#include "NDNSF-DistributedInference/cpp/adapters/qwen/NativeQwenPlanner.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/native-qwen-tensor-split.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-state-role-mapping.hpp"

#include <algorithm>
#include <iterator>
#include <optional>
#include <set>
#include <stdexcept>
#include <sstream>
#include <variant>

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
  std::map<std::string, std::vector<std::string>> rankArtifactDigestsByRole,
  bool tensorEqualAlignment)
  : m_layerRanges(std::move(layerRanges))
  , m_artifactDigestsByRole(std::move(artifactDigestsByRole))
  , m_weightBytesByRole(std::move(weightBytesByRole))
  , m_roles(std::move(roles))
  , m_tensorDegrees(std::move(tensorDegrees))
  , m_inputIngressRole(std::move(inputIngressRole))
  , m_resultEgressRole(std::move(resultEgressRole))
  , m_modelFamily(std::move(modelFamily))
  , m_rankArtifactDigestsByRole(std::move(rankArtifactDigestsByRole))
  , m_tensorEqualAlignment(tensorEqualAlignment)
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
  const bool supportsSourceUnits =
    (m_modelFamily == "qwen" || m_modelFamily == "llama") && m_roles.size() > 1 &&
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
  if ((m_modelFamily != "qwen" && m_modelFamily != "llama") || m_roles.empty() || !region)
    throw std::invalid_argument("transformer SOURCE tensor plan requires stages and a source region");
  const bool fullK = projection != QwenTpProjection::PARTIAL_SUM;
  if (fullK && !shape.linear.layers.empty())
    throw std::invalid_argument("full-K projection requires uniform attention groups");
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
    if (degree > 1 && !shape.linear.layers.empty()) {
      // The Provider derives both attention axes from its own stage graph.
      const auto& linear = shape.linear.layers;
      const auto count = static_cast<std::uint64_t>(
        std::distance(linear.lower_bound(begin), linear.lower_bound(end)));
      if (!count || count == end - begin)
        throw std::invalid_argument("mixed Qwen TP stage cannot derive both attention axes");
    }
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
      auto ranges = resolveQwenTpRankRanges(shape, weights->second,
        m_tensorEqualAlignment || !shape.linear.layers.empty());
      const bool equal = std::all_of(ranges.begin(), ranges.end(), [&](const auto& range) {
        return range.kvEnd - range.kvBegin == ranges.front().kvEnd &&
               range.ffnEnd - range.ffnBegin == ranges.front().ffnEnd;
      });
      if (fullK || !equal || !shape.linear.layers.empty())
        window.rankRanges = std::move(ranges);
      ++resolvedStages;
    }
    else if (fullK || (degree > 1 && (m_tensorEqualAlignment || !shape.linear.layers.empty()))) {
      window.rankRanges = resolveQwenTpRankRanges(
        shape, std::vector<std::uint64_t>(degree, 1),
        m_tensorEqualAlignment || !shape.linear.layers.empty());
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
  candidate.executionPlan.modelFamily = m_modelFamily;
  candidate.tensorEqualAlignment = m_tensorEqualAlignment;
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

static NativeGraphSnapshot
makePlanningGraph(const NativeModelDescriptor& model, const std::string& revision,
                  std::uint64_t maxNodes, std::uint64_t layers,
                  const std::vector<NativeQwenLayerSplit::LayerRange>* partition,
                  const std::optional<std::uint64_t>& sourceHidden = std::nullopt)
{
  model.validate();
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
    // A source-bound hidden width keeps batch and sequence request-bound while
    // making the cut tensor priceable. Without it the width stays symbolic and
    // the dependency stays unknown, which is the maintained behaviour.
    const auto hiddenDimension = sourceHidden
      ? std::variant<std::int64_t, std::string>(static_cast<std::int64_t>(*sourceHidden))
      : std::variant<std::int64_t, std::string>(std::string("hidden"));
    result.edges.push_back({edge, result.topologicalOrder[i - 1], {id},
      {edge, model.precision, {std::string("batch"), std::string("sequence"), hiddenDimension}, std::nullopt}});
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
  if (partition) {
    auto ranges = NativeJson::array();
    for (const auto& range : *partition)
      ranges.push_back(NativeJson::array({range.first, range.second}));
    identity["layer_ranges"] = std::move(ranges);
  }
  else {
    identity["schema"] = "ndnsf-di-transformer-source-planning-graph-v1";
    identity["content_digest"] = model.contentDigest;
  }
  result.graphDigest = nativePlanningDigest(nativeCanonicalJson(identity));
  return result;
}

void
NativeQwenLayerSplit::bindSourceHidden(std::optional<std::uint64_t> hidden)
{
  m_sourceHidden = hidden;
  // Grouped layouts keep their own copies, so bind every one of them.
  for (auto& layout : m_layouts)
    layout.m_sourceHidden = hidden;
}

NativeGraphSnapshot
NativeQwenLayerSplit::inspectGraph(const NativeModelDescriptor& model,
                                   const std::string& revision, std::uint64_t maxNodes) const
{
  const auto& layout = m_layouts.empty() ? *this : m_layouts.front();
  auto result = makePlanningGraph(model, revision, maxNodes, layout.m_layerRanges.back().second,
                                  m_layouts.empty() ? &m_layerRanges : nullptr,
                                  layout.m_sourceHidden);
  result.validate(model);
  return result;
}

NativeJson
deriveQwenLayoutCatalog(NativeJson catalog, const NativeJson& requests, std::size_t limit)
{
  using Ranges = std::vector<NativeQwenLayerSplit::LayerRange>;
  NativeCandidateBudget{limit}.validate();
  const auto& base = catalog.at("splitter");
  const auto model = NativeModelDescriptor::fromCanonicalJson(nativeCanonicalJson(catalog.at("model")));
  const auto maxNodes = catalog.at("recipe").at("max_nodes").get<std::uint64_t>();
  const auto whole = base.at("layer_ranges").get<Ranges>();
  if (base.at("kind") != "QWEN" || model.adapterId != "qwen" || base.at("roles").size() != 1 ||
      base.at("tensor_degrees") != NativeJson::array({1}) || whole.size() != 1 ||
      whole.front().first != 0 || !requests.is_array() || requests.empty() ||
      requests.size() > 1024)
    throw std::invalid_argument("layout generation requires a whole Qwen source catalog");
  const auto layers = whole.front().second;
  const auto& inputs = catalog.at("state_inputs");
  const auto& outputs = catalog.at("state_outputs");
  const auto name = base.at("roles").at(0).get<std::string>();
  if (layers == 0 || layers > 4096 || inputs.size() != 1 || outputs.size() != 1 ||
      inputs.at(name).size() != 2 * layers || outputs.at(name).size() != 2 * layers)
    throw std::invalid_argument("layout generation requires complete decoder state");
  makePlanningGraph(model, model.sourceRevision, maxNodes, layers, &whole).validate(model);
  const auto prefix = name.substr(0, name.rfind('/') + 1);
  auto layouts = NativeJson::array();
  std::set<std::string> seen;
  Ranges ranges;
  std::size_t catalogBytes = 0;
  for (const auto& request : requests) {
    const auto& degrees = request.at("tensor_degrees");
    const auto stages = degrees.size();
    const bool fixed = request.contains("layer_counts");
    if (request.size() != (fixed ? 2U : 1U) || !degrees.is_array() || !stages ||
        stages > layers || (fixed && (!request.at("layer_counts").is_array() ||
                                     request.at("layer_counts").size() != stages)))
      throw std::invalid_argument("invalid transformer stage specification");
    std::vector<std::uint64_t> counts;
    std::uint64_t end = 0;
    std::size_t ranks = 0;
    for (std::size_t i = 0; i < stages; ++i) {
      if (!degrees[i].is_number_unsigned() || degrees[i] == 0 || degrees[i] > 1024 ||
          (fixed && !request.at("layer_counts")[i].is_number_unsigned()))
        throw std::invalid_argument("invalid transformer rank or layer count");
      ranks += degrees[i].get<std::size_t>();
      const auto count = fixed ? request.at("layer_counts")[i].get<std::uint64_t>() :
        (i + 1) * layers / stages - end;
      if (ranks > 1024 || !count || count > layers - end)
        throw std::invalid_argument("transformer partition exceeds source or rank budget");
      counts.push_back(count);
      end += count;
    }
    if (end != layers)
      throw std::invalid_argument("transformer partition leaves a gap");
    const auto append = [&] {
      if (layouts.size() >= limit || !seen.insert(nativeCanonicalJson(
            NativeJson::array({counts, degrees}))).second)
        return;
      ranges.clear();
      auto roles = NativeJson::array();
      NativeJson layout{{"tensor_degrees", degrees}};
      std::uint64_t begin = 0;
      for (std::size_t i = 0; i < stages; ++i) {
        const auto role = prefix + std::to_string(i);
        roles.push_back(role);
        const auto finish = begin + counts[i];
        ranges.emplace_back(begin, finish);
        const auto degree = degrees[i].get<std::uint64_t>();
        const auto binding = nativeCanonicalJson(NativeJson::array({
          model.contentDigest, base.at("artifact_digests_by_role").at(name),
          catalog.at("recipe").at("artifact_profile_digest"), begin, finish, degree}));
        layout["artifact_digests_by_role"][role] = nativePlanningDigest(binding);
        if (degree > 1) {
          auto digests = NativeJson::array();
          for (std::uint64_t rank = 0; rank < degree; ++rank)
            digests.push_back(nativePlanningDigest(binding + "#" + std::to_string(rank)));
          layout["rank_artifact_digests_by_role"][role] = std::move(digests);
        }
        for (const auto* field : {"resources_by_role", "weight_bytes_by_role"})
          layout[field][role] = base.at(field).at(name);
        for (auto layer = begin; layer < finish; ++layer) {
          for (const auto* type : {"key.", "value."}) {
            const auto suffix = type + std::to_string(layer);
            const auto in = "past_" + suffix;
            const auto out = "present_" + suffix;
            layout["state_inputs"][role][in] = inputs.at(name).at(in);
            layout["state_outputs"][role][out] = outputs.at(name).at(out);
          }
        }
        begin = finish;
      }
      // Resolve replicated whole-model budgets at catalog load, where the
      // inspected graph can identify the actual initializers of each stage.
      if (stages > 1 && std::all_of(degrees.begin(), degrees.end(),
                                   [] (const auto& degree) { return degree == 1; }))
        layout["resources_from_whole_model"] = true;
      layout["input_ingress_role"] = roles.front();
      layout["result_egress_role"] = roles.back();
      layout["roles"] = std::move(roles);
      layout["layer_ranges"] = ranges;
      catalogBytes += nativeCanonicalJson(layout).size();
      if (catalogBytes > 4U * 1024 * 1024)
        throw std::invalid_argument("generated Qwen layouts exceed catalog budget");
      layouts.push_back(std::move(layout));
    };
    append();
    // Visit each cut in both directions around equal partitioning. Each move
    // preserves contiguous, nonempty stages. The budget applies to unique layouts.
    for (std::uint64_t delta = 1; !fixed && stages > 1 && layouts.size() < limit &&
         delta < *std::max_element(counts.begin(), counts.end()); ++delta) {
      for (std::size_t i = 1; i < stages && layouts.size() < limit; ++i) {
        for (const auto donor : {i - 1, i}) {
          if (counts[donor] <= delta) continue;
          const auto other = donor == i ? i - 1 : i;
          counts[donor] -= delta;
          counts[other] += delta;
          append();
          counts[donor] += delta;
          counts[other] -= delta;
        }
      }
    }
  }
  const bool grouped = layouts.size() > 1;
  catalog["model"]["graph_digest"] = makePlanningGraph(model, model.sourceRevision,
    maxNodes, layers, grouped ? nullptr : &ranges).graphDigest;
  if (grouped) {
    catalog.erase("state_inputs");
    catalog.erase("state_outputs");
    catalog["splitter"] = {{"kind", "QWEN"}, {"layouts", std::move(layouts)}};
  }
  else {
    auto& single = layouts.front();
    for (const auto* field : {"state_inputs", "state_outputs"}) {
      catalog[field] = std::move(single.at(field));
      single.erase(field);
    }
    single["kind"] = "QWEN";
    single["model_family"] = "qwen";
    catalog["splitter"] = std::move(single);
  }
  return catalog;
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


NativeJson
QwenLayerResourceProfile::canonicalJson() const
{
  NativeJson value{
    {"layers", layers}, {"hidden", hidden}, {"vocab", vocab},
    {"weight_bytes", weightBytes}, {"embedding_bytes", embeddingBytes},
    {"kv_bytes_per_token", kvBytesPerToken},
    {"activation_bytes", activationBytes}, {"workspace_bytes", workspaceBytes},
    {"transient_bytes", transientBytes}};
  if (kvBytesAtRefContext || refContextTokens) {
    value["kv_bytes_at_ref_context"] = kvBytesAtRefContext;
    value["ref_context_tokens"] = refContextTokens;
  }
  return value;
}

QwenLayerResourceProfile
QwenLayerResourceProfile::parse(const NativeJson& value)
{
  if (!value.is_object())
    throw std::invalid_argument("layer resource profile must be an object");
  static const std::set<std::string> allowed{
    "layers", "hidden", "vocab", "weight_bytes", "embedding_bytes",
    "kv_bytes_per_token", "kv_bytes_at_ref_context", "ref_context_tokens",
    "activation_bytes", "workspace_bytes", "transient_bytes"};
  for (auto field = value.begin(); field != value.end(); ++field)
    if (!allowed.count(field.key()))
      throw std::invalid_argument("layer resource profile has an unknown field: " + field.key());
  const auto unsignedField = [&](const char* name, bool required,
                                 std::uint64_t fallback = 0) -> std::uint64_t {
    const auto found = value.find(name);
    if (found == value.end()) {
      if (required) throw std::invalid_argument(
        std::string("layer resource profile is missing field: ") + name);
      return fallback;
    }
    if (!found->is_number_unsigned())
      throw std::invalid_argument(std::string("layer resource profile field is invalid: ") + name);
    return found->get<std::uint64_t>();
  };
  QwenLayerResourceProfile result;
  result.layers = unsignedField("layers", true);
  result.hidden = unsignedField("hidden", true);
  result.vocab = unsignedField("vocab", true);
  result.weightBytes = unsignedField("weight_bytes", true);
  result.embeddingBytes = unsignedField("embedding_bytes", true);
  result.activationBytes = unsignedField("activation_bytes", true);
  result.workspaceBytes = unsignedField("workspace_bytes", true);
  result.transientBytes = unsignedField("transient_bytes", true);
  result.kvBytesPerToken = unsignedField("kv_bytes_per_token", false);
  result.kvBytesAtRefContext = unsignedField("kv_bytes_at_ref_context", false);
  result.refContextTokens = unsignedField("ref_context_tokens", false);
  if (result.layers == 0 || result.hidden == 0 || result.vocab == 0 ||
      result.weightBytes < result.layers || result.weightBytes == 0)
    throw std::invalid_argument("layer resource profile bounds are invalid");
  const bool perToken = result.kvBytesPerToken != 0;
  const bool atReference = result.kvBytesAtRefContext != 0 && result.refContextTokens != 0;
  if (!perToken && !atReference)
    throw std::invalid_argument(
      "layer resource profile requires kv_bytes_per_token or kv_bytes_at_ref_context");
  if ((result.kvBytesAtRefContext != 0) != (result.refContextTokens != 0))
    throw std::invalid_argument("layer resource profile reference context is incomplete");
  return result;
}

NativeJointLayerResourceProfile
QwenLayerResourceProfile::toJointProfile() const
{
  if (layers == 0 || hidden == 0 || weightBytes < layers)
    throw std::invalid_argument("layer resource profile cannot be priced");
  NativeJointLayerResourceProfile result;
  result.totalLayers = layers;
  result.weightBytesPerLayer = weightBytes / layers;
  result.kvBytesPerTokenFullModel = kvBytesPerToken != 0
    ? kvBytesPerToken
    : kvBytesAtRefContext / refContextTokens;
  if (result.kvBytesPerTokenFullModel == 0)
    throw std::invalid_argument("layer resource profile KV bytes per token is zero");
  result.activationBytesPerLayer = activationBytes / layers;
  result.workspaceBytesPerLayer = workspaceBytes / layers;
  result.transientBytesPerLayer = transientBytes / layers;
  result.embeddingBytes = embeddingBytes;
  result.headBytes = 0;
  result.fixedBytes = 0;
  result.perStageOverheadBytes = 0;
  result.hiddenBytes = hidden * sizeof(float);
  result.assemblyHeadroomFactor = 1.10;
  return result;
}

NativeStrategyIdentity
nativeAdaptiveQwenSplitIdentity(const QwenLayerResourceProfile& profile,
                                const std::string& sourceDigest,
                                const std::string& modelFamily = "qwen")
{
  NativeJson configuration{
    {"profile", profile.canonicalJson()}, {"source_digest", sourceDigest}};
  if (modelFamily != "qwen") {
    configuration["model_family"] = modelFamily;
  }
  return {"native-" + modelFamily + "-adaptive-split", "1",
          nativePlanningDigest(nativeCanonicalJson(configuration))};
}

NativeAdaptiveQwenSplitStrategy::NativeAdaptiveQwenSplitStrategy(
  QwenLayerResourceProfile profile, std::string sourceDigest,
  std::shared_ptr<const CooperativeModelSplitStrategy> wholeModelFallback,
  Materializer materializer, std::string modelFamily)
  : m_profile(std::move(profile)), m_sourceDigest(std::move(sourceDigest)),
    m_modelFamily(std::move(modelFamily)),
    m_fallback(std::move(wholeModelFallback)), m_materializer(std::move(materializer))
{
  if (m_modelFamily != "qwen" && m_modelFamily != "llama")
    throw std::invalid_argument("adaptive transformer splitter model family is unsupported");
  if (m_profile.layers == 0 || m_profile.hidden == 0 || m_profile.weightBytes == 0 ||
      m_sourceDigest.empty() || !m_fallback || !m_materializer)
    throw std::invalid_argument("adaptive transformer splitter is incomplete");
  m_profile.toJointProfile();
}

NativeStrategyIdentity
NativeAdaptiveQwenSplitStrategy::identity() const
{
  return nativeAdaptiveQwenSplitIdentity(m_profile, m_sourceDigest, m_modelFamily);
}

std::vector<NativeSplitCandidate>
NativeAdaptiveQwenSplitStrategy::enumerate(
  const NativeModelDescriptor& model, const NativeGraphSnapshot& graph,
  const NativeCandidateBudget& budget, const ExtensionControl& control) const
{
  control.requireActive();
  auto candidates = m_fallback->enumerate(model, graph, budget, control);
  const auto owner = identity();
  for (auto& candidate : candidates) {
    candidate.splitter = owner;
    candidate.candidateDigest = candidate.computedDigest();
    candidate.validate(graph);
  }
  control.requireActive();
  return candidates;
}

std::optional<NativeDynamicLayoutResult>
NativeAdaptiveQwenSplitStrategy::materializeLayout(
  const NativeJson& layout, const NativeRequestControl& control) const
{
  control.requireActive();
  std::string cacheKey;
  if (layout.is_object() && layout.contains("stage_layers") &&
      layout.contains("tensor_degrees") && layout.contains("rank_weights")) {
    cacheKey = nativeCanonicalJson(NativeJson{
      {"stage_layers", layout.at("stage_layers")},
      {"tensor_degrees", layout.at("tensor_degrees")},
      {"rank_weights", layout.at("rank_weights")}});
  }
  if (!cacheKey.empty()) {
    std::lock_guard<std::mutex> lock(m_cacheMutex);
    const auto found = m_layoutCache.find(cacheKey);
    if (found != m_layoutCache.end())
      return found->second;
  }
  auto result = m_materializer(layout, control);
  if (result && !cacheKey.empty()) {
    std::lock_guard<std::mutex> lock(m_cacheMutex);
    if (m_layoutCache.size() >= 32)
      m_layoutCache.clear();
    m_layoutCache.emplace(cacheKey, *result);
  }
  return result;
}

} // namespace ndnsf::di::qwen
