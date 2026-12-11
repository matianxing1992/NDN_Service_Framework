#include "NDNSF-DistributedInference/cpp/adapters/qwen/NativeQwenPlanner.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/native-qwen-tensor-split.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-state-role-mapping.hpp"

#include <algorithm>
#include <set>
#include <stdexcept>
#include <sstream>

namespace ndnsf::di::qwen {
namespace {

bool isDigest(const std::string& value)
{
  return value.size() == 71 && value.compare(0, 7, "sha256:") == 0 &&
    std::all_of(value.begin() + 7, value.end(), [] (char c) {
      return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

std::string
hybridRankRole(const std::string& stage, std::uint64_t rank)
{
  return stage + "/Tensor/Rank/" + std::to_string(rank);
}

} // namespace

NativeQwenLayerSplit::NativeQwenLayerSplit(
  std::vector<LayerRange> layerRanges,
  std::map<std::string, std::string> artifactDigestsByRole,
  std::map<std::string, std::uint64_t> weightBytesByRole,
  std::vector<std::string> roles,
  std::vector<std::uint64_t> tensorDegrees,
  std::string inputIngressRole,
  std::string resultEgressRole,
  std::string modelFamily,
  std::map<std::string, std::vector<std::string>> rankArtifactDigestsByRole)
  : m_layerRanges(std::move(layerRanges))
  , m_artifactDigestsByRole(std::move(artifactDigestsByRole))
  , m_weightBytesByRole(std::move(weightBytesByRole))
  , m_roles(std::move(roles))
  , m_tensorDegrees(std::move(tensorDegrees))
  , m_inputIngressRole(std::move(inputIngressRole))
  , m_resultEgressRole(std::move(resultEgressRole))
  , m_modelFamily(std::move(modelFamily))
  , m_rankArtifactDigestsByRole(std::move(rankArtifactDigestsByRole))
{
  if (m_modelFamily != "qwen" && m_modelFamily != "llama")
    throw std::invalid_argument("native splitter model family is unsupported");
  if (m_roles.empty() || m_layerRanges.size() != m_roles.size() ||
      m_tensorDegrees.size() != m_roles.size() ||
      std::set<std::string>(m_roles.begin(), m_roles.end()).size() != m_roles.size() ||
      m_artifactDigestsByRole.size() != m_roles.size() ||
      m_weightBytesByRole.size() != m_roles.size()) {
    throw std::invalid_argument("native transformer splitter role cover is incomplete");
  }
  for (std::size_t i = 0; i < m_roles.size(); ++i) {
    // The layer range stays a stage range: one stage covers [begin, end) and
    // its degree says how many ranks share that range. Two stages may not
    // repeat a range, so the continuity check below is unchanged.
    if (m_layerRanges[i].first >= m_layerRanges[i].second ||
        (i != 0 && m_layerRanges[i - 1].second != m_layerRanges[i].first) ||
        m_tensorDegrees[i] == 0 || m_tensorDegrees[i] > 1024 ||
        m_weightBytesByRole.at(m_roles[i]) == 0 ||
        !isDigest(m_artifactDigestsByRole.at(m_roles[i]))) {
      throw std::invalid_argument("native transformer splitter configuration is unsupported");
    }
    // A sharded stage must name one distinct artifact per rank. Reusing the
    // stage artifact would give every rank the same identity, which the
    // downstream role expansion would then hand to each rank unchanged.
    const auto ranked = m_rankArtifactDigestsByRole.find(m_roles[i]);
    if (m_tensorDegrees[i] == 1) {
      if (ranked != m_rankArtifactDigestsByRole.end())
        throw std::invalid_argument("native transformer splitter shards a degree-one stage");
      continue;
    }
    if (ranked == m_rankArtifactDigestsByRole.end() ||
        ranked->second.size() != m_tensorDegrees[i] ||
        std::set<std::string>(ranked->second.begin(), ranked->second.end()).size() !=
          ranked->second.size() ||
        std::any_of(ranked->second.begin(), ranked->second.end(),
                    [] (const auto& digest) { return !isDigest(digest); })) {
      throw std::invalid_argument(
        "native transformer splitter sharded stage needs one distinct artifact per rank");
    }
  }
  if (m_layerRanges.front().first != 0) {
    throw std::invalid_argument("native transformer splitter must start at layer zero");
  }
  const bool supportsSourceUnits = m_modelFamily == "qwen" && m_roles.size() > 1 &&
    std::any_of(m_tensorDegrees.begin(), m_tensorDegrees.end(), [] (auto degree) {
      return degree > 1;
    });
  const auto declaresOwner = [&] (const std::string& name, std::size_t stage) {
    if (std::find(m_roles.begin(), m_roles.end(), name) != m_roles.end()) return true;
    if (supportsSourceUnits) {
      for (std::uint64_t rank = 0; rank < m_tensorDegrees[stage]; ++rank) {
        if (name == hybridRankRole(m_roles[stage], rank)) return true;
      }
    }
    return false;
  };
  if (m_inputIngressRole.empty() != m_resultEgressRole.empty() ||
      (!m_inputIngressRole.empty() &&
       (!declaresOwner(m_inputIngressRole, 0) ||
        !declaresOwner(m_resultEgressRole, m_roles.size() - 1)))) {
    throw std::invalid_argument("native transformer splitter ingress/egress role is undeclared");
  }
}

NativeQwenLayerSplit::NativeQwenLayerSplit(std::vector<NativeQwenLayerSplit> layouts)
  : m_layouts(std::move(layouts))
{
  if (m_layouts.size() < 2)
    throw std::invalid_argument("native transformer layout count is out of range");
  NativeCandidateBudget{m_layouts.size()}.validate();
  const auto& first = m_layouts.front();
  if (!first.m_layouts.empty())
    throw std::invalid_argument("native transformer layout sets cannot be nested");
  m_modelFamily = first.m_modelFamily;
  const auto layers = first.m_layerRanges.back().second;
  std::set<std::string> identities;
  for (const auto& layout : m_layouts) {
    if (!layout.m_layouts.empty() || layout.m_modelFamily != m_modelFamily ||
        layout.m_layerRanges.back().second != layers)
      throw std::invalid_argument("native transformer layouts must cover the same decoder graph");
    if (!identities.insert(layout.identity().configurationDigest).second)
      throw std::invalid_argument("native transformer layouts contain a duplicate");
  }
}

std::pair<NativeSplitCandidate, std::map<std::string, std::string>>
NativeQwenLayerSplit::lowerSourceHybrid(const NativeModelDescriptor& model,
  const NativeGraphSnapshot& graph, const QwenTpShape& shape,
  const std::map<std::string, NativeRoleResourceRequirement>& resources,
  const NativeOnnxGraphInspection& source, const QwenTpSourceRegionPort& region,
  const NativeStateTensorMapping& stateMapping, const ExtensionControl& control,
  const std::map<std::string, std::vector<std::uint64_t>>& rankWeights,
  QwenTpProjection projection) const
{
  if (m_modelFamily != "qwen" || m_roles.empty() || !region)
    throw std::invalid_argument("Qwen SOURCE tensor plan requires stages and a source region");
  const bool fullK = projection != QwenTpProjection::PARTIAL_SUM;
  if (fullK && (m_roles.size() != 1 || m_tensorDegrees.front() < 2))
    throw std::invalid_argument("full-K Qwen projection requires one multi-rank stage");
  std::vector<QwenTpStageWindow> windows;
  std::vector<std::vector<QwenTpUnit>> stageUnits;
  std::map<std::string, std::string> artifacts;
  std::map<std::string, std::string> sourceRoleByUnit;
  std::map<std::string, NativeRoleResourceRequirement> requirements;
  std::size_t resolvedStages = 0;
  for (std::size_t stage = 0; stage < m_roles.size(); ++stage) {
    control.requireActive();
    const auto& role = m_roles[stage];
    const auto [begin, end] = m_layerRanges[stage];
    const auto degree = m_tensorDegrees[stage];
    const auto profile = resources.find(role);
    if (profile == resources.end())
      throw std::invalid_argument("hybrid Qwen catalog has no resource profile for its stage");
    auto& units = stageUnits.emplace_back();
    for (std::uint64_t rank = 0; rank < degree; ++rank) {
      control.requireActive();
      const auto unit = hybridRankRole(role, rank);
      if (!sourceRoleByUnit.emplace(unit, role).second)
        throw std::invalid_argument("hybrid Qwen rank identity is duplicated");
      artifacts.emplace(unit, degree == 1 ? m_artifactDigestsByRole.at(role)
                                          : m_rankArtifactDigestsByRole.at(role).at(rank));
      requirements.emplace(unit, profile->second);
      units.push_back({unit, rank, begin, end});
    }
    auto& window = windows.emplace_back();
    window.stageId = role;
    window.layerBegin = begin;
    window.layerEnd = end;
    window.projection = projection;
    if (const auto weights = rankWeights.find(role); weights != rankWeights.end()) {
      if (degree < 2 || weights->second.size() != degree)
        throw std::invalid_argument("tensor rank weights disagree with stage degree");
      auto ranges = resolveQwenTpRankRanges(shape, weights->second);
      const bool equal = std::all_of(ranges.begin(), ranges.end(), [&](const auto& range) {
        return range.kvEnd - range.kvBegin == ranges.front().kvEnd &&
               range.ffnEnd - range.ffnBegin == ranges.front().ffnEnd;
      });
      if (fullK || !equal)
        window.rankRanges = std::move(ranges);
      ++resolvedStages;
    }
    else if (fullK) {
      window.rankRanges = resolveQwenTpRankRanges(shape, std::vector<std::uint64_t>(degree, 1));
    }
    if (stage > 0) {
      window.upstreamUnit = stageUnits[stage - 1].front().roleId;
      window.upstreamStepId = window.upstreamUnit + "/MLP/" + std::to_string(begin - 1);
      window.upstreamSlotId = "post_residual";
      window.upstreamMlpStepId = window.upstreamUnit + "/SUM_MLP/" + std::to_string(begin - 1);
      window.upstreamMlpSlotId = "merged";
    }
  }
  if (resolvedStages != rankWeights.size())
    throw std::invalid_argument("tensor rank weights name an unknown stage");
  const auto resolveOwner = [&] (const std::string& name, std::size_t stage,
                                  const std::string& defaultUnit) -> std::string {
    const auto unit = sourceRoleByUnit.find(name);
    if (unit != sourceRoleByUnit.end() && unit->second == m_roles[stage]) return unit->first;
    if (unit == sourceRoleByUnit.end() && (name.empty() || name == m_roles[stage]))
      return defaultUnit;
    throw std::invalid_argument("hybrid Qwen ingress/egress must belong to its boundary stage");
  };
  const auto ingress = resolveOwner(m_inputIngressRole, 0, stageUnits.front().front().roleId);
  const auto egress = resolveOwner(m_resultEgressRole, m_roles.size() - 1,
                                   stageUnits.back().back().roleId);
  const auto unitState = detail::remapNativeStateRoles(stateMapping, sourceRoleByUnit);
  auto candidate = buildQwenHybridCandidate(graph, shape, windows, stageUnits, "entry", egress,
    model, artifacts, requirements, source, region, unitState);
  candidate.inputIngressRole = ingress;
  candidate.splitter = identity();
  candidate.candidateDigest = candidate.computedDigest();
  candidate.validate(graph);
  return {std::move(candidate), std::move(sourceRoleByUnit)};
}

NativeStrategyIdentity NativeQwenLayerSplit::identity() const
{
  if (!m_layouts.empty()) {
    auto digests = NativeJson::array();
    for (const auto& layout : m_layouts)
      digests.push_back(layout.identity().configurationDigest);
    return {"native-" + m_modelFamily + "-layer-split", "2",
            nativePlanningDigest(nativeCanonicalJson(digests))};
  }
  std::ostringstream canonical;
  canonical << m_modelFamily << "-layer-split|1|";
  for (std::size_t i = 0; i < m_roles.size(); ++i) {
      canonical << m_roles[i] << ':' << m_layerRanges[i].first << '-' <<
      m_layerRanges[i].second << ':' << m_artifactDigestsByRole.at(m_roles[i]) <<
      ":d" << m_tensorDegrees[i];
      // A sharded stage's identity depends on its per-rank artifacts, so two
      // different shard sets cannot claim the same splitter identity.
      const auto ranked = m_rankArtifactDigestsByRole.find(m_roles[i]);
      if (ranked != m_rankArtifactDigestsByRole.end()) {
        canonical << '[';
        for (const auto& digest : ranked->second) canonical << digest << ',';
        canonical << ']';
      }
      canonical << ';';
  }
  if (!m_inputIngressRole.empty())
    canonical << "ingress=" << m_inputIngressRole << ";egress=" << m_resultEgressRole << ';';
  return {"native-" + m_modelFamily + "-layer-split", "1", nativePlanningDigest(canonical.str())};
}

NativeGraphSnapshot NativeQwenLayerSplit::inspectGraph(const NativeModelDescriptor& model,
  const std::string& revision, std::uint64_t maxNodes) const
{
  model.validate();
  const auto& graphLayout = m_layouts.empty() ? *this : m_layouts.front();
  const auto layers = graphLayout.m_layerRanges.back().second;
  if (revision.empty() || maxNodes < 2 || layers > maxNodes - 2)
    throw std::invalid_argument("native transformer metadata revision or graph size is invalid");
  NativeGraphSnapshot result;
  result.topologicalOrder.push_back("embedding");
  for (std::uint64_t i = 0; i < layers; ++i)
    result.topologicalOrder.push_back("layer-" + std::string(i < 10 ? "0" : "") + std::to_string(i));
  result.topologicalOrder.push_back("final-norm-head");
  for (std::size_t i = 0; i < result.topologicalOrder.size(); ++i) {
    const auto& id = result.topologicalOrder[i];
    result.nodes.push_back({id, id, i});
    if (i == 0) continue;
    const auto edge = i == 1 ? "hidden-embedding-to-layer-00" :
      i == result.topologicalOrder.size() - 1 ? "hidden-layer-" + std::to_string(layers - 1) + "-to-final" :
      "hidden-layer-" + std::to_string(i - 2) + "-to-" + std::to_string(i - 1);
    result.edges.push_back({edge, result.topologicalOrder[i - 1], {id},
      {edge, model.precision, {std::string("batch"), std::string("sequence"), std::string("hidden")}, std::nullopt}});
    result.legalCutEdges.push_back(edge);
  }
  result.modelInputs = {{"input_ids", "int64", {std::string("batch"), std::string("sequence")}, std::nullopt}};
  result.modelOutputs = {{"logits", model.precision,
    {std::string("batch"), std::string("sequence"), std::string("vocabulary")}, std::nullopt}};
  NativeJson identity{
    {"model", model.modelName}, {"revision", revision}, {"precision", model.precision},
    {"decode_mode", "single-token-autoregressive"}, {"modality", "text-only"},
    {"mtp_enabled", false}, {"thinking_mode", "disabled"}, {"nodes", result.topologicalOrder},
    {"edges", result.legalCutEdges}, {"legal_cuts", result.legalCutEdges}};
  if (m_layouts.empty()) {
    auto ranges = NativeJson::array();
    for (const auto& range : m_layerRanges)
      ranges.push_back(NativeJson::array({range.first, range.second}));
    identity["layer_ranges"] = std::move(ranges);
  }
  else {
    identity["schema"] = "ndnsf-di-transformer-source-planning-graph-v1";
    identity["content_digest"] = model.contentDigest;
  }
  result.graphDigest = nativePlanningDigest(nativeCanonicalJson(identity));
  result.validate(model);
  return result;
}

std::vector<NativeSplitCandidate> NativeQwenLayerSplit::enumerateFromMetadata(
  const NativeModelDescriptor& model, const std::string& revision, std::uint64_t maxNodes,
  const NativeCandidateBudget& budget) const
{
  budget.validate();
  return enumerate(model, inspectGraph(model, revision, maxNodes), budget);
}

std::vector<NativeSplitCandidate>
NativeQwenLayerSplit::enumerateImpl(const NativeModelDescriptor& model,
                                    const NativeGraphSnapshot& graph,
                                    const NativeCandidateBudget& budget,
                                    const ExtensionControl* control) const
{
  if (control) control->requireActive();
  budget.validate();
  model.validate();
  graph.validate(model);
  if (!m_layouts.empty()) {
    const auto owner = identity();
    std::vector<NativeSplitCandidate> result;
    const auto count = std::min(budget.maxCandidates, m_layouts.size());
    result.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
      auto individual = m_layouts[index].enumerateImpl(model, graph, budget, control);
      auto& candidate = individual.front();
      candidate.splitter = owner;
      candidate.candidateDigest = candidate.computedDigest();
      candidate.validate(graph);
      result.push_back(std::move(candidate));
    }
    return result;
  }
  const bool adapterMatches = m_modelFamily == "qwen"
    ? (model.adapterId.find("qwen") != std::string::npos ||
       model.modelName.find("Qwen") != std::string::npos)
    : (model.adapterId == "llama" || model.adapterId.find("smollm") != std::string::npos ||
       model.modelName.find("SmolLM") != std::string::npos);
  if (!adapterMatches)
    throw std::invalid_argument("native transformer splitter received another adapter");
  const auto layerCount = m_layerRanges.back().second;
  if (graph.nodes.size() != layerCount + 2 ||
      graph.nodes.front().id != "embedding" ||
      graph.nodes.back().id != "final-norm-head") {
    throw std::invalid_argument("native transformer graph does not match the supported layer cover");
  }
  for (std::size_t i = 0; i < layerCount; ++i) {
    if (control) control->requireActive();
    const auto expected = std::string("layer-") +
      (i < 10 ? "0" : "") + std::to_string(i);
    if (graph.nodes[i + 1].id != expected) {
      throw std::invalid_argument("native transformer graph layer order is not canonical");
    }
  }

  NativeSplitCandidate candidate;
  candidate.source = "PRE_SPLIT";
  candidate.splitter = identity();
  candidate.model = model;
  candidate.graphDigest = graph.graphDigest;
  candidate.executionPlan.version = 1;
  candidate.executionPlan.modelName = model.modelName;
  candidate.executionPlan.modelFamily = m_modelFamily;
  candidate.executionPlan.modelFormat = model.modelFormat;
  candidate.executionPlan.plannerKind = "native-" + m_modelFamily + "-layer";
  candidate.executionPlan.executionPolicy = "DATA_DRIVEN_V2";
  candidate.executionPlan.roles = m_roles;
  candidate.inputIngressRole = m_inputIngressRole;
  candidate.resultEgressRole = m_resultEgressRole;
  candidate.nodeRoles["embedding"] = m_roles.front();
  candidate.nodeRoles["final-norm-head"] = m_roles.back();
  for (std::size_t i = 0; i + 1 < m_roles.size(); ++i) {
    if (control) control->requireActive();
    NativeDependencySpec dependency;
    dependency.producers = {m_roles[i]};
    dependency.consumers = {m_roles[i + 1]};
    dependency.keyScope = "native-" + m_modelFamily + "-activation";
    const auto topicFamily = m_modelFamily == "qwen" ? "QWEN" : "LLAMA";
    dependency.topicPrefix = std::string("/NDNSF/DI/") + topicFamily;
    dependency.objectNameTemplate =
      std::string("{producerProvider}/NDNSF/DI/") + topicFamily +
      "/{sessionId}/{producerRole}/{consumerRole}/{sequence}";
    dependency.tensors = {"hidden-layer-" + std::to_string(m_layerRanges[i].second - 1) +
                          "-to-" + std::to_string(m_layerRanges[i].second)};
    dependency.operationKind = "ACTIVATION";
    candidate.executionPlan.dependencies.push_back(std::move(dependency));
    candidate.crossPartitionTensors.push_back(
      "hidden-layer-" + std::to_string(m_layerRanges[i].second - 1) +
      "-to-" + std::to_string(m_layerRanges[i].second));
  }
  for (std::size_t i = 0; i < m_roles.size(); ++i) {
    if (control) control->requireActive();
    const auto& role = m_roles[i];
    const auto& artifact = m_artifactDigestsByRole.at(role);
    std::vector<NativeTensorContract> stateInputs;
    std::vector<NativeTensorContract> stateOutputs;
    // Abstract planning placeholders are independent of model size/name.
    // Catalog preparation replaces them from the checked source boundary;
    // they do not assert the state layout of a hybrid transformer export.
    for (std::size_t layer = m_layerRanges[i].first;
         layer < m_layerRanges[i].second; ++layer) {
      const auto suffix = std::to_string(layer);
      stateInputs.push_back({"past_key." + suffix, model.precision,
                             {"batch", "heads", "sequence", "head-dimension"},
                             std::nullopt});
      stateInputs.push_back({"past_value." + suffix, model.precision,
                             {"batch", "heads", "sequence", "head-dimension"},
                             std::nullopt});
      stateOutputs.push_back({"present_key." + suffix, model.precision,
                              {"batch", "heads", "sequence", "head-dimension"},
                              std::nullopt});
      stateOutputs.push_back({"present_value." + suffix, model.precision,
                              {"batch", "heads", "sequence", "head-dimension"},
                              std::nullopt});
    }
    for (std::size_t layer = m_layerRanges[i].first; layer < m_layerRanges[i].second; ++layer) {
      if (control) control->requireActive();
      candidate.nodeRoles[graph.nodes[layer + 1].id] = role;
    }
    candidate.roleStateInputsByRole[role] = stateInputs;
    candidate.roleStateOutputsByRole[role] = stateOutputs;
    const auto ranked = m_rankArtifactDigestsByRole.find(role);
    const auto degree = m_tensorDegrees[i];
    candidate.fragmentsByRole[role] = artifact;
    if (ranked == m_rankArtifactDigestsByRole.end()) {
      candidate.artifactsByRole[role] = {artifact};
      candidate.rankArtifactDigestsByRole[role] = {artifact};
    }
    else {
      candidate.artifactsByRole[role] = ranked->second;
      candidate.rankArtifactDigestsByRole[role] = ranked->second;
    }
    candidate.tensorDegreesByRole[role] = degree;
    candidate.requirementsByRole[role] = {
      {"onnxruntime"},
      m_weightBytesByRole.at(role), std::nullopt, std::nullopt,
      std::nullopt, std::nullopt, 1.10};
  }
  // Communication is derived from the step template rather than declared by
  // hand. Until a step plan exists this pipeline candidate moves hidden states
  // whose sizes the abstract planning placeholders do not fix, so they stay
  // unknown instead of being reported as zero bytes.
  const auto transfer = nativeStepCommunicationCost(candidate.executionPlan);
  // A sharded stage needs a sealed hybrid plan: the generic candidate check
  // refuses a degree > 1 without one, because rank topology and redistribution
  // must be part of the sealed contract rather than inferred at run time.
  if (std::any_of(m_tensorDegrees.begin(), m_tensorDegrees.end(),
                  [] (std::uint64_t degree) { return degree != 1; })) {
    NativeHybridPlan hybrid;
    hybrid.stages = m_roles.size();
    hybrid.tensorDegrees = m_tensorDegrees;
    for (std::size_t stage = 0; stage < m_roles.size(); ++stage)
      for (std::uint64_t rank = 0; rank < m_tensorDegrees[stage]; ++rank)
        hybrid.rankLabels.push_back("S" + std::to_string(stage) + "R" + std::to_string(rank));
    candidate.hybridPlan = std::move(hybrid);
  }
  candidate.estimatedCosts = {{"role_count", std::uint64_t(m_roles.size())},
    {"rank_count", std::uint64_t(m_roles.size())}, {"decoder_layers", std::uint64_t(m_layerRanges.back().second)},
    {"known_transfer_bytes", transfer.knownTransferBytes},
    {"unknown_transfer_tensors", transfer.unknownTransferTensors + std::uint64_t(2)}};
  candidate.candidateDigest = candidate.computedDigest();
  candidate.validate(graph);
  return {std::move(candidate)};
}

std::vector<NativeSplitCandidate> NativeQwenLayerSplit::enumerate(
  const NativeModelDescriptor& model, const NativeGraphSnapshot& graph,
  const NativeCandidateBudget& budget) const
{
  return enumerateImpl(model, graph, budget, nullptr);
}

std::vector<NativeSplitCandidate> NativeQwenLayerSplit::enumerate(
  const NativeModelDescriptor& model, const NativeGraphSnapshot& graph,
  const NativeCandidateBudget& budget, const ExtensionControl& control) const
{
  control.requireActive();
  auto result = enumerateImpl(model, graph, budget, &control);
  control.requireActive();
  return result;
}

} // namespace ndnsf::di::qwen
