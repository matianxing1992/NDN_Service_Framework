#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-catalog.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"

#include <algorithm>
#include <cstdint>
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
requireStringArray(const NativeJson& object, const std::string& where, const char* key)
{
  const auto& value = object.at(key);
  if (!value.is_array() || value.empty())
    fail("field '" + where + "." + key + "' is not a non-empty string array");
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

std::uint64_t
maximumOrdinal(const std::vector<std::uint64_t>& ordinals)
{
  std::uint64_t result = 0;
  for (const auto ordinal : ordinals)
    result = std::max(result, ordinal);
  return result;
}

/** One semantic planning node and the canonical source ordinals it covers. */
struct SemanticNode
{
  std::string id;
  std::uint64_t layer = 0;
  std::vector<std::uint64_t> ordinals;
};

/** Validate the catalog's semantic mapping and derive the ordered planning
 * nodes from the model facts and the inspected source graph. */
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
  std::uint64_t previousOrdinal = 0;
  bool firstNode = true;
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
      // A semantic node owns a contiguous source run and the runs follow the
      // model-fact order. This lets the planning graph stay a faithful view of
      // the inspected graph without accepting a caller-supplied reordering.
      std::stable_sort(semantic.ordinals.begin(), semantic.ordinals.end());
      const auto lowest = semantic.ordinals.front();
      if (!firstNode && lowest <= previousOrdinal)
        fail("node mapping for '" + node + "' overlaps or reorders its neighbour");
      previousOrdinal = maximumOrdinal(semantic.ordinals);
      firstNode = false;
      result.push_back(std::move(semantic));
    }
  }
  if (semanticByOrdinal.size() != sourceGraph.nodes.size())
    fail("node mapping omits a source graph node");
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
  requireExactKeys(splitter, "splitter",
                   {"kind", "roles", "input_ingress_role", "result_egress_role", "layer_cut",
                    "boundary_outputs", "facts_digest", "artifact_digests_by_role",
                    "fragment_digests_by_role", "resources_by_role"});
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

  const auto roles = requireStringArray(splitter, "splitter", "roles");
  if (roles.size() != 2 || roles[0] == roles[1])
    fail("requires exactly two distinct pipeline roles");
  if (requireString(splitter, "splitter", "input_ingress_role") != roles[0] ||
      requireString(splitter, "splitter", "result_egress_role") != roles[1])
    fail("the catalog ingress/egress roles are not the declared pipeline order");
  const auto boundaryOutputs = requireStringArray(splitter, "splitter", "boundary_outputs");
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

  const auto cut = requireUint(splitter, "splitter", "layer_cut", false);
  if (cut >= facts.layerCount)
    fail("cut " + std::to_string(cut) + " is outside the " + std::to_string(facts.layerCount) +
         "-layer model");
  const auto conflict = facts.dependencyConflict(cut);
  if (!conflict.empty())
    fail("cut " + std::to_string(cut) + " " + conflict);
  if (std::find(facts.legalWholeLayerCuts.begin(), facts.legalWholeLayerCuts.end(), cut) ==
      facts.legalWholeLayerCuts.end())
    fail("cut " + std::to_string(cut) + " is not an allowed whole-layer cut");
  control.requireActive();

  const auto semanticNodes = checkedSemanticNodes(facts, sourceGraph, nodeMapping);
  layout.nodeMapping.clear();
  std::map<std::string, std::vector<std::uint64_t>> ownedByRole;
  std::map<std::string, std::string> nodeRoles;
  for (const auto& semantic : semanticNodes) {
    const auto& role = semantic.layer < cut ? roles[0] : roles[1];
    nodeRoles.emplace(semantic.id, role);
    auto& owned = ownedByRole[role];
    owned.insert(owned.end(), semantic.ordinals.begin(), semantic.ordinals.end());
    layout.nodeMapping.emplace(semantic.id, semantic.ordinals);
  }
  layout.graph = planningGraph(descriptor.graphDigest, semanticNodes, sourceGraph);

  // The declared handoff frontier must be exactly the tensors that cross the
  // two roles in the inspected graph. This is what keeps `h`/`pre_mix` from
  // being replaced by a stage output that the other role never consumes.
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
  // input/output tensors that the assembler will bind.
  std::map<std::string, SlotList> expectedSlots;
  std::map<std::string, std::vector<NativeTensorContract>> stateInputs;
  std::map<std::string, std::vector<NativeTensorContract>> stateOutputs;
  for (const auto& layer : facts.layers) {
    const auto& role = layer.index < cut ? roles[0] : roles[1];
    for (const auto& slot : layer.stateSlots) {
      expectedSlots[role].push_back(&slot);
      stateInputs[role].push_back(contractFromSlot(slot));
      stateOutputs[role].push_back(contractFromSlot(slot));
    }
  }
  if (stateMapping.inputs.size() != roles.size() || stateMapping.outputs.size() != roles.size())
    fail("state map must cover exactly the two pipeline roles");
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
  candidate.executionPlan.dependencies.push_back(NativeDependencySpec{
    {roles[0]}, {roles[1]}, HANDOFF_SCOPE, HANDOFF_TOPIC, HANDOFF_TEMPLATE, 1, 0,
    boundaryOutputs});
  candidate.nodeRoles = std::move(nodeRoles);
  candidate.crossPartitionTensors = boundaryOutputs;
  candidate.fragmentsByRole = fragments;
  candidate.artifactsByRole = artifacts;
  candidate.requirementsByRole = std::move(requirements);
  candidate.roleStateInputsByRole = std::move(stateInputs);
  candidate.roleStateOutputsByRole = std::move(stateOutputs);
  candidate.inputIngressRole = roles[0];
  candidate.resultEgressRole = roles[1];
  candidate.candidateDigest = candidate.computedDigest();
  candidate.validate(layout.graph);
  control.requireActive();
  layout.candidate = std::move(candidate);
  layout.stateMapping = stateMapping;
  return layout;
}

} // namespace ndnsf::di::deepseek
