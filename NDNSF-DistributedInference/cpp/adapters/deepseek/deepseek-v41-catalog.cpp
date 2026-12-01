#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-catalog.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-tp.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestEnvelope.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRunnerPreparation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-generation-feedback.hpp"

#include <openssl/evp.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace ndnsf::di::deepseek {
namespace {

using ndnsf::di::NativeJson;
using SlotList = std::vector<const DeepSeekV41StateSlot*>;

constexpr const char* HANDOFF_SCOPE = "deepseek-v41-stage-handoff";
constexpr const char* HANDOFF_TOPIC = "/NDNSF/DI/DeepSeekV41/Pipeline";
constexpr const char* HANDOFF_TEMPLATE =
  "/NDNSF/DI/DeepSeekV41/Pipeline/{sessionId}/{producerRole}/{sequence}";

[[noreturn]] void
fail(const std::string& message)
{
  throw std::invalid_argument("deepseek v41 catalog " + message);
}

void
require(bool condition, const std::string& message)
{
  if (!condition)
    fail(message);
}

const NativeJson&
requireObject(const NativeJson& value, const std::string& where)
{
  if (!value.is_object())
    fail("field '" + where + "' is not an object");
  return value;
}

void
requireExactKeys(const NativeJson& object, const std::string& where,
                 std::initializer_list<const char*> keys)
{
  std::set<std::string> allowed;
  for (const auto* key : keys)
    allowed.insert(key);
  for (const auto& item : object.items()) {
    if (!allowed.count(item.key()))
      fail("unknown field '" + item.key() + "' in '" + where + "'");
  }
  for (const auto* key : keys) {
    if (!object.count(key))
      fail("missing field '" + std::string(key) + "' in '" + where + "'");
  }
}


void
requireKeysExcept(const NativeJson& object, const std::string& where,
                  std::initializer_list<const char*> required,
                  std::initializer_list<const char*> optional)
{
  std::set<std::string> allowed;
  for (const auto* key : required) allowed.insert(key);
  for (const auto* key : optional) allowed.insert(key);
  for (const auto& item : object.items()) {
    if (!allowed.count(item.key()))
      fail("unknown field '" + item.key() + "' in '" + where + "'");
  }
  for (const auto* key : required) {
    if (!object.count(key))
      fail("field '" + std::string(key) + "' is missing in '" + where + "'");
  }
}
std::string
requireString(const NativeJson& object, const std::string& where, const char* key)
{
  const auto& value = object.at(key);
  if (!value.is_string())
    fail("field '" + where + "." + key + "' is not a string");
  auto text = value.get<std::string>();
  if (text.empty())
    fail("field '" + where + "." + key + "' is empty");
  return text;
}

std::uint64_t
requireUint(const NativeJson& object, const std::string& where, const char* key, bool allowZero)
{
  const auto& value = object.at(key);
  if (!value.is_number_unsigned())
    fail("field '" + where + "." + key + "' is not an unsigned integer");
  const auto number = value.get<std::uint64_t>();
  if (!allowZero && number == 0)
    fail("field '" + where + "." + key + "' is zero");
  return number;
}

std::vector<std::string>
requireStringArray(const NativeJson& object, const std::string& where, const char* key,
                   bool allowEmpty = false)
{
  const auto& value = object.at(key);
  if (!value.is_array() || (!allowEmpty && value.empty()))
    fail("field '" + where + "." + key + "' is not a " +
         (allowEmpty ? std::string("string array") : std::string("non-empty string array")));
  std::vector<std::string> result;
  for (const auto& item : value) {
    if (!item.is_string() || item.get<std::string>().empty())
      fail("field '" + where + "." + key + "' has an empty or non-string entry");
    result.push_back(item.get<std::string>());
  }
  return result;
}

bool
looksLikeDigest(const std::string& value)
{
  if (value.size() != 71 || value.compare(0, 7, "sha256:") != 0)
    return false;
  return std::all_of(value.begin() + 7, value.end(), [] (unsigned char character) {
    return (character >= '0' && character <= '9') || (character >= 'a' && character <= 'f');
  });
}

std::string
requireDigest(const NativeJson& object, const std::string& where, const char* key)
{
  const auto text = requireString(object, where, key);
  if (!looksLikeDigest(text))
    fail("field '" + where + "." + key + "' is not a sha256 digest");
  return text;
}

bool
sameShape(const std::vector<std::variant<std::int64_t, std::string>>& actual,
          const std::vector<std::int64_t>& expected)
{
  if (actual.size() != expected.size())
    return false;
  for (std::size_t index = 0; index < actual.size(); ++index) {
    const auto* dimension = std::get_if<std::int64_t>(&actual.at(index));
    if (dimension == nullptr || *dimension != expected.at(index))
      return false;
  }
  return true;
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

/** Declared epoch-zero value of one facts slot in the plan's spelling. */
NativeStateInitialValue
initialValueFromSlot(const DeepSeekV41StateSlot& slot)
{
  NativeStateInitialValue value;
  switch (slot.initKind) {
  case DeepSeekV41StateInitKind::ZEROS:
    return value;
  case DeepSeekV41StateInitKind::VALUE:
    value.kind = NativeStateInitialValue::Kind::Value;
    value.value = slot.initValue;
    return value;
  case DeepSeekV41StateInitKind::NEG_INF:
    value.kind = NativeStateInitialValue::Kind::NegInf;
    return value;
  }
  fail("state slot '" + slot.name + "' has an unsupported initial value");
}

/** One semantic planning node and the canonical source ordinals it covers. */
struct SemanticNode
{
  std::string id;
  std::uint64_t layer = 0;
  std::vector<std::uint64_t> ordinals;
};

/** Validate the catalog's semantic mapping and derive the ordered planning
 * nodes from the model facts and the inspected source graph.
 *
 * A source export need not append a layer's state successor `Identity` node
 * inside the layer's own source run: the maintained toy exporter appends every
 * successor output at the graph tail (see
 * `tests/fixtures/spec272/generate_deepseek_v41_toy.py`).  Ordinal order alone
 * therefore cannot prove layer ownership, and requiring it would accept only a
 * synthetic export shape.  Ownership is instead explicit in `node_mapping` and
 * is checked structurally: every semantic node's ordinals are sorted, no
 * ordinal belongs to two nodes, and every inspected tensor edge runs from an
 * equal-or-earlier semantic node to a later one.  A caller-supplied mapping
 * that reorders the graph against its own edges is still rejected.
 */
std::vector<SemanticNode>
checkedSemanticNodes(const DeepSeekV41Facts& facts, const NativeGraphSnapshot& sourceGraph,
                     const NativeCanonicalRolePreparer::NodeMap& nodeMapping)
{
  std::size_t factNodeCount = 0;
  for (const auto& layer : facts.layers)
    factNodeCount += layer.nodes.size();
  if (nodeMapping.size() != factNodeCount)
    fail("node mapping does not cover the model facts exactly");
  std::map<std::uint64_t, std::string> semanticByOrdinal;
  std::vector<SemanticNode> result;
  result.reserve(nodeMapping.size());
  for (const auto& layer : facts.layers) {
    for (const auto& node : layer.nodes) {
      const auto found = nodeMapping.find(node);
      if (found == nodeMapping.end() || found->second.empty())
        fail("node mapping omits model-fact node '" + node + "'");
      SemanticNode semantic;
      semantic.id = node;
      semantic.layer = layer.index;
      semantic.ordinals = found->second;
      for (const auto ordinal : semantic.ordinals) {
        if (ordinal >= sourceGraph.nodes.size())
          fail("node mapping for '" + node + "' names source ordinal " +
               std::to_string(ordinal) + " outside the inspected graph");
        const auto inserted = semanticByOrdinal.emplace(ordinal, node).second;
        if (!inserted)
          fail("node mapping maps source ordinal " + std::to_string(ordinal) +
               " to more than one semantic node");
      }
      std::stable_sort(semantic.ordinals.begin(), semantic.ordinals.end());
      if (std::adjacent_find(semantic.ordinals.begin(), semantic.ordinals.end()) !=
          semantic.ordinals.end())
        fail("node mapping repeats an ordinal for '" + node + "'");
      result.push_back(std::move(semantic));
    }
  }
  if (semanticByOrdinal.size() != sourceGraph.nodes.size())
    fail("node mapping omits a source graph node");
  std::map<std::uint64_t, std::size_t> semanticIndexByOrdinal;
  for (std::size_t index = 0; index < result.size(); ++index) {
    for (const auto ordinal : result.at(index).ordinals)
      semanticIndexByOrdinal.emplace(ordinal, index);
  }
  std::map<std::string, std::uint64_t> ordinalByNodeId;
  for (const auto& node : sourceGraph.nodes)
    ordinalByNodeId.emplace(node.id, node.ordinal);
  for (const auto& edge : sourceGraph.edges) {
    const auto producerNode = ordinalByNodeId.find(edge.producer);
    if (producerNode == ordinalByNodeId.end())
      fail("inspected graph edge '" + edge.id + "' has an unknown producer node");
    const auto producer = semanticIndexByOrdinal.find(producerNode->second);
    if (producer == semanticIndexByOrdinal.end())
      fail("inspected graph edge '" + edge.id + "' has an unmapped producer");
    for (const auto& consumerId : edge.consumers) {
      const auto consumerNode = ordinalByNodeId.find(consumerId);
      if (consumerNode == ordinalByNodeId.end())
        fail("inspected graph edge '" + edge.id + "' has an unknown consumer node");
      const auto consumer = semanticIndexByOrdinal.find(consumerNode->second);
      if (consumer == semanticIndexByOrdinal.end())
        fail("inspected graph edge '" + edge.id + "' has an unmapped consumer");
      if (producer->second > consumer->second)
        fail("node ownership reorders graph tensor '" + edge.id + "' against its edge");
    }
  }
  return result;
}

/** Collapse the inspected graph onto the semantic planning nodes. */
NativeGraphSnapshot
planningGraph(const std::string& graphDigest, const std::vector<SemanticNode>& semanticNodes,
              const NativeGraphSnapshot& sourceGraph)
{
  NativeGraphSnapshot result;
  result.graphDigest = graphDigest;
  std::map<std::uint64_t, std::string> idByOrdinal;
  for (std::size_t index = 0; index < semanticNodes.size(); ++index) {
    const auto& semantic = semanticNodes.at(index);
    result.nodes.push_back({semantic.id, sourceGraph.nodes.at(semantic.ordinals.front()).opType,
                            static_cast<std::uint64_t>(index)});
    result.topologicalOrder.push_back(semantic.id);
    for (const auto ordinal : semantic.ordinals)
      idByOrdinal.emplace(ordinal, semantic.id);
  }
  std::map<std::string, std::uint64_t> ordinalById;
  for (std::size_t index = 0; index < sourceGraph.topologicalOrder.size(); ++index)
    ordinalById.emplace(sourceGraph.topologicalOrder.at(index), index);
  for (const auto& edge : sourceGraph.edges) {
    const auto producer = ordinalById.find(edge.producer);
    if (producer == ordinalById.end())
      fail("inspected graph edge '" + edge.id + "' has an unknown producer");
    const auto& producerId = idByOrdinal.at(producer->second);
    std::vector<std::string> consumers;
    for (const auto& consumerId : edge.consumers) {
      const auto consumer = ordinalById.find(consumerId);
      if (consumer == ordinalById.end())
        fail("inspected graph edge '" + edge.id + "' has an unknown consumer");
      const auto& semantic = idByOrdinal.at(consumer->second);
      if (semantic == producerId)
        continue;
      if (std::find(consumers.begin(), consumers.end(), semantic) == consumers.end())
        consumers.push_back(semantic);
    }
    if (consumers.empty())
      continue;
    result.edges.push_back({edge.id, producerId, std::move(consumers), edge.tensor});
    result.legalCutEdges.push_back(edge.id);
  }
  result.modelInputs = sourceGraph.modelInputs;
  result.modelOutputs = sourceGraph.modelOutputs;
  return result;
}

void
checkLiveCarriedEdges(const DeepSeekV41Facts& facts, const NativeGraphSnapshot& graph,
                      const std::vector<SemanticNode>& semanticNodes)
{
  if (facts.carriedState.empty() || facts.carriedState.front().liveTensor.empty())
    return;
  std::map<std::string, std::uint64_t> layerByNode;
  for (const auto& node : semanticNodes)
    layerByNode.emplace(node.id, node.layer);

  for (const auto& entry : facts.carriedState) {
    const auto edge = std::find_if(graph.edges.begin(), graph.edges.end(), [&entry] (const auto& e) {
      return e.id == entry.liveTensor;
    });
    if (edge == graph.edges.end() || layerByNode.at(edge->producer) != entry.producerLayer)
      fail("live carried tensor '" + entry.liveTensor + "' has no matching graph producer");
    std::set<std::uint64_t> consumers;
    for (const auto& node : edge->consumers) {
      const auto layer = layerByNode.at(node);
      if (layer != entry.producerLayer)
        consumers.insert(layer);
    }
    if (consumers != std::set<std::uint64_t>{entry.consumers.begin(), entry.consumers.end()})
      fail("live carried tensor '" + entry.liveTensor + "' graph consumers differ from facts");

    NativeTensorContract contract;
    for (const auto dimension : entry.shape) {
      if (dimension == DeepSeekV41CarriedTensorFacts::TOKEN_SEQUENCE_DIMENSION)
        contract.shape.emplace_back("seq");
      else
        contract.shape.emplace_back(dimension);
    }
    if (edge->tensor.dtype != entry.dtype || edge->tensor.shape != contract.shape)
      fail("live carried tensor '" + entry.liveTensor + "' graph type differs from facts");
  }
}

/** Physical tensors of one state-map side, checked against the facts. */
void
checkedStateSide(const NativeGraphSnapshot& sourceGraph,
                 const std::string& graphMetadata, const std::string& role,
                 const std::map<std::string, SlotList>& expectedSlots,
                 const std::map<std::string, std::vector<std::uint64_t>>& ownedByRole,
                 const NativeStateTensorMapping::Roles& mapped, bool input,
                 const NativeRequestControl& control)
{
  const auto roleSlots = expectedSlots.find(role);
  if (roleSlots == expectedSlots.end())
    fail("the model facts declare no state slot for role '" + role + "'");
  const auto found = mapped.find(role);
  if (found == mapped.end())
    fail(std::string("state map omits role '") + role + "'");
  if (found->second.size() != roleSlots->second.size())
    fail("state map for role '" + role + "' does not cover every model-fact state slot");
  std::set<std::string> physical;
  std::vector<std::string> additionalOutputs;
  for (const auto* slot : roleSlots->second) {
    const auto entry = found->second.find(slot->name);
    if (entry == found->second.end() || entry->second.empty())
      fail("state map omits state slot '" + slot->name + "' for role '" + role + "'");
    for (const auto& name : entry->second) {
      if (!physical.insert(name).second)
        fail("state map repeats physical state tensor '" + name + "'");
      if (!input)
        additionalOutputs.push_back(name);
    }
  }
  const auto owned = ownedByRole.find(role);
  if (owned == ownedByRole.end())
    fail("state map role '" + role + "' owns no source node");
  const auto metadata = nativeParseJson(graphMetadata);
  if (!input) {
    // Every successor tensor must be produced by the role that owns the slot;
    // report the slot and tensor instead of a generic boundary error.
    const auto& producers = metadata.at("tensorProducers");
    const std::set<std::uint64_t> ownedSet(owned->second.begin(), owned->second.end());
    for (const auto* slot : roleSlots->second) {
      for (const auto& name : found->second.at(slot->name)) {
        const auto producer = producers.find(name);
        if (producer == producers.end() || !ownedSet.count(producer->get<std::uint64_t>()))
          fail("state slot '" + slot->name + "' output tensor '" + name +
               "' is not produced by role '" + role + "'");
      }
    }
  }
  NativeSourceRegionBoundary boundary;
  try {
    boundary = inspectNativeSourceBoundary(sourceGraph, metadata, std::set<std::uint64_t>{
      owned->second.begin(), owned->second.end()}, additionalOutputs,
      [&] { control.requireActive(); });
  }
  catch (const std::invalid_argument& error) {
    fail(std::string("role '") + role + "' has no bindable state boundary: " + error.what());
  }
  for (const auto* slot : roleSlots->second) {
    const auto entry = found->second.at(slot->name);
    for (const auto& name : entry) {
      const auto& ports = input ? boundary.inputs : boundary.outputs;
      const auto port = ports.find(name);
      if (port == ports.end())
        fail("state slot '" + slot->name + "' " + (input ? "input" : "output") + " tensor '" +
             name + "' is missing from role '" + role + "' source boundary");
      if (port->second.dtype != slot->dtype)
        fail("state slot '" + slot->name + "' declares dtype '" + slot->dtype +
             "' but its source tensor is '" + port->second.dtype + "'");
      if (!sameShape(port->second.shape, slot->shape))
        fail("state slot '" + slot->name + "' declares a shape that differs from its source tensor");
    }
  }
}

std::map<std::string, std::string>
requireRoleFragments(const NativeJson& splitter, const std::vector<std::string>& roles)
{
  const auto& object = requireObject(splitter.at("fragment_digests_by_role"),
                                     "splitter.fragment_digests_by_role");
  if (object.size() != roles.size())
    fail("splitter.fragment_digests_by_role does not cover the declared roles");
  std::map<std::string, std::string> result;
  for (const auto& role : roles)
    result.emplace(role,
                   requireDigest(object, "splitter.fragment_digests_by_role", role.c_str()));
  return result;
}

std::map<std::string, std::vector<std::string>>
requireRoleArtifacts(const NativeJson& splitter, const std::vector<std::string>& roles)
{
  const auto& object = requireObject(splitter.at("artifact_digests_by_role"),
                                     "splitter.artifact_digests_by_role");
  if (object.size() != roles.size())
    fail("splitter.artifact_digests_by_role does not cover the declared roles");
  std::map<std::string, std::vector<std::string>> result;
  for (const auto& role : roles) {
    const auto& value = object.at(role);
    if (!value.is_array() || value.empty())
      fail("splitter.artifact_digests_by_role has no artifact array for role '" + role + "'");
    std::vector<std::string> digests;
    for (const auto& digest : value) {
      if (!digest.is_string() || !looksLikeDigest(digest.get<std::string>()))
        fail("splitter.artifact_digests_by_role has a non-digest artifact for role '" + role + "'");
      digests.push_back(digest.get<std::string>());
    }
    result.emplace(role, std::move(digests));
  }
  return result;
}

} // namespace

DeepSeekV41TensorDegrees
nativeDeepSeekTensorDegrees(const DeepSeekV41Facts& facts, const NativeJson& splitter,
                            const std::vector<std::string>& roles)
{
  requireObject(splitter, "splitter");
  DeepSeekV41TensorDegrees result;
  const auto degreeJson = splitter.find("tensor_degrees");
  const auto artifactsJson = splitter.find("rank_artifact_digests_by_role");
  if (degreeJson == splitter.end()) {
    if (artifactsJson != splitter.end())
      fail("splitter.rank_artifact_digests_by_role requires tensor_degrees");
    return result;
  }
  if (!degreeJson->is_number_unsigned())
    fail("splitter.tensor_degrees is not an unsigned integer");
  result.degree = degreeJson->get<std::uint64_t>();
  if (result.degree == 0)
    fail("splitter.tensor_degrees must be positive");
  if (result.degree > 1) {
    if (!facts.parallel)
      fail("tensor_degrees>1 requires deepseek facts v2 with the parallel section");
    const auto& legal = facts.parallel->legalDegrees;
    if (std::find(legal.begin(), legal.end(), result.degree) == legal.end())
      fail("tensor_degrees " + std::to_string(result.degree) +
           " is not a legal degree declared by the facts");
  }
  std::vector<std::string> expectedRoles;
  for (const auto& role : roles) {
    if (role.empty())
      fail("a DeepSeek role name is empty");
    if (result.degree == 1)
      expectedRoles.push_back(role);
    else {
      for (std::uint64_t rank = 0; rank < result.degree; ++rank)
        expectedRoles.push_back(role + "#" + std::to_string(rank));
    }
  }
  if (artifactsJson == splitter.end()) {
    if (result.degree > 1)
      fail("tensor_degrees>1 requires splitter.rank_artifact_digests_by_role");
    return result;
  }
  if (!artifactsJson->is_object() ||
      artifactsJson->size() != expectedRoles.size())
    fail("splitter.rank_artifact_digests_by_role does not cover every rank role");
  std::set<std::string> seenDigests;
  for (const auto& rankRole : expectedRoles) {
    const auto entry = artifactsJson->find(rankRole);
    if (entry == artifactsJson->end() || !entry->is_array() || entry->size() != 1)
      fail("splitter.rank_artifact_digests_by_role needs exactly one artifact for '" +
           rankRole + "'");
    if (!entry->front().is_string() || !looksLikeDigest(entry->front().get<std::string>()))
      fail("splitter.rank_artifact_digests_by_role has a non-digest artifact for '" +
           rankRole + "'");
    // Every rank executes a different weight slice, so two rank roles sharing
    // one artifact digest would silently execute the same weights twice.
    if (!seenDigests.insert(entry->front().get<std::string>()).second)
      fail("splitter.rank_artifact_digests_by_role reuses one artifact digest across ranks");
    result.artifactDigestsByRankRole.emplace(
      rankRole, std::vector<std::string>{entry->front().get<std::string>()});
  }
  return result;
}

void
nativeValidateCarriedConsumerPorts(
  const std::vector<DeepSeekV41CarriedPlanSlot>& slots,
  const std::map<std::string,
    std::map<std::string, DeepSeekV41CarriedOutputContract>>& consumerInputs)
{
  for (const auto& slot : slots) {
    for (const auto& consumerRole : slot.consumerRoles) {
      const auto role = consumerInputs.find(consumerRole);
      if (role == consumerInputs.end())
        fail("carried input '" + slot.name + "' has no sealed input contract for role '" +
             consumerRole + "'");
      const auto port = role->second.find(slot.name);
      if (port == role->second.end())
        continue;  // the remote slot itself declares the consumer's input
      if (port->second.dtype != slot.dtype || port->second.shape != slot.shape)
        fail("carried input '" + slot.name + "' conflicts with the sealed consumer port of '" +
             consumerRole + "'");
    }
  }
}

std::vector<DeepSeekV41CarriedPlanSlot>
nativeDeepSeekCarriedPlanSlots(const DeepSeekV41Facts& facts, std::uint64_t cut,
                               const std::map<std::string,
                                 std::pair<std::uint64_t, std::uint64_t>>& roleRanges,
                               const std::map<std::string,
                                 std::map<std::string, DeepSeekV41CarriedOutputContract>>& roleOutputs,
                               const std::map<std::string, std::vector<std::string>>&
                                 carriedPhysicalOutputs)
{
  std::vector<DeepSeekV41CarriedPlanSlot> result;
  if (cut == 0)
    return result;
  const auto roleOfLayer = [&roleRanges](std::uint64_t layer) -> std::string {
    for (const auto& [role, range] : roleRanges) {
      if (layer >= range.first && layer < range.second)
        return role;
    }
    fail("carried state names layer " + std::to_string(layer) +
         " outside every role range");
    throw std::logic_error("unreachable");
  };
  std::set<std::string> names;
  for (const auto& entry : facts.carriedState) {
    const auto producerRole = roleOfLayer(entry.producerLayer);
    std::vector<std::string> consumerRoles;
    for (const auto consumer : entry.consumers) {
      const auto role = roleOfLayer(consumer);
      if (role == producerRole)
        continue;
      if (std::find(consumerRoles.begin(), consumerRoles.end(), role) == consumerRoles.end())
        consumerRoles.push_back(role);
    }
    if (consumerRoles.empty())
      continue;
    if (consumerRoles.size() != 1)
      fail("carried tensor '" + std::string(toString(entry.kind)) +
           "' crosses more than one pipeline boundary");
    const std::string key =
      std::string(toString(entry.kind)) + "." + std::to_string(entry.producerLayer);
    std::vector<std::string> physicalNames;
    const auto physical = carriedPhysicalOutputs.find(key);
    if (physical == carriedPhysicalOutputs.end() || physical->second.empty())
      fail("C14 assembly wiring pending: no exported output for carried '" + key + "'");
    physicalNames.insert(physicalNames.end(), physical->second.begin(), physical->second.end());
    // C14 bundles the validity counters with the tensor: the consumer cannot
    // interpret the valid region from the tensor alone.
    if (!entry.counters.empty()) {
      const auto counters = carriedPhysicalOutputs.find(key + ".counters");
      if (counters == carriedPhysicalOutputs.end() || counters->second.empty())
        fail("C14 assembly wiring pending: no exported counter output for carried '" +
             key + "'");
      physicalNames.insert(physicalNames.end(), counters->second.begin(),
                           counters->second.end());
    }
    const auto outputs = roleOutputs.find(producerRole);
    if (outputs == roleOutputs.end())
      fail("producer role '" + producerRole + "' has no sealed output contract");
    for (const auto& name : physicalNames) {
      // The same counter tensor bounds several carried tensors (for example one
      // compress_len shared by the KV/index pair), so an identical physical
      // output is carried once rather than rejected as a duplicate.
      if (!names.insert(name).second)
        continue;
      const auto contract = outputs->second.find(name);
      if (contract == outputs->second.end())
        fail("C14 assembly wiring pending: producer role '" + producerRole +
             "' does not expose the carried output '" + name + "'");
      DeepSeekV41CarriedPlanSlot slot;
      slot.name = name;
      slot.dtype = contract->second.dtype;
      slot.shape = contract->second.shape;
      slot.producerRole = producerRole;
      slot.consumerRoles = consumerRoles;
      result.push_back(std::move(slot));
    }
  }
  return result;
}

DeepSeekV41RankStagePlan
nativeBuildDeepSeekRankStagePlan(const DeepSeekV41Facts& facts, std::uint64_t degree,
                                 const std::string& baseRole,
                                 std::pair<std::uint64_t, std::uint64_t> sourceLayers,
                                 const std::map<std::string, std::string>& artifactDigestByRankRole,
                                 const NativeStepSlotSpec& partialSlot,
                                 const NativeStepSlotSpec& outputSlot)
{
  require(!baseRole.empty(), "rank stage base role is empty");
  require(sourceLayers.first < sourceLayers.second &&
          sourceLayers.second <= facts.layerCount, "rank stage layer range is invalid");
  require(partialSlot.slotId != outputSlot.slotId,
          "rank partial and reduced output must have distinct slot names");
  require(!partialSlot.dtype.empty() && !partialSlot.shape.empty(),
          "rank partial contract is incomplete");
  require(partialSlot.source == "LOCAL_STEP", "partial slot must be a local step output");
  require(outputSlot.source == "LOCAL_STEP", "reduced slot must be a local step output");
  // The degree must be declared and legal for every shardable axis.
  require(facts.parallel.has_value(), "rank stage requires parallel facts");
  (void)nativeDeepSeekRankSlices(*facts.parallel, degree);
  DeepSeekV41RankStagePlan project;
  project.roles.reserve(degree);
  std::set<std::string> digests;
  for (std::uint64_t rank = 0; rank < degree; ++rank) {
    const auto role = nativeDeepSeekRankRole(baseRole, degree, rank);
    project.roles.push_back(role);
    const auto digest = artifactDigestByRankRole.find(role);
    if (digest == artifactDigestByRankRole.end() ||
        digest->second.size() != 71 ||
        digest->second.compare(0, 7, "sha256:") != 0)
      fail("rank role '" + role + "' has no sealed artifact digest");
    if (!digests.insert(digest->second).second)
      fail("rank roles share the same artifact digest");
    NativeExecutionStepSpec step;
    step.stepId = role + "/call/0";
    step.unitId = role;
    step.operation = "CALL_SUBGRAPH";
    step.artifactEntry = role + "/artifact/0";
    step.sourceLayers = sourceLayers;
    step.outputSlots.push_back(partialSlot);
    const auto rejectReserved = [&role] (const NativeStepSlotSpec& slot) {
      if (slot.slotId == "banked_state" || slot.slotId == "request_input")
        fail("rank step '" + role + "' reuses a reserved slot name");
    };
    rejectReserved(partialSlot);
    project.steps.push_back(std::move(step));
  }
  // The receiving SUM step reduces the per-rank partials into the final tensor.
  NativeExecutionStepSpec sum;
  // The receiving SUM is executed by an already declared rank unit; the last
  // rank consumes its own partial as a local step and the peers' partials over
  // Named Data, so the plan never names an undeclared unit.
  sum.stepId = project.roles.back() + "/sum/0";
  sum.unitId = project.roles.back();
  sum.operation = "SUM";
  NativeStepSlotSpec reduced = outputSlot;
  sum.outputSlots.push_back(std::move(reduced));
  for (std::uint64_t rank = 0; rank < degree; ++rank) {
    NativeStepSlotSpec input = partialSlot;
    const bool localContribution = rank + 1 == degree;
    input.source = localContribution ? "LOCAL_STEP" : "REMOTE_STEP";
    // A SUM step needs one distinct input slot per contributing rank; the
    // producer slot is always the partial output name.
    input.slotId = partialSlot.slotId + "." + std::to_string(rank);
    input.producerStepId = project.roles.at(rank) + "/call/0";
    input.producerSlotId = partialSlot.slotId;
    sum.inputSlots.push_back(input);
    if (localContribution)
      continue;
    NativeDependencySpec dependency;
    dependency.keyScope = "deepseek-v41/rank-partial/" + baseRole + "/" +
                          partialSlot.slotId + "/" + std::to_string(rank);
    dependency.topicPrefix = "/NDNSF/DI/DeepSeekV41/RankPartial";
    dependency.objectNameTemplate =
      "/NDNSF/DI/DeepSeekV41/RankPartial/{sessionId}/{producerRole}/{sequence}";
    dependency.producers = {project.roles.at(rank)};
    dependency.consumers = {project.roles.back()};
    dependency.tensors = {partialSlot.slotId};
    dependency.operationKind = "RANK_PARTIAL";
    dependency.dependencyId = dependency.keyScope;
    dependency.producerStepId = project.roles.at(rank) + "/call/0";
    dependency.producerSlotId = partialSlot.slotId;
    dependency.consumerStepId = sum.stepId;
    dependency.consumerSlotId = partialSlot.slotId + "." + std::to_string(rank);
    project.dependencies.push_back(std::move(dependency));
  }
  project.steps.push_back(std::move(sum));
  // The project is only valid if every produced step satisfies the sealed step
  // contract (unique slots, producer bindings, SUM input/output separation).
  for (const auto& step : project.steps)
    step.validate();
  return project;
}

DeepSeekV41CatalogLayout
buildDeepSeekV41CatalogLayout(const NativeModelDescriptor& descriptor,
                              const NativeGraphSnapshot& sourceGraph,
                              const std::string& graphMetadata,
                              const NativeJson& splitter,
                              const NativeJson& factsSection,
                              const NativeCanonicalRolePreparer::NodeMap& nodeMapping,
                              std::map<std::string, NativeRoleResourceRequirement> requirements,
                              const NativeStateTensorMapping& stateMapping,
                              const NativeRequestControl& control)
{
  control.requireActive();
  requireObject(splitter, "splitter");
  requireObject(factsSection, "deepseek_v41");
  // A layout is either the single-role FULL layout over the whole frozen graph
  // or the two-role pipeline layout split at one legal whole-layer cut.  The
  // two forms deliberately carry different keys: a FULL layout has no cut and
  // must not declare a cross-role handoff, and a pipeline layout needs both.
  const auto roles = requireStringArray(splitter, "splitter", "roles");
  if (roles.size() != 1 && roles.size() != 2)
    fail("requires one (FULL) or two (pipeline) pipeline roles, not " +
         std::to_string(roles.size()));
  const bool fullLayout = roles.size() == 1;
  if (roles.size() == 2 && roles[0] == roles[1])
    fail("requires two distinct pipeline roles");
  requireKeysExcept(splitter, "splitter",
                    fullLayout
                      ? std::initializer_list<const char*>{
                          "kind", "roles", "input_ingress_role", "result_egress_role",
                          "boundary_outputs", "facts_digest", "artifact_digests_by_role",
                          "fragment_digests_by_role", "resources_by_role"}
                      : std::initializer_list<const char*>{
                          "kind", "roles", "input_ingress_role", "result_egress_role",
                          "layer_cut", "boundary_outputs", "facts_digest",
                          "artifact_digests_by_role", "fragment_digests_by_role",
                          "resources_by_role"},
                    {"tensor_degrees", "rank_artifact_digests_by_role"});
  if (requireString(splitter, "splitter", "kind") != "DEEPSEEK_V41")
    fail("splitter.kind is not DEEPSEEK_V41");
  // The versioned facts section is authenticated by the catalog as a whole; its
  // strict parser rejects unknown fields and defaulted facts.
  DeepSeekV41CatalogLayout layout;
  layout.facts = DeepSeekV41Facts::fromJson(nativeCanonicalJson(factsSection));
  const auto& facts = layout.facts;
  control.requireActive();
  if (facts.adapterId != descriptor.adapterId || facts.adapterId != "deepseek-v41")
    fail("the facts bind adapter '" + facts.adapterId + "', not the deepseek-v41 catalog route");
  if (facts.modelName != descriptor.modelName)
    fail("the facts bind another model name than the catalog descriptor");
  if (descriptor.sourceRevision.empty() || facts.revision != descriptor.sourceRevision)
    fail("the facts bind another source revision than the catalog descriptor");
  if (requireDigest(splitter, "splitter", "facts_digest") != facts.digest())
    fail("sealed facts digest differs from the deepseek_v41 section");
  // Multi-rank geometry is declared and validated here, but the sealed plan
  // builder still emits a single-rank plan; admitting degree>1 would silently
  // drop the rank partition, so the catalog fails closed until T20b completes.
  const auto degrees = nativeDeepSeekTensorDegrees(facts, splitter, roles);
  if (degrees.degree > 1)
    fail("DEEPSEEK_MULTI_RANK_PLAN_UNSUPPORTED: tensor_degrees " +
         std::to_string(degrees.degree) +
         " is declared and valid, but the sealed plan builder is still single-rank");

  if (fullLayout) {
    if (requireString(splitter, "splitter", "input_ingress_role") != roles.front() ||
        requireString(splitter, "splitter", "result_egress_role") != roles.front())
      fail("a single-role FULL layout must use its only role as ingress and egress");
    // The shared role preparer derives a role's layer interval from its semantic
    // `layer-<n>` nodes only for the maintained stage/pipeline role kinds; a
    // component-set name would silently leave the interval empty.  Keep the FULL
    // role on the named whole-layer convention instead of guessing a default.
    auto lowered = roles.front();
    std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                   [] (unsigned char character) { return std::tolower(character); });
    if (lowered.find("stage") == std::string::npos &&
        lowered.find("pipeline") == std::string::npos)
      fail("a single-role FULL layout role name must contain 'stage' or 'pipeline' "
           "so the prepared role keeps its whole-layer interval");
  }
  else if (requireString(splitter, "splitter", "input_ingress_role") != roles[0] ||
           requireString(splitter, "splitter", "result_egress_role") != roles[1])
    fail("the catalog ingress/egress roles are not the declared pipeline order");
  const auto boundaryOutputs =
    requireStringArray(splitter, "splitter", "boundary_outputs", true);
  if (fullLayout && !boundaryOutputs.empty())
    fail("a single-role FULL layout cannot declare a cross-role boundary");
  std::set<std::string> boundarySet(boundaryOutputs.begin(), boundaryOutputs.end());
  if (boundarySet.size() != boundaryOutputs.size())
    fail("splitter.boundary_outputs repeats a handoff tensor");
  const auto artifacts = requireRoleArtifacts(splitter, roles);
  const auto fragments = requireRoleFragments(splitter, roles);
  if (requirements.size() != roles.size())
    fail("splitter.resources_by_role does not cover the declared roles");
  for (const auto& role : roles) {
    const auto found = requirements.find(role);
    if (found == requirements.end())
      fail("splitter.resources_by_role omits role '" + role + "'");
    found->second.validate();
  }

  // A FULL layout executes the entire frozen graph as one role; a pipeline
  // layout names one admitted whole-layer cut.  The cut is validated against
  // the facts' dependency and legal-horizon rules in both cases it exists.
  std::uint64_t cut = 0;
  if (!fullLayout) {
    cut = requireUint(splitter, "splitter", "layer_cut", false);
    nativeValidateDeepSeekCut(facts, cut);
  }
  control.requireActive();

  const auto semanticNodes = checkedSemanticNodes(facts, sourceGraph, nodeMapping);
  layout.nodeMapping.clear();
  std::map<std::string, std::vector<std::uint64_t>> ownedByRole;
  std::map<std::string, std::string> nodeRoles;
  for (const auto& semantic : semanticNodes) {
    const auto& role = fullLayout || semantic.layer < cut ? roles[0] : roles[1];
    nodeRoles.emplace(semantic.id, role);
    auto& owned = ownedByRole[role];
    owned.insert(owned.end(), semantic.ordinals.begin(), semantic.ordinals.end());
    layout.nodeMapping.emplace(semantic.id, semantic.ordinals);
  }
  layout.graph = planningGraph(descriptor.graphDigest, semanticNodes, sourceGraph);
  checkLiveCarriedEdges(facts, layout.graph, semanticNodes);

  // The declared handoff frontier must be exactly the tensors that cross the
  // two roles in the inspected graph. This is what keeps `h`/`pre_mix` from
  // being replaced by a stage output that the other role never consumes.  A
  // single-role FULL layout has no crossing tensor by construction, so its
  // handoff frontier must be empty.
  std::set<std::string> crossing;
  for (const auto& edge : layout.graph.edges) {
    const auto& producerRole = nodeRoles.at(edge.producer);
    for (const auto& consumerId : edge.consumers) {
      const auto& consumerRole = nodeRoles.at(consumerId);
      if (producerRole != consumerRole) {
        if (producerRole != roles[0] || consumerRole != roles[1])
          fail("graph tensor '" + edge.id + "' crosses the roles backwards");
        crossing.insert(edge.id);
      }
    }
  }
  for (const auto& tensor : boundaryOutputs) {
    if (!crossing.count(tensor))
      fail("role boundary is missing the declared handoff tensor '" + tensor + "'");
  }
  for (const auto& tensor : crossing) {
    if (!boundarySet.count(tensor))
      fail("role boundary exposes unsealed handoff tensor '" + tensor + "'");
  }
  control.requireActive();

  // Derive the state table from the facts. Each layer's declared slot names are
  // the semantic contract names; the catalog maps them to the physical source
  // input/output tensors that the assembler will bind.  A FULL layout owns every
  // layer's state as one role, including the model's single shared Engram tail;
  // the pipeline layout keeps one role-local tail per role.
  std::map<std::string, SlotList> expectedSlots;
  std::map<std::string, std::vector<NativeTensorContract>> stateInputs;
  std::map<std::string, std::vector<NativeTensorContract>> stateOutputs;
  for (const auto& layer : facts.layers) {
    const auto& role = fullLayout || layer.index < cut ? roles[0] : roles[1];
    for (const auto& slot : layer.stateSlots) {
      expectedSlots[role].push_back(&slot);
      stateInputs[role].push_back(contractFromSlot(slot));
      stateOutputs[role].push_back(contractFromSlot(slot));
    }
  }
  if (stateMapping.inputs.size() != roles.size() || stateMapping.outputs.size() != roles.size())
    fail("state map must cover exactly the " + std::to_string(roles.size()) +
         " declared pipeline role(s)");
  for (const auto& role : roles) {
    checkedStateSide(sourceGraph, graphMetadata, role, expectedSlots, ownedByRole,
                     stateMapping.inputs, true, control);
    control.requireActive();
    checkedStateSide(sourceGraph, graphMetadata, role, expectedSlots, ownedByRole,
                     stateMapping.outputs, false, control);
    control.requireActive();
  }

  NativeSplitCandidate candidate;
  candidate.source = "PRE_SPLIT";
  candidate.splitter = deepSeekV41SplitterIdentity(facts);
  candidate.model = descriptor;
  candidate.graphDigest = layout.graph.graphDigest;
  candidate.executionPlan.roles = roles;
  if (!fullLayout) {
    candidate.executionPlan.dependencies.push_back(NativeDependencySpec{
      {roles[0]}, {roles[1]}, HANDOFF_SCOPE, HANDOFF_TOPIC, HANDOFF_TEMPLATE, 1, 0,
      boundaryOutputs});
  }
  candidate.nodeRoles = std::move(nodeRoles);
  candidate.crossPartitionTensors = boundaryOutputs;
  candidate.fragmentsByRole = fragments;
  candidate.artifactsByRole = artifacts;
  candidate.requirementsByRole = std::move(requirements);
  candidate.roleStateInputsByRole = std::move(stateInputs);
  candidate.roleStateOutputsByRole = std::move(stateOutputs);
  candidate.inputIngressRole = roles.front();
  candidate.resultEgressRole = roles.back();
  candidate.candidateDigest = candidate.computedDigest();
  candidate.validate(layout.graph);
  control.requireActive();
  layout.candidate = std::move(candidate);
  layout.stateMapping = stateMapping;
  return layout;
}

} // namespace ndnsf::di::deepseek

namespace ndnsf::di::deepseek {
namespace {

constexpr const char* PLAN_HANDOFF_OPERATION = "PIPELINE";
constexpr const char* PLAN_STAGE_PREFIX = "deepseek-v41/stage/";

std::string
joinNames(const std::vector<std::string>& names)
{
  std::string result;
  for (const auto& name : names) {
    if (!result.empty()) result += ',';
    result += name;
  }
  return result;
}

/** Layout identity of one step slot: a cross-role tensor is carried under the
 * same source tensor name on both sides, so the role is not part of its layout. */
std::string
slotLayoutDigest(const NativeAssemblyTensorContractV3& port)
{
  NativeJson shape = NativeJson::array();
  for (const auto& dimension : port.shape)
    std::visit([&shape] (const auto& value) { shape.push_back(value); }, dimension);
  return nativePlanningDigest(nativeCanonicalJson(
    NativeJson{{"name", port.name}, {"dtype", port.dtype}, {"shape", std::move(shape)}}));
}

const NativeAssemblyTensorContractV3*
findPort(const std::vector<NativeAssemblyTensorContractV3>& ports, const std::string& name)
{
  const auto found = std::find_if(ports.begin(), ports.end(),
    [&name] (const auto& port) { return port.name == name; });
  return found == ports.end() ? nullptr : &*found;
}

bool
fixedShape(const NativeAssemblyTensorContractV3& port, std::vector<std::int64_t>& shape)
{
  shape.clear();
  for (const auto& dimension : port.shape) {
    const auto* value = std::get_if<std::int64_t>(&dimension);
    if (value == nullptr || *value <= 0) return false;
    shape.push_back(*value);
  }
  return !shape.empty();
}

const NativeSelectionRoleV3&
preparedRole(const std::vector<NativeSelectionRoleV3>& roles, const std::string& role)
{
  const auto found = std::find_if(roles.begin(), roles.end(),
    [&role] (const auto& value) { return value.role == role; });
  if (found == roles.end())
    fail("prepared role '" + role + "' is absent from the layout");
  return *found;
}

const std::vector<NativeTensorContract>&
requireStateSide(const std::map<std::string, std::vector<NativeTensorContract>>& byRole,
                 const std::string& role, const char* side)
{
  const auto found = byRole.find(role);
  if (found == byRole.end() || found->second.empty())
    fail("role '" + role + "' declares no prepared state " + side);
  return found->second;
}

/** Facts slots of one prepared role interval, in facts order. */
std::vector<const DeepSeekV41StateSlot*>
roleStateSlots(const DeepSeekV41Facts& facts, std::uint64_t layerBegin,
               std::uint64_t layerEnd)
{
  if (layerBegin >= layerEnd || layerEnd > facts.layerCount)
    fail("prepared role layer interval [" + std::to_string(layerBegin) + "," +
         std::to_string(layerEnd) + ") is outside the " + std::to_string(facts.layerCount) +
         "-layer model facts");
  std::vector<const DeepSeekV41StateSlot*> slots;
  for (std::uint64_t layer = layerBegin; layer < layerEnd; ++layer) {
    for (const auto& slot : facts.layerAt(layer).stateSlots)
      slots.push_back(&slot);
  }
  if (slots.empty())
    fail("prepared role declares no facts-derived state slot");
  return slots;
}

/** The single sealed producer/consumer role pair of one cross-role tensor. */
std::pair<std::string, std::string>
crossingRoles(const NativeSplitCandidate& candidate, const std::string& tensor)
{
  std::pair<std::string, std::string> result;
  bool found = false;
  for (const auto& dependency : candidate.executionPlan.dependencies) {
    const auto declared =
      std::find(dependency.tensors.begin(), dependency.tensors.end(), tensor);
    if (declared == dependency.tensors.end()) continue;
    if (dependency.producers.size() != 1 || dependency.consumers.size() != 1)
      fail("cross-role tensor '" + tensor + "' has an ambiguous owner");
    if (found)
      fail("cross-role tensor '" + tensor + "' is declared by more than one dependency");
    result = {dependency.producers.front(), dependency.consumers.front()};
    found = true;
  }
  if (!found)
    fail("cross-role tensor '" + tensor + "' has no sealed dependency");
  return result;
}

} // namespace

DeepSeekV41StateContract
deepSeekV41PreparedStateContract(const NativeSplitCandidate& candidate)
{
  if (candidate.executionPlan.roles.empty())
    fail("prepared candidate declares no role");
  DeepSeekV41StateContract contract;
  std::set<std::string> inputs;
  std::set<std::string> outputs;
  for (const auto& roleName : candidate.executionPlan.roles) {
    const auto& stateInputs = requireStateSide(candidate.roleStateInputsByRole, roleName,
                                                "inputs");
    const auto& stateOutputs = requireStateSide(candidate.roleStateOutputsByRole, roleName,
                                                 "outputs");
    if (stateInputs.size() != stateOutputs.size())
      fail("role '" + roleName + "' prepared state input/output counts differ");
    for (std::size_t index = 0; index < stateInputs.size(); ++index) {
      const auto& input = stateInputs.at(index);
      const auto& output = stateOutputs.at(index);
      if (input.name.empty() || output.name.empty())
        fail("role '" + roleName + "' prepared state tensor has an empty name");
      if (input.dtype != output.dtype)
        fail("role '" + roleName + "' prepared state pair has another dtype");
      if (!inputs.insert(input.name).second || !outputs.insert(output.name).second)
        fail("role '" + roleName + "' repeats a prepared state tensor");
      contract.stateInputNames.push_back(input.name);
      contract.stateOutputNames.push_back(output.name);
      contract.successorInputByOutput.emplace(output.name, input.name);
    }
  }
  if (contract.stateInputNames.empty())
    fail("prepared candidate owns no state pair");
  for (std::size_t index = 0; index < contract.stateInputNames.size(); ++index) {
    if (index != 0) contract.stateSuccessorMap += ',';
    contract.stateSuccessorMap += contract.stateInputNames.at(index) + '=' +
                                  contract.stateOutputNames.at(index);
  }
  return contract;
}

DeepSeekV41StateContract
buildDeepSeekV41StateContract(const DeepSeekV41Facts& facts,
                              const NativeSplitCandidate& candidate,
                              const std::vector<NativeSelectionRoleV3>& roles)
{
  facts.validate();
  if (candidate.executionPlan.roles.empty())
    fail("prepared candidate declares no role");
  DeepSeekV41StateContract contract;
  std::set<std::string> inputs;
  std::set<std::string> outputs;
  for (const auto& roleName : candidate.executionPlan.roles) {
    const auto& role = preparedRole(roles, roleName);
    const auto slots = roleStateSlots(facts, role.layerBegin, role.layerEnd);
    const auto& stateInputs = requireStateSide(candidate.roleStateInputsByRole, roleName, "inputs");
    const auto& stateOutputs = requireStateSide(candidate.roleStateOutputsByRole, roleName, "outputs");
    if (stateInputs.size() != slots.size() || stateOutputs.size() != slots.size())
      fail("role '" + roleName +
           "' prepared state cover differs from the model-fact slot count");
    for (std::size_t index = 0; index < slots.size(); ++index) {
      const auto& slot = *slots.at(index);
      const auto& input = stateInputs.at(index);
      const auto& output = stateOutputs.at(index);
      if (input.name.empty() || output.name.empty())
        fail("role '" + roleName + "' prepared state tensor has an empty name");
      if (input.dtype != slot.dtype || output.dtype != slot.dtype)
        fail("role '" + roleName + "' state slot '" + slot.name +
             "' has another prepared dtype");
      const auto sameShape = [&slot] (const NativeTensorContract& tensor) {
        if (tensor.shape.size() != slot.shape.size()) return false;
        for (std::size_t dimension = 0; dimension < slot.shape.size(); ++dimension) {
          const auto* value = std::get_if<std::int64_t>(&tensor.shape.at(dimension));
          if (value == nullptr || *value != slot.shape.at(dimension)) return false;
        }
        return true;
      };
      if (!sameShape(input) || !sameShape(output))
        fail("role '" + roleName + "' state slot '" + slot.name +
             "' has another prepared shape");
      if (!inputs.insert(input.name).second || !outputs.insert(output.name).second)
        fail("role '" + roleName + "' repeats a prepared state tensor");
      if (findPort(role.expectedInputs, input.name) == nullptr ||
          findPort(role.expectedOutputs, output.name) == nullptr)
        fail("role '" + roleName + "' state slot '" + slot.name +
             "' is absent from its prepared source boundary");
      contract.stateInputNames.push_back(input.name);
      contract.stateOutputNames.push_back(output.name);
      contract.successorInputByOutput.emplace(output.name, input.name);
      contract.stateInitialValues.emplace(input.name, initialValueFromSlot(slot));
      std::vector<std::int64_t> shape;
      if (fixedShape(*findPort(role.expectedInputs, input.name), shape))
        contract.fixedStateShapes.emplace(input.name, std::move(shape));
    }
  }
  for (std::size_t index = 0; index < contract.stateInputNames.size(); ++index) {
    if (index != 0) contract.stateSuccessorMap += ',';
    contract.stateSuccessorMap += contract.stateInputNames.at(index) + '=' +
                                  contract.stateOutputNames.at(index);
  }
  return contract;
}

void
validateDeepSeekV41StateContract(const DeepSeekV41Facts& facts,
                                 const NativeSplitCandidate& candidate,
                                 const NativeStateTensorMapping& mapping,
                                 const std::vector<NativeSelectionRoleV3>& roles)
{
  facts.validate();
  std::set<std::string> boundPhysical;
  std::size_t checked = 0;
  for (const auto& roleName : candidate.executionPlan.roles) {
    const auto& role = preparedRole(roles, roleName);
    const auto slots = roleStateSlots(facts, role.layerBegin, role.layerEnd);
    const auto inputSide = mapping.inputs.find(roleName);
    const auto outputSide = mapping.outputs.find(roleName);
    if (inputSide == mapping.inputs.end() || outputSide == mapping.outputs.end() ||
        inputSide->second.size() != slots.size() ||
        outputSide->second.size() != slots.size())
      fail("role '" + roleName + "' state mapping does not cover every model-fact slot");
    const auto& preparedInputs = requireStateSide(candidate.roleStateInputsByRole, roleName,
                                                  "inputs");
    const auto& preparedOutputs = requireStateSide(candidate.roleStateOutputsByRole, roleName,
                                                   "outputs");
    if (preparedInputs.size() != slots.size() || preparedOutputs.size() != slots.size())
      fail("role '" + roleName +
           "' bound state contracts differ from the model-fact slot count");
    for (std::size_t index = 0; index < slots.size(); ++index) {
      const auto& slot = *slots.at(index);
      const auto input = inputSide->second.find(slot.name);
      const auto output = outputSide->second.find(slot.name);
      if (input == inputSide->second.end() || output == outputSide->second.end() ||
          input->second.size() != 1 || output->second.size() != 1)
        fail("state slot '" + slot.name + "' needs exactly one physical input and output");
      const auto& physicalInput = input->second.front();
      const auto& physicalOutput = output->second.front();
      if (physicalInput.empty() || physicalOutput.empty() ||
          physicalInput == physicalOutput)
        fail("state slot '" + slot.name + "' has an empty or shared physical tensor");
      if (!boundPhysical.insert(physicalInput).second ||
          !boundPhysical.insert(physicalOutput).second)
        fail("state slot '" + slot.name + "' reuses another slot's physical tensor");
      const auto* inputPort = findPort(role.expectedInputs, physicalInput);
      const auto* outputPort = findPort(role.expectedOutputs, physicalOutput);
      if (inputPort == nullptr || outputPort == nullptr)
        fail("state slot '" + slot.name + "' physical tensor is absent from its role boundary");
      const auto checkPhysical = [&slot] (const NativeAssemblyTensorContractV3& port) {
        if (port.dtype != slot.dtype || port.shape.size() != slot.shape.size())
          return false;
        for (std::size_t dimension = 0; dimension < slot.shape.size(); ++dimension) {
          const auto* value = std::get_if<std::int64_t>(&port.shape.at(dimension));
          if (value == nullptr || *value != slot.shape.at(dimension)) return false;
        }
        return true;
      };
      if (!checkPhysical(*inputPort) || !checkPhysical(*outputPort))
        fail("state slot '" + slot.name + "' physical tensor differs from its model-fact dtype/shape");
      if (preparedInputs.at(index).name != physicalInput ||
          preparedOutputs.at(index).name != physicalOutput)
        fail("state slot '" + slot.name +
             "' prepared contract differs from the catalog state mapping");
      switch (slot.validRegion) {
      case DeepSeekV41ValidRegionKind::WINDOW:
        if (slot.capacity == 0 || slot.shape.size() < 2 ||
            static_cast<std::uint64_t>(slot.shape.at(1)) != slot.capacity)
          fail("window state slot '" + slot.name +
               "' valid region does not match its physical rows");
        break;
      case DeepSeekV41ValidRegionKind::COUNT:
        if (slot.capacity != 1 || slot.shape.size() != 1 || slot.shape.front() != 1)
          fail("count state slot '" + slot.name +
               "' is not an explicit scalar cursor");
        break;
      case DeepSeekV41ValidRegionKind::COMPRESSED_GROUP:
        if (slot.capacity != 0 || slot.ratio == 0 || slot.shape.size() < 2 ||
            slot.shape.at(1) < static_cast<std::int64_t>(slot.ratio))
          fail("compressed state slot '" + slot.name +
               "' valid region disagrees with its physical buffer");
        break;
      case DeepSeekV41ValidRegionKind::PREFIX_TAIL: {
        // The physical tail holds at most `capacity - 1` preceding ids; a toy
        // fixture may export the whole n-gram capacity as its fixed extent.
        if (slot.capacity <= 1 || slot.shape.size() != 2)
          fail("Engram state slot '" + slot.name +
               "' valid region disagrees with its physical n-gram tail");
        const auto rows = static_cast<std::uint64_t>(slot.shape.at(1));
        if (rows > slot.capacity || rows + 1 < slot.capacity)
          fail("Engram state slot '" + slot.name +
               "' valid region disagrees with its physical n-gram tail");
        break;
      }
      }
      ++checked;
    }
  }
  (void)checked;
}

void
validateDeepSeekV41RequestStateContract(
  const DeepSeekV41StateContract& prepared,
  const NativeGenerationExecutionContractV1& request)
{
  if (request.stateInputNames.empty() || prepared.stateInputNames.empty())
    fail("generation state contract is empty");
  if (request.stateInputNames != prepared.stateInputNames ||
      request.stateOutputNames != prepared.stateOutputNames)
    fail("generation state input/output order differs from the prepared state contract");
  if (request.tokenInputName.empty())
    fail("generation token input name is empty");
  std::map<std::string, std::string> requested;
  for (const auto& pair : parseNativeStateSuccessorMap(request.stateSuccessorMap)) {
    if (!requested.emplace(pair.second, pair.first).second)
      fail("generation state successor map repeats an output");
  }
  if (requested != prepared.successorInputByOutput)
    fail("generation state successor map differs from the prepared successor contract");
}

std::map<std::string, std::string>
deepSeekV41RunnerStateMetadata(const NativeSelectionProjectionV3& projection)
{
  std::map<std::string, std::string> metadata;
  const auto& generation = projection.generationContract;
  if (!generation.enabled)
    return metadata;
  const auto& role = projection.assemblyContract();
  // The DeepSeek position/cursor arithmetic is graph-internal.  Declaring the
  // Qwen/Llama reserved names would select their proprietary position policy
  // instead of the frozen Gather table, so such a boundary is refused here.
  for (const auto& port : role.expectedInputs) {
    for (const auto* reserved : {"attention_mask", "position_ids", "cache_position"}) {
      if (port.name == reserved)
        fail(std::string("DeepSeek role boundary must not declare the reserved input '") +
             reserved + "'");
    }
  }
  const auto localInput = [&role] (const std::string& name) {
    return findPort(role.expectedInputs, name) != nullptr;
  };
  const auto localOutput = [&role] (const std::string& name) {
    return findPort(role.expectedOutputs, name) != nullptr;
  };
  std::vector<std::string> inputs;
  std::vector<std::string> outputs;
  std::string successors;
  for (std::size_t index = 0; index < generation.stateInputNames.size(); ++index) {
    const auto& input = generation.stateInputNames.at(index);
    const auto& requestedOutput = generation.stateOutputNames.at(index);
    if (!localInput(input) && !localOutput(requestedOutput)) continue;
    if (!localInput(input) || !localOutput(requestedOutput))
      fail("generation state pair crosses the selected role boundary");
    if (findPort(role.expectedInputs, input) == nullptr ||
        findPort(role.expectedOutputs, requestedOutput) == nullptr)
      fail("generation state pair is absent from the selected role boundary");
    for (const auto* reserved : {"attention_mask", "position_ids", "cache_position"}) {
      if (input == reserved || requestedOutput == reserved)
        fail(std::string("DeepSeek state contract must not use the reserved input '") +
             reserved + "'");
    }
    inputs.push_back(input);
    outputs.push_back(requestedOutput);
    if (!successors.empty()) successors += ',';
    successors += input + '=' + requestedOutput;
  }
  if (inputs.empty())
    fail("selected DeepSeek role owns no generation state");
  metadata.emplace("statefulModel", "true");
  metadata.emplace("stateInputNames", joinNames(inputs));
  metadata.emplace("stateOutputNames", joinNames(outputs));
  metadata.emplace("stateSuccessorMap", std::move(successors));
  for (const auto& input : inputs) {
    const auto* port = findPort(role.expectedInputs, input);
    std::vector<std::int64_t> shape;
    if (!fixedShape(*port, shape)) continue;
    std::string encoded;
    for (const auto dimension : shape) {
      if (!encoded.empty()) encoded += ',';
      encoded += std::to_string(dimension);
    }
    metadata.emplace("inputShape." + input, std::move(encoded));
  }
  if (!projection.plan.stateInitialValues.empty()) {
    // The sealed plan declares the epoch-zero value of every state input.  A
    // partial declaration would silently zero-fill the rest, and a name outside
    // the authenticated state contract would bind an undeclared tensor.
    for (const auto& [name, value] : projection.plan.stateInitialValues) {
      (void)value;
      if (std::find(generation.stateInputNames.begin(), generation.stateInputNames.end(),
                    name) == generation.stateInputNames.end())
        fail("plan declares an epoch-zero value for undeclared state input '" + name + "'");
    }
    const auto integralDtype = [] (const std::string& dtype) {
      return dtype == "int64" || dtype == "int32" || dtype == "int8" || dtype == "uint8";
    };
    const auto floatingDtype = [] (const std::string& dtype) {
      return dtype == "float32" || dtype == "float16" || dtype == "bfloat16";
    };
    for (const auto& input : inputs) {
      const auto found = projection.plan.stateInitialValues.find(input);
      if (found == projection.plan.stateInitialValues.end())
        fail("plan omits the epoch-zero value of state input '" + input + "'");
      const auto* port = findPort(role.expectedInputs, input);
      switch (found->second.kind) {
      case NativeStateInitialValue::Kind::Zeros:
        break;
      case NativeStateInitialValue::Kind::Value:
        if (!integralDtype(port->dtype))
          fail("state input '" + input + "' declares an integer epoch-zero value for dtype '" +
               port->dtype + "'");
        break;
      case NativeStateInitialValue::Kind::NegInf:
        if (!floatingDtype(port->dtype))
          fail("state input '" + input +
               "' declares a negative-infinity epoch-zero value for dtype '" +
               port->dtype + "'");
        break;
      }
      metadata.emplace("initialState." + input,
                       nativeStateInitialValueSpelling(found->second));
    }
  }
  return metadata;
}

DeepSeekV41ExecutionPlan
buildDeepSeekV41ExecutionPlan(const DeepSeekV41Facts& facts,
                              const NativeSplitCandidate& candidate,
                              const std::vector<NativeSelectionRoleV3>& roles,
                              const std::string& serviceName,
                              const NativeStateTensorMapping* stateMapping)
{
  if (serviceName.empty())
    fail("execution plan service name is empty");
  if (candidate.executionPlan.roles.empty() ||
      (candidate.executionPlan.roles.size() != 1 &&
       candidate.executionPlan.roles.size() != 2))
    fail("execution plan requires a one- or two-role DeepSeek layout");
  // The prepared role intervals must partition the model facts in candidate
  // order; a FULL layout covers the whole model with one role.
  std::uint64_t expectedBegin = 0;
  for (const auto& roleName : candidate.executionPlan.roles) {
    const auto& role = preparedRole(roles, roleName);
    if (role.layerBegin != expectedBegin || role.layerEnd <= role.layerBegin)
      fail("prepared roles do not partition the model-fact layers");
    expectedBegin = role.layerEnd;
  }
  if (expectedBegin != facts.layerCount)
    fail("prepared roles do not cover the whole model-fact layer table");

  DeepSeekV41ExecutionPlan result;
  result.states = buildDeepSeekV41StateContract(facts, candidate, roles);
  auto& plan = result.plan;
  // The declared epoch-zero state is a model fact, so it is sealed with the
  // plan instead of relying on the ONNX adapter's all-zero fallback.
  plan.stateInitialValues = result.states.stateInitialValues;
  plan.version = 1;
  plan.serviceName = serviceName;
  plan.modelName = candidate.model.modelName.empty() ? facts.modelName : candidate.model.modelName;
  plan.modelFamily = "deepseek-v41";
  plan.modelFormat = candidate.model.modelFormat.empty() ? "onnx" : candidate.model.modelFormat;
  plan.plannerKind = "deepseek-v41-whole-region";
  plan.executionPolicy = "DATA_DRIVEN_V2";
  plan.stepPlanVersion = NATIVE_STEP_PLAN_VERSION_V2;
  plan.roles = candidate.executionPlan.roles;
  plan.tensorDegree = 1;
  for (std::size_t index = 0; index < plan.roles.size(); ++index) {
    NativeStageLayout stage;
    stage.stageId = std::string(PLAN_STAGE_PREFIX) + std::to_string(index);
    stage.sourceRegionDigest =
      nativePlanningDigest("deepseek-v41/source-region/" + plan.roles.at(index));
    stage.unitRoleIds = {plan.roles.at(index)};
    plan.stageLayout.push_back(std::move(stage));
  }

  std::set<std::string> boundary(candidate.crossPartitionTensors.begin(),
                                 candidate.crossPartitionTensors.end());
  if (plan.roles.size() == 1 && !boundary.empty())
    fail("a single-role layout cannot declare a cross-role tensor");
  // Cross-role tensors are bound by name; the two role assemblies must expose the
  // same source tensor name for a producer slot and its consumer slot.
  std::set<std::string> consumedBoundary;
  for (const auto& roleName : plan.roles) {
    const auto& role = preparedRole(roles, roleName);
    const auto artifacts = candidate.artifactsByRole.find(roleName);
    if (artifacts == candidate.artifactsByRole.end() || artifacts->second.size() != 1)
      fail("role '" + roleName + "' needs exactly one whole-region artifact");
    NativeExecutionStepSpec step;
    step.stepId = roleName + "/call/0";
    step.unitId = roleName;
    step.operation = "CALL_SUBGRAPH";
    step.artifactEntry = roleName + "/artifact/0";
    step.sourceLayers = {role.layerBegin, role.layerEnd};

    const auto stateInput = [&result] (const std::string& name) {
      return std::find(result.states.stateInputNames.begin(),
                       result.states.stateInputNames.end(), name) !=
             result.states.stateInputNames.end();
    };
    const auto stateOutput = [&result] (const std::string& name) {
      return std::find(result.states.stateOutputNames.begin(),
                       result.states.stateOutputNames.end(), name) !=
             result.states.stateOutputNames.end();
    };
    for (const auto& port : role.expectedInputs) {
      if (stateInput(port.name)) continue;
      NativeStepSlotSpec slot;
      slot.slotId = port.name;
      slot.dtype = port.dtype;
      slot.shape = port.shape;
      slot.layoutDigest = slotLayoutDigest(port);
      if (boundary.count(port.name) != 0) {
        const auto crossing = crossingRoles(candidate, port.name);
        if (crossing.second != roleName)
          fail("cross-role tensor '" + port.name + "' names another consumer role");
        const auto& producer = preparedRole(roles, crossing.first);
        if (findPort(producer.expectedOutputs, port.name) == nullptr)
          fail("cross-role tensor '" + port.name +
               "' has no same-name producer boundary slot");
        slot.source = "REMOTE_STEP";
        slot.producerStepId = crossing.first + "/call/0";
        slot.producerSlotId = port.name;
        consumedBoundary.insert(port.name);
      }
      else {
        slot.source = "EPOCH_INPUT";
      }
      step.inputSlots.push_back(std::move(slot));
    }
    for (const auto& port : role.expectedOutputs) {
      if (stateOutput(port.name)) continue;
      NativeStepSlotSpec slot;
      slot.slotId = port.name;
      slot.dtype = port.dtype;
      slot.shape = port.shape;
      slot.layoutDigest = slotLayoutDigest(port);
      slot.source = "LOCAL_STEP";
      step.outputSlots.push_back(std::move(slot));
    }
    step.localStateSlots = roleName == candidate.executionPlan.roles.front()
      ? [&facts, &candidate, &roles, &roleName] {
          std::vector<std::string> names;
          const auto& role = preparedRole(roles, roleName);
          for (std::uint64_t layer = role.layerBegin; layer < role.layerEnd; ++layer)
            for (const auto& slot : facts.layerAt(layer).stateSlots)
              names.push_back(slot.name);
          return names;
        }()
      : [&facts, &candidate, &roles, &roleName] {
          std::vector<std::string> names;
          const auto& role = preparedRole(roles, roleName);
          for (std::uint64_t layer = role.layerBegin; layer < role.layerEnd; ++layer)
            for (const auto& slot : facts.layerAt(layer).stateSlots)
              names.push_back(slot.name);
          return names;
        }();
    plan.steps.push_back(std::move(step));
  }
  if (consumedBoundary != boundary)
    fail("a sealed cross-role tensor has no consuming step input");

  // Replace the layout's coarse handoff dependency with one step-bound edge per
  // cross-role tensor; the step template requires an explicit producer/consumer
  // slot pair and a unique dependency identity.
  std::vector<NativeDependencySpec> original;
  for (const auto& dependency : candidate.executionPlan.dependencies) {
    if (dependency.operationKind == "TOKEN_FEEDBACK")
      fail("the prepared layout already carries request-owned token feedback");
    original.push_back(dependency);
  }
  plan.dependencies.clear();
  for (const auto& tensor : candidate.crossPartitionTensors) {
    const auto crossing = crossingRoles(candidate, tensor);
    NativeDependencySpec dependency;
    for (const auto& candidateDependency : original) {
      if (std::find(candidateDependency.tensors.begin(), candidateDependency.tensors.end(),
                    tensor) == candidateDependency.tensors.end()) continue;
      dependency.keyScope = candidateDependency.keyScope + "/" + tensor;
      dependency.topicPrefix = candidateDependency.topicPrefix;
      dependency.objectNameTemplate = candidateDependency.objectNameTemplate;
      dependency.expectedSegments = candidateDependency.expectedSegments;
      dependency.expectedBytes = candidateDependency.expectedBytes;
      break;
    }
    if (dependency.keyScope.empty()) {
      dependency.keyScope = "deepseek-v41-handoff/" + tensor;
      dependency.topicPrefix = "/NDNSF/DI/DeepSeekV41/Pipeline";
      dependency.objectNameTemplate =
        "/NDNSF/DI/DeepSeekV41/Pipeline/{sessionId}/{producerRole}/{sequence}";
    }
    dependency.producers = {crossing.first};
    dependency.consumers = {crossing.second};
    dependency.tensors = {tensor};
    dependency.operationKind = PLAN_HANDOFF_OPERATION;
    dependency.dependencyId = dependency.keyScope;
    dependency.producerStepId = crossing.first + "/call/0";
    dependency.producerSlotId = tensor;
    dependency.consumerStepId = crossing.second + "/call/0";
    dependency.consumerSlotId = tensor;
    plan.dependencies.push_back(std::move(dependency));
  }

  // Live graph handoffs are already typed, step-bound dependencies above. The
  // legacy C14 declaration instead refers to persistent successor ports.
  if (plan.roles.size() == 2 && !facts.carriedState.empty() &&
      facts.carriedState.front().liveTensor.empty()) {
    if (stateMapping == nullptr)
      fail("C14 assembly wiring pending: carried state requires the sealed state mapping");
    std::map<std::string, std::pair<std::uint64_t, std::uint64_t>> roleRanges;
    std::map<std::string, std::map<std::string, DeepSeekV41CarriedOutputContract>> roleOutputs;
    for (const auto& roleName : plan.roles) {
      const auto& role = preparedRole(roles, roleName);
      roleRanges.emplace(roleName, std::make_pair(role.layerBegin, role.layerEnd));
      auto& outputs = roleOutputs[roleName];
      for (const auto& port : role.expectedOutputs) {
        DeepSeekV41CarriedOutputContract contract;
        contract.dtype = port.dtype;
        for (const auto& dimension : port.shape) {
          if (const auto* value = std::get_if<std::int64_t>(&dimension))
            contract.shape.push_back(*value);
          else
            fail("carried output '" + port.name + "' has a non-integer dimension");
        }
        outputs.emplace(port.name, std::move(contract));
      }
    }
    const auto cut = preparedRole(roles, plan.roles.front()).layerEnd;
    // Physical successor tensors of the carried state: the owner assembly already
    // exposes every state successor as an extra output, so the mapping is the
    // sealed state-output table of the producer role.
    std::map<std::string, std::vector<std::string>> carriedPhysical;
    for (const auto& entry : facts.carriedState) {
      std::string suffix;
      switch (entry.kind) {
      case DeepSeekV41CarriedTensorKind::COMPRESS_KV: suffix = ".compress_kv"; break;
      case DeepSeekV41CarriedTensorKind::INDEX_K: suffix = ".index_k"; break;
      case DeepSeekV41CarriedTensorKind::TOPK_IDX: suffix = ".topk_idx"; break;
      case DeepSeekV41CarriedTensorKind::CANDIDATE_MASK: suffix = ".candidate_mask"; break;
      case DeepSeekV41CarriedTensorKind::COUNTERS: suffix = ""; break;
      }
      const auto& producerLayer = facts.layerAt(entry.producerLayer);
      std::vector<std::string> slotNames;
      if (entry.kind == DeepSeekV41CarriedTensorKind::COUNTERS) {
        slotNames = entry.counters;
      }
      else {
        for (const auto& slot : producerLayer.stateSlots) {
          if (slot.name.size() >= suffix.size() &&
              slot.name.compare(slot.name.size() - suffix.size(), suffix.size(), suffix) == 0)
            slotNames.push_back(slot.name);
        }
        if (slotNames.empty())
          fail("C14 assembly wiring pending: producer layer has no '" + suffix +
               "' state slot for the carried tensor");
      }
      std::vector<std::string>& physical =
        carriedPhysical[std::string(toString(entry.kind)) + "." +
                        std::to_string(entry.producerLayer)];
      const std::string producerRole = [&] {
        for (const auto& roleName : plan.roles) {
          const auto& role = preparedRole(roles, roleName);
          if (entry.producerLayer >= role.layerBegin && entry.producerLayer < role.layerEnd)
            return roleName;
        }
        fail("carried producer layer has no plan role");
        throw std::logic_error("unreachable");
      }();
      const auto outputs = stateMapping->outputs.find(producerRole);
      if (outputs == stateMapping->outputs.end())
        fail("C14 assembly wiring pending: state map has no outputs for the producer role");
      for (const auto& slotName : slotNames) {
        const auto mapped = outputs->second.find(slotName);
        if (mapped == outputs->second.end() || mapped->second.empty())
          fail("C14 assembly wiring pending: state map exposes no output for slot '" +
               slotName + "'");
        physical.insert(physical.end(), mapped->second.begin(), mapped->second.end());
      }
      if (!entry.counters.empty()) {
        auto& counterPhysical =
          carriedPhysical[std::string(toString(entry.kind)) + "." +
                          std::to_string(entry.producerLayer) + ".counters"];
        for (const auto& counter : entry.counters) {
          const auto mapped = outputs->second.find(counter);
          if (mapped == outputs->second.end() || mapped->second.empty())
            fail("C14 assembly wiring pending: state map exposes no counter output for '" +
                 counter + "'");
          counterPhysical.insert(counterPhysical.end(), mapped->second.begin(),
                                 mapped->second.end());
        }
      }
    }
    const auto carried = nativeDeepSeekCarriedPlanSlots(facts, cut, roleRanges, roleOutputs,
                                                        carriedPhysical);
    // The consumer's sealed graph inputs must not disagree with the carried
    // tensor (an absent port is fine: the remote step slot supplies it).
    std::map<std::string,
      std::map<std::string, DeepSeekV41CarriedOutputContract>> consumerInputs;
    for (const auto& roleName : plan.roles) {
      auto& contracts = consumerInputs[roleName];
      for (const auto& port : preparedRole(roles, roleName).expectedInputs) {
        DeepSeekV41CarriedOutputContract contract;
        contract.dtype = port.dtype;
        for (const auto& dimension : port.shape) {
          if (const auto* value = std::get_if<std::int64_t>(&dimension))
            contract.shape.push_back(*value);
          else
            fail("consumer input '" + port.name + "' has a non-integer dimension");
        }
        contracts.emplace(port.name, std::move(contract));
      }
    }
    nativeValidateCarriedConsumerPorts(carried, consumerInputs);
    for (const auto& slot : carried) {
      auto& producerStep = [&] () -> NativeExecutionStepSpec& {
        for (auto& step : plan.steps) {
          if (step.unitId == slot.producerRole)
            return step;
        }
        fail("carried tensor '" + slot.name + "' has no producer step");
        throw std::logic_error("unreachable");
      }();
      NativeStepSlotSpec output;
      output.slotId = slot.name;
      output.dtype = slot.dtype;
      for (const auto dimension : slot.shape)
        output.shape.emplace_back(dimension);
      output.layoutDigest = nativePlanningDigest("deepseek-v41/carried/" + slot.name);
      output.source = "LOCAL_STEP";
      const auto existingOutput = std::find_if(producerStep.outputSlots.begin(),
        producerStep.outputSlots.end(), [&slot] (const NativeStepSlotSpec& existing) {
          return existing.slotId == slot.name;
        });
      if (existingOutput != producerStep.outputSlots.end()) {
        if (existingOutput->source != "LOCAL_STEP" || existingOutput->dtype != output.dtype ||
            existingOutput->shape != output.shape)
          fail("carried output '" + slot.name + "' conflicts with the sealed owner output");
      }
      else {
        producerStep.outputSlots.push_back(std::move(output));
      }
      for (const auto& consumerRole : slot.consumerRoles) {
        auto& consumerStep = [&] () -> NativeExecutionStepSpec& {
          for (auto& step : plan.steps) {
            if (step.unitId == consumerRole)
              return step;
          }
          fail("carried tensor '" + slot.name + "' has no consumer step");
          throw std::logic_error("unreachable");
        }();
        NativeStepSlotSpec input;
        input.slotId = slot.name;
        input.dtype = slot.dtype;
        for (const auto dimension : slot.shape)
          input.shape.emplace_back(dimension);
        input.layoutDigest = nativePlanningDigest("deepseek-v41/carried/" + slot.name);
        input.source = "REMOTE_STEP";
        input.producerStepId = slot.producerRole + "/call/0";
        input.producerSlotId = slot.name;
        const auto existingInput = std::find_if(consumerStep.inputSlots.begin(),
          consumerStep.inputSlots.end(), [&slot] (const NativeStepSlotSpec& existing) {
            return existing.slotId == slot.name;
          });
        if (existingInput != consumerStep.inputSlots.end()) {
          if (existingInput->source != "REMOTE_STEP" ||
              existingInput->producerStepId != input.producerStepId ||
              existingInput->producerSlotId != input.producerSlotId ||
              existingInput->dtype != input.dtype || existingInput->shape != input.shape)
            fail("carried input '" + slot.name +
                 "' conflicts with the sealed consumer input");
        }
        else {
          consumerStep.inputSlots.push_back(std::move(input));
        }

        NativeDependencySpec dependency;
        dependency.keyScope = "deepseek-v41-carried/" + slot.name;
        dependency.topicPrefix = "/NDNSF/DI/DeepSeekV41/Pipeline";
        dependency.objectNameTemplate =
          "/NDNSF/DI/DeepSeekV41/Pipeline/{sessionId}/{producerRole}/{sequence}";
        dependency.producers = {slot.producerRole};
        dependency.consumers = {consumerRole};
        dependency.tensors = {slot.name};
        dependency.operationKind = PLAN_HANDOFF_OPERATION;
        dependency.dependencyId = dependency.keyScope;
        dependency.producerStepId = slot.producerRole + "/call/0";
        dependency.producerSlotId = slot.name;
        dependency.consumerStepId = consumerRole + "/call/0";
        dependency.consumerSlotId = slot.name;
        plan.dependencies.push_back(std::move(dependency));
      }
    }
  }
  plan.validateSteps();
  return result;
}

namespace {

constexpr std::uint64_t MAX_GENERATION_TOKEN_BYTES = 64U << 20;

[[noreturn]] void
failGeneration(const std::string& message)
{
  throw std::invalid_argument("deepseek generation contract " + message);
}

std::uint64_t
dtypeByteWidth(const std::string& dtype)
{
  static const std::map<std::string, std::uint64_t> widths{
    {"bool", 1},    {"uint8", 1},   {"int8", 1},   {"uint16", 2},
    {"int16", 2},   {"float16", 2}, {"bfloat16", 2}, {"uint32", 4},
    {"int32", 4},   {"float32", 4}, {"uint64", 8}, {"int64", 8},
    {"float64", 8}};
  const auto found = widths.find(dtype);
  if (found == widths.end())
    failGeneration("tensor dtype '" + dtype + "' has no fixed width");
  return found->second;
}

/** Bytes of one tensor contract with symbolic dimensions charged at `extent`. */
std::uint64_t
boundedTensorBytes(const NativeAssemblyTensorContractV3& port, std::uint64_t extent)
{
  std::uint64_t elements = 1;
  for (const auto& dimension : port.shape) {
    const auto* fixed = std::get_if<std::int64_t>(&dimension);
    const auto value = fixed == nullptr ? extent
      : static_cast<std::uint64_t>(*fixed);
    if (fixed != nullptr && *fixed <= 0)
      failGeneration("tensor '" + port.name + "' has a non-positive dimension");
    if (value == 0 || elements > std::numeric_limits<std::uint64_t>::max() / value)
      failGeneration("tensor '" + port.name + "' element count overflows");
    elements *= value;
  }
  const auto width = dtypeByteWidth(port.dtype);
  if (elements > std::numeric_limits<std::uint64_t>::max() / width)
    failGeneration("tensor '" + port.name + "' byte count overflows");
  return elements * width;
}

std::uint64_t
fixedTensorBytes(const NativeTensorContract& tensor)
{
  std::uint64_t elements = 1;
  for (const auto& dimension : tensor.shape) {
    const auto* fixed = std::get_if<std::int64_t>(&dimension);
    if (fixed == nullptr || *fixed <= 0)
      failGeneration("state tensor '" + tensor.name + "' is not fixed-size");
    const auto value = static_cast<std::uint64_t>(*fixed);
    if (elements > std::numeric_limits<std::uint64_t>::max() / value)
      failGeneration("state tensor '" + tensor.name + "' element count overflows");
    elements *= value;
  }
  const auto width = dtypeByteWidth(tensor.dtype);
  if (elements > std::numeric_limits<std::uint64_t>::max() / width)
    failGeneration("state tensor '" + tensor.name + "' byte count overflows");
  return elements * width;
}

const NativeSelectionRoleV3&
boundRole(const std::vector<NativeSelectionRoleV3>& roles, const std::string& name)
{
  const auto found = std::find_if(roles.begin(), roles.end(),
    [&name] (const auto& role) { return role.role == name && role.rank == 0; });
  if (found == roles.end())
    failGeneration("prepared role '" + name + "' is absent from the layout");
  return *found;
}

std::vector<std::uint8_t>
decodeInlineBase64(const std::string& value, const std::string& what)
{
  if (value.empty() || value.size() % 4 != 0)
    failGeneration(what + " is not a bounded base64 payload");
  std::vector<std::uint8_t> payload(3 * (value.size() / 4));
  const auto decoded = EVP_DecodeBlock(payload.data(),
    reinterpret_cast<const unsigned char*>(value.data()),
    static_cast<int>(value.size()));
  if (decoded < 0)
    failGeneration(what + " is not valid base64");
  const auto padding = (value.back() == '=') + (value[value.size() - 2] == '=');
  if (static_cast<std::size_t>(decoded) < padding)
    failGeneration(what + " is truncated base64");
  payload.resize(static_cast<std::size_t>(decoded) - padding);
  return payload;
}

/** Read the request's inline prefill tokens from its authenticated payload. */
std::vector<std::int64_t>
requestPrefillTokens(const DeepSeekV41Facts& facts, const NativeEncodedRequest& request,
                     const NativeRequestControl& control)
{
  const auto envelope = parseNativeRequestEnvelope(
    std::string(request.wire.begin(), request.wire.end()));
  if (!envelope)
    failGeneration("request is not a native request envelope");
  if (envelope->value("input_transport", std::string{}) != "INLINE")
    failGeneration("requires an inline token input");
  const auto payload = decodeInlineBase64(
    envelope->value("input_payload_b64", std::string{}), "request input payload");
  if (payload.empty() || payload.size() > MAX_GENERATION_TOKEN_BYTES ||
      !isEncodedTensorBundle(payload))
    failGeneration("request input is not an encoded token tensor bundle");
  const auto tensors = decodeTensorBundle(payload, control.workStatistics);
  const auto token = std::find_if(tensors.begin(), tensors.end(),
    [&facts] (const auto& tensor) { return tensor.name == facts.generation.tokenInputName; });
  if (token == tensors.end())
    failGeneration("request input has no token tensor '" +
                   facts.generation.tokenInputName + "'");
  if (token->elementType != TensorElementType::Int64 ||
      token->shape.size() != 2 || token->shape.front() != 1 ||
      token->shape.back() <= 0 ||
      token->payload.size() != static_cast<std::size_t>(token->shape.back()) *
                                sizeof(std::int64_t))
    failGeneration("token tensor is not an int64 [1,seq] token vector");
  std::vector<std::int64_t> tokens(static_cast<std::size_t>(token->shape.back()));
  if (!tokens.empty())
    std::memcpy(tokens.data(), token->payload.data(), token->payload.size());
  return tokens;
}

void
validateTokenRange(const DeepSeekV41Facts& facts, std::int64_t token, const char* what)
{
  if (token < 0 || static_cast<std::uint64_t>(token) >= facts.generation.vocabularySize)
    failGeneration(std::string(what) + " token id " + std::to_string(token) +
                   " is outside the frozen vocabulary bound " +
                   std::to_string(facts.generation.vocabularySize));
}

} // namespace

DeepSeekV41GenerationAdmission
validateDeepSeekV41GenerationRequest(const DeepSeekV41Facts& facts,
                                     const NativeGenerationExecutionContractV1& generation,
                                     const NativeEncodedRequest& request,
                                     const NativeRequestControl& control)
{
  facts.validate();
  control.requireActive();
  if (generation.tokenInputName != facts.generation.tokenInputName)
    failGeneration("request token input '" + generation.tokenInputName +
                   "' differs from the frozen '" + facts.generation.tokenInputName + "'");
  if (!generation.positionInputPolicy.empty())
    failGeneration("request position policy '" + generation.positionInputPolicy +
                   "' rewrites the frozen graph-internal cursor convention");
  for (const auto* reserved : {"attention_mask", "position_ids", "cache_position"}) {
    if (!generation.attentionMaskInputName.empty() &&
        generation.attentionMaskInputName == reserved)
      failGeneration(std::string("request declares reserved input '") + reserved + "'");
    if (!generation.positionIdsInputName.empty() &&
        generation.positionIdsInputName == reserved)
      failGeneration(std::string("request declares reserved input '") + reserved + "'");
    if (!generation.cachePositionInputName.empty() &&
        generation.cachePositionInputName == reserved)
      failGeneration(std::string("request declares reserved input '") + reserved + "'");
  }
  if (!generation.attentionMaskInputName.empty() ||
      !generation.positionIdsInputName.empty() ||
      !generation.cachePositionInputName.empty())
    failGeneration("request declares a position/mask input the frozen graph does not use");
  std::vector<std::int64_t> requestedEos = generation.eosTokenIds;
  std::sort(requestedEos.begin(), requestedEos.end());
  requestedEos.erase(std::unique(requestedEos.begin(), requestedEos.end()), requestedEos.end());
  if (requestedEos.empty() || requestedEos != facts.generation.eosTokenIds)
    failGeneration("request EOS list differs from the frozen stop contract");
  const auto tokens = requestPrefillTokens(facts, request, control);
  control.requireActive();
  if (tokens.empty())
    failGeneration("request has an empty prefill");
  for (const auto token : tokens)
    validateTokenRange(facts, token, "prefill");
  for (const auto token : generation.committedPrefixTokenIds) {
    validateTokenRange(facts, token, "committed prefix");
    if (std::binary_search(facts.generation.eosTokenIds.begin(),
                           facts.generation.eosTokenIds.end(), token))
      failGeneration("committed prefix contains a frozen EOS token");
  }
  if (tokens.size() > facts.generation.maxContextTokens)
    failGeneration("prefill length " + std::to_string(tokens.size()) +
                   " exceeds the frozen context limit " +
                   std::to_string(facts.generation.maxContextTokens));
  const auto remaining = facts.generation.maxContextTokens -
    static_cast<std::uint64_t>(tokens.size());
  if (generation.maxGeneratedTokens > remaining)
    failGeneration("prefill plus generation budget exceeds the frozen context limit " +
                   std::to_string(facts.generation.maxContextTokens));
  DeepSeekV41GenerationAdmission result;
  result.prefillTokenCount = static_cast<std::uint64_t>(tokens.size());
  return result;
}

void
validateDeepSeekV41RequestInputBytes(const DeepSeekV41Facts& facts,
                                     const NativeSplitCandidate& candidate,
                                     const std::vector<NativeSelectionRoleV3>& roles)
{
  facts.validate();
  if (candidate.executionPlan.roles.empty())
    failGeneration("prepared candidate declares no role");
  std::map<std::string, std::uint64_t> counts;
  std::map<std::string, std::uint64_t> bytes;
  const auto charge = [] (auto& total, std::uint64_t value, const std::string& what) {
    if (total > std::numeric_limits<std::uint64_t>::max() - value)
      failGeneration(what + " byte count overflows");
    total += value;
  };
  for (const auto& roleName : candidate.executionPlan.roles) {
    const auto& role = boundRole(roles, roleName);
    auto& roleBytes = bytes[roleName];
    auto& roleCount = counts[roleName];
    const auto stateInputs = candidate.roleStateInputsByRole.find(roleName);
    if (stateInputs != candidate.roleStateInputsByRole.end()) {
      for (const auto& tensor : stateInputs->second) {
        charge(roleBytes, fixedTensorBytes(tensor), "role '" + roleName + "'");
        ++roleCount;
      }
    }
    for (const auto& tensor : candidate.crossPartitionTensors) {
      bool consumer = false;
      for (const auto& dependency : candidate.executionPlan.dependencies) {
        if (std::find(dependency.tensors.begin(), dependency.tensors.end(), tensor) ==
            dependency.tensors.end())
          continue;
        consumer = dependency.consumers.size() == 1 &&
          dependency.consumers.front() == roleName;
        break;
      }
      if (!consumer) continue;
      const auto port = std::find_if(role.expectedInputs.begin(), role.expectedInputs.end(),
        [&tensor] (const auto& value) { return value.name == tensor; });
      if (port == role.expectedInputs.end())
        failGeneration("role '" + roleName + "' lacks the cross-role input '" + tensor + "'");
      charge(roleBytes,
             boundedTensorBytes(*port, facts.generation.maxContextTokens),
             "role '" + roleName + "'");
      ++roleCount;
    }
    const auto token = std::find_if(role.expectedInputs.begin(), role.expectedInputs.end(),
      [&facts] (const auto& value) {
        return value.name == facts.generation.tokenInputName;
      });
    if (token != role.expectedInputs.end()) {
      charge(roleBytes,
             boundedTensorBytes(*token, facts.generation.maxContextTokens),
             "role '" + roleName + "'");
      ++roleCount;
    }
  }
  for (const auto& [roleName, count] : counts) {
    if (count > facts.nonModelInputMaxTensors)
      failGeneration("role '" + roleName + "' non-model inputs need " +
                     std::to_string(count) + " tensors, over the sealed cap " +
                     std::to_string(facts.nonModelInputMaxTensors));
  }
  for (const auto& [roleName, total] : bytes) {
    if (total > facts.nonModelInputMaxBytes)
      failGeneration("role '" + roleName + "' non-model inputs need " +
                     std::to_string(total) + " bytes at the sealed context limit " +
                     std::to_string(facts.generation.maxContextTokens) +
                     ", over the sealed cap " + std::to_string(facts.nonModelInputMaxBytes));
  }
}

void
bindDeepSeekV41GenerationFeedback(NativeExecutionPlan& plan,
                                  const std::string& egressRole,
                                  const std::string& tokenInputName,
                                  const std::string& requestId,
                                  std::uint64_t attempt,
                                  const std::map<std::string, std::string>& providerByRole)
{
  const auto topology = nativeGenerationFeedbackTopology(plan, egressRole, tokenInputName);
  if (topology.consumerRoles.size() != plan.roles.size())
    fail("generation feedback does not reach every token-consuming role");
  bindNativeGenerationFeedback(plan, topology, tokenInputName, requestId, attempt,
                               providerByRole);
  plan.validateSteps();
}

} // namespace ndnsf::di::deepseek
