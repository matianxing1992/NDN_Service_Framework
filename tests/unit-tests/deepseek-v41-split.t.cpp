// Spec272 T02 batch 1: the DeepSeek-V4.1 whole-layer split strategy and its
// versioned model facts.
//
// The cases build synthetic NativeModelDescriptor/NativeGraphSnapshot values and
// the versioned DEEPSEEK_V41 facts JSON, then exercise the production strategy
// contract:
//
//   * the maintained toy layout produces its one admitted cut (4);
//   * the official layout produces the four admitted cuts (8/14/20/37);
//   * cut 24 is rejected because it separates a Reindex layer from the
//     candidate mask produced by full-attention layer 20;
//   * overlapping and non-contiguous layer ownership, out-of-range cuts,
//     insufficient budgets, wrong identities, split compression groups, a
//     missing predecessor frontier tensor, an unwired region frontier and an
//     over-cap non-model input shape are all rejected before any candidate is
//     published (the frontier probe must never run);
//   * the frozen result is reused for the same model/graph/strategy identity
//     and the cooperative overload honours cancellation and deadlines.
//
// No weights, ONNX session, catalog or Provider is involved; the region
// frontier is injected exactly through the port the C1 catalog will bind.

#include "tests/boost-test.hpp"

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-facts.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-split.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "tests/fixtures/spec182/native-model-fixture.hpp"

#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

namespace {

using namespace ndnsf::di;
using ndnsf::di::deepseek::DeepSeekV41Facts;
using ndnsf::di::deepseek::DeepSeekV41SourceRegionFn;
using ndnsf::di::deepseek::DeepSeekV41SplitStrategy;
using ndnsf::di::deepseek::DeepSeekV41StateSlot;
using ndnsf::di::deepseek::deepSeekV41SplitterIdentity;

constexpr const char* ROLE0 = "/deepseek/pipeline/stage/0";
constexpr const char* ROLE1 = "/deepseek/pipeline/stage/1";

std::string
textDigest(const std::string& value)
{
  return nativePlanningDigest(value);
}

/** One layer of a synthetic DeepSeek-V4.1 schedule. */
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

std::uint64_t
ratioOf(const std::string& compression)
{
  return compression == "ratio2" ? 2 : (compression == "ratio1" ? 1 : 0);
}

std::string
nodeName(std::uint64_t layer, const char* suffix)
{
  return "layer-" + std::to_string(layer) + suffix;
}

NativeJson
slotJson(const std::string& name, const std::string& dtype,
         const std::vector<std::int64_t>& shape, const char* region, std::uint64_t capacity,
         std::uint64_t ratio)
{
  return NativeJson{{"name", name},
                    {"dtype", dtype},
                    {"shape", shape},
                    {"validRegion", NativeJson{{"kind", region},
                                               {"capacity", capacity},
                                               {"ratio", ratio}}}};
}

std::vector<NativeJson>
stateSlotsJson(std::uint64_t index, const LayerSchedule& layer)
{
  std::vector<NativeJson> slots;
  slots.push_back(slotJson("layer" + std::to_string(index) + ".window_kv", "float32",
                           {1, 4, 16}, "window", 4, 0));
  slots.push_back(
    slotJson("layer" + std::to_string(index) + ".window_cursor", "int64", {1}, "count", 1, 0));
  if (std::string(layer.attention) != "SWA") {
    const auto ratio = ratioOf(layer.compression);
    slots.push_back(slotJson("layer" + std::to_string(index) + ".compress_kv", "float32",
                             {1, 8, 16}, "compressed-group", 0, ratio));
    slots.push_back(slotJson("layer" + std::to_string(index) + ".index_k", "float32", {1, 8, 8},
                             "compressed-group", 0, ratio));
    slots.push_back(
      slotJson("layer" + std::to_string(index) + ".compress_len", "int64", {1}, "count", 1, 0));
  }
  if (layer.engram)
    slots.push_back(slotJson("layer" + std::to_string(index) + ".engram_tail", "int64", {1, 4, 8},
                             "prefix-tail", 4, 0));
  return slots;
}

NativeJson
buildFactsJson(const std::vector<LayerSchedule>& schedule,
               const std::vector<std::uint64_t>& engramLayers,
               const std::vector<std::uint64_t>& legalCuts, std::uint64_t maxBytes = 1U << 20,
               std::uint64_t maxTensors = 512, const std::string& adapterId = "deepseek-v41",
               const std::string& modelName = "deepseek-v41-flash-1017",
               const std::string& revision = "1bae0e1089993b9b82de08f59de5be5a34e42170")
{
  NativeJson layers = NativeJson::array();
  for (std::size_t index = 0; index < schedule.size(); ++index) {
    const auto& layer = schedule.at(index);
    NativeJson nodes = NativeJson::array(
      {nodeName(index, "/attn"), nodeName(index, "/ffn")});
    NativeJson slots = NativeJson::array();
    for (const auto& slot : stateSlotsJson(index, layer))
      slots.push_back(slot);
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
    {"adapterId", adapterId},
    {"modelName", modelName},
    {"revision", revision},
    {"layerCount", schedule.size()},
    {"hiddenSize", 64},
    {"engram",
     NativeJson{{"layers", engramLayers}, {"layout", "engram-token-prefix-v1"}}},
    {"generation", NativeJson{{"tokenInputName", "input_ids"},
                              {"vocabularySize", 64},
                              {"eosTokenIds", std::vector<std::int64_t>{1}},
                              {"positionInputPolicy", ""},
                              {"maxContextTokens", 32}}},
    {"nonModelInputMaxBytes", maxBytes},
    {"nonModelInputMaxTensors", maxTensors},
    {"layers", std::move(layers)},
    {"legalWholeLayerCuts", legalCuts}};
}

/** Contract section 1 toy: SWA,Full2,Reuse2,Reindex2 / Full1+Candidates,Reuse1. */
std::vector<LayerSchedule>
toySchedule()
{
  std::vector<LayerSchedule> schedule(8);
  schedule[0].attention = "SWA";
  schedule[0].compression = "none";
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

/** Contract section 1 official 40-layer schedule: pure SWA 0-1 and 37-39, full
 * attention owners 2/8/14/20, Reindex 24/28/32/36, layer 20 produces the
 * candidate mask those Reindex layers consume. */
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

NativeTensorContract
contractFromSlot(const DeepSeekV41StateSlot& slot)
{
  NativeTensorContract contract;
  contract.name = slot.name;
  contract.dtype = slot.dtype;
  for (const auto dimension : slot.shape)
    contract.shape.push_back(dimension);
  return contract;
}

NativeAssemblyTensorContractV3
portFromTensor(const NativeTensorContract& tensor)
{
  NativeAssemblyTensorContractV3 port;
  port.name = tensor.name;
  port.dtype = tensor.dtype;
  port.shape = tensor.shape;
  return port;
}

NativeAssemblyTensorContractV3
portFromSlot(const DeepSeekV41StateSlot& slot)
{
  return portFromTensor(contractFromSlot(slot));
}

/** Synthetic graph and model descriptor derived from the same facts. */
struct Fixture
{
  std::string factsText;
  DeepSeekV41Facts facts;
  NativeModelDescriptor model;
  NativeGraphSnapshot graph;

  using FrontierShape = std::vector<std::variant<std::int64_t, std::string>>;

  explicit Fixture(const NativeJson& json,
                   FrontierShape frontierShape = {1, 1, 4, 64})
  {
    factsText = json.dump();
    facts = DeepSeekV41Facts::fromJson(factsText);
    graph.graphDigest = textDigest("deepseek-v41-graph|" + facts.digest());
    for (const auto& layer : facts.layers) {
      for (const auto& node : layer.nodes) {
        graph.nodes.push_back(
          {node, "DeepSeekV41Layer", static_cast<std::uint64_t>(graph.nodes.size())});
        graph.topologicalOrder.push_back(node);
        nodeLayers.emplace(node, layer.index);
      }
    }
    for (std::size_t index = 0; index + 1 < graph.nodes.size(); ++index) {
      const auto producerLayer = nodeLayers.at(graph.nodes[index].id);
      const auto consumerLayer = nodeLayers.at(graph.nodes[index + 1].id);
      const bool crossing = producerLayer != consumerLayer;
      const auto tensor = crossing ? frontierTensor(consumerLayer)
                                   : "layer" + std::to_string(producerLayer) + ".mid";
      NativeTensorContract contract;
      contract.name = tensor;
      contract.dtype = "float32";
      contract.shape = crossing ? frontierShape
                                : FrontierShape{std::int64_t{1}, std::int64_t{1},
                                                std::int64_t{4}, std::int64_t{64}};
      graph.edges.push_back({tensor, graph.nodes[index].id, {graph.nodes[index + 1].id},
                             contract});
      graph.legalCutEdges.push_back(tensor);
    }
    graph.modelInputs = {{"input_ids", "int64", {std::int64_t{1}, std::int64_t{7}}, std::nullopt}};
    graph.modelOutputs = {
      {"logits", "float32", {std::int64_t{1}, std::int64_t{64}}, std::nullopt}};
    model = fixture::completeModel({facts.modelName, textDigest("content|" + facts.digest()),
                                    textDigest("semantics|" + facts.digest()), graph.graphDigest,
                                    "onnx", "float32", facts.adapterId, "1"});
    model.sourceRevision = facts.revision;
  }

  std::uint64_t
  layerOf(const std::string& node) const
  {
    const auto found = nodeLayers.find(node);
    BOOST_REQUIRE(found != nodeLayers.end());
    return found->second;
  }

  static std::string
  frontierTensor(std::uint64_t cut)
  {
    return "h.layer" + std::to_string(cut);
  }

  const NativeGraphEdge&
  frontierEdge(std::uint64_t cut) const
  {
    for (const auto& edge : graph.edges) {
      if (edge.id == frontierTensor(cut))
        return edge;
    }
    BOOST_FAIL("fixture has no frontier edge at cut " + std::to_string(cut));
    return graph.edges.front();
  }

  NativeModelDescriptor
  modelWithAdapter(const std::string& adapterId, const std::string& revision) const
  {
    auto value = fixture::completeModel(
      {facts.modelName, textDigest("content|" + facts.digest()),
       textDigest("semantics|" + facts.digest()), graph.graphDigest, "onnx", "float32",
       adapterId, "1"});
    value.sourceRevision = revision;
    return value;
  }

  NativeSplitCandidate
  candidate(std::uint64_t cut, const std::optional<NativeModelDescriptor>& descriptor =
                                 std::nullopt) const
  {
    NativeSplitCandidate value;
    value.source = "PRE_SPLIT";
    value.splitter = deepSeekV41SplitterIdentity(facts);
    value.model = descriptor ? *descriptor : model;
    value.graphDigest = graph.graphDigest;
    value.executionPlan.roles = {ROLE0, ROLE1};
    const auto frontier = frontierTensor(cut);
    value.executionPlan.dependencies.push_back(NativeDependencySpec{
      {ROLE0}, {ROLE1}, "deepseek-stage-handoff", "/deepseek/pipeline",
      "/deepseek/pipeline/{sessionId}/{producerRole}/{sequence}", 1, 0, {frontier}});
    for (const auto& layer : facts.layers) {
      const std::string role = layer.index < cut ? ROLE0 : ROLE1;
      for (const auto& slot : layer.stateSlots) {
        value.roleStateInputsByRole[role].push_back(contractFromSlot(slot));
        value.roleStateOutputsByRole[role].push_back(contractFromSlot(slot));
      }
      for (const auto& node : layer.nodes)
        value.nodeRoles[node] = role;
    }
    value.crossPartitionTensors = {frontier};
    value.fragmentsByRole = {{ROLE0, textDigest("fragment-0")}, {ROLE1, textDigest("fragment-1")}};
    value.artifactsByRole = {{ROLE0, {textDigest("artifact-0")}},
                             {ROLE1, {textDigest("artifact-1")}}};
    value.rankArtifactDigestsByRole = value.artifactsByRole;
    value.tensorDegreesByRole = {{ROLE0, 1}, {ROLE1, 1}};
    value.requirementsByRole = {
      {ROLE0, {{"onnxruntime"}, 1, 0, 0, 0, 0, 1.0}},
      {ROLE1, {{"onnxruntime"}, 1, 0, 0, 0, 0, 1.0}}};
    value.inputIngressRole = ROLE0;
    value.resultEgressRole = ROLE1;
    value.candidateDigest = value.computedDigest();
    return value;
  }

  /** Synthetic region port: ports are the owned layers' state slots plus the
   * source-graph edges that cross the region boundary. */
  DeepSeekV41SourceRegionFn
  frontier(const std::shared_ptr<int>& calls, const std::string& omitTensor = {}) const
  {
    return [this, calls, omitTensor] (const std::vector<std::string>& nodeIds,
                                      const std::vector<std::string>&,
                                      const NativeRequestControl&) {
      ++*calls;
      NativeSourceRegionBoundary boundary;
      const std::set<std::string> owned(nodeIds.begin(), nodeIds.end());
      for (const auto& layer : facts.layers) {
        if (!owned.count(layer.nodes.front()))
          continue;
        for (const auto& slot : layer.stateSlots) {
          boundary.inputs.emplace(slot.name, portFromSlot(slot));
          boundary.outputs.emplace(slot.name, portFromSlot(slot));
        }
      }
      for (const auto& edge : graph.edges) {
        if (owned.count(edge.producer)) {
          bool exposed = false;
          for (const auto& consumer : edge.consumers)
            exposed = exposed || !owned.count(consumer);
          if (exposed && edge.id != omitTensor)
            boundary.outputs.emplace(edge.id, portFromTensor(edge.tensor));
        }
        else {
          bool consumed = false;
          for (const auto& consumer : edge.consumers)
            consumed = consumed || owned.count(consumer);
          if (consumed && edge.id != omitTensor)
            boundary.inputs.emplace(edge.id, portFromTensor(edge.tensor));
        }
      }
      boundary.identityDigest = textDigest("deepseek-frontier|" +
                                           std::to_string(nodeIds.size()));
      return boundary;
    };
  }

  std::map<std::string, std::uint64_t> nodeLayers;
};

NativeCandidateBudget
defaultBudget()
{
  return NativeCandidateBudget{1, 100, 1};
}

void
reseal(NativeSplitCandidate& candidate)
{
  candidate.candidateDigest = candidate.computedDigest();
}

/** Run one enumeration and return the rejection text; fail when it succeeds. */
template<typename Callable>
std::string
expectInvalidArgument(Callable&& call)
{
  std::string message;
  bool threw = false;
  try {
    call();
  }
  catch (const std::invalid_argument& error) {
    threw = true;
    message = error.what();
  }
  BOOST_REQUIRE_MESSAGE(threw, "expected std::invalid_argument");
  return message;
}

template<typename Callable>
std::string
expectRuntimeError(Callable&& call)
{
  std::string message;
  bool threw = false;
  try {
    call();
  }
  catch (const std::runtime_error& error) {
    threw = true;
    message = error.what();
  }
  BOOST_REQUIRE_MESSAGE(threw, "expected std::runtime_error");
  return message;
}

Fixture
toyFixture(std::vector<std::int64_t> frontierShape = {1, 1, 4, 64})
{
  Fixture::FrontierShape converted(frontierShape.begin(), frontierShape.end());
  return Fixture(buildFactsJson(toySchedule(), {1, 4}, {4}), std::move(converted));
}

Fixture
officialFixture()
{
  return Fixture(buildFactsJson(officialSchedule(), {1, 14}, {8, 14, 20, 37}));
}

} // namespace

BOOST_AUTO_TEST_SUITE(Spec272DeepSeekSplit)

BOOST_AUTO_TEST_CASE(VersionedFactsRoundTripAndDeclareTheirCuts)
{
  const auto toy = toyFixture();
  BOOST_CHECK_EQUAL(toy.facts.schema, DeepSeekV41Facts::SCHEMA);
  BOOST_CHECK_EQUAL(toy.facts.layerCount, 8U);
  BOOST_CHECK_EQUAL(toy.facts.legalWholeLayerCuts.size(), 1U);
  BOOST_CHECK_EQUAL(toy.facts.legalWholeLayerCuts.front(), 4U);
  const auto roundTrip = DeepSeekV41Facts::fromJson(toy.facts.canonicalJson());
  BOOST_CHECK_EQUAL(roundTrip.digest(), toy.facts.digest());
  BOOST_CHECK_EQUAL(roundTrip.digest(), DeepSeekV41Facts::fromJson(toy.factsText).digest());
  BOOST_CHECK(toy.facts.layerAt(1).attention ==
              ndnsf::di::deepseek::DeepSeekV41AttentionMode::FULL);
  BOOST_CHECK(toy.facts.layerAt(3).attention ==
              ndnsf::di::deepseek::DeepSeekV41AttentionMode::REINDEX);
  BOOST_CHECK_EQUAL(toy.facts.layerAt(1).nodes.size(), 2U);
  BOOST_CHECK(toy.facts.layerAt(1).engram);
  BOOST_CHECK(toy.facts.layerAt(4).candidateSource);
  BOOST_CHECK_EQUAL(toy.facts.layerAt(6).candidateMaskProducer.value(), 4U);

  const auto derived = toy.facts.derivedLegalWholeLayerCuts();
  BOOST_CHECK(std::find(derived.begin(), derived.end(), 4U) != derived.end());

  const auto official = officialFixture();
  const auto officialDerived = official.facts.derivedLegalWholeLayerCuts();
  for (const auto cut : {8U, 14U, 20U, 37U}) {
    BOOST_CHECK_MESSAGE(std::find(officialDerived.begin(), officialDerived.end(), cut) !=
                          officialDerived.end(),
                        "derived legal cuts must contain " + std::to_string(cut));
  }
  BOOST_CHECK(std::find(officialDerived.begin(), officialDerived.end(), 24U) ==
              officialDerived.end());
  BOOST_CHECK_EQUAL(official.facts.layerAt(24).candidateMaskProducer.value(), 20U);
  BOOST_CHECK(official.facts.dependencyConflict(24).find("candidate mask") != std::string::npos);
  BOOST_CHECK(official.facts.dependencyConflict(20).empty());
}

BOOST_AUTO_TEST_CASE(FactsRejectMissingUnknownAndContradictoryFields)
{
  const auto toy = toyFixture();
  const auto good = nativeParseJson(toy.factsText);

  {
    auto broken = good;
    broken.erase("revision");
    const auto message = expectInvalidArgument(
      [&] { DeepSeekV41Facts::fromJson(broken.dump()); });
    BOOST_CHECK(message.find("missing field 'revision'") != std::string::npos);
  }
  {
    auto broken = good;
    broken["unexpected"] = 1;
    const auto message = expectInvalidArgument(
      [&] { DeepSeekV41Facts::fromJson(broken.dump()); });
    BOOST_CHECK(message.find("unknown field 'unexpected'") != std::string::npos);
  }
  {
    auto broken = good;
    broken["schema"] = "ndnsf-di-deepseek-v41-facts-v0";
    const auto message = expectInvalidArgument(
      [&] { DeepSeekV41Facts::fromJson(broken.dump()); });
    BOOST_CHECK(message.find("unsupported schema") != std::string::npos);
  }
  {
    auto broken = good;
    broken["layerCount"] = 7;
    const auto message = expectInvalidArgument(
      [&] { DeepSeekV41Facts::fromJson(broken.dump()); });
    BOOST_CHECK(message.find("does not match the layer table") != std::string::npos);
  }
  {
    // A declared cut that separates the Reindex group from the candidate mask
    // producer contradicts the layer table.
    auto broken = good;
    broken["legalWholeLayerCuts"] = NativeJson::array({4, 6});
    const auto message = expectInvalidArgument(
      [&] { DeepSeekV41Facts::fromJson(broken.dump()); });
    BOOST_CHECK(message.find("candidate mask") != std::string::npos);
  }
  {
    // Two layers may not own the same source node.
    auto broken = good;
    broken["layers"][2]["nodes"][0] = broken["layers"][1]["nodes"][0];
    const auto message = expectInvalidArgument(
      [&] { DeepSeekV41Facts::fromJson(broken.dump()); });
    BOOST_CHECK(message.find("more than one layer owner") != std::string::npos);
  }
  {
    // A SWA layer cannot declare a CSA2 compression group.
    auto broken = good;
    broken["layers"][0]["compression"] = "ratio2";
    const auto message = expectInvalidArgument(
      [&] { DeepSeekV41Facts::fromJson(broken.dump()); });
    BOOST_CHECK(message.find("SWA layer 0") != std::string::npos);
  }
  {
    // A compressed-group slot must carry the layer's declared ratio.
    auto broken = good;
    broken["layers"][2]["stateSlots"][2]["validRegion"]["ratio"] = 1;
    const auto message = expectInvalidArgument(
      [&] { DeepSeekV41Facts::fromJson(broken.dump()); });
    BOOST_CHECK(message.find("another compression ratio") != std::string::npos);
  }
  {
    // The adapter route is versioned; another family is not admitted.
    auto broken = good;
    broken["adapterId"] = "qwen";
    const auto message = expectInvalidArgument(
      [&] { DeepSeekV41Facts::fromJson(broken.dump()); });
    BOOST_CHECK(message.find("deepseek-v41 adapter") != std::string::npos);
  }
}

BOOST_AUTO_TEST_CASE(ToyCutFourProducesTheSealedCandidateAndReusesIt)
{
  auto fixture = toyFixture();
  const auto candidate = fixture.candidate(4);
  BOOST_CHECK_NO_THROW(candidate.validate(fixture.graph));
  const auto calls = std::make_shared<int>(0);
  const DeepSeekV41SplitStrategy strategy(candidate, fixture.facts, fixture.frontier(calls));
  BOOST_CHECK_EQUAL(strategy.identity().name, "native-deepseek-v41-split");
  BOOST_CHECK_EQUAL(strategy.identity().configurationDigest,
                    candidate.splitter.configurationDigest);

  const auto first = strategy.enumerate(fixture.model, fixture.graph, defaultBudget());
  BOOST_REQUIRE_EQUAL(first.size(), 1U);
  BOOST_CHECK_EQUAL(first.front().candidateDigest, candidate.candidateDigest);
  BOOST_CHECK_EQUAL(first.front().nodeRoles.at(nodeName(3, "/ffn")), ROLE0);
  BOOST_CHECK_EQUAL(first.front().nodeRoles.at(nodeName(4, "/attn")), ROLE1);
  BOOST_CHECK_EQUAL(first.front().crossPartitionTensors.size(), 1U);
  BOOST_CHECK_EQUAL(first.front().crossPartitionTensors.front(), "h.layer4");
  BOOST_CHECK_EQUAL(*calls, 2);

  // The same model/graph/strategy identity is served from the frozen result.
  const auto second = strategy.enumerate(fixture.model, fixture.graph, defaultBudget());
  BOOST_REQUIRE_EQUAL(second.size(), 1U);
  BOOST_CHECK_EQUAL(second.front().candidateDigest, candidate.candidateDigest);
  BOOST_CHECK_EQUAL(*calls, 2);

  // The cooperative overload returns the same frozen candidate.
  ExtensionControl control{std::chrono::steady_clock::now() + std::chrono::seconds(10), {}};
  const auto third = strategy.enumerate(fixture.model, fixture.graph, defaultBudget(), control);
  BOOST_REQUIRE_EQUAL(third.size(), 1U);
  BOOST_CHECK_EQUAL(third.front().candidateDigest, candidate.candidateDigest);
  BOOST_CHECK_EQUAL(*calls, 2);
}

BOOST_AUTO_TEST_CASE(OfficialWholeLayerCutsProduceTheirCandidates)
{
  const auto fixture = officialFixture();
  for (const auto cut : {8U, 14U, 20U, 37U}) {
    const auto candidate = fixture.candidate(cut);
    BOOST_CHECK_NO_THROW(candidate.validate(fixture.graph));
    const auto calls = std::make_shared<int>(0);
    const DeepSeekV41SplitStrategy strategy(candidate, fixture.facts, fixture.frontier(calls));
    const auto result = strategy.enumerate(fixture.model, fixture.graph, defaultBudget());
    BOOST_REQUIRE_EQUAL(result.size(), 1U);
    BOOST_CHECK_EQUAL(result.front().candidateDigest, candidate.candidateDigest);
    BOOST_CHECK_EQUAL(result.front().nodeRoles.at(nodeName(cut - 1, "/ffn")), ROLE0);
    BOOST_CHECK_EQUAL(result.front().nodeRoles.at(nodeName(cut, "/attn")), ROLE1);
    BOOST_CHECK_EQUAL(result.front().crossPartitionTensors.front(),
                      "h.layer" + std::to_string(cut));
    BOOST_CHECK_EQUAL(*calls, 2);
  }
}

BOOST_AUTO_TEST_CASE(CutTwentyFourIsRejectedBeforeAnyFrontierWork)
{
  const auto fixture = officialFixture();
  const auto candidate = fixture.candidate(24);
  const auto calls = std::make_shared<int>(0);
  const DeepSeekV41SplitStrategy strategy(candidate, fixture.facts, fixture.frontier(calls));
  const auto message = expectInvalidArgument(
    [&] { strategy.enumerate(fixture.model, fixture.graph, defaultBudget()); });
  BOOST_CHECK(message.find("cut 24") != std::string::npos);
  BOOST_CHECK(message.find("compression group") != std::string::npos);
  BOOST_CHECK(message.find("candidate mask") != std::string::npos);
  BOOST_CHECK_EQUAL(*calls, 0);

  // A rejected enumeration must not publish or cache a partial candidate.
  const auto repeated = expectInvalidArgument(
    [&] { strategy.enumerate(fixture.model, fixture.graph, defaultBudget()); });
  BOOST_CHECK_EQUAL(repeated, message);
  BOOST_CHECK_EQUAL(*calls, 0);
}

BOOST_AUTO_TEST_CASE(RejectsOverlappingAndNonContiguousLayerOwnership)
{
  auto fixture = toyFixture();
  {
    auto candidate = fixture.candidate(4);
    candidate.nodeRoles[nodeName(4, "/attn")] = ROLE0;
    reseal(candidate);
    const auto calls = std::make_shared<int>(0);
    const DeepSeekV41SplitStrategy strategy(candidate, fixture.facts, fixture.frontier(calls));
    const auto message = expectInvalidArgument(
      [&] { strategy.enumerate(fixture.model, fixture.graph, defaultBudget()); });
    BOOST_CHECK(message.find("more than one role") != std::string::npos);
    BOOST_CHECK_EQUAL(*calls, 0);
  }
  {
    auto candidate = fixture.candidate(4);
    for (const auto& node : fixture.facts.layerAt(2).nodes)
      candidate.nodeRoles[node] = ROLE1;
    reseal(candidate);
    const auto calls = std::make_shared<int>(0);
    const DeepSeekV41SplitStrategy strategy(candidate, fixture.facts, fixture.frontier(calls));
    const auto message = expectInvalidArgument(
      [&] { strategy.enumerate(fixture.model, fixture.graph, defaultBudget()); });
    BOOST_CHECK(message.find("not contiguous") != std::string::npos);
    BOOST_CHECK_EQUAL(*calls, 0);
  }
}

BOOST_AUTO_TEST_CASE(RejectsAnOutOfRangeCut)
{
  auto fixture = toyFixture();
  {
    auto candidate = fixture.candidate(4);
    for (auto& [node, role] : candidate.nodeRoles) {
      (void)node;
      role = ROLE0;
    }
    reseal(candidate);
    const auto calls = std::make_shared<int>(0);
    const DeepSeekV41SplitStrategy strategy(candidate, fixture.facts, fixture.frontier(calls));
    const auto message = expectInvalidArgument(
      [&] { strategy.enumerate(fixture.model, fixture.graph, defaultBudget()); });
    BOOST_CHECK(message.find("cut is out of range") != std::string::npos);
    BOOST_CHECK_EQUAL(*calls, 0);
  }
  {
    auto candidate = fixture.candidate(4);
    for (auto& [node, role] : candidate.nodeRoles) {
      (void)node;
      role = ROLE1;
    }
    reseal(candidate);
    const auto calls = std::make_shared<int>(0);
    const DeepSeekV41SplitStrategy strategy(candidate, fixture.facts, fixture.frontier(calls));
    const auto message = expectInvalidArgument(
      [&] { strategy.enumerate(fixture.model, fixture.graph, defaultBudget()); });
    BOOST_CHECK(message.find("cut is out of range") != std::string::npos);
    BOOST_CHECK_EQUAL(*calls, 0);
  }
}

BOOST_AUTO_TEST_CASE(RejectsACutThatSplitsACompressionGroup)
{
  const auto fixture = toyFixture();
  const auto candidate = fixture.candidate(2);
  const auto calls = std::make_shared<int>(0);
  const DeepSeekV41SplitStrategy strategy(candidate, fixture.facts, fixture.frontier(calls));
  const auto message = expectInvalidArgument(
    [&] { strategy.enumerate(fixture.model, fixture.graph, defaultBudget()); });
  BOOST_CHECK(message.find("cut 2") != std::string::npos);
  BOOST_CHECK(message.find("compression group owned by layer 1") != std::string::npos);
  BOOST_CHECK_EQUAL(*calls, 0);
}

BOOST_AUTO_TEST_CASE(RejectsInsufficientBudgetsWithoutPublishingCandidates)
{
  const auto fixture = toyFixture();
  const auto candidate = fixture.candidate(4);
  const auto calls = std::make_shared<int>(0);
  const DeepSeekV41SplitStrategy strategy(candidate, fixture.facts, fixture.frontier(calls));
  const auto message = expectInvalidArgument([&] {
    strategy.enumerate(fixture.model, fixture.graph, NativeCandidateBudget{0, 100, 1});
  });
  BOOST_CHECK(message.find("budget cannot hold") != std::string::npos);
  const auto malformed = expectInvalidArgument([&] {
    strategy.enumerate(fixture.model, fixture.graph, NativeCandidateBudget{1, 0, 1});
  });
  BOOST_CHECK(malformed.find("out of range") != std::string::npos);
  BOOST_CHECK_EQUAL(*calls, 0);
}

BOOST_AUTO_TEST_CASE(RejectsAnotherModelGraphOrStrategyIdentity)
{
  auto fixture = toyFixture();
  const auto candidate = fixture.candidate(4);
  const auto calls = std::make_shared<int>(0);
  DeepSeekV41SplitStrategy strategy(candidate, fixture.facts, fixture.frontier(calls));
  {
    auto other = fixture.model;
    other.modelName = "another-model";
    other.contentDigest = textDigest("another-content");
    const auto message = expectInvalidArgument(
      [&] { strategy.enumerate(other, fixture.graph, defaultBudget()); });
    BOOST_CHECK(message.find("another model") != std::string::npos);
    BOOST_CHECK_EQUAL(*calls, 0);
  }
  {
    auto otherGraph = fixture.graph;
    BOOST_CHECK_THROW(otherGraph.graphDigest = textDigest("another-graph");
                      strategy.enumerate(fixture.model, otherGraph, defaultBudget()),
                      std::invalid_argument);
    BOOST_CHECK_EQUAL(*calls, 0);
  }
  {
    auto foreign = candidate;
    foreign.splitter = deepSeekV41SplitterIdentity(fixture.facts);
    foreign.splitter.name = "another-splitter";
    reseal(foreign);
    BOOST_CHECK_THROW(DeepSeekV41SplitStrategy(foreign, fixture.facts, fixture.frontier(calls)),
                      std::invalid_argument);
    BOOST_CHECK_EQUAL(*calls, 0);
  }
  {
    // Facts and descriptor must agree on the versioned adapter route.
    auto qwenModel = fixture.modelWithAdapter("qwen", fixture.facts.revision);
    const auto qwenCandidate = fixture.candidate(4, qwenModel);
    const DeepSeekV41SplitStrategy qwenStrategy(qwenCandidate, fixture.facts,
                                                fixture.frontier(calls));
    const auto message = expectInvalidArgument(
      [&] { qwenStrategy.enumerate(qwenModel, fixture.graph, defaultBudget()); });
    BOOST_CHECK(message.find("facts bind adapter") != std::string::npos);
    BOOST_CHECK_EQUAL(*calls, 0);
  }
  {
    auto revisionModel = fixture.modelWithAdapter(fixture.facts.adapterId, "another-revision");
    const auto revisionCandidate = fixture.candidate(4, revisionModel);
    const DeepSeekV41SplitStrategy revisionStrategy(revisionCandidate, fixture.facts,
                                                    fixture.frontier(calls));
    const auto message = expectInvalidArgument(
      [&] { revisionStrategy.enumerate(revisionModel, fixture.graph, defaultBudget()); });
    BOOST_CHECK(message.find("facts bind another source revision") != std::string::npos);
    BOOST_CHECK_EQUAL(*calls, 0);
  }
}

BOOST_AUTO_TEST_CASE(RejectsAMissingOrForeignPredecessorFrontierTensor)
{
  auto fixture = toyFixture();
  {
    auto candidate = fixture.candidate(4);
    candidate.crossPartitionTensors.clear();
    reseal(candidate);
    const auto calls = std::make_shared<int>(0);
    const DeepSeekV41SplitStrategy strategy(candidate, fixture.facts, fixture.frontier(calls));
    const auto message = expectInvalidArgument(
      [&] { strategy.enumerate(fixture.model, fixture.graph, defaultBudget()); });
    BOOST_CHECK(message.find("missing the predecessor frontier tensor") != std::string::npos);
    BOOST_CHECK_EQUAL(*calls, 0);
  }
  {
    auto candidate = fixture.candidate(4);
    candidate.crossPartitionTensors.push_back("bogus.tensor");
    reseal(candidate);
    const auto calls = std::make_shared<int>(0);
    const DeepSeekV41SplitStrategy strategy(candidate, fixture.facts, fixture.frontier(calls));
    const auto message = expectInvalidArgument(
      [&] { strategy.enumerate(fixture.model, fixture.graph, defaultBudget()); });
    BOOST_CHECK(message.find("does not cross the roles") != std::string::npos);
    BOOST_CHECK_EQUAL(*calls, 0);
  }
}

BOOST_AUTO_TEST_CASE(RejectsFixedStateOverflowBehindASymbolicFrontier)
{
  // A symbolic frontier dimension used to clear the `exact` flag and hide the
  // already-known fixed state bytes: the byte cap was skipped entirely.  The
  // known lower bound is now always compared, so a role whose fixed state alone
  // exceeds the sealed cap is rejected even when the frontier is symbolic.
  const auto json = buildFactsJson(toySchedule(), {1, 4}, {4}, 1, 512);
  const auto fixture = Fixture(
    json, {std::int64_t{1}, std::string("seq"), std::int64_t{4}, std::int64_t{64}});
  const auto candidate = fixture.candidate(4);
  const auto calls = std::make_shared<int>(0);
  const DeepSeekV41SplitStrategy strategy(candidate, fixture.facts, fixture.frontier(calls));
  const auto message = expectInvalidArgument(
    [&] { strategy.enumerate(fixture.model, fixture.graph, defaultBudget()); });
  BOOST_CHECK(message.find("non-model inputs overflow the model-fact byte cap") !=
              std::string::npos);
}

BOOST_AUTO_TEST_CASE(RejectsACandidateShapeOverflowAndAnUnwiredFrontier)
{
  {
    const auto fixture = toyFixture({1, 1 << 20});
    const auto candidate = fixture.candidate(4);
    const auto calls = std::make_shared<int>(0);
    const DeepSeekV41SplitStrategy strategy(candidate, fixture.facts, fixture.frontier(calls));
    const auto message = expectInvalidArgument(
      [&] { strategy.enumerate(fixture.model, fixture.graph, defaultBudget()); });
    BOOST_CHECK(message.find("non-model inputs overflow the model-fact byte cap") !=
                std::string::npos);
    BOOST_CHECK_EQUAL(*calls, 0);
  }
  {
    auto json = buildFactsJson(toySchedule(), {1, 4}, {4}, 1U << 20, 4);
    const auto fixture = Fixture(json);
    const auto candidate = fixture.candidate(4);
    const auto calls = std::make_shared<int>(0);
    const DeepSeekV41SplitStrategy strategy(candidate, fixture.facts, fixture.frontier(calls));
    const auto message = expectInvalidArgument(
      [&] { strategy.enumerate(fixture.model, fixture.graph, defaultBudget()); });
    BOOST_CHECK(message.find("non-model inputs overflow the model-fact tensor cap") !=
                std::string::npos);
    BOOST_CHECK_EQUAL(*calls, 0);
  }
  {
    const auto fixture = toyFixture();
    const auto candidate = fixture.candidate(4);
    const DeepSeekV41SplitStrategy strategy(candidate, fixture.facts);
    const auto message = expectInvalidArgument(
      [&] { strategy.enumerate(fixture.model, fixture.graph, defaultBudget()); });
    BOOST_CHECK(message.find("requires the catalog source-region frontier") != std::string::npos);
  }
}

BOOST_AUTO_TEST_CASE(RejectsAFrontierThatOmitsTheHandoffTensor)
{
  const auto fixture = toyFixture();
  const auto candidate = fixture.candidate(4);
  const auto calls = std::make_shared<int>(0);
  const DeepSeekV41SplitStrategy strategy(candidate, fixture.facts,
                                          fixture.frontier(calls, "h.layer4"));
  const auto message = expectInvalidArgument(
    [&] { strategy.enumerate(fixture.model, fixture.graph, defaultBudget()); });
  BOOST_CHECK(message.find("frontier does not expose predecessor tensor") != std::string::npos);
  BOOST_CHECK_EQUAL(*calls, 2);
}

BOOST_AUTO_TEST_CASE(TheCatalogRegionPortReceivesTheHandoffOutputs)
{
  // C1 binds the production role preparer as the region port. The strategy must
  // ask the upstream region for the sealed handoff tensors explicitly instead of
  // relying on incidental consumer edges, so a later `h`/`pre_mix` boundary can
  // never be dropped from the forced region outputs.
  const auto fixture = toyFixture();
  const auto candidate = fixture.candidate(4);
  const auto calls = std::make_shared<int>(0);
  const auto base = fixture.frontier(calls);
  const auto observed = std::make_shared<std::vector<std::vector<std::string>>>();
  const DeepSeekV41SourceRegionFn recording =
    [base, observed] (const std::vector<std::string>& nodeIds,
                      const std::vector<std::string>& additionalOutputs,
                      const NativeRequestControl& control) {
      observed->push_back(additionalOutputs);
      return base(nodeIds, additionalOutputs, control);
    };
  const DeepSeekV41SplitStrategy strategy(candidate, fixture.facts, recording);
  const auto result = strategy.enumerate(fixture.model, fixture.graph, defaultBudget());
  BOOST_REQUIRE_EQUAL(result.size(), 1U);
  BOOST_REQUIRE_EQUAL(observed->size(), 2U);
  BOOST_CHECK_EQUAL_COLLECTIONS(observed->at(0).begin(), observed->at(0).end(),
                                candidate.crossPartitionTensors.begin(),
                                candidate.crossPartitionTensors.end());
  BOOST_CHECK(!observed->at(0).empty());
  // The downstream region is a consumer, not a producer, of the frontier.
  BOOST_CHECK(observed->at(1).empty());
}

BOOST_AUTO_TEST_CASE(CooperativeOverloadHonoursCancellationAndDeadline)
{
  const auto fixture = toyFixture();
  const auto candidate = fixture.candidate(4);
  const auto calls = std::make_shared<int>(0);
  const DeepSeekV41SplitStrategy strategy(candidate, fixture.facts, fixture.frontier(calls));
  {
    ExtensionControl cancelled{std::chrono::steady_clock::time_point::max(),
                               [] { return true; }};
    const auto message = expectRuntimeError([&] {
      strategy.enumerate(fixture.model, fixture.graph, defaultBudget(), cancelled);
    });
    BOOST_CHECK(message.find("cancelled") != std::string::npos);
    BOOST_CHECK_EQUAL(*calls, 0);
  }
  {
    ExtensionControl expired{std::chrono::steady_clock::now() - std::chrono::seconds(1), {}};
    const auto message = expectRuntimeError([&] {
      strategy.enumerate(fixture.model, fixture.graph, defaultBudget(), expired);
    });
    BOOST_CHECK(message.find("deadline exceeded") != std::string::npos);
    BOOST_CHECK_EQUAL(*calls, 0);
  }
}

BOOST_AUTO_TEST_SUITE_END()
