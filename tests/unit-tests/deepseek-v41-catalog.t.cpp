// Spec272 T02 batch 2: the DeepSeek-V4.1 NativeRequestCatalog route (C1) and
// the facts-derived role/state binding (C3).
//
// Every case drives the real `NativeRequestCatalog::load` path with a complete,
// synthetic but self-consistent ONNX source and catalog JSON:
//
//   * a legal two-stage catalog parses the versioned `deepseek_v41` facts,
//     derives the sealed candidate from the inspected graph, resolves the
//     `h`/`pre_mix` handoff as forced upstream region outputs, binds the
//     facts-derived state map and hands it to the maintained role preparer;
//   * the prepared planning cache is reused for the same layout and a repeated
//     load reproduces the same sealed identities;
//   * unknown schemas, a missing facts section, adapter/kind drift, cut 24,
//     state name/dtype/shape contradictions, a missing `h`/`pre_mix` handoff and
//     digest drift are all rejected before any partial candidate is published;
//   * a minimal ONNX_SOURCE catalog still loads and enumerates unchanged.
//
// The fixture writes no files. The ONNX graph is built inline and the JSON is
// passed straight to the production loader.

#include "tests/boost-test.hpp"

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-catalog.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-facts.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-split.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/NativeOnnxRecipeAssembler.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeModelRunner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestCatalog.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestPreparation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRunnerPreparation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-entry-runner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-generation-feedback.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-whole-region-entry.hpp"
#include "tests/fixtures/spec182/native-model-fixture.hpp"

#include <onnx/onnx_pb.h>

#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace ndnsf::di;
using ndnsf::di::deepseek::DeepSeekV41Facts;
using ndnsf::di::deepseek::DeepSeekV41StateSlot;
using ndnsf::di::deepseek::DeepSeekV41ValidRegionKind;

constexpr const char* ROLE0 = "/deepseek/pipeline/stage/0";
constexpr const char* ROLE1 = "/deepseek/pipeline/stage/1";
constexpr const char* MODEL_NAME = "deepseek-v41-catalog-toy";
constexpr const char* REVISION = "1bae0e1088993b9b82de08f59de5be5a34e42170";

std::string
digest(const std::string& value)
{
  return nativePlanningDigest(value);
}

NativeAssemblyControl
assemblyControl()
{
  return {std::chrono::steady_clock::now() + std::chrono::minutes(2), [] {},
          8U << 20, 8U << 20};
}

NativeRequestControl
requestControl()
{
  return {"/fixture/deepseek-v41-catalog", 1,
          std::chrono::steady_clock::now() + std::chrono::minutes(1), {}};
}

/** One layer of the synthetic DeepSeek-V4.1 schedule. */
struct LayerSchedule
{
  const char* attention = "SWA";
  const char* compression = "none";
  bool engram = false;
  std::optional<std::uint64_t> kvProducer;
  std::optional<std::uint64_t> indexKProducer;
  std::optional<std::uint64_t> candidateMaskProducer;
  bool indexSource = false;
  bool candidateSource = false;
  bool candidateConsumer = false;
};

/** Contract section 1 toy: SWA,Full2,Reuse2,Reindex2 / Full1+Candidates,Reuse1. */
std::vector<LayerSchedule>
toySchedule()
{
  std::vector<LayerSchedule> schedule(8);
  LayerSchedule full2;
  full2.attention = "FULL";
  full2.compression = "ratio2";
  full2.engram = true;
  full2.kvProducer = 1;
  full2.indexKProducer = 1;
  full2.indexSource = true;
  schedule[1] = full2;
  LayerSchedule reuse2;
  reuse2.attention = "REUSE";
  reuse2.compression = "ratio2";
  reuse2.kvProducer = 1;
  reuse2.indexKProducer = 1;
  schedule[2] = reuse2;
  LayerSchedule reindex2;
  reindex2.attention = "REINDEX";
  reindex2.compression = "ratio2";
  reindex2.kvProducer = 1;
  reindex2.indexKProducer = 1;
  reindex2.indexSource = true;
  schedule[3] = reindex2;
  LayerSchedule full1;
  full1.attention = "FULL";
  full1.compression = "ratio1";
  full1.engram = true;
  full1.kvProducer = 4;
  full1.indexKProducer = 4;
  full1.indexSource = true;
  full1.candidateSource = true;
  full1.candidateMaskProducer = 4;
  schedule[4] = full1;
  for (std::uint64_t index = 5; index < 8; ++index) {
    LayerSchedule layer;
    layer.attention = index == 6 ? "REINDEX" : "REUSE";
    layer.compression = "ratio1";
    layer.kvProducer = 4;
    layer.indexKProducer = 4;
    layer.indexSource = index == 6;
    layer.candidateConsumer = true;
    layer.candidateMaskProducer = 4;
    schedule[index] = layer;
  }
  return schedule;
}

/** Contract section 1 official 40-layer schedule; cut 24 is dependency-unsafe. */
std::vector<LayerSchedule>
officialSchedule()
{
  const std::set<std::uint64_t> fullOwners{2, 8, 14, 20};
  const std::set<std::uint64_t> reindexLayers{24, 28, 32, 36};
  std::vector<LayerSchedule> schedule(40);
  std::uint64_t owner = 0;
  for (std::uint64_t index = 0; index < 40; ++index) {
    LayerSchedule layer;
    if (index < 2 || index >= 37) {
      layer.attention = "SWA";
      layer.compression = "none";
    }
    else if (fullOwners.count(index)) {
      layer.attention = "FULL";
      layer.compression = "ratio2";
      layer.kvProducer = index;
      layer.indexKProducer = index;
      layer.indexSource = true;
      owner = index;
      if (index == 20) {
        layer.candidateSource = true;
        layer.candidateMaskProducer = index;
      }
    }
    else {
      layer.attention = reindexLayers.count(index) ? "REINDEX" : "REUSE";
      layer.compression = "ratio2";
      layer.kvProducer = owner;
      layer.indexKProducer = owner;
      layer.indexSource = reindexLayers.count(index);
      if (reindexLayers.count(index)) {
        layer.candidateConsumer = true;
        layer.candidateMaskProducer = owner;
      }
    }
    layer.engram = index == 1 || index == 14;
    schedule[index] = layer;
  }
  return schedule;
}

struct SlotSpec
{
  std::string name;
  std::string dtype;
  std::vector<std::int64_t> shape;
  const char* region = "count";
  std::uint64_t capacity = 1;
  std::uint64_t ratio = 0;
};

std::uint64_t
ratioOf(const std::string& compression)
{
  return compression == "ratio2" ? 2 : (compression == "ratio1" ? 1 : 0);
}

std::vector<SlotSpec>
slotsOf(std::uint64_t index, const LayerSchedule& layer)
{
  const auto prefix = "layer" + std::to_string(index) + ".";
  std::vector<SlotSpec> slots;
  slots.push_back({prefix + "window_kv", "float32", {1, 4, 16}, "window", 4, 0});
  slots.push_back({prefix + "window_cursor", "int64", {1}, "count", 1, 0});
  if (std::string(layer.attention) != "SWA") {
    const auto ratio = ratioOf(layer.compression);
    slots.push_back({prefix + "compress_kv", "float32", {1, 8, 16}, "compressed-group", 0,
                     ratio});
    slots.push_back({prefix + "index_k", "float32", {1, 8, 8}, "compressed-group", 0, ratio});
    slots.push_back({prefix + "compress_len", "int64", {1}, "count", 1, 0});
  }
  if (layer.engram)
    slots.push_back({prefix + "engram_tail", "int64", {1, 4}, "prefix-tail", 4, 0});
  return slots;
}

std::string
nodeId(std::uint64_t layer, const std::string& suffix)
{
  return "layer-" + std::to_string(layer) + suffix;
}

std::vector<std::string>
layerNodeIds(std::uint64_t index, const LayerSchedule& layer)
{
  std::vector<std::string> ids;
  for (const auto& slot : slotsOf(index, layer)) {
    const auto separator = slot.name.find('.');
    ids.push_back(nodeId(index, "/state/" + slot.name.substr(separator + 1)));
  }
  ids.push_back(nodeId(index, ""));
  ids.push_back(nodeId(index, "/pre_mix"));
  // Every layer consumes the request token ids for its Engram/embedding path, so
  // each role's source boundary exposes the same token port.  The C4 plan then
  // declares EPOCH_INPUT per role and token feedback has two consumers.
  ids.push_back(nodeId(index, "/token"));
  return ids;
}

NativeJson
slotJson(const SlotSpec& slot)
{
  return NativeJson{{"name", slot.name},
                    {"dtype", slot.dtype},
                    {"shape", slot.shape},
                    {"validRegion", NativeJson{{"kind", slot.region},
                                               {"capacity", slot.capacity},
                                               {"ratio", slot.ratio}}}};
}

NativeJson
buildFactsJson(const std::vector<LayerSchedule>& schedule,
               const std::vector<std::uint64_t>& legalCuts,
               const std::string& modelName = MODEL_NAME,
               const std::string& revision = REVISION)
{
  NativeJson layers = NativeJson::array();
  std::vector<std::uint64_t> engramLayers;
  for (std::size_t index = 0; index < schedule.size(); ++index) {
    const auto& layer = schedule.at(index);
    if (layer.engram)
      engramLayers.push_back(index);
    NativeJson nodes = NativeJson::array();
    for (const auto& id : layerNodeIds(index, layer))
      nodes.push_back(id);
    NativeJson slots = NativeJson::array();
    for (const auto& slot : slotsOf(index, layer))
      slots.push_back(slotJson(slot));
    layers.push_back(NativeJson{
      {"index", index},
      {"attention", layer.attention},
      {"compression", layer.compression},
      {"engram", layer.engram},
      {"nodes", std::move(nodes)},
      {"kvProducer", layer.kvProducer ? NativeJson(*layer.kvProducer) : NativeJson(nullptr)},
      {"indexKProducer",
       layer.indexKProducer ? NativeJson(*layer.indexKProducer) : NativeJson(nullptr)},
      {"candidateMaskProducer",
       layer.candidateMaskProducer ? NativeJson(*layer.candidateMaskProducer)
                                   : NativeJson(nullptr)},
      {"indexSource", layer.indexSource},
      {"candidateSource", layer.candidateSource},
      {"candidateConsumer", layer.candidateConsumer},
      {"stateSlots", std::move(slots)}});
  }
  return NativeJson{
    {"schema", DeepSeekV41Facts::SCHEMA},
    {"adapterId", "deepseek-v41"},
    {"modelName", modelName},
    {"revision", revision},
    {"layerCount", schedule.size()},
    {"hiddenSize", 64},
    {"engram", NativeJson{{"layers", engramLayers}, {"layout", "engram-token-prefix-v1"}}},
    {"generation", NativeJson{{"tokenInputName", "input_ids"},
                              {"vocabularySize", 64},
                              {"eosTokenIds", std::vector<std::int64_t>{1}},
                              {"positionInputPolicy", ""},
                              {"maxContextTokens", 32}}},
    {"nonModelInputMaxBytes", 16U << 20},
    {"nonModelInputMaxTensors", 4096},
    {"layers", std::move(layers)},
    {"legalWholeLayerCuts", legalCuts}};
}

int
elementType(const std::string& dtype)
{
  if (dtype == "float32")
    return onnx::TensorProto::FLOAT;
  if (dtype == "int64")
    return onnx::TensorProto::INT64;
  if (dtype == "float16")
    return onnx::TensorProto::FLOAT16;
  std::abort();
}

void
addValueInfo(onnx::ValueInfoProto* value, const std::string& name, int type,
             const std::vector<std::int64_t>& shape)
{
  value->set_name(name);
  auto* tensor = value->mutable_type()->mutable_tensor_type();
  tensor->set_elem_type(type);
  for (const auto dimension : shape)
    tensor->mutable_shape()->add_dim()->set_dim_value(dimension);
}

void
addInput(onnx::GraphProto* graph, const std::string& name, int type,
         const std::vector<std::int64_t>& shape)
{
  addValueInfo(graph->add_input(), name, type, shape);
}

void
addOutput(onnx::GraphProto* graph, const std::string& name, int type,
          const std::vector<std::int64_t>& shape)
{
  addValueInfo(graph->add_output(), name, type, shape);
}

void
addIdentity(onnx::GraphProto* graph, const std::string& name, const std::string& input,
            const std::string& output)
{
  auto* node = graph->add_node();
  node->set_name(name);
  node->set_op_type("Identity");
  node->add_input(input);
  node->add_output(output);
}

/** Physical state tensor name; the semantic successor is declared separately. */
std::string
stateInputName(const std::string& slotName)
{
  return "state/" + slotName + ".in";
}

std::string
stateOutputName(const std::string& slotName)
{
  return "state/" + slotName + ".out";
}

/** Activation/pre-mix tensor name after one layer.
 *
 * The stage handoff at `handoffCut` is always named `h`/`pre_mix`; every other
 * layer keeps a layer-local name and the terminal layer produces `logits`.
 */
std::string
activationOutput(std::uint64_t layer, bool premix, std::uint64_t handoffCut,
                 std::uint64_t lastLayer)
{
  if (!premix) {
    if (layer + 1 == handoffCut)
      return "h";
    if (layer == lastLayer)
      return "logits";
    return "act.layer" + std::to_string(layer);
  }
  if (layer + 1 == handoffCut)
    return "pre_mix";
  return "pm.layer" + std::to_string(layer);
}

struct BuiltGraph
{
  std::vector<std::uint8_t> bytes;
  NativeJson nodeMapping = NativeJson::object();
};

/** Build the synthetic two-role source graph.
 *
 * The activation and pre-mix chains run through every layer; layers 3 and 4
 * exchange exactly `h` and `pre_mix`. State slots are a graph input consumed by
 * their owner layer and a graph output produced by it, so every slot has a real
 * physical input and successor tensor.
 *
 * `omitPremixHandoff` makes layer 4 consume `h` on its pre-mix chain instead of
 * the predecessor pre-mix, which drops `pre_mix` from the role frontier.
 */
BuiltGraph
buildGraph(const std::vector<LayerSchedule>& schedule, bool omitPremixHandoff,
           std::uint64_t handoffCut)
{
  const auto lastLayer = static_cast<std::uint64_t>(schedule.size() - 1);
  const auto previous = [&] (std::uint64_t layer, bool premix) {
    return activationOutput(layer - 1, premix, handoffCut, lastLayer);
  };
  onnx::ModelProto model;
  model.set_ir_version(8);
  model.set_producer_name("spec272-deepseek-v41-catalog-fixture");
  model.add_opset_import()->set_version(17);
  auto* graph = model.mutable_graph();
  graph->set_name("spec272-deepseek-v41-catalog");
  BuiltGraph result;

  for (std::size_t index = 0; index < schedule.size(); ++index) {
    for (const auto& slot : slotsOf(index, schedule.at(index))) {
      addInput(graph, stateInputName(slot.name), elementType(slot.dtype), slot.shape);
      addOutput(graph, stateOutputName(slot.name), elementType(slot.dtype), slot.shape);
    }
  }
  addInput(graph, "input.activation", onnx::TensorProto::FLOAT, {1, 7, 64});
  addInput(graph, "input.pre_mix", onnx::TensorProto::FLOAT, {1, 7, 4});
  addInput(graph, "input_ids", onnx::TensorProto::INT64, {1, 7});
  addOutput(graph, "logits", onnx::TensorProto::FLOAT, {1, 7, 64});

  for (std::size_t index = 0; index < schedule.size(); ++index) {
    const auto layer = static_cast<std::uint64_t>(index);
    for (const auto& slot : slotsOf(index, schedule.at(index))) {
      const auto separator = slot.name.find('.');
      const auto id = nodeId(layer, "/state/" + slot.name.substr(separator + 1));
      addIdentity(graph, id, stateInputName(slot.name), stateOutputName(slot.name));
      result.nodeMapping[id] = std::vector<std::uint64_t>{graph->node_size() - 1};
    }
    const auto actInput = index == 0 ? std::string("input.activation")
                                     : previous(layer, false);
    addIdentity(graph, nodeId(layer, ""), actInput,
                activationOutput(layer, false, handoffCut, lastLayer));
    result.nodeMapping[nodeId(layer, "")] =
      std::vector<std::uint64_t>{graph->node_size() - 1};
    addIdentity(graph, nodeId(layer, "/token"), "input_ids",
                "tokens.used." + std::to_string(layer));
    result.nodeMapping[nodeId(layer, "/token")] =
      std::vector<std::uint64_t>{graph->node_size() - 1};
    const auto premixInput = index == 0 ? std::string("input.pre_mix")
      : (omitPremixHandoff && layer == handoffCut ? "h" : previous(layer, true));
    addIdentity(graph, nodeId(layer, "/pre_mix"), premixInput,
                activationOutput(layer, true, handoffCut, lastLayer));
    result.nodeMapping[nodeId(layer, "/pre_mix")] =
      std::vector<std::uint64_t>{graph->node_size() - 1};
  }

  const auto wire = model.SerializeAsString();
  result.bytes.assign(wire.begin(), wire.end());
  return result;
}

NativeModelDescriptor
descriptorWithGraph(const std::string& modelName, const std::string& revision,
                    const std::string& graphDigest)
{
  auto value = fixture::completeModel({modelName, digest("content|" + modelName),
                                       digest("semantics|" + modelName), graphDigest, "onnx",
                                       "float32", "deepseek-v41", "1"});
  value.sourceRevision = revision;
  return value;
}

NativeJson
resourceProfile()
{
  return NativeJson{{"backends", std::vector<std::string>{"onnxruntime"}},
                    {"weight_bytes", 1},
                    {"workspace_bytes", 1},
                    {"kv_bytes", 0},
                    {"activation_bytes", 1},
                    {"transient_bytes", 0},
                    {"safety_margin", 1.1}};
}

NativeJson
stateRolesJson(const NativeStateTensorMapping::Roles::mapped_type& slots)
{
  NativeJson values = NativeJson::object();
  for (const auto& item : slots)
    values[item.first] = item.second;
  return values;
}

struct CatalogFixture
{
  std::vector<std::uint8_t> bytes;
  NativeModelDescriptor descriptor;
  NativeJson facts;
  std::string catalogText;
  std::string canonicalGraphDigest;
};

/** Assemble a complete synthetic catalog from the same schedule that built the
 * ONNX graph. */
CatalogFixture
makeCatalog(const std::vector<LayerSchedule>& schedule,
            const std::vector<std::uint64_t>& legalCuts, std::uint64_t cut,
            const std::string& modelName = MODEL_NAME,
            const std::string& revision = REVISION, bool omitPremixHandoff = false)
{
  CatalogFixture fixture;
  const auto built = buildGraph(schedule, omitPremixHandoff, cut);
  fixture.bytes = built.bytes;
  NativeCanonicalSource source;
  source.modelBytes = built.bytes;
  const auto control = assemblyControl();
  const auto identity = canonicalOnnxSourceIdentity(source, control);
  fixture.canonicalGraphDigest = identity.graphDigest;
  fixture.descriptor = descriptorWithGraph(modelName, revision, identity.graphDigest);
  fixture.facts = buildFactsJson(schedule, legalCuts, modelName, revision);
  auto parsedFacts = DeepSeekV41Facts::fromJson(nativeCanonicalJson(fixture.facts));

  NativeStateTensorMapping mapping;
  NativeJson resources = NativeJson::object();
  for (std::size_t index = 0; index < schedule.size(); ++index) {
    const auto role = index < cut ? ROLE0 : ROLE1;
    for (const auto& slot : slotsOf(index, schedule.at(index))) {
      mapping.inputs[role][slot.name] = {stateInputName(slot.name)};
      mapping.outputs[role][slot.name] = {stateOutputName(slot.name)};
    }
  }
  resources[ROLE0] = resourceProfile();
  resources[ROLE1] = resourceProfile();
  NativeJson stateInputs = NativeJson::object();
  NativeJson stateOutputs = NativeJson::object();
  for (const auto& role : {ROLE0, ROLE1}) {
    stateInputs[role] = stateRolesJson(mapping.inputs.at(role));
    stateOutputs[role] = stateRolesJson(mapping.outputs.at(role));
  }

  const NativeJson configuration{
    {"schema", "ndnsf-di-native-request-catalog-v1"},
    {"model", nativeParseJson(fixture.descriptor.canonicalJson())},
    {"source", {{"data_name", "/fixture/deepseek-v41/source"},
                {"digest", nativePlanningDigest(fixture.bytes.data(), fixture.bytes.size())},
                {"model_manifest_digest", digest("deepseek-v41-fixture-manifest")},
                {"canonical_graph_digest", fixture.canonicalGraphDigest}}},
    {"recipe", {{"artifact_profile_digest", digest("deepseek-v41-fixture-profile")},
                {"assembler_descriptor_digest", digest("deepseek-v41-fixture-assembler-v1")},
                {"backend_abi", "fixture-abi"},
                {"precision", fixture.descriptor.precision},
                {"quantization", fixture.descriptor.quantizationSubtype},
                {"layout", "NCHW"},
                {"padding", "none"},
                {"protection_epoch", "fixture-epoch"},
                {"max_source_bytes", 8U << 20},
                {"max_assembled_bytes", 8U << 20},
                {"max_nodes", 4096}}},
    {"publication", {{"artifact_root", "/fixture/artifacts"}}},
    {"input_format", "JSON"},
    {"max_payload_bytes", 128},
    {"splitter", {{"kind", "DEEPSEEK_V41"},
                  {"roles", std::vector<std::string>{ROLE0, ROLE1}},
                  {"input_ingress_role", ROLE0},
                  {"result_egress_role", ROLE1},
                  {"layer_cut", cut},
                  {"boundary_outputs", std::vector<std::string>{"h", "pre_mix"}},
                  {"facts_digest", parsedFacts.digest()},
                  {"artifact_digests_by_role",
                   NativeJson{{ROLE0, std::vector<std::string>{digest("artifact-0")}},
                              {ROLE1, std::vector<std::string>{digest("artifact-1")}}}},
                  {"fragment_digests_by_role",
                   NativeJson{{ROLE0, digest("fragment-0")},
                              {ROLE1, digest("fragment-1")}}},
                  {"resources_by_role", std::move(resources)}}},
    {"deepseek_v41", fixture.facts},
    {"node_mapping", built.nodeMapping},
    {"state_inputs", stateInputs},
    {"state_outputs", stateOutputs}};
  fixture.catalogText = nativeCanonicalJson(configuration);
  return fixture;
}

NativeRequestCatalog
loadCatalog(const CatalogFixture& fixture)
{
  NativeCanonicalSource source;
  source.modelBytes = fixture.bytes;
  return NativeRequestCatalog::load(fixture.catalogText, std::move(source),
                                    assemblyControl());
}

NativeRequestCatalog
loadCatalogText(const std::string& catalogText, const std::vector<std::uint8_t>& bytes)
{
  NativeCanonicalSource source;
  source.modelBytes = bytes;
  return NativeRequestCatalog::load(catalogText, std::move(source), assemblyControl());
}

template <typename Callable>
std::string
expectRejected(Callable&& call)
{
  std::string message;
  bool threw = false;
  try {
    call();
  }
  catch (const std::exception& error) {
    threw = true;
    message = error.what();
  }
  BOOST_REQUIRE_MESSAGE(threw, "expected the catalog load to be rejected");
  return message;
}

const NativeSelectionRoleV3&
roleNamed(const std::vector<NativeSelectionRoleV3>& roles, const std::string& name)
{
  const auto found = std::find_if(roles.begin(), roles.end(),
                                 [&] (const auto& role) { return role.role == name; });
  BOOST_REQUIRE_MESSAGE(found != roles.end(), "prepared role " + name + " is absent");
  return *found;
}

bool
hasPort(const std::vector<NativeAssemblyTensorContractV3>& ports, const std::string& name)
{
  return std::any_of(ports.begin(), ports.end(),
                     [&] (const auto& port) { return port.name == name; });
}

const NativeTensorContract*
findContract(const std::vector<NativeTensorContract>& contracts, const std::string& name)
{
  const auto found = std::find_if(contracts.begin(), contracts.end(),
                                  [&] (const auto& contract) { return contract.name == name; });
  return found == contracts.end() ? nullptr : &*found;
}

/** Locate the fact slot of one layer. */
const DeepSeekV41StateSlot&
factSlot(const DeepSeekV41Facts& facts, std::uint64_t layer, const std::string& name)
{
  for (const auto& slot : facts.layerAt(layer).stateSlots)
    if (slot.name == name)
      return slot;
  BOOST_FAIL("model facts have no state slot " + name);
  return facts.layerAt(layer).stateSlots.front();
}

NativeJson
mutatedCatalog(const CatalogFixture& fixture)
{
  return nativeParseJson(fixture.catalogText);
}

std::string
refreshedFactsDigest(NativeJson& catalog)
{
  const auto facts =
    DeepSeekV41Facts::fromJson(nativeCanonicalJson(catalog.at("deepseek_v41")));
  catalog["splitter"]["facts_digest"] = facts.digest();
  return facts.digest();
}

} // namespace

BOOST_AUTO_TEST_SUITE(Spec272DeepSeekCatalog)

BOOST_AUTO_TEST_CASE(LegalCatalogSealsTheTwoStageLayoutAndHandoff)
{
  const auto fixture = makeCatalog(toySchedule(), {4}, 4);
  const auto loaded = loadCatalog(fixture);
  BOOST_REQUIRE(loaded.cooperativeSplitter);
  BOOST_CHECK_EQUAL(loaded.cooperativeSplitter->identity().name, "native-deepseek-v41-split");
  BOOST_CHECK_EQUAL(loaded.model.descriptor.adapterId, "deepseek-v41");
  BOOST_CHECK_EQUAL(loaded.model.descriptor.sourceRevision, REVISION);
  BOOST_REQUIRE(loaded.planningCache);
  BOOST_REQUIRE_EQUAL(loaded.planningCache->candidates.size(), 1U);
  const auto& prepared = loaded.planningCache->candidates.front();
  const auto& candidate = prepared.candidate;
  BOOST_REQUIRE_EQUAL(candidate.executionPlan.roles.size(), 2U);
  BOOST_CHECK_EQUAL(candidate.inputIngressRole, ROLE0);
  BOOST_CHECK_EQUAL(candidate.resultEgressRole, ROLE1);
  BOOST_CHECK_EQUAL(candidate.graphDigest, loaded.model.graph.graphDigest);
  BOOST_CHECK_EQUAL(candidate.candidateDigest, candidate.computedDigest());

  // The role boundary is exactly the two stage-handoff tensors the contract
  // names, and the candidate's node partition follows the layer cut.
  const std::vector<std::string> expectedFrontier{"h", "pre_mix"};
  BOOST_CHECK_EQUAL_COLLECTIONS(candidate.crossPartitionTensors.begin(),
                                candidate.crossPartitionTensors.end(),
                                expectedFrontier.begin(), expectedFrontier.end());
  BOOST_CHECK_EQUAL(candidate.nodeRoles.at(nodeId(3, "")), ROLE0);
  BOOST_CHECK_EQUAL(candidate.nodeRoles.at(nodeId(3, "/pre_mix")), ROLE0);
  BOOST_CHECK_EQUAL(candidate.nodeRoles.at(nodeId(4, "")), ROLE1);
  BOOST_CHECK_EQUAL(candidate.nodeRoles.at(nodeId(4, "/pre_mix")), ROLE1);
  BOOST_CHECK_EQUAL(candidate.nodeRoles.at(nodeId(3, "/state/window_kv")), ROLE0);
  BOOST_CHECK_EQUAL(candidate.nodeRoles.at(nodeId(4, "/state/window_kv")), ROLE1);

  BOOST_REQUIRE_EQUAL(prepared.roles.size(), 2U);
  const auto& upstream = roleNamed(prepared.roles, ROLE0);
  const auto& downstream = roleNamed(prepared.roles, ROLE1);
  // C3: the forced upstream region outputs carry the handoff, and the downstream
  // role expects them as inputs.
  BOOST_CHECK(hasPort(upstream.expectedOutputs, "h"));
  BOOST_CHECK(hasPort(upstream.expectedOutputs, "pre_mix"));
  BOOST_CHECK(hasPort(downstream.expectedInputs, "h"));
  BOOST_CHECK(hasPort(downstream.expectedInputs, "pre_mix"));
  BOOST_CHECK_EQUAL(upstream.roleKind, "PIPELINE_RANGE");
  BOOST_CHECK_EQUAL(upstream.layerBegin, 0U);
  BOOST_CHECK_EQUAL(upstream.layerEnd, 4U);
  BOOST_CHECK_EQUAL(downstream.layerBegin, 4U);
  BOOST_CHECK_EQUAL(downstream.layerEnd, 8U);

  // The facts-derived state contract reaches the assembler: semantic slot
  // `layer0.window_kv` is bound to its physical input tensor and successor
  // output tensor with the model-fact dtype/shape.
  const auto facts = DeepSeekV41Facts::fromJson(nativeCanonicalJson(fixture.facts));
  const auto& windowSlot = factSlot(facts, 0, "layer0.window_kv");
  BOOST_CHECK(windowSlot.validRegion == DeepSeekV41ValidRegionKind::WINDOW);
  BOOST_CHECK_EQUAL(windowSlot.capacity, 4U);
  const auto* inputContract =
    findContract(candidate.roleStateInputsByRole.at(ROLE0), stateInputName("layer0.window_kv"));
  BOOST_REQUIRE(inputContract != nullptr);
  BOOST_CHECK_EQUAL(inputContract->dtype, windowSlot.dtype);
  BOOST_CHECK(inputContract->shape.size() == windowSlot.shape.size());
  const auto* outputContract =
    findContract(candidate.roleStateOutputsByRole.at(ROLE0), stateOutputName("layer0.window_kv"));
  BOOST_REQUIRE(outputContract != nullptr);
  BOOST_CHECK_EQUAL(outputContract->dtype, windowSlot.dtype);
  // The sealed one-layout state map is the semantic-name to physical-tensor
  // successor mapping that the catalog admitted.
  BOOST_CHECK_EQUAL(loaded.stateMapping.inputs.at(ROLE0).at("layer0.window_kv").front(),
                    stateInputName("layer0.window_kv"));
  BOOST_CHECK_EQUAL(loaded.stateMapping.outputs.at(ROLE0).at("layer0.window_kv").front(),
                    stateOutputName("layer0.window_kv"));
  BOOST_CHECK(hasPort(upstream.expectedInputs, stateInputName("layer0.window_kv")));
  BOOST_CHECK(hasPort(upstream.expectedOutputs, stateOutputName("layer0.window_kv")));

  // Exactly one state map is sealed for this layout, and it covers every fact
  // slot of both roles exactly once (name/dtype/shape declarations plus the
  // physical successor mapping).
  std::size_t upstreamSlots = 0;
  std::size_t downstreamSlots = 0;
  for (std::uint64_t layer = 0; layer < facts.layerCount; ++layer) {
    (layer < 4 ? upstreamSlots : downstreamSlots) += facts.layerAt(layer).stateSlots.size();
  }
  BOOST_CHECK_EQUAL(loaded.stateMapping.inputs.size(), 2U);
  BOOST_CHECK_EQUAL(loaded.stateMapping.outputs.size(), 2U);
  BOOST_CHECK_EQUAL(loaded.stateMapping.inputs.at(ROLE0).size(), upstreamSlots);
  BOOST_CHECK_EQUAL(loaded.stateMapping.outputs.at(ROLE0).size(), upstreamSlots);
  BOOST_CHECK_EQUAL(loaded.stateMapping.inputs.at(ROLE1).size(), downstreamSlots);
  BOOST_CHECK_EQUAL(loaded.stateMapping.outputs.at(ROLE1).size(), downstreamSlots);
  BOOST_CHECK_EQUAL(candidate.roleStateInputsByRole.at(ROLE0).size(), upstreamSlots);
  BOOST_CHECK_EQUAL(candidate.roleStateOutputsByRole.at(ROLE0).size(), upstreamSlots);
  BOOST_CHECK_EQUAL(candidate.roleStateInputsByRole.at(ROLE1).size(), downstreamSlots);
  BOOST_CHECK_EQUAL(candidate.roleStateOutputsByRole.at(ROLE1).size(), downstreamSlots);
  std::size_t factNodes = 0;
  for (const auto& layer : facts.layers)
    factNodes += layer.nodes.size();
  BOOST_CHECK_EQUAL(loaded.model.graph.nodes.size(), factNodes);

  // The source-region port itself exposes both handoff tensors as outputs of
  // the upstream region and inputs of the downstream region.
  std::vector<std::string> upstreamNodes;
  for (const auto& id : loaded.model.graph.topologicalOrder)
    if (candidate.nodeRoles.at(id) == ROLE0)
      upstreamNodes.push_back(id);
  const auto boundary = loaded.preparation->sourceRegion(
    loaded.model, upstreamNodes, {"h", "pre_mix"}, requestControl());
  BOOST_CHECK_EQUAL(boundary.outputs.count("h"), 1U);
  BOOST_CHECK_EQUAL(boundary.outputs.count("pre_mix"), 1U);
  BOOST_CHECK(!boundary.identityDigest.empty());

  // The catalog's own splitter re-enumerates the sealed candidate.
  BOOST_REQUIRE(loaded.cooperativeSplitter);
  const auto enumerated = loaded.cooperativeSplitter->enumerate(
    loaded.model.descriptor, loaded.model.graph, NativeCandidateBudget{8, 1000, 1},
    ExtensionControl{std::chrono::steady_clock::time_point::max(), {}});
  BOOST_REQUIRE_EQUAL(enumerated.size(), 1U);
  // The splitter re-enumerates its own sealed (pre-binding) candidate; the
  // catalog's prepared candidate is that same layout after the facts-derived
  // state contracts are bound and resealed.
  BOOST_CHECK_EQUAL(enumerated.front().candidateDigest,
                    enumerated.front().computedDigest());
  BOOST_CHECK_EQUAL_COLLECTIONS(enumerated.front().crossPartitionTensors.begin(),
                                enumerated.front().crossPartitionTensors.end(),
                                expectedFrontier.begin(), expectedFrontier.end());
}

BOOST_AUTO_TEST_CASE(SealsThePerRoleV2StepPlanAndTokenFeedback)
{
  const auto fixture = makeCatalog(toySchedule(), {4}, 4);
  const auto loaded = loadCatalog(fixture);
  BOOST_REQUIRE(loaded.planningCache);
  BOOST_REQUIRE_EQUAL(loaded.planningCache->candidates.size(), 1U);
  const auto& prepared = loaded.planningCache->candidates.front();
  const auto& plan = prepared.candidate.executionPlan;
  const auto facts = DeepSeekV41Facts::fromJson(nativeCanonicalJson(fixture.facts));

  // C4: one V2 step template, one whole-region CALL per role, no node cuts.
  BOOST_CHECK_EQUAL(plan.stepPlanVersion, NATIVE_STEP_PLAN_VERSION_V2);
  BOOST_REQUIRE_EQUAL(plan.roles.size(), 2U);
  BOOST_REQUIRE_EQUAL(plan.steps.size(), 2U);
  BOOST_REQUIRE_EQUAL(plan.stageLayout.size(), 2U);
  BOOST_CHECK_EQUAL(plan.tensorDegree, 1U);
  BOOST_CHECK_EQUAL(plan.modelFamily, "deepseek-v41");
  plan.validateSteps();
  for (std::size_t index = 0; index < plan.steps.size(); ++index) {
    const auto& step = plan.steps.at(index);
    const auto& stage = plan.stageLayout.at(index);
    BOOST_CHECK_EQUAL(step.unitId, plan.roles.at(index));
    BOOST_CHECK_EQUAL(step.operation, "CALL_SUBGRAPH");
    BOOST_CHECK_EQUAL(step.artifactEntry, step.unitId + "/artifact/0");
    BOOST_CHECK(step.onnxNodeIndices.empty());
    BOOST_CHECK_EQUAL(stage.degree(), 1U);
    BOOST_CHECK_EQUAL(stage.unitRoleIds.front(), step.unitId);
    std::uint64_t slots = 0;
    for (std::uint64_t layer = 0; layer < facts.layerCount; ++layer) {
      const auto begin = index == 0 ? 0 : 4;
      const auto end = index == 0 ? 4 : 8;
      if (layer >= begin && layer < end) slots += facts.layerAt(layer).stateSlots.size();
    }
    BOOST_CHECK_EQUAL(step.localStateSlots.size(), slots);
    bool token = false;
    for (const auto& slot : step.inputSlots) {
      if (slot.slotId == "input_ids") {
        token = true;
        BOOST_CHECK_EQUAL(slot.source, "EPOCH_INPUT");
      }
    }
    BOOST_CHECK(token);
  }
  const auto& upstream = plan.steps.front();
  const auto& downstream = plan.steps.back();
  BOOST_CHECK_EQUAL(plan.roles.front(), ROLE0);
  BOOST_CHECK_EQUAL(plan.roles.back(), ROLE1);
  for (const auto& name : {"h", "pre_mix"}) {
    const auto input = std::find_if(downstream.inputSlots.begin(),
      downstream.inputSlots.end(), [&name] (const auto& slot) { return slot.slotId == name; });
    BOOST_REQUIRE(input != downstream.inputSlots.end());
    BOOST_CHECK_EQUAL(input->source, "REMOTE_STEP");
    BOOST_CHECK_EQUAL(input->producerStepId, upstream.stepId);
    BOOST_CHECK_EQUAL(input->producerSlotId, name);
    const auto output = std::find_if(upstream.outputSlots.begin(),
      upstream.outputSlots.end(), [&name] (const auto& slot) { return slot.slotId == name; });
    BOOST_REQUIRE(output != upstream.outputSlots.end());
    BOOST_CHECK_EQUAL(output->dtype, input->dtype);
    BOOST_CHECK_EQUAL(output->layoutDigest, input->layoutDigest);
  }
  BOOST_CHECK_EQUAL(plan.dependencies.size(), 2U);
  for (const auto& dependency : plan.dependencies) {
    BOOST_CHECK_EQUAL(dependency.operationKind, "PIPELINE");
    BOOST_CHECK_EQUAL(dependency.consumers.front(), ROLE1);
    BOOST_CHECK_EQUAL(dependency.producerStepId, upstream.stepId);
    BOOST_CHECK_EQUAL(dependency.consumerStepId, downstream.stepId);
  }

  // C4: the prepared plan also carries the facts-derived state contract that the
  // request-time check and the runner metadata use.
  const auto states = deepseek::buildDeepSeekV41StateContract(
    facts, prepared.candidate, prepared.roles);
  std::size_t totalSlots = 0;
  for (const auto& layer : facts.layers) totalSlots += layer.stateSlots.size();
  BOOST_CHECK_EQUAL(states.stateInputNames.size(), totalSlots);
  BOOST_CHECK_EQUAL(states.stateOutputNames.size(), totalSlots);
  BOOST_CHECK_EQUAL(states.successorInputByOutput.size(), totalSlots);
  const auto parsePairs = [] (const std::string& encoded) {
    std::map<std::string, std::string> pairs;
    for (const auto& pair : parseNativeStateSuccessorMap(encoded))
      pairs.emplace(pair.first, pair.second);
    return pairs;
  };
  std::map<std::string, std::string> expectedInputToOutput;
  for (std::size_t index = 0; index < states.stateInputNames.size(); ++index)
    expectedInputToOutput.emplace(states.stateInputNames.at(index),
                                  states.stateOutputNames.at(index));
  BOOST_CHECK(parsePairs(states.stateSuccessorMap) == expectedInputToOutput);

  // The existing generation feedback helper binds exactly one TOKEN_FEEDBACK
  // edge per token-consuming role.
  auto feedbackPlan = plan;
  const auto feedbackProviders = std::map<std::string, std::string>{
    {ROLE0, "/fixture/provider-0"}, {ROLE1, "/fixture/provider-1"}};
  deepseek::bindDeepSeekV41GenerationFeedback(feedbackPlan, ROLE1, "input_ids",
                                              "/fixture/request", 1, feedbackProviders);
  std::set<std::string> feedbackConsumers;
  std::set<std::uint64_t> feedbackIndexes;
  for (const auto& dependency : feedbackPlan.dependencies) {
    if (dependency.operationKind != "TOKEN_FEEDBACK") continue;
    BOOST_CHECK_EQUAL(dependency.producers.front(), ROLE1);
    BOOST_CHECK_EQUAL(dependency.tensors.front(), "input_ids");
    feedbackConsumers.insert(dependency.consumers.front());
    feedbackIndexes.insert(dependency.collectiveOperationIndex);
  }
  BOOST_CHECK_EQUAL(feedbackConsumers.size(), 2U);
  BOOST_CHECK_EQUAL(feedbackIndexes.size(), 2U);
  // The existing binder counts every transported tensor: two pipeline handoff
  // edges plus two token-feedback edges.
  BOOST_CHECK_EQUAL(feedbackPlan.streamingOperationStride, 4U);

  // The plan is expressible as the existing selection projection and passes the
  // whole-region entry binder for each prepared role.
  for (const auto& roleName : plan.roles) {
    const auto preparedRole = std::find_if(prepared.roles.begin(), prepared.roles.end(),
      [&roleName] (const auto& role) { return role.role == roleName; });
    BOOST_REQUIRE(preparedRole != prepared.roles.end());
    NativeSelectionRoleV3 role = *preparedRole;
    role.selectedRole = roleName;
    role.backend = "onnxruntime-cpu";
    role.backendAbi = "onnxruntime-1-cpu";
    role.roleKind = "COMPONENT_SET";
    NativeSelectionProjectionV3 projection;
    projection.provider = "/fixture/catalog-provider";
    projection.requestId = "/fixture/catalog-request";
    projection.attempt = 1;
    projection.planCoreDigest = digest("plan-core|" + roleName);
    projection.planDigest = digest("plan|" + roleName);
    projection.ackClosedDigest = digest("ack");
    projection.offerDigest = digest("offer");
    projection.securityPolicySnapshotDigest = digest("security");
    projection.deadlineMs = 120000;
    projection.selectedRole = role;
    projection.assembly = role;
    projection.executionRole.roleId = roleName;
    projection.executionRole.stageId = plan.stageLayout.front().stageId;
    projection.executionRole.layerBegin = role.layerBegin;
    projection.executionRole.layerEnd = role.layerEnd;
    projection.executionRole.backend = role.backend;
    projection.executionRole.adapterId = role.adapterId;
    projection.executionRole.adapterVersion = role.adapterVersion;
    projection.dataflow.role = roleName;
    projection.dataflow.requestId = projection.requestId;
    projection.dataflow.attempt = projection.attempt;
    projection.dataflow.planDigest = projection.planDigest;
    projection.dataflow.dataflowDigest = digest("dataflow|" + roleName);
    projection.dataflow.terminalResponseOwner = roleName == ROLE1;
    projection.deviceBinding.mode = "CPU";
    projection.deviceBinding.provider = projection.provider;
    projection.deviceBinding.role = roleName;
    projection.deviceBinding.offerDigest = projection.offerDigest;
    projection.deviceBinding.sharingPolicy = "EXCLUSIVE_ROLE";
    auto& generation = projection.generationContract;
    generation.enabled = true;
    generation.mode = "automatic";
    generation.tokenInputName = "input_ids";
    generation.stateInputNames = states.stateInputNames;
    generation.stateOutputNames = states.stateOutputNames;
    generation.stateSuccessorMap = states.stateSuccessorMap;
    projection.plan = feedbackPlan;
    NativeModelRunnerSpec spec;
    spec.role = roleName;
    spec.kind = "onnx";
    spec.backend = role.backend;
    spec.metadata["assembledModelDigest"] = digest("assembled|" + roleName);
    if (!detail::bindNativeWholeRegionEntry(projection, spec))
      BOOST_FAIL("prepared DeepSeek step plan did not bind as a whole-region entry");
    BOOST_REQUIRE(spec.entryContract);
    BOOST_CHECK_EQUAL(spec.entryContract->unitId, roleName);
    BOOST_CHECK_EQUAL(spec.entryContract->entryId, roleName + "/artifact/0");
    std::size_t localSlots = 0;
    for (std::uint64_t layer = 0; layer < facts.layerCount; ++layer) {
      const auto begin = roleName == ROLE0 ? 0 : 4;
      const auto end = roleName == ROLE0 ? 4 : 8;
      if (layer >= begin && layer < end) localSlots += facts.layerAt(layer).stateSlots.size();
    }
    BOOST_CHECK_EQUAL(spec.entryContract->stateSuccessorByInputGraphName.size(), localSlots);
    BOOST_CHECK_EQUAL(spec.entryContract->inputNames.size(), role.expectedInputs.size());
    BOOST_CHECK_EQUAL(spec.entryContract->outputNames.size(), role.expectedOutputs.size());
  }
}

BOOST_AUTO_TEST_CASE(OfficialFortyLayerCatalogSealsAnotherAllowedCut)
{
  // A second legal whole-layer cut exercises the same C1/C3 path on the real
  // 40-layer schedule instead of the 8-layer toy.
  const auto fixture = makeCatalog(officialSchedule(), {8, 14, 20, 37}, 8);
  const auto loaded = loadCatalog(fixture);
  BOOST_REQUIRE(loaded.planningCache);
  BOOST_REQUIRE_EQUAL(loaded.planningCache->candidates.size(), 1U);
  const auto& prepared = loaded.planningCache->candidates.front();
  const auto& candidate = prepared.candidate;
  BOOST_REQUIRE_EQUAL(candidate.executionPlan.roles.size(), 2U);
  BOOST_CHECK_EQUAL(candidate.nodeRoles.at(nodeId(7, "/pre_mix")), ROLE0);
  BOOST_CHECK_EQUAL(candidate.nodeRoles.at(nodeId(8, "")), ROLE1);
  const std::vector<std::string> expectedFrontier{"h", "pre_mix"};
  BOOST_CHECK_EQUAL_COLLECTIONS(candidate.crossPartitionTensors.begin(),
                                candidate.crossPartitionTensors.end(),
                                expectedFrontier.begin(), expectedFrontier.end());
  const auto& upstream = roleNamed(prepared.roles, ROLE0);
  const auto& downstream = roleNamed(prepared.roles, ROLE1);
  BOOST_CHECK(hasPort(upstream.expectedOutputs, "h"));
  BOOST_CHECK(hasPort(upstream.expectedOutputs, "pre_mix"));
  BOOST_CHECK(hasPort(downstream.expectedInputs, "h"));
  BOOST_CHECK(hasPort(downstream.expectedInputs, "pre_mix"));
  BOOST_CHECK_EQUAL(upstream.layerBegin, 0U);
  BOOST_CHECK_EQUAL(upstream.layerEnd, 8U);
  BOOST_CHECK_EQUAL(downstream.layerBegin, 8U);
  BOOST_CHECK_EQUAL(downstream.layerEnd, 40U);
  const auto enumerated = loaded.cooperativeSplitter->enumerate(
    loaded.model.descriptor, loaded.model.graph, NativeCandidateBudget{8, 1000, 1},
    ExtensionControl{std::chrono::steady_clock::time_point::max(), {}});
  BOOST_REQUIRE_EQUAL(enumerated.size(), 1U);
  BOOST_CHECK_EQUAL(enumerated.front().candidateDigest,
                    enumerated.front().computedDigest());
}

BOOST_AUTO_TEST_CASE(RepeatedLoadHitsThePreparedPlanningCache)
{
  const auto fixture = makeCatalog(toySchedule(), {4}, 4);
  const auto first = loadCatalog(fixture);
  const auto second = loadCatalog(fixture);
  BOOST_REQUIRE(first.planningCache);
  BOOST_REQUIRE(second.planningCache);
  BOOST_REQUIRE_EQUAL(first.planningCache->candidates.size(), 1U);
  BOOST_REQUIRE_EQUAL(second.planningCache->candidates.size(), 1U);

  // The same layout produces the same frozen candidate/role identities.
  BOOST_CHECK_EQUAL(second.planningCache->candidates.front().candidate.canonicalJson(),
                    first.planningCache->candidates.front().candidate.canonicalJson());
  BOOST_CHECK_EQUAL(second.planningCache->candidates.front().roles.front().recipeDigest,
                    first.planningCache->candidates.front().roles.front().recipeDigest);
  BOOST_CHECK_EQUAL(second.model.graph.graphDigest, first.model.graph.graphDigest);

  // The validated planning template is the request-time cache: the exact owned
  // model plus the registered strategy resolves it, and the prepared role JSON
  // is reusable for the unchanged role set.
  const auto modelRef = first.preparation->modelRefFor(first.model.descriptor);
  const auto cached = first.planningCache->validatedTemplate(
    *modelRef, first.cooperativeSplitter.get());
  BOOST_REQUIRE(cached != nullptr);
  BOOST_CHECK(cached == first.planningCache->validatedTemplate(
                           *modelRef, first.cooperativeSplitter.get()));
  BOOST_REQUIRE(first.planningCache->preparedRoleJson(0) != nullptr);
  BOOST_CHECK_EQUAL(first.planningCache->preparedRoleJson(0)->size(), 2U);
}

BOOST_AUTO_TEST_CASE(RejectsUnknownSchemaAndAMissingFactsSection)
{
  const auto fixture = makeCatalog(toySchedule(), {4}, 4);
  {
    auto broken = mutatedCatalog(fixture);
    broken["schema"] = "ndnsf-di-native-request-catalog-v2";
    const auto message = expectRejected(
      [&] { loadCatalogText(nativeCanonicalJson(broken), fixture.bytes); });
    BOOST_CHECK(message.find("unsupported native request catalog schema") != std::string::npos);
  }
  {
    auto broken = mutatedCatalog(fixture);
    broken.erase("deepseek_v41");
    const auto message = expectRejected(
      [&] { loadCatalogText(nativeCanonicalJson(broken), fixture.bytes); });
    BOOST_CHECK(message.find("deepseek_v41 facts section") != std::string::npos);
  }
  {
    // The versioned facts schema is strict: a different version is refused.
    auto broken = mutatedCatalog(fixture);
    broken["deepseek_v41"]["schema"] = "ndnsf-di-deepseek-v41-facts-v0";
    const auto message = expectRejected(
      [&] { loadCatalogText(nativeCanonicalJson(broken), fixture.bytes); });
    BOOST_CHECK(message.find("unsupported schema") != std::string::npos);
  }
}

BOOST_AUTO_TEST_CASE(RejectsAdapterAndSplitterKindDrift)
{
  const auto fixture = makeCatalog(toySchedule(), {4}, 4);
  {
    // A DeepSeek splitter kind without the versioned adapter identity.
    auto broken = mutatedCatalog(fixture);
    broken["model"]["adapter"]["name"] = "qwen";
    const auto message = expectRejected(
      [&] { loadCatalogText(nativeCanonicalJson(broken), fixture.bytes); });
    BOOST_CHECK(message.find("must agree on the DeepSeek V4.1 catalog route") !=
                std::string::npos);
  }
  {
    // A deepseek-v41 model may not fall back to a legacy route.
    auto broken = mutatedCatalog(fixture);
    broken["splitter"]["kind"] = "AUTOMATIC";
    const auto message = expectRejected(
      [&] { loadCatalogText(nativeCanonicalJson(broken), fixture.bytes); });
    BOOST_CHECK(message.find("must agree on the DeepSeek V4.1 catalog route") !=
                std::string::npos);
  }
}

BOOST_AUTO_TEST_CASE(RejectsCutTwentyFourBeforeAnyLayoutIsPublished)
{
  const auto fixture = makeCatalog(officialSchedule(), {8, 14, 20, 37}, 24);
  const auto message = expectRejected([&] { loadCatalog(fixture); });
  BOOST_CHECK(message.find("cut 24") != std::string::npos);
  BOOST_CHECK(message.find("candidate mask") != std::string::npos);
  BOOST_CHECK(message.find("compression group") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(RejectsStateNameDtypeAndShapeContradictions)
{
  const auto fixture = makeCatalog(toySchedule(), {4}, 4);
  {
    auto broken = mutatedCatalog(fixture);
    broken["state_inputs"][ROLE0]["layer0.window_kv.bogus"] =
      broken["state_inputs"][ROLE0]["layer0.window_kv"];
    broken["state_inputs"][ROLE0].erase("layer0.window_kv");
    const auto message = expectRejected(
      [&] { loadCatalogText(nativeCanonicalJson(broken), fixture.bytes); });
    BOOST_CHECK(message.find("state map omits state slot 'layer0.window_kv'") !=
                std::string::npos);
  }
  {
    // The boundary dtype contradicts the facts dtype.
    auto broken = mutatedCatalog(fixture);
    broken["deepseek_v41"]["layers"][0]["stateSlots"][0]["dtype"] = "float16";
    refreshedFactsDigest(broken);
    const auto message = expectRejected(
      [&] { loadCatalogText(nativeCanonicalJson(broken), fixture.bytes); });
    BOOST_CHECK(message.find("dtype 'float16'") != std::string::npos);
  }
  {
    // The boundary shape contradicts the facts shape.
    auto broken = mutatedCatalog(fixture);
    broken["deepseek_v41"]["layers"][0]["stateSlots"][0]["shape"] =
      std::vector<std::int64_t>{1, 8, 16};
    refreshedFactsDigest(broken);
    const auto message = expectRejected(
      [&] { loadCatalogText(nativeCanonicalJson(broken), fixture.bytes); });
    BOOST_CHECK(message.find("shape that differs from its source tensor") !=
                std::string::npos);
  }
  {
    // A physical state name that the owner region does not produce is refused.
    auto broken = mutatedCatalog(fixture);
    broken["state_outputs"][ROLE0]["layer0.window_kv"] =
      std::vector<std::string>{"state/layer0.window_kv.missing"};
    const auto message = expectRejected(
      [&] { loadCatalogText(nativeCanonicalJson(broken), fixture.bytes); });
    BOOST_CHECK(message.find("state slot 'layer0.window_kv' output tensor "
                             "'state/layer0.window_kv.missing'") != std::string::npos);
  }
}

BOOST_AUTO_TEST_CASE(RejectsAMissingHandoffBoundary)
{
  const auto fixture = makeCatalog(toySchedule(), {4}, 4, MODEL_NAME, REVISION, true);
  const auto message = expectRejected([&] { loadCatalog(fixture); });
  BOOST_CHECK(message.find("missing the declared handoff tensor 'pre_mix'") !=
              std::string::npos);
}

BOOST_AUTO_TEST_CASE(RejectsSealedDigestDriftWithoutPartialState)
{
  const auto fixture = makeCatalog(toySchedule(), {4}, 4);
  const auto good = loadCatalog(fixture);
  const auto expectedDigest =
    good.planningCache->candidates.front().candidate.candidateDigest;
  {
    auto broken = mutatedCatalog(fixture);
    broken["splitter"]["facts_digest"] = digest("drifted-facts");
    const auto message = expectRejected(
      [&] { loadCatalogText(nativeCanonicalJson(broken), fixture.bytes); });
    BOOST_CHECK(message.find("sealed facts digest differs") != std::string::npos);
  }
  {
    auto broken = mutatedCatalog(fixture);
    broken["source"]["digest"] = digest("drifted-source");
    const auto message = expectRejected(
      [&] { loadCatalogText(nativeCanonicalJson(broken), fixture.bytes); });
    BOOST_CHECK(message.find("request source bytes differ from pinned digest") !=
                std::string::npos);
  }
  {
    auto broken = mutatedCatalog(fixture);
    broken["source"]["canonical_graph_digest"] = digest("drifted-graph");
    const auto message = expectRejected(
      [&] { loadCatalogText(nativeCanonicalJson(broken), fixture.bytes); });
    BOOST_CHECK(message.find("deepseek source graph digest differs from the pinned catalog") !=
                std::string::npos);
  }
  {
    // A planning graph identity that is not the verified source identity is
    // refused even when the catalog's source digest still matches.
    auto broken = mutatedCatalog(fixture);
    broken["model"]["graph_digest"] = digest("drifted-planning-graph");
    const auto message = expectRejected(
      [&] { loadCatalogText(nativeCanonicalJson(broken), fixture.bytes); });
    BOOST_CHECK(message.find("must equal the pinned canonical source graph digest") !=
                std::string::npos);
  }
  // The rejected loads published nothing: the next legal load still seals the
  // same candidate.
  const auto again = loadCatalog(fixture);
  BOOST_REQUIRE(again.planningCache);
  BOOST_CHECK_EQUAL(again.planningCache->candidates.front().candidate.candidateDigest,
                    expectedDigest);
}

BOOST_AUTO_TEST_CASE(OnnxSourceCatalogStillLoads)
{
  // Regression smoke for the untouched ONNX_SOURCE route: one stateless Add
  // graph, one full-region role, loaded through the same catalog entry point.
  onnx::ModelProto model;
  model.set_ir_version(9);
  model.add_opset_import()->set_version(20);
  auto* graph = model.mutable_graph();
  graph->set_name("onnx-source-catalog-smoke");
  const auto configure = [] (auto* port, const std::string& name) {
    port->set_name(name);
    auto* type = port->mutable_type()->mutable_tensor_type();
    type->set_elem_type(onnx::TensorProto::FLOAT);
    type->mutable_shape()->add_dim()->set_dim_value(2);
  };
  configure(graph->add_input(), "latent");
  configure(graph->add_input(), "conditioning");
  configure(graph->add_output(), "result");
  auto* add = graph->add_node();
  add->set_name("add");
  add->set_op_type("Add");
  add->add_input("latent");
  add->add_input("conditioning");
  add->add_output("result");

  NativeCanonicalSource source;
  const auto wire = model.SerializeAsString();
  source.modelBytes.assign(wire.begin(), wire.end());
  const auto control = assemblyControl();
  const auto identity = canonicalOnnxSourceIdentity(source, control);
  auto descriptor = fixture::completeModel(
    {"onnx-source-smoke", digest("onnx-source-smoke-content"),
     digest("onnx-source-smoke-semantics"), identity.graphDigest, "onnx", "float32",
     "onnx-source-smoke", "1"});
  // The ONNX_SOURCE route replaces the planning graph with its inspected
  // adapter-bound digest, so the catalog descriptor must carry that identity.
  descriptor.graphDigest = inspectNativeOnnxSourceGraph(source, descriptor, control).graph.graphDigest;
  const NativeJson configuration{
    {"schema", "ndnsf-di-native-request-catalog-v1"},
    {"model", nativeParseJson(descriptor.canonicalJson())},
    {"source", {{"data_name", "/fixture/onnx-source/source"},
                {"digest", nativePlanningDigest(wire)},
                {"model_manifest_digest", digest("onnx-source-smoke-manifest")},
                {"canonical_graph_digest", identity.graphDigest}}},
    {"recipe", {{"artifact_profile_digest", digest("onnx-source-smoke-profile")},
                {"assembler_descriptor_digest", digest("onnx-source-smoke-assembler")},
                {"backend_abi", "fixture-abi"},
                {"precision", descriptor.precision},
                {"quantization", descriptor.quantizationSubtype},
                {"layout", "NCHW"},
                {"padding", "none"},
                {"protection_epoch", "fixture-epoch"},
                {"max_source_bytes", 4U << 20},
                {"max_assembled_bytes", 4U << 20},
                {"max_nodes", 64}}},
    {"publication", {{"artifact_root", "/fixture/artifacts"}}},
    {"input_format", "JSON"},
    {"max_payload_bytes", 32},
    {"splitter", {{"kind", "ONNX_SOURCE"},
                  {"selection_mode", "full"},
                  {"roles", std::vector<std::string>{"FullModel"}},
                  {"input_ingress_role", "FullModel"},
                  {"result_egress_role", "FullModel"},
                  {"postprocessing", NativeJson::object()}}}};
  const auto loaded = NativeRequestCatalog::load(nativeCanonicalJson(configuration),
                                                source, control);
  BOOST_REQUIRE(loaded.cooperativeSplitter);
  const auto candidates = loaded.cooperativeSplitter->enumerate(loaded.model.descriptor,
                                                     loaded.model.graph, {},
    ExtensionControl{std::chrono::steady_clock::time_point::max(), {}});
  BOOST_REQUIRE_EQUAL(candidates.size(), 1U);
  BOOST_CHECK_EQUAL(candidates.front().executionPlan.roles.size(), 1U);
  BOOST_CHECK_NO_THROW(candidates.front().validate(loaded.model.graph));
  const auto roles = loaded.preparation->prepareRoles(loaded.model, candidates.front(),
                                                      requestControl());
  BOOST_CHECK_EQUAL(roles.size(), 1U);
}

/** A bounded component may legitimately contain no Engram layer at all.  The
 * official backbone places its two Engram tables on layers 1 and 14, so the
 * A-route cut-1 stage0 component (embedding + backbone layer 0) has none.  The
 * facts parser accepts the empty list only when no layer declares Engram; a
 * layer/table contradiction still fails closed. */
BOOST_AUTO_TEST_CASE(FactsAdmitAComponentWithoutEngramLayers)
{
  std::vector<LayerSchedule> schedule(2);
  schedule[0].attention = "SWA";
  schedule[1].attention = "SWA";
  const auto accepted = DeepSeekV41Facts::fromJson(
    nativeCanonicalJson(buildFactsJson(schedule, {1})));
  BOOST_CHECK_EQUAL(accepted.layerCount, 2U);
  BOOST_CHECK(accepted.engram.layers.empty());
  BOOST_REQUIRE_EQUAL(accepted.layers.size(), 2U);
  BOOST_CHECK(!accepted.layers.at(0).engram);
  BOOST_CHECK(!accepted.layers.at(1).engram);

  auto contradicted = buildFactsJson(schedule, {1});
  contradicted["layers"][1]["engram"] = true;
  const auto message = expectRejected([&] {
    DeepSeekV41Facts::fromJson(nativeCanonicalJson(contradicted));
  });
  BOOST_CHECK(message.find("Engram") != std::string::npos);
}

BOOST_AUTO_TEST_SUITE_END()
