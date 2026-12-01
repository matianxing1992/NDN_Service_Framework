#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-split.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"

#include <algorithm>
#include <chrono>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>

namespace ndnsf::di::deepseek {
namespace {

using ndnsf::di::NativeJson;

constexpr const char* STRATEGY_NAME = "native-deepseek-v41-split";
constexpr const char* STRATEGY_VERSION = "1";

[[noreturn]] void
fail(const std::string& message)
{
  throw std::invalid_argument("deepseek split " + message);
}

std::uint64_t
dtypeBytes(const std::string& dtype)
{
  static const std::map<std::string, std::uint64_t> widths{
    {"bool", 1},    {"uint8", 1},  {"int8", 1},  {"uint16", 2},
    {"int16", 2},   {"float16", 2}, {"bfloat16", 2}, {"uint32", 4},
    {"int32", 4},   {"float32", 4}, {"uint64", 8}, {"int64", 8},
    {"float64", 8}};
  const auto found = widths.find(dtype);
  if (found == widths.end())
    fail("candidate tensor dtype '" + dtype + "' has no fixed width");
  return found->second;
}

std::optional<std::uint64_t>
fixedElementCount(const std::vector<std::variant<std::int64_t, std::string>>& shape)
{
  std::uint64_t elements = 1;
  for (const auto& dimension : shape) {
    const auto* size = std::get_if<std::int64_t>(&dimension);
    if (size == nullptr)
      return std::nullopt;
    if (*size <= 0)
      fail("candidate tensor shape has a non-positive dimension");
    const auto extent = static_cast<std::uint64_t>(*size);
    if (elements > std::numeric_limits<std::uint64_t>::max() / extent)
      fail("candidate tensor shape overflows the element count");
    elements *= extent;
  }
  return elements;
}

std::optional<std::uint64_t>
fixedTensorBytes(const NativeTensorContract& tensor)
{
  const auto elements = fixedElementCount(tensor.shape);
  if (!elements)
    return std::nullopt;
  const auto width = dtypeBytes(tensor.dtype);
  if (*elements > std::numeric_limits<std::uint64_t>::max() / width)
    fail("candidate tensor shape overflows its byte size");
  return *elements * width;
}

std::optional<std::uint64_t>
fixedSlotBytes(const DeepSeekV41StateSlot& slot)
{
  const auto width = dtypeBytes(slot.dtype);
  std::uint64_t elements = 1;
  for (const auto dimension : slot.shape) {
    if (dimension <= 0)
      fail("state slot '" + slot.name + "' has a non-positive dimension");
    const auto extent = static_cast<std::uint64_t>(dimension);
    if (elements > std::numeric_limits<std::uint64_t>::max() / extent)
      fail("state slot '" + slot.name + "' shape overflows the element count");
    elements *= extent;
  }
  if (elements > std::numeric_limits<std::uint64_t>::max() / width)
    fail("state slot '" + slot.name + "' shape overflows its byte size");
  return elements * width;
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

bool
sameIdentity(const NativeStrategyIdentity& left, const NativeStrategyIdentity& right)
{
  return left.name == right.name && left.version == right.version &&
         left.configurationDigest == right.configurationDigest &&
         left.deterministic == right.deterministic;
}

/** The verified layer partition implied by the sealed candidate.
 *
 * A two-role pipeline layout reports the whole-layer cut that separates its
 * upstream and downstream roles.  A single-role FULL layout covers the complete
 * layer table and has no cut, no handoff frontier and no cross-role state; it is
 * marked by `full` and leaves `cut` at zero. */
struct LayerPartition
{
  std::map<std::string, std::uint64_t> nodeLayer;
  std::vector<std::string> layerRole;
  std::uint64_t cut = 0;
  std::string upstream;
  std::string downstream;
  bool full = false;
};

LayerPartition
partitionLayers(const DeepSeekV41Facts& facts, const NativeGraphSnapshot& graph,
                const NativeSplitCandidate& candidate)
{
  const auto& roles = candidate.executionPlan.roles;
  if (roles.size() != 1 && roles.size() != 2)
    fail("requires one (FULL) or two (pipeline) roles, not " +
         std::to_string(roles.size()));
  const std::set<std::string> roleSet(roles.begin(), roles.end());
  if (roleSet.size() != roles.size())
    fail("candidate declares duplicate pipeline roles");
  LayerPartition result;
  result.full = roles.size() == 1;
  result.upstream = candidate.inputIngressRole;
  result.downstream = candidate.resultEgressRole;
  if (result.upstream.empty() || result.downstream.empty())
    fail("candidate does not declare its ingress/egress roles");
  if (!roleSet.count(result.upstream) || !roleSet.count(result.downstream))
    fail("candidate ingress/egress role is undeclared");
  if (result.full) {
    if (result.upstream != result.downstream)
      fail("a single-role FULL layout must use its only role for ingress and egress");
  }
  else {
    if (result.upstream == result.downstream)
      fail("candidate uses one role for both ingress and egress");
  }
  if (candidate.nodeRoles.size() != graph.nodes.size())
    fail("candidate does not partition every graph node");

  for (const auto& layer : facts.layers) {
    for (const auto& node : layer.nodes)
      result.nodeLayer.emplace(node, layer.index);
  }
  std::set<std::string> graphNodes;
  for (const auto& node : graph.nodes) {
    if (!result.nodeLayer.count(node.id))
      fail("graph node '" + node.id + "' has no model-fact owner");
    graphNodes.insert(node.id);
  }
  if (graphNodes.size() != result.nodeLayer.size())
    fail("model facts name a graph node that the snapshot does not contain");

  result.layerRole.assign(static_cast<std::size_t>(facts.layerCount), std::string{});
  for (const auto& node : graph.nodes) {
    const auto owner = candidate.nodeRoles.find(node.id);
    if (owner == candidate.nodeRoles.end())
      fail("candidate does not assign graph node '" + node.id + "'");
    if (!roleSet.count(owner->second))
      fail("candidate assigns graph node '" + node.id + "' to an undeclared role");
    auto& layerRole = result.layerRole.at(static_cast<std::size_t>(result.nodeLayer.at(node.id)));
    if (layerRole.empty())
      layerRole = owner->second;
    else if (layerRole != owner->second)
      fail("candidate assigns layer " + std::to_string(result.nodeLayer.at(node.id)) +
           " to more than one role");
  }

  bool downstreamSeen = false;
  for (std::uint64_t index = 0; index < facts.layerCount; ++index) {
    const auto& role = result.layerRole.at(static_cast<std::size_t>(index));
    if (role.empty())
      fail("candidate leaves layer " + std::to_string(index) + " unassigned");
    if (result.full) {
      if (role != result.upstream)
        fail("a single-role FULL layout must own every layer");
      continue;
    }
    if (role == result.upstream) {
      if (downstreamSeen)
        fail("candidate layer ranges are not contiguous");
    }
    else if (role == result.downstream) {
      if (!downstreamSeen) {
        result.cut = index;
        downstreamSeen = true;
      }
    }
    else {
      fail("candidate assigns layer " + std::to_string(index) + " to a foreign role");
    }
  }
  if (result.full)
    return result;
  if (!downstreamSeen)
    fail("cut is out of range: the candidate owns no downstream layer");
  if (result.cut == 0)
    fail("cut is out of range: the candidate owns no upstream layer");
  return result;
}


std::set<std::string>
frontierTensors(const NativeGraphSnapshot& graph, const LayerPartition& partition)
{
  std::set<std::string> result;
  for (const auto& edge : graph.edges) {
    const auto producer = partition.nodeLayer.find(edge.producer);
    if (producer == partition.nodeLayer.end())
      fail("graph edge '" + edge.id + "' has a producer outside the layer facts");
    for (const auto& consumerNode : edge.consumers) {
      const auto consumer = partition.nodeLayer.find(consumerNode);
      if (consumer == partition.nodeLayer.end())
        fail("graph edge '" + edge.id + "' has a consumer outside the layer facts");
      if (producer->second > consumer->second)
        fail("graph tensor edge '" + edge.id + "' runs backwards across layers");
      const auto& producerRole =
        partition.layerRole.at(static_cast<std::size_t>(producer->second));
      const auto& consumerRole =
        partition.layerRole.at(static_cast<std::size_t>(consumer->second));
      if (producerRole != consumerRole)
        result.insert(edge.id);
    }
  }
  return result;
}

using ExpectedSlots = std::map<std::string, std::map<std::string, const DeepSeekV41StateSlot*>>;

ExpectedSlots
expectedSlotsByRole(const DeepSeekV41Facts& facts, const LayerPartition& partition)
{
  ExpectedSlots result;
  for (std::uint64_t index = 0; index < facts.layerCount; ++index) {
    auto& role = result[partition.layerRole.at(static_cast<std::size_t>(index))];
    for (const auto& slot : facts.layerAt(index).stateSlots) {
      if (!role.emplace(slot.name, &slot).second)
        fail("layer " + std::to_string(index) + " repeats state slot '" + slot.name + "'");
    }
  }
  return result;
}

void
validateStateContracts(const NativeSplitCandidate& candidate, const LayerPartition& partition,
                        const ExpectedSlots& expected)
{
  // Role membership comes from the candidate itself; the partition was already
  // validated by `partitionLayers`, and a FULL layout has no cut to consult.
  (void)partition;
  const auto check = [&] (const std::map<std::string, std::vector<NativeTensorContract>>& contracts,
                          const std::string& role, const char* side,
                          const std::map<std::string, const DeepSeekV41StateSlot*>& required) {
    const auto found = contracts.find(role);
    if (found == contracts.end())
      fail("role '" + role + "' has no declared state " + side);
    std::map<std::string, const NativeTensorContract*> declared;
    for (const auto& tensor : found->second) {
      if (!declared.emplace(tensor.name, &tensor).second)
        fail("role '" + role + "' repeats state " + side + " slot '" + tensor.name + "'");
    }
    for (const auto& [name, slot] : required) {
      const auto tensor = declared.find(name);
      if (tensor == declared.end())
        fail("role '" + role + "' state " + side + " is missing slot '" + name + "'");
      if (tensor->second->dtype != slot->dtype)
        fail("role '" + role + "' state slot '" + name + "' has dtype '" +
             tensor->second->dtype + "' but the model facts require '" + slot->dtype + "'");
      if (!sameShape(tensor->second->shape, slot->shape))
        fail("role '" + role + "' state slot '" + name + "' has another shape");
      declared.erase(tensor);
    }
    if (!declared.empty())
      fail("role '" + role + "' declares state " + side + " slot '" +
           declared.begin()->first + "' that the model facts do not own");
  };
  // Each declared role is checked exactly once; the FULL layout's single role is
  // both upstream and downstream, so the old pair-wise form would check it twice.
  for (const auto& role : candidate.executionPlan.roles) {
    check(candidate.roleStateInputsByRole, role, "inputs", expected.at(role));
    check(candidate.roleStateOutputsByRole, role, "outputs", expected.at(role));
  }
}

void
validateNonModelInputCaps(const DeepSeekV41Facts& facts, const NativeGraphSnapshot& graph,
                          const LayerPartition& partition, const ExpectedSlots& expected,
                          const std::set<std::string>& frontier)
{
  std::map<std::string, const NativeGraphEdge*> edgeById;
  for (const auto& edge : graph.edges)
    edgeById.emplace(edge.id, &edge);
  std::map<std::string, std::uint64_t> counts;
  std::map<std::string, std::uint64_t> bytes;
  std::map<std::string, bool> exact;
  // Known bytes are a lower bound and are always accumulated, even after a
  // symbolic dimension has been seen.  A symbolic dimension is charged at its
  // minimum admissible extent (1) so the bound stays sound instead of being
  // dropped: previously one symbolic tensor cleared `exact` and hid fixed state
  // bytes that already exceeded the sealed cap.
  const auto lowerBoundBytes = [&] (const NativeTensorContract& tensor)
    -> std::optional<std::uint64_t> {
    const auto width = dtypeBytes(tensor.dtype);
    std::uint64_t elements = 1;
    for (const auto& dimension : tensor.shape) {
      const auto* value = std::get_if<std::int64_t>(&dimension);
      const auto extent = (value == nullptr || *value <= 0)
        ? std::uint64_t{1} : static_cast<std::uint64_t>(*value);
      if (elements > std::numeric_limits<std::uint64_t>::max() / extent)
        return std::nullopt;
      elements *= extent;
    }
    if (elements > std::numeric_limits<std::uint64_t>::max() / width)
      return std::nullopt;
    return elements * width;
  };
  const auto charge = [&] (const std::string& role, std::optional<std::uint64_t> size,
                           bool exactSize = true) {
    ++counts[role];
    auto& known = exact[role];
    if (!known)
      known = true;
    if (!size) {
      known = false;
      return;
    }
    if (!exactSize) known = false;
    auto& total = bytes[role];
    if (total > std::numeric_limits<std::uint64_t>::max() - *size)
      fail("role '" + role + "' non-model input bytes overflow");
    total += *size;
  };
  for (const auto& [role, slots] : expected) {
    for (const auto& [name, slot] : slots) {
      (void)name;
      charge(role, fixedSlotBytes(*slot));
    }
  }
  for (const auto& tensor : frontier) {
    const auto edge = edgeById.find(tensor);
    if (edge == edgeById.end())
      fail("frontier tensor '" + tensor + "' has no graph edge");
    const auto fixed = fixedTensorBytes(edge->second->tensor);
    charge(partition.downstream,
           fixed ? fixed : lowerBoundBytes(edge->second->tensor),
           fixed.has_value());
  }
  for (const auto& [role, count] : counts) {
    if (count > facts.nonModelInputMaxTensors)
      fail("role '" + role + "' non-model inputs overflow the model-fact tensor cap");
    // The known lower bound is checked whether or not every dimension is static.
    if (bytes.at(role) > facts.nonModelInputMaxBytes)
      fail("role '" + role + "' non-model inputs overflow the model-fact byte cap");
  }
}

void
verifyFrontier(const NativeGraphSnapshot& graph, const NativeSplitCandidate& candidate,
               const LayerPartition& partition, const std::set<std::string>& frontier,
               const DeepSeekV41SourceRegionFn& sourceRegion, const ExtensionControl* control)
{
  if (!sourceRegion)
    fail("requires the catalog source-region frontier, which is not wired yet");
  if (!partition.full && frontier.empty())
    fail("requires a non-empty role handoff frontier");
  if (partition.full && !frontier.empty())
    fail("a single-role FULL layout cannot expose a cross-role frontier");
  NativeRequestControl requestControl;
  // The production role preparer validates this control as a real request-owner
  // fence; enumeration is a prepare-time step with its own stable identity.
  requestControl.requestId = "deepseek-v41-region-frontier";
  requestControl.attempt = 1;
  requestControl.deadline = control ? control->deadline
                                    : std::chrono::steady_clock::time_point::max();
  requestControl.cancelled = control ? control->cancelled : std::function<bool()>{};
  const auto regionNodeIds = [&graph, &candidate] (const std::string& role) {
    std::vector<std::string> nodeIds;
    for (const auto& node : graph.topologicalOrder) {
      const auto owner = candidate.nodeRoles.find(node);
      if (owner != candidate.nodeRoles.end() && owner->second == role)
        nodeIds.push_back(node);
    }
    return nodeIds;
  };
  if (partition.full) {
    // The single role owns the whole frozen graph.  The region must still be a
    // real prepared region with a stable identity, which keeps a FULL layout
    // from being a hand-built candidate with no source.  The sealed state map is
    // bound to the physical source tensors by the catalog and checked by
    // `validateStateContracts` above; the region ports themselves carry the
    // physical export names and are not a second semantic contract.
    const auto boundary = sourceRegion(regionNodeIds(partition.upstream), {}, requestControl);
    if (control)
      control->requireActive();
    if (boundary.identityDigest.empty())
      fail("FULL region returned no region identity");
    if (boundary.inputs.empty() || boundary.outputs.empty())
      fail("FULL region exposes no source boundary");
    return;
  }
  // The upstream region must expose the handoff tensors as forced outputs.
  // Without this the assembly boundary would be inferred from consumer edges
  // alone, and an already-sealed `h`/`pre_mix` frontier would only be checked
  // against the producer's incidental graph outputs rather than against the
  // frontier the candidate declares.
  const std::vector<std::string> handoffOutputs(frontier.begin(), frontier.end());
  std::map<std::string, NativeSourceRegionBoundary> boundaries;
  for (const auto& role : {partition.upstream, partition.downstream}) {
    boundaries.emplace(role, sourceRegion(regionNodeIds(role),
      role == partition.upstream ? handoffOutputs : std::vector<std::string>{},
      requestControl));
    if (control)
      control->requireActive();
  }
  for (const auto& tensor : frontier) {
    const auto& upstream = boundaries.at(partition.upstream);
    const auto& downstream = boundaries.at(partition.downstream);
    if (!upstream.outputs.count(tensor) || !downstream.inputs.count(tensor))
      fail("frontier does not expose predecessor tensor '" + tensor + "'");
  }
  for (const auto& [role, boundary] : boundaries) {
    (void)role;
    if (boundary.identityDigest.empty())
      fail("frontier returned no region identity");
  }
}

} // namespace

void
nativeValidateDeepSeekCut(const DeepSeekV41Facts& facts, std::uint64_t cut)
{
  if (cut == 0 || cut >= facts.layerCount)
    fail("cut " + std::to_string(cut) + " is outside the " +
         std::to_string(facts.layerCount) + "-layer model");
  const auto derived = facts.derivedLegalWholeLayerCuts();
  if (std::find(derived.begin(), derived.end(), cut) == derived.end()) {
    const auto conflict = facts.dependencyConflict(cut);
    fail("cut " + std::to_string(cut) + (conflict.empty()
      ? " is not an allowed whole-layer cut" : " " + conflict));
  }
  if (std::find(facts.legalWholeLayerCuts.begin(), facts.legalWholeLayerCuts.end(), cut) ==
      facts.legalWholeLayerCuts.end()) {
    fail("cut " + std::to_string(cut) + " is not an allowed whole-layer cut");
  }
}

NativeStrategyIdentity
deepSeekV41SplitterIdentity(const DeepSeekV41Facts& facts)
{
  facts.validate();
  NativeStrategyIdentity identity;
  identity.name = STRATEGY_NAME;
  identity.version = STRATEGY_VERSION;
  identity.configurationDigest = nativePlanningDigest(nativeCanonicalJson(NativeJson{
    {"strategy", identity.name},
    {"version", identity.version},
    {"facts_schema", facts.schema},
    {"facts_digest", facts.digest()}}));
  identity.deterministic = true;
  return identity;
}

DeepSeekV41SplitStrategy::DeepSeekV41SplitStrategy(NativeSplitCandidate candidate)
  : m_candidate(std::move(candidate))
{
  fail("requires the versioned DEEPSEEK_V41 model facts");
}

DeepSeekV41SplitStrategy::DeepSeekV41SplitStrategy(NativeSplitCandidate candidate,
                                                   DeepSeekV41Facts facts,
                                                   DeepSeekV41SourceRegionFn sourceRegion)
  : m_candidate(std::move(candidate))
  , m_facts(std::move(facts))
  , m_sourceRegion(std::move(sourceRegion))
{
  m_facts.validate();
  m_candidate.model.validate();
  m_identity = deepSeekV41SplitterIdentity(m_facts);
  if (m_candidate.source != "PRE_SPLIT" && m_candidate.source != "GENERATED")
    fail("candidate has an unsupported source");
  if (m_candidate.executionPlan.plannerKind != NATIVE_DEEPSEEK_RANK_PLANNER &&
      m_candidate.executionPlan.roles.size() != 1 &&
      m_candidate.executionPlan.roles.size() != 2)
    fail("requires one (FULL) or two (pipeline) roles");
  if (m_candidate.inputIngressRole.empty() || m_candidate.resultEgressRole.empty())
    fail("candidate does not declare its ingress/egress roles");
  if (!sameIdentity(m_candidate.splitter, m_identity))
    fail("candidate carries another strategy identity");
  if (m_candidate.candidateDigest != m_candidate.computedDigest())
    fail("candidate digest does not match its sealed content");
  m_candidateModelJson = m_candidate.model.canonicalJson();
}

NativeStrategyIdentity
DeepSeekV41SplitStrategy::identity() const
{
  return m_identity;
}

std::vector<NativeSplitCandidate>
DeepSeekV41SplitStrategy::enumerate(const NativeModelDescriptor& model,
                                    const NativeGraphSnapshot& graph,
                                    const NativeCandidateBudget& budget) const
{
  return enumerateImpl(model, graph, budget, nullptr);
}

std::vector<NativeSplitCandidate>
DeepSeekV41SplitStrategy::enumerate(const NativeModelDescriptor& model,
                                    const NativeGraphSnapshot& graph,
                                    const NativeCandidateBudget& budget,
                                    const ExtensionControl& control) const
{
  control.requireActive();
  auto result = enumerateImpl(model, graph, budget, &control);
  control.requireActive();
  return result;
}

std::vector<NativeSplitCandidate>
DeepSeekV41SplitStrategy::enumerateImpl(const NativeModelDescriptor& model,
                                        const NativeGraphSnapshot& graph,
                                        const NativeCandidateBudget& budget,
                                        const ExtensionControl* control) const
{
  const auto active = [&] {
    if (control)
      control->requireActive();
  };
  active();
  if (budget.maxCandidates < 1)
    fail("candidate budget cannot hold any candidate");
  budget.validate();
  active();

  model.validate();
  graph.validate(model);
  const auto modelJson = model.canonicalJson();
  if (modelJson != m_candidateModelJson)
    fail("received another model");
  if (graph.graphDigest != m_candidate.graphDigest ||
      graph.graphDigest != m_candidate.model.graphDigest)
    fail("received another graph");
  if (m_facts.adapterId != model.adapterId)
    fail("facts bind adapter '" + model.adapterId + "', not the DeepSeek route");
  if (m_facts.modelName != model.modelName)
    fail("facts bind another model name");
  if (!model.sourceRevision.empty() && m_facts.revision != model.sourceRevision)
    fail("facts bind another source revision");
  if (!sameIdentity(m_candidate.splitter, m_identity))
    fail("candidate carries another strategy identity");

  const auto modelDigest = nativePlanningDigest(modelJson);
  std::lock_guard<std::mutex> guard(m_cacheMutex);
  if (m_cache && m_cache->modelDigest == modelDigest &&
      m_cache->graphDigest == graph.graphDigest &&
      m_cache->strategyDigest == m_identity.configurationDigest) {
    active();
    return m_cache->candidates;
  }

  if (m_candidate.executionPlan.plannerKind == NATIVE_DEEPSEEK_RANK_PLANNER) {
    // The native rank compiler already verified the source frontier of each
    // step against the checked whole-layer layout and the original ONNX graph.
    m_candidate.validate(graph);
    active();
    return {m_candidate};
  }
  const auto partition = partitionLayers(m_facts, graph, m_candidate);
  active();
  // A FULL layout has no cut: the whole frozen layer table belongs to its only
  // role.  A pipeline layout must name a facts-admitted, dependency-safe cut.
  if (!partition.full)
    nativeValidateDeepSeekCut(m_facts, partition.cut);
  const auto frontier = frontierTensors(graph, partition);
  const auto& candidate = m_candidate;
  const std::set<std::string> declared(candidate.crossPartitionTensors.begin(),
                                       candidate.crossPartitionTensors.end());
  if (declared.size() != candidate.crossPartitionTensors.size())
    fail("candidate declares duplicate frontier tensors");
  for (const auto& tensor : frontier) {
    if (!declared.count(tensor))
      fail("candidate is missing the predecessor frontier tensor '" + tensor + "'");
  }
  for (const auto& tensor : declared) {
    if (!frontier.count(tensor))
      fail("candidate declares a frontier tensor '" + tensor + "' that does not cross the roles");
  }
  const auto expected = expectedSlotsByRole(m_facts, partition);
  validateStateContracts(candidate, partition, expected);
  active();
  validateNonModelInputCaps(m_facts, graph, partition, expected, frontier);
  candidate.validate(graph);
  active();
  verifyFrontier(graph, candidate, partition, frontier, m_sourceRegion, control);
  active();

  FrozenCandidates frozen;
  frozen.modelDigest = modelDigest;
  frozen.graphDigest = graph.graphDigest;
  frozen.strategyDigest = m_identity.configurationDigest;
  frozen.candidates.push_back(candidate);
  m_cache = std::move(frozen);
  return {candidate};
}

} // namespace ndnsf::di::deepseek
