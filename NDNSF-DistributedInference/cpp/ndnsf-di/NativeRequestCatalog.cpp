#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestCatalog.hpp"

#include "NDNSF-DistributedInference/cpp/adapters/onnx/automatic-onnx-catalog.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/native-onnx-rank-transfers.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeSourcePartitionStrategy.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-gguf-folder.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-gguf-folder-catalog.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/prepared-onnx-metadata.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/automatic-onnx-split.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/native-onnx-source-transform.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/RuntimeTiming.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-catalog.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-gguf-catalog.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-kernel-admission.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/NativeQwenPlanner.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/native-qwen-tensor-split.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/wan/wan-preparation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeSelectionJsonValues.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/FixedAssignmentWork.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativePhaseTiming.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-state-role-mapping.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-step-template-json.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-manifest.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-source-transform.hpp"

#include <onnx/onnx_pb.h>

#include <algorithm>
#include <cfenv>
#include <cstring>
#include <limits>
#include <locale>
#include <mutex>
#include <set>
#include <string_view>

namespace ndnsf::di {

bool
NativeRequestCatalog::isLocalGgufSplitter(std::string_view kind)
{
  return kind == LOCAL_GGUF_SPLITTER || kind == GGUF_FOLDER_SPLITTER;
}

bool
NativeRequestCatalog::usesLocalGguf(const NativeJson& configuration)
{
  const auto splitter = configuration.find("splitter");
  if (splitter == configuration.end() || !splitter->is_object())
    return false;
  const auto kind = splitter->value("kind", NativeJson{});
  return kind.is_string() && isLocalGgufSplitter(kind.get_ref<const std::string&>());
}

namespace {
enum class CatalogRoute { QWEN, LLAMA, ONNX_SOURCE, AUTOMATIC, DEEPSEEK_V41 };

qwen::NativeQwenLayerSplit
transformerLayerSplit(const NativeJson& layout, const std::string& family)
{
  using RankArtifacts = std::map<std::string, std::vector<std::string>>;
  if (layout.contains("tensor_equal_alignment") &&
      !layout.at("tensor_equal_alignment").is_boolean())
    throw std::invalid_argument("tensor_equal_alignment must be a boolean");
  return qwen::NativeQwenLayerSplit(
    layout.at("layer_ranges").get<std::vector<qwen::NativeQwenLayerSplit::LayerRange>>(),
    layout.at("artifact_digests_by_role").get<std::map<std::string, std::string>>(),
    layout.at("weight_bytes_by_role").get<std::map<std::string, std::uint64_t>>(),
    layout.at("roles").get<std::vector<std::string>>(),
    layout.at("tensor_degrees").get<std::vector<std::uint64_t>>(),
    layout.value("input_ingress_role", std::string{}),
    layout.value("result_egress_role", std::string{}), family,
    layout.value("rank_artifact_digests_by_role", RankArtifacts{}),
    layout.value("tensor_equal_alignment", false));
}

bool
hasTensorRanks(const NativeJson& layout)
{
  const auto& degrees = layout.at("tensor_degrees");
  return std::any_of(degrees.begin(), degrees.end(),
    [] (const auto& degree) { return degree.template get<std::uint64_t>() > 1; });
}

qwen::QwenTpProjection
tensorProjection(const NativeJson& layout)
{
  const auto mode = layout.value("tensor_projection", std::string{"partial-sum"});
  if (mode == "partial-sum") return qwen::QwenTpProjection::PARTIAL_SUM;
  if (mode == "full-k") return qwen::QwenTpProjection::FULL_K;
  if (mode == "full-k-local-output") return qwen::QwenTpProjection::FULL_K_LOCAL_OUTPUT;
  throw std::invalid_argument("unsupported tensor projection mode");
}

std::map<std::string, std::vector<std::uint64_t>>
tensorRankWeights(const NativeJson& layout, bool sourceBound)
{
  const auto weights = layout.find("tensor_rank_weights_by_role");
  if (weights == layout.end())
    return {};
  if (!sourceBound || !weights->is_object() || weights->empty())
    throw std::invalid_argument("tensor rank weights require a source-bound sharded Qwen plan");
  std::map<std::string, std::vector<std::uint64_t>> result;
  for (const auto& stage : weights->items()) {
    if (!stage.value().is_array() || stage.value().empty())
      throw std::invalid_argument("tensor rank weights require a nonempty array per stage");
    auto& values = result[stage.key()];
    for (const auto& weight : stage.value()) {
      if (!weight.is_number_integer() || weight < 1 ||
          weight > std::numeric_limits<std::int32_t>::max())
        throw std::invalid_argument("tensor rank weights must be bounded positive integers");
      values.push_back(weight.get<std::uint64_t>());
    }
  }
  return result;
}

class PreparedGgufPipelineSplit final : public CooperativeModelSplitStrategy
{
public:
  explicit PreparedGgufPipelineSplit(NativeSplitCandidate candidate)
    : m_candidate(std::move(candidate))
  {
  }

  NativeStrategyIdentity identity() const override { return m_candidate.splitter; }

  std::vector<NativeSplitCandidate>
  enumerate(const NativeModelDescriptor& model, const NativeGraphSnapshot& graph,
            const NativeCandidateBudget& budget) const
  {
    budget.validate();
    if (model.canonicalJson() != m_candidate.model.canonicalJson() ||
        graph.graphDigest != m_candidate.graphDigest)
      throw std::invalid_argument("DI_GGUF_PIPELINE_CATALOG_CANDIDATE_MISMATCH");
    m_candidate.validate(graph);
    return {m_candidate};
  }

  std::vector<NativeSplitCandidate>
  enumerate(const NativeModelDescriptor& model, const NativeGraphSnapshot& graph,
            const NativeCandidateBudget& budget, const ExtensionControl& control) const override
  {
    control.requireActive();
    auto result = enumerate(model, graph, budget);
    control.requireActive();
    return result;
  }

private:
  NativeSplitCandidate m_candidate;
};

std::map<std::string, NativeRoleResourceRequirement>
resourceProfilesFromCatalog(const NativeJson& split, const std::vector<std::string>& roles,
                            const std::vector<std::string>& allowedBackends);

std::uint64_t
scaleUp(std::uint64_t value, std::uint64_t num, std::uint64_t den);

NativeRoleResourceRequirement
ggufStageResources(NativeRoleResourceRequirement resources, std::uint64_t span,
                   std::uint64_t layers)
{
  if (resources.weightBytes)
    resources.weightBytes = scaleUp(*resources.weightBytes, span, layers);
  return resources;
}

/** Adaptive whole-model GGUF folder splitter supporting SINGLE and dynamic PP-2. */
class AdaptiveGgufFolderSplitStrategy final : public CooperativeModelSplitStrategy
{
public:
  AdaptiveGgufFolderSplitStrategy(NativeJson rootConfig,
                                  NativeModelDescriptor descriptor,
                                  NativeSplitCandidate wholeCandidate,
                                  std::vector<NativeSelectionRoleV3> wholeRoles,
                                  qwen::QwenLayerResourceProfile profile,
                                  std::string recipeDigest,
                                  std::uint64_t totalLayers,
                                  std::uint64_t maxSourceBytes)
    : m_rootConfig(std::move(rootConfig))
    , m_descriptor(std::move(descriptor))
    , m_wholeCandidate(std::move(wholeCandidate))
    , m_wholeRoles(std::move(wholeRoles))
    , m_profile(std::move(profile))
    , m_recipeDigest(std::move(recipeDigest))
    , m_totalLayers(totalLayers)
    , m_maxSourceBytes(maxSourceBytes)
  {
    const NativeJson configJson{
      {"graph_digest", m_wholeCandidate.graphDigest},
      {"source_digest", m_descriptor.contentDigest},
      {"recipe_digest", m_recipeDigest},
      {"profile", m_profile.canonicalJson()}};
    m_identity = {"native-gguf-folder-adaptive-split", "1",
                  nativePlanningDigest(nativeCanonicalJson(configJson))};
    m_wholeCandidate.splitter = m_identity;
    m_wholeCandidate.candidateDigest = m_wholeCandidate.computedDigest();
  }

  NativeStrategyIdentity
  identity() const override
  {
    return m_identity;
  }

  std::vector<NativeSplitCandidate>
  enumerate(const NativeModelDescriptor& model, const NativeGraphSnapshot& graph,
            const NativeCandidateBudget& budget, const ExtensionControl& control) const override
  {
    control.requireActive();
    budget.validate();
    if (model.canonicalJson() != m_wholeCandidate.model.canonicalJson() ||
        graph.graphDigest != m_wholeCandidate.graphDigest)
      throw std::invalid_argument("DI_GGUF_PIPELINE_CATALOG_CANDIDATE_MISMATCH");
    m_wholeCandidate.validate(graph);
    control.requireActive();
    return {m_wholeCandidate};
  }

  std::optional<NativeDynamicLayoutResult>
  materializeLayout(const NativeJson& layout, const NativeRequestControl& control) const
  {
    control.requireActive();
    if (!layout.is_object() ||
        layout.value("schema", std::string{}) != "ndnsf-di-joint-layout-v1") {
      return std::nullopt;
    }
    const auto stageLayers = layout.find("stage_layers");
    const auto degrees = layout.find("tensor_degrees");
    if (stageLayers == layout.end() || !stageLayers->is_array() ||
        stageLayers->empty() || stageLayers->size() > 2 ||
        degrees == layout.end() || !degrees->is_array() ||
        degrees->size() != stageLayers->size()) {
      return std::nullopt;
    }
    const auto unsignedValue = [] (const NativeJson& value) -> std::optional<std::uint64_t> {
      if (value.is_number_unsigned()) return value.get<std::uint64_t>();
      if (value.is_number_integer() && value.get<std::int64_t>() >= 0)
        return static_cast<std::uint64_t>(value.get<std::int64_t>());
      return std::nullopt;
    };
    std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
    std::uint64_t expectedBegin = 0;
    for (std::size_t i = 0; i < stageLayers->size(); ++i) {
      const auto& range = stageLayers->at(i);
      const auto degree = unsignedValue(degrees->at(i));
      if (!range.is_array() || range.size() != 2 || !degree || *degree != 1)
        return std::nullopt;
      const auto begin = unsignedValue(range.at(0));
      const auto finish = unsignedValue(range.at(1));
      if (!begin || !finish || *begin != expectedBegin || *finish <= *begin ||
          *finish > m_totalLayers)
        return std::nullopt;
      ranges.emplace_back(*begin, *finish);
      expectedBegin = *finish;
    }
    if (expectedBegin != m_totalLayers)
      return std::nullopt;

    const auto cacheKey = nativeCanonicalJson(NativeJson{
      {"stage_layers", *stageLayers}, {"tensor_degrees", *degrees}});
    {
      std::lock_guard<std::mutex> lock(m_cacheMutex);
      const auto found = m_cache.find(cacheKey);
      if (found != m_cache.end())
        return found->second;
    }

    std::optional<NativeDynamicLayoutResult> result;
    if (ranges.size() == 1) {
      result = NativeDynamicLayoutResult{m_wholeCandidate, m_wholeRoles};
    }
    else {
      const auto& split = m_rootConfig.at("splitter");
      const auto baseRole = split.at("roles").at(0).get<std::string>();
      const auto slash = baseRole.rfind('/');
      const std::string stage0 = slash == std::string::npos
        ? baseRole + "/0"
        : baseRole.substr(0, slash + 1) + "0";
      const std::string stage1 = slash == std::string::npos
        ? baseRole + "/1"
        : baseRole.substr(0, slash + 1) + "1";
      const std::vector<std::string> stageRoles{stage0, stage1};
      const auto baseResourceJson = split.at("resources_by_role").at(baseRole);
      const auto baseResources = resourceProfilesFromCatalog(
        split, {baseRole}, m_descriptor.adapter.backends).at(baseRole);
      const std::uint64_t cut = ranges[0].second;
      NativeJson stageRoot = m_rootConfig;
      auto& stageSplit = stageRoot.at("splitter");
      stageSplit.erase("adaptive");
      stageSplit.erase("layer_resource_profile");
      stageSplit["roles"] = stageRoles;
      stageSplit["cuts"] = NativeJson::array({cut});
      NativeJson resourcesJson = NativeJson::object();
      std::map<std::string, NativeRoleResourceRequirement> stageResourceMap;
      for (std::size_t i = 0; i < 2; ++i) {
        const std::uint64_t span = ranges[i].second - ranges[i].first;
        auto req = ggufStageResources(baseResources, span, m_totalLayers);
        auto reqJson = baseResourceJson;
        if (reqJson.is_object() && reqJson.contains("weight_bytes") &&
            req.weightBytes && *req.weightBytes > 0)
          reqJson["weight_bytes"] = *req.weightBytes;
        resourcesJson[stageRoles[i]] = std::move(reqJson);
        stageResourceMap.emplace(stageRoles[i], std::move(req));
      }
      stageSplit["resources_by_role"] = std::move(resourcesJson);
      auto& stageRecipe = stageRoot.at("recipe");
      const auto wholeAbi = stageRecipe.at("backend_abi").get<std::string>();
      if (wholeAbi == GGUF_FOLDER_WHOLE_ABI)
        stageRecipe["backend_abi"] = GGUF_FOLDER_RANGE_ABI;
      else if (wholeAbi == GGUF_STRATA_WHOLE_ABI)
        stageRecipe["backend_abi"] = GGUF_STRATA_RANGE_ABI;
      else
        return std::nullopt;
      try {
        const NativeAssemblyControl stageControl{
          control.deadline, control.cancelled, m_maxSourceBytes, m_maxSourceBytes};
        auto built = buildNativeGgufFolderCatalog(
          stageRoot, m_descriptor, std::move(stageResourceMap), stageControl, nullptr);
        built.candidate.splitter = m_identity;
        built.candidate.candidateDigest = built.candidate.computedDigest();
        result = NativeDynamicLayoutResult{std::move(built.candidate), std::move(built.roles)};
      }
      catch (const std::exception&) {
        return std::nullopt;
      }
    }

    if (result) {
      std::lock_guard<std::mutex> lock(m_cacheMutex);
      if (m_cache.size() >= 32)
        m_cache.clear();
      m_cache.emplace(cacheKey, *result);
    }
    return result;
  }

private:
  NativeJson m_rootConfig;
  NativeModelDescriptor m_descriptor;
  NativeSplitCandidate m_wholeCandidate;
  std::vector<NativeSelectionRoleV3> m_wholeRoles;
  qwen::QwenLayerResourceProfile m_profile;
  std::string m_recipeDigest;
  std::uint64_t m_totalLayers = 0;
  std::uint64_t m_maxSourceBytes = 0;
  NativeStrategyIdentity m_identity;
  mutable std::mutex m_cacheMutex;
  mutable std::map<std::string, NativeDynamicLayoutResult> m_cache;
};

CatalogRoute
parseCatalogRoute(std::string_view kind)
{
  if (kind == "QWEN") return CatalogRoute::QWEN;
  if (kind == "LLAMA") return CatalogRoute::LLAMA;
  if (kind == "YOLO")
    throw std::runtime_error(
      "DI_NATIVE_LEGACY_YOLO_SPLITTER_RETIRED: kind=YOLO is retired; "
      "use splitter.kind=ONNX_SOURCE");
  if (kind == "ONNX_SOURCE") return CatalogRoute::ONNX_SOURCE;
  if (kind == "AUTOMATIC") return CatalogRoute::AUTOMATIC;
  if (kind == "DEEPSEEK_V41") return CatalogRoute::DEEPSEEK_V41;
  throw std::invalid_argument("unsupported native request splitter");
}

std::map<std::string, NativeRoleResourceRequirement>
resourceProfilesFromCatalog(const NativeJson& split, const std::vector<std::string>& roles,
                            const std::vector<std::string>& allowedBackends)
{
  const auto profiles = split.find("resources_by_role");
  if (roles.empty() || std::set<std::string>(roles.begin(), roles.end()).size() != roles.size() ||
      profiles == split.end() || !profiles->is_object() || profiles->size() != roles.size())
    throw std::invalid_argument("native transformer requires explicit per-role resource profiles");
  std::map<std::string, NativeRoleResourceRequirement> result;
  for (const auto& role : roles) {
    if (role.empty()) throw std::invalid_argument("native role resource identity is empty");
    const auto entry = profiles->find(role);
    if (entry == profiles->end())
      throw std::invalid_argument("native role resource profile is missing");
    NativeRoleResourceRequirement profile =
      nativeRoleResourceRequirementFromJson(*entry, "native", allowedBackends);
    // The placement/validation path still consumes the legacy five-budget peak
    // and does not understand host-module or collective buffers yet. Admitting
    // such a profile here would under-report device memory, so the normal
    // entry rejects it until those consumers are extended.
    if (profile.hostModuleBytes || profile.collectiveBytes)
      throw std::invalid_argument("extended role resource budgets are not admitted by the "
                                  "placement path yet");
    result.emplace(role, std::move(profile));
  }
  return result;
}


std::uint64_t
scaleUp(std::uint64_t value, std::uint64_t num, std::uint64_t den)
{
  if (value == 0 || num >= den)
    return value;
  if (num && value % den > (UINT64_MAX - (den - 1)) / num)
    throw std::overflow_error("role resource scaling exceeds uint64");
  return (value / den) * num + ((value % den) * num + (den - 1)) / den;
}

/** Price contiguous stages without reparsing graph metadata for every cut.
 * Charge a shared initializer once per stage containing at least one user. */
class PipelineWeights
{
public:
  PipelineWeights(std::uint64_t layers, const NativeCanonicalRolePreparer::NodeMap& groups,
                  const NativeOnnxGraphInspection& inspection, const NativeAssemblyControl& control,
                  const qwen::QwenTpShape* shape)
  {
    if (!layers || layers > 4096)
      throw std::invalid_argument("invalid pipeline layer count");
    m_prefix.resize(layers + 1);
    std::map<std::uint64_t, std::uint64_t> owner;
    const auto add = [&] (const std::string& group, std::uint64_t layer) {
      for (const auto node : groups.at(group))
        if (!owner.emplace(node, layer).second)
          throw std::invalid_argument("overlapping pipeline node groups");
    };
    add("embedding", 0);
    add("final-norm-head", layers - 1);
    for (std::uint64_t i = 0; i < layers; ++i)
      add(std::string(i < 10 ? "layer-0" : "layer-") + std::to_string(i), i);
    const auto metadata = nativeParseJson(inspection.graphMetadataJson);
    const auto& tensors = metadata.at("tensors");
    // The logical hidden edge may carry multiple residual activations.
    // Count sequence tensors crossing each decoder cut before ranking it.
    m_boundary.resize(layers);
    for (const auto& row : metadata.at("tensorProducers").items()) {
      control.requireActive();
      const auto& consumers = metadata.at("tensorConsumers");
      const auto found = consumers.find(row.key());
      if (found == consumers.end() || !tensors.contains(row.key()))
        continue;
      const auto first = owner.at(row.value().get<std::uint64_t>());
      auto last = first;
      for (const auto& node : *found)
        last = std::max(last, owner.at(node.get<std::uint64_t>()));
      if (first >= last) continue;
      const auto& tensor = tensors.at(row.key());
      const auto& shape = tensor.at("shape");
      if (shape.size() != 3 ||
          (shape[0] != "batch" && shape[0] != "batch_size" && shape[0] != 1) ||
          (shape[1] != "sequence" && shape[1] != "sequence_length") ||
          !shape[2].is_number_integer() || shape[2].get<std::int64_t>() <= 0)
        continue;
      const auto type = tensorElementTypeFromName(tensor.at("dtype").get<std::string>());
      const auto bytes = tensorStorageByteSize(type, {shape[2].get<std::int64_t>()});
      for (auto cut = first + 1; cut <= last; ++cut) {
        if (bytes > UINT64_MAX - m_boundary[cut])
          throw std::overflow_error("pipeline cut bytes exceed uint64");
        m_boundary[cut] += bytes;
      }
    }
    std::uint64_t total = 0;
    for (const auto& [name, users] : inspection.initializerConsumers) {
      control.requireActive();
      if (users.empty()) continue;
      const auto& size = tensors.at(name).at("sizeBytes");
      if (!size.is_number_unsigned() || size.get<std::uint64_t>() > UINT64_MAX - total)
        throw std::invalid_argument("invalid pipeline initializer size");
      const auto bytes = size.get<std::uint64_t>();
      total += bytes;
      std::set<std::uint64_t> used;
      for (auto node : users)
        used.insert(owner.at(node));
      if (used.size() == 1)
        m_prefix[*used.begin() + 1] += bytes;
      else
        m_shared[std::move(used)] += bytes;
    }
    for (std::size_t i = 1; i < m_prefix.size(); ++i)
      m_prefix[i] += m_prefix[i - 1];
    if (shape) {
      // Only the packed projections and their scales shrink. Shared tables,
      // norms and other initializers remain in the stage total on every rank.
      const qwen::QwenTpRankRange whole{0, shape->kvHeads, 0, shape->ffn,
                                        0, shape->linear.keyHeads};
      m_sliced.resize(layers + 1);
      for (const auto& layer : qwen::planQwenTensorSlices(*shape, whole, 0, layers)) {
        control.requireActive();
        auto& sums = m_sliced[layer.layer + 1];
        sums = m_sliced[layer.layer];
        for (const auto& slice : layer.initializers) {
          auto& group = slice.name.find(".attn.") == std::string::npos ? sums.ffn :
                        layer.linear ? sums.linear : sums.kv;
          for (const auto* suffix : {"_Q4", "_scales"}) {
            const auto name = slice.name + suffix;
            const auto& users = inspection.initializerConsumers.at(name);
            if (!users.empty() && std::all_of(users.begin(), users.end(),
                [&](auto node) { return owner.at(node) == layer.layer; }))
              group += tensors.at(name).at("sizeBytes").get<std::uint64_t>();
          }
        }
      }
    }
  }

  const std::vector<std::uint64_t>&
  boundaryBytes() const
  {
    return m_boundary;
  }

  std::uint64_t
  bytes(std::uint64_t begin, std::uint64_t end) const
  {
    if (begin >= end || end >= m_prefix.size())
      throw std::invalid_argument("invalid pipeline stage interval");
    auto result = m_prefix[end] - m_prefix[begin];
    for (const auto& [users, size] : m_shared) {
      const auto first = users.lower_bound(begin);
      if (first != users.end() && *first < end)
        result += size;
    }
    return result;
  }

  /** All units of the stage advertise the largest resolved rank requirement. */
  std::uint64_t
  rankBytes(const qwen::QwenTpShape& shape, std::uint64_t begin, std::uint64_t end,
            const std::vector<qwen::QwenTpRankRange>& ranges) const
  {
    const auto stage = bytes(begin, end);
    if (m_sliced.empty()) return stage;
    const auto kv = m_sliced[end].kv - m_sliced[begin].kv;
    const auto linear = m_sliced[end].linear - m_sliced[begin].linear;
    const auto ffn = m_sliced[end].ffn - m_sliced[begin].ffn;
    const auto fixed = stage - kv - linear - ffn;
    std::uint64_t largest = 0;
    for (const auto& r : ranges) {
      auto rank = fixed + nativeFfnSliceBytes(ffn, shape.ffn, r.ffnEnd - r.ffnBegin);
      if (kv)
        rank += nativeFfnSliceBytes(kv, shape.kvHeads, r.kvEnd - r.kvBegin);
      if (linear)
        rank += nativeFfnSliceBytes(linear, shape.linear.keyHeads, r.linearEnd - r.linearBegin);
      largest = std::max(largest, rank);
    }
    return largest;
  }

  std::pair<NativeRoleResourceRequirement, std::uint64_t>
  requirement(NativeRoleResourceRequirement base, std::uint64_t begin, std::uint64_t end) const
  {
    const auto consumed = bytes(begin, end);
    if (!base.weightBytes || consumed > *base.weightBytes)
      throw std::invalid_argument("pipeline stage exceeds source weight budget");
    const auto layers = m_prefix.size() - 1;
    if (end - begin < layers) {
      base.weightBytes = std::max<std::uint64_t>(1, consumed);
      if (base.kvBytes)
        base.kvBytes = scaleUp(*base.kvBytes, end - begin, layers);
    }
    return {std::move(base), consumed};
  }

  void
  apply(const NativeJson& layout,
        std::map<std::string, NativeRoleResourceRequirement>& resources) const
  {
    const auto& roles = layout.at("roles");
    const auto& ranges = layout.at("layer_ranges");
    if (roles.size() < 2 || hasTensorRanks(layout) || roles.size() != ranges.size() ||
        ranges.back().at(1) != m_prefix.size() - 1)
      throw std::invalid_argument("whole-model resources require a pipeline layout");
    const auto base = resources.at(roles.front().get<std::string>());
    for (std::size_t i = 0; i < roles.size(); ++i) {
      auto& stage = resources.at(roles.at(i).get<std::string>());
      if (stage.canonicalJson() != base.canonicalJson())
        throw std::invalid_argument("whole-model pipeline budgets disagree");
      stage = requirement(base, ranges.at(i).at(0), ranges.at(i).at(1)).first;
    }
  }

private:
  struct ProjectionBytes
  {
    std::uint64_t kv = 0;
    std::uint64_t linear = 0;
    std::uint64_t ffn = 0;
  };

  std::vector<ProjectionBytes> m_sliced;
  std::vector<std::uint64_t> m_boundary;
  std::vector<std::uint64_t> m_prefix;
  std::map<std::set<std::uint64_t>, std::uint64_t> m_shared;
};

void
buildNativeSourceBlockEntries(NativeSourcePartitionProfile& profile,
                              const NativeJson& attention,
                              const NativeOnnxGraphInspection& inspection,
                              const NativeGraphSnapshot& snapshot, const NativeJson& metadata,
                              const onnx::ModelProto& original,
                              const NativeAssemblyControl& control)
{
  const auto& order = snapshot.topologicalOrder;
  const auto& graph = original.graph();
  const auto ordinal = [&] (const std::string& id) -> std::uint64_t {
    const auto found = inspection.canonicalNodeIndices.find(id);
    if (found == inspection.canonicalNodeIndices.end() ||
        found->second >= static_cast<std::uint64_t>(graph.node_size()) ||
        order.at(found->second) != id)
      throw std::invalid_argument("source block anchor is not a canonical node: " + id);
    return found->second;
  };
  const auto first = ordinal(profile.boundaryNode);
  const auto last = ordinal(profile.suffixNode);
  if (first == 0 || first >= last || attention.size() != 2 * profile.ffnWindows.size())
    throw std::invalid_argument("source block program requires two ordered attentions per FFN");
  const auto& tensors = metadata.at("tensors");
  const auto& uses = inspection.initializerConsumers;
  const auto region = [&] (std::uint64_t begin, std::uint64_t end) {
    if (begin >= end || end > order.size())
      throw std::invalid_argument("source block window has invalid bounds");
    NativeSourceBlockEntry result;
    result.recipe.sourceNodes.assign(order.begin() + begin, order.begin() + end);
    std::set<std::uint64_t> indices;
    for (auto i = begin; i < end; ++i) indices.insert(i);
    const auto frontier = inspectNativeSourceBoundary(snapshot, metadata, indices, {},
                                                      control.requireActive);
    const auto append = [&] (const auto& ports, auto& destination) {
      for (const auto& [name, port] : ports) {
        const auto& shape = port.shape;
        const auto bytes = tensors.at(name).at("sizeBytes");
        if (port.dtype != "float32" || !bytes.is_number_unsigned() || shape.empty() ||
            std::any_of(shape.begin(), shape.end(), [] (const auto& dim) {
              const auto* size = std::get_if<std::int64_t>(&dim);
              return size == nullptr || *size <= 0;
            }))
          throw std::invalid_argument("source block frontier requires exact FP32 shapes: " + name);
        destination.push_back({name, port.dtype, shape, bytes.template get<std::uint64_t>()});
      }
    };
    append(frontier.inputs, result.inputs);
    append(frontier.outputs, result.outputs);
    for (const auto& [name, consumers] : uses) {
      control.requireActive();
      if (std::none_of(consumers.begin(), consumers.end(), [&] (auto node) {
            return node >= begin && node < end;
          }))
        continue;
      const auto bytes = tensors.at(name).at("sizeBytes").get<std::uint64_t>();
      if (bytes > std::numeric_limits<std::uint64_t>::max() - result.initializerBytes)
        throw std::overflow_error("source block initializer memory exceeds uint64");
      result.initializerBytes += bytes;
    }
    return result;
  };
  auto cursor = first;
  const auto plainUntil = [&] (std::uint64_t end) {
    if (end < cursor)
      throw std::invalid_argument("source block declarations overlap or are out of order");
    if (cursor == end) return;
    // Each selected projection must be admitted through a named TP region.
    for (auto i = cursor; i < end; ++i) {
      const auto& node = graph.node(static_cast<int>(i));
      if (node.op_type() == "MatMul" || node.op_type() == "MatMulNBits" ||
          node.op_type() == "Gemm" || node.op_type() == "Attention" ||
          node.op_type() == "MultiHeadAttention")
        throw std::invalid_argument("unassigned projection in the source block window");
    }
    auto plain = region(cursor, end);
    plain.recipe.transform.kind = "attention-source-component";
    plain.recipe.transform.node = order.at(cursor);
    profile.blockEntries.push_back(std::move(plain));
    cursor = end;
  };
  for (std::size_t block = 0; block < profile.ffnWindows.size(); ++block) {
    control.requireActive();
    for (std::size_t branch = 0; branch < 2; ++branch) {
      const auto& entry = attention.at(2 * block + branch);
      if (!entry.is_object() || entry.size() != 7 ||
          entry.at("kind") != (branch == 0 ? "self" : "cross"))
        throw std::invalid_argument("source block requires ordered self and cross attention");
      const auto anchor = [&] (const auto* key) {
        return ordinal(entry.at(key).template get<std::string>());
      };
      const auto q = anchor("q"), k = anchor("k"), v = anchor("v");
      const auto qMean = anchor("q_stat"), kMean = anchor("k_stat"), o = anchor("out");
      if (!(q < k && k < v && v + 1 < qMean && qMean + 6 == kMean && kMean + 5 < o))
        throw std::invalid_argument("source attention anchors are not in canonical order");
      const auto& qNode = graph.node(static_cast<int>(q));
      const auto& kNode = graph.node(static_cast<int>(k));
      const auto& vNode = graph.node(static_cast<int>(v));
      const auto& oNode = graph.node(static_cast<int>(o));
      const auto qDims = inspectNativeOnnxLinearProjection(original, qNode);
      const auto kDims = inspectNativeOnnxLinearProjection(original, kNode);
      const auto vDims = inspectNativeOnnxLinearProjection(original, vNode);
      const auto oDims = inspectNativeOnnxLinearProjection(original, oNode);
      if (qDims.n != kDims.n || qDims.n != vDims.n || qDims.n != oDims.k ||
          (qNode.input(0) == kNode.input(0)) != (branch == 0) ||
          kNode.input(0) != vNode.input(0))
        throw std::invalid_argument("source attention projections do not share their declared geometry");
      plainUntil(q);
      auto projections = region(q, qMean - 1);
      auto qNorm = region(qMean - 1, kMean - 1);
      auto kNorm = region(kMean - 1, kMean + 5);
      auto tail = region(kMean + 5, o + 1);
      if (projections.outputs.size() != 3 || qNorm.inputs.size() != 1 ||
          qNorm.outputs.size() != 1 || kNorm.inputs.size() != 1 || kNorm.outputs.size() != 1 ||
          tail.outputs.size() != 1 || tail.outputs.front().name != oNode.output(0))
        throw std::invalid_argument("source attention window has unexpected original ports");
      const auto& qInput = qNorm.inputs.front().name;
      const auto& kInput = kNorm.inputs.front().name;
      const auto& qOutput = qNorm.outputs.front().name;
      const auto& kOutput = kNorm.outputs.front().name;
      const auto vInput = std::find_if(projections.outputs.begin(), projections.outputs.end(),
        [&] (const auto& port) { return port.name != qInput && port.name != kInput; });
      std::vector<std::int64_t> geometry;
      for (auto i = kMean + 5; i < o; ++i) {
        const auto& node = graph.node(static_cast<int>(i));
        if (node.op_type() == "Reshape" && node.domain().empty() && node.input_size() == 2 &&
            node.output_size() == 1 && node.input(0) == qOutput)
          geometry = tensors.at(node.output(0)).at("shape").get<std::vector<std::int64_t>>();
      }
      const auto projectionPort = [&] (const auto& projection, const std::string& target) {
        if (projection.output(0) == target) return true;
        const auto producer = metadata.at("tensorProducers").at(target).get<std::uint64_t>();
        const auto& add = graph.node(static_cast<int>(producer));
        return producer >= q && producer < qMean - 1 && add.op_type() == "Add" &&
               add.domain().empty() && add.input_size() == 2 &&
               std::find(add.input().begin(), add.input().end(), projection.output(0)) !=
                 add.input().end();
      };
      if (vInput == projections.outputs.end() || !projectionPort(qNode, qInput) ||
          !projectionPort(kNode, kInput) || !projectionPort(vNode, vInput->name) ||
          geometry.size() != 4 || geometry[2] < 2 || geometry[3] <= 0 ||
          geometry[2] > qDims.n || qDims.n % geometry[2] != 0 ||
          qDims.n / geometry[2] != geometry[3])
        throw std::invalid_argument("source attention head layout or projection ports differ");
      const auto heads = static_cast<std::uint64_t>(geometry[2]);
      const auto width = static_cast<std::uint64_t>(geometry[3]);
      const auto split = nativeConvInputChannelRanges(heads, 2).front().second;
      if (oDims.packed && split * width % oDims.blockSize != 0)
        throw std::invalid_argument("source attention output rank splits a packed K block");
      const auto bind = [&] (NativeSourceBlockEntry& window, const char* kind) -> auto& {
        auto& transform = window.recipe.transform;
        transform.kind = kind;
        transform.node = window.recipe.sourceNodes.front();
        transform.axis = "attention-head";
        transform.end = split;
        transform.extent = heads;
        transform.headWidth = width;
        return transform;
      };
      bind(projections, "attention-qkv").attentionPorts = {qInput, kInput, vInput->name};
      bind(tail, "attention-heads").attentionPorts = {qOutput, kOutput, vInput->name};
      // The order of the Q/K/V projection graph outputs is part of the sealed ABI.
      const auto projectionOrder = projections.recipe.transform.attentionPorts;
      std::sort(projections.outputs.begin(), projections.outputs.end(),
        [&] (const auto& a, const auto& b) {
          return std::find(projectionOrder.begin(), projectionOrder.end(), a.name) <
                 std::find(projectionOrder.begin(), projectionOrder.end(), b.name);
        });
      profile.blockEntries.push_back(std::move(projections));
      const auto emitNorm = [&] (NativeSourceBlockEntry window, std::uint64_t mean) {
        const auto& node = graph.node(static_cast<int>(mean));
        if (node.op_type() != "ReduceMean" || node.output_size() != 1)
          throw std::invalid_argument("source attention RMS statistic is not ReduceMean");
        auto& transform = bind(window, "attention-rms-stat");
        transform.input = window.inputs.front().name;
        transform.output = window.outputs.front().name;
        transform.statistic = node.output(0);
        transform.globalStatistic = transform.statistic + "/global";
        if (tensors.contains(transform.globalStatistic) ||
            window.initializerBytes > std::numeric_limits<std::uint64_t>::max() - sizeof(float))
          throw std::invalid_argument("source attention RMS synthetic port or memory collides");
        window.initializerBytes += sizeof(float);
        profile.blockEntries.push_back(window);
        transform.kind = "attention-rms-normalize";
        profile.blockEntries.push_back(std::move(window));
      };
      emitNorm(std::move(qNorm), qMean);
      emitNorm(std::move(kNorm), kMean);
      profile.blockEntries.push_back(std::move(tail));
      cursor = o + 1;
    }
    const auto& ffn = profile.ffnWindows[block];
    const auto up = ordinal(ffn.transform.node);
    const auto down = ordinal(ffn.transform.downNode);
    plainUntil(up);
    auto window = region(up, down + 1);
    if (window.inputs.size() != 1 || window.inputs.front().name != ffn.transform.input ||
        window.outputs.size() != 1 || window.outputs.front().name != ffn.transform.output)
      throw std::invalid_argument("source block FFN has extra original ports");
    window.recipe.transform = ffn.transform;
    profile.blockEntries.push_back(std::move(window));
    cursor = down + 1;
  }
  if (cursor >= last)
    throw std::invalid_argument("source block has no final post-FFN operations");
  plainUntil(last);
  profile.outerEntries = {region(0, first), region(last, order.size())};
  const auto qkv = std::find_if(profile.blockEntries.begin(), profile.blockEntries.end(),
    [] (const auto& entry) { return entry.recipe.transform.kind == "attention-qkv"; });
  profile.inputChannels = qkv == profile.blockEntries.end() ? 0 : qkv->recipe.transform.extent;
  if (profile.inputChannels == 0)
    throw std::invalid_argument("source block has no admitted head geometry");
  profile.convInputAxis = "attention-head";
  profile.denseWeightBytesByRole[profile.roles.front()] = profile.outerEntries.front().initializerBytes;
  profile.denseWeightBytesByRole[profile.roles.back()] = profile.outerEntries.back().initializerBytes;
}

} // namespace

NativeStateTensorMapping
detail::remapNativeStateRoles(const NativeStateTensorMapping& source,
                             const std::map<std::string, std::string>& sourceRoleByUnit)
{
  if (sourceRoleByUnit.empty())
    throw std::invalid_argument("native state role expansion has no units");
  NativeStateTensorMapping result;
  for (const auto& [unit, sourceRole] : sourceRoleByUnit) {
    const auto inputs = source.inputs.find(sourceRole);
    const auto outputs = source.outputs.find(sourceRole);
    if (unit.empty() || sourceRole.empty() || inputs == source.inputs.end() ||
        outputs == source.outputs.end() ||
        inputs->second.empty() != outputs->second.empty())
      throw std::invalid_argument("native state role expansion omits a source state contract");
    result.inputs.emplace(unit, inputs->second);
    result.outputs.emplace(unit, outputs->second);
  }
  return result;
}

NativePreparedPlanningTemplate::NativePreparedPlanningTemplate(
  std::shared_ptr<const NativeInspectedModel> model,
  std::shared_ptr<const CooperativeModelSplitStrategy> splitter,
  std::vector<NativePreparedPlanningCandidate> candidates,
  std::shared_ptr<const deepseek::DeepSeekV41GenerationFacts> ggufGeneration)
  : m_model(std::move(model)), m_splitter(std::move(splitter)),
    m_candidates(std::move(candidates)), m_ggufGeneration(std::move(ggufGeneration)),
    m_retainedBytes(sizeof(*this))
{
  if (!m_model || !m_splitter || m_candidates.empty())
    throw std::invalid_argument("prepared planning template is incomplete");
  const auto charge = [this](std::size_t bytes) {
    // Include both the compatibility copy and owned static facts, plus
    // conservative parser/container overhead, in the existing package budget.
    if (bytes > (std::numeric_limits<std::size_t>::max() - m_retainedBytes) / 8)
      throw std::runtime_error("DI_NATIVE_PREPARATION_SIZE_OVERFLOW");
    m_retainedBytes += bytes * 8;
  };
  if (m_ggufGeneration) {
    charge(sizeof(*m_ggufGeneration) + m_ggufGeneration->tokenInputName.size() +
           m_ggufGeneration->tokenizerDigest.size() +
           m_ggufGeneration->eosTokenIds.size() * sizeof(std::int64_t));
  }
  m_execution.reserve(m_candidates.size());
  m_roleJson.reserve(m_candidates.size());
  m_snapshotFixedCanonical.reserve(m_candidates.size());
  for (const auto& prepared : m_candidates) {
    NativeRequestPreparation::validateRoles(*m_model, prepared.candidate, prepared.roles);
    charge(prepared.candidate.canonicalJson().size());
    auto execution = prepared.candidate.executionPlan;
    execution.roles.clear();
    std::set<std::string> selected;
    std::map<std::string, std::vector<std::string>> selectedByStage;
    NativeJson roleValues = NativeJson::array();
    for (const auto& role : prepared.roles) {
      if (role.selectedRole.empty() || !selected.insert(role.selectedRole).second)
        throw std::invalid_argument("prepared planning template role cover is invalid");
      auto roleValue = nativeAssemblyJson(role);
      const auto roleBytes = nativeCanonicalJson(roleValue).size();
      charge(roleBytes);
      charge(roleBytes); // retained JSON fields in addition to typed roles
      roleValues.push_back(std::move(roleValue));
      execution.roles.push_back(role.selectedRole);
      selectedByStage[role.role].push_back(role.selectedRole);
    }
    m_roleJson.push_back(std::move(roleValues));
    std::map<std::string, std::string> fixedCanonical;
    if (std::fegetround() == FE_TONEAREST && std::locale() == std::locale::classic()) {
      const NativeJson fixedFields{
        {"candidate_digest", prepared.candidate.candidateDigest},
        {"graph_digest", prepared.candidate.graphDigest},
        {"node_roles", prepared.candidate.nodeRoles},
        {"roles", m_roleJson.back()},
        {"stage_order", prepared.candidate.executionPlan.roles}};
      for (auto field = fixedFields.begin(); field != fixedFields.end(); ++field) {
        ++detail::fixedAssignmentWork().snapshotFixedEncodes;
        auto bytes = nativeCanonicalJson(field.value());
        charge(bytes.size());
        fixedCanonical.emplace(field.key(), std::move(bytes));
      }
    }
    m_snapshotFixedCanonical.push_back(std::move(fixedCanonical));
    const auto expand = [&selectedByStage](const std::vector<std::string>& stages) {
      std::vector<std::string> result;
      for (const auto& stage : stages) {
        const auto& roles = selectedByStage.at(stage);
        result.insert(result.end(), roles.begin(), roles.end());
      }
      return result;
    };
    for (auto& dependency : execution.dependencies) {
      dependency.producers = expand(dependency.producers);
      dependency.consumers = expand(dependency.consumers);
    }
    // A stage's steps run on every rank of that stage, so one stage step becomes one
    // step per rank. Rewriting only the dependencies would leave each step naming the
    // stage, which is no longer one of the plan's roles -- and the worker looks a step's
    // unit up in that list. Slot references between steps follow the same rename, per
    // rank, so an intra-unit edge keeps pointing at its own rank's producer rather than
    // at whichever rank was rewritten last.
    const bool canonicalEntries = std::any_of(execution.steps.begin(), execution.steps.end(),
      [] (const auto& step) { return !step.onnxNodeIndices.empty(); });
    if (canonicalEntries) {
      // These step IDs, producer references and dependencies already identify
      // physical ONNX CALL owners. Stage expansion would rename only the steps.
      for (const auto& unit : prepared.candidate.executionPlan.roles) {
        if (selectedByStage.at(unit) != std::vector<std::string>{unit})
          throw std::invalid_argument("prepared canonical ONNX roles require physical unit IDs");
      }
      execution.validateSteps();
    }
    else if (!execution.steps.empty()) {
      std::vector<NativeExecutionStepSpec> expandedSteps;
      expandedSteps.reserve(execution.steps.size() * selectedByStage.size());
      for (const auto& step : execution.steps) {
        const auto stageStep = selectedByStage.find(step.unitId);
        if (stageStep == selectedByStage.end())
          throw std::invalid_argument(
            "prepared step names a unit with no selected roles: " + step.unitId);
        const auto renamed = [&stageStep] (const std::string& stepId) {
          // Step ids are "<stage>/<kind>/<index>"; a rank's copy is
          // "<rank>/<kind>/<index>". Only ids that begin with this stage's prefix
          // belong to it, so an edge from another stage is left alone.
          const std::string prefix = stageStep->first + "/";
          if (stepId.rfind(prefix, 0) != 0) return stepId;
          return stepId.substr(prefix.size());
        };
        for (const auto& selected : stageStep->second) {
          auto copy = step;
          copy.unitId = selected;
          copy.stepId = selected + "/" + renamed(step.stepId);
          for (auto& slot : copy.inputSlots) {
            if (slot.producerStepId.empty()) continue;
            // The producer is in the same stage: its copy on this rank. A producer in
            // another stage keeps its own expansion, which that stage's loop renames.
            if (slot.producerStepId.rfind(stageStep->first + "/", 0) == 0) {
              slot.producerStepId = selected + "/" + renamed(slot.producerStepId);
            }
          }
          expandedSteps.push_back(std::move(copy));
        }
      }
      execution.steps = std::move(expandedSteps);
    }
    m_execution.push_back(std::move(execution));
  }
}

const NativeJson* NativePreparedPlanningCache::preparedRoleJson(std::size_t index) const
{
  if (!m_template || index >= candidates.size() || index >= m_template->candidates().size())
    return nullptr;
  const auto& current = candidates[index].roles;
  const auto& prepared = m_template->candidates()[index].roles;
  if (current.size() != prepared.size() ||
      !std::equal(current.begin(), current.end(), prepared.begin(),
        [](const auto& left, const auto& right) {
          return nativeSelectionRoleContractsEqualV3(left, right);
        }))
    return nullptr;
  return &m_template->roleJson(index);
}

std::string nativePlacementObservationCanonicalJson(const NativeJson& snapshot,
  const NativePreparedPlanningTemplate* prepared)
{
  if (!snapshot.is_object()) return nativeCanonicalJson(snapshot);
  const bool canReuse = prepared && std::fegetround() == FE_TONEAREST &&
    std::locale() == std::locale::classic();
  const auto fixedField = [](const std::string& key) {
    return key == "candidate_digest" || key == "graph_digest" ||
      key == "node_roles" || key == "roles" || key == "stage_order";
  };
  // Match the actual request-owned JSON after every callback. The owner is
  // an optimization hint; it never certifies mutable snapshot contents.
  const auto matches = [&](const NativeJson& graph, std::size_t index) {
    if (!canReuse || index >= prepared->m_candidates.size() ||
        prepared->m_snapshotFixedCanonical[index].empty()) return false;
    const auto& expected = prepared->m_candidates[index];
    const auto stringMatches = [&](const char* field, const std::string& text) {
      const auto found = graph.find(field);
      return found != graph.end() && found->is_string() &&
        found->get_ref<const NativeJson::string_t&>() == text;
    };
    if (!stringMatches("candidate_digest", expected.candidate.candidateDigest) ||
        !stringMatches("graph_digest", expected.candidate.graphDigest)) return false;
    const auto nodes = graph.find("node_roles");
    if (nodes == graph.end() || !nodes->is_object() ||
        nodes->size() != expected.candidate.nodeRoles.size()) return false;
    for (const auto& entry : expected.candidate.nodeRoles) {
      const auto found = nodes->find(entry.first);
      if (found == nodes->end() || !found->is_string() ||
          found->get_ref<const NativeJson::string_t&>() != entry.second) return false;
    }
    const auto stages = graph.find("stage_order");
    const auto& expectedStages = expected.candidate.executionPlan.roles;
    if (stages == graph.end() || !stages->is_array() ||
        stages->size() != expectedStages.size()) return false;
    for (std::size_t i = 0; i < expectedStages.size(); ++i) {
      if (!(*stages)[i].is_string() ||
          (*stages)[i].get_ref<const NativeJson::string_t&>() != expectedStages[i]) return false;
    }
    const auto roles = graph.find("roles");
    if (roles == graph.end() || !roles->is_array() ||
        roles->size() != expected.roles.size()) return false;
    for (std::size_t i = 0; i < expected.roles.size(); ++i) {
      if (!nativeAssemblyJsonMatches(expected.roles[i], (*roles)[i])) return false;
    }
    return true;
  };
  std::string output;
  const auto appendKey = [&](const std::string& key) {
    canonical_json_detail::append(output, NativeJson(key));
    output += ':';
  };
  output += '{';
  bool firstRoot = true;
  for (auto root = snapshot.begin(); root != snapshot.end(); ++root) {
    if (!firstRoot) output += ',';
    firstRoot = false;
    appendKey(root.key());
    if (root.key() != "prepared_role_graph" || !root.value().is_array()) {
      canonical_json_detail::append(output, root.value());
      continue;
    }
    output += '[';
    for (std::size_t index = 0; index < root.value().size(); ++index) {
      if (index) output += ',';
      const auto& graph = root.value()[index];
      if (!graph.is_object()) {
        canonical_json_detail::append(output, graph);
        continue;
      }
      const auto* cached = matches(graph, index)
        ? &prepared->m_snapshotFixedCanonical[index] : nullptr;
      output += '{';
      bool firstGraph = true;
      for (auto field = graph.begin(); field != graph.end(); ++field) {
        if (!firstGraph) output += ',';
        firstGraph = false;
        appendKey(field.key());
        if (cached && fixedField(field.key())) output += cached->at(field.key());
        else {
          if (fixedField(field.key())) ++detail::fixedAssignmentWork().snapshotFixedEncodes;
          canonical_json_detail::append(output, field.value());
        }
      }
      output += '}';
    }
    output += ']';
  }
  output += '}';
  return output;
}

NativeRequestCatalog NativeRequestCatalog::load(const std::string& configurationJson,
  NativeCanonicalSource source, const NativeAssemblyControl& control)
{
  return loadImpl(configurationJson, std::move(source), control, nullptr);
}

NativeRequestCatalog
NativeRequestCatalog::loadWithTensorLayouts(const std::string& configurationJson,
  NativeCanonicalSource source, const NativeAssemblyControl& control,
  std::vector<NativeOnnxNodeLayout>& layouts)
{
  std::vector<NativeOnnxNodeLayout> checkedLayouts;
  auto result = loadImpl(configurationJson, std::move(source), control, &checkedLayouts);
  layouts = std::move(checkedLayouts);
  return result;
}

NativeRequestCatalog
NativeRequestCatalog::loadStoredGgufChat(const std::string& configurationJson,
  const NativeGgufFolder& folder, const NativeAssemblyControl& control)
{
  return loadImpl(configurationJson, {}, control, nullptr, &folder);
}

NativeRequestCatalog
NativeRequestCatalog::loadImpl(const std::string& configurationJson, NativeCanonicalSource source,
  const NativeAssemblyControl& control, std::vector<NativeOnnxNodeLayout>* layouts,
  const NativeGgufFolder* storedGguf)
{
  control.requireActive();
  if (configurationJson.size() > NATIVE_REQUEST_CATALOG_MAX_BYTES)
    throw std::invalid_argument("request catalog configuration exceeds limit: actual=" +
      std::to_string(configurationJson.size()) + " limit=" +
      std::to_string(NATIVE_REQUEST_CATALOG_MAX_BYTES));
  const auto root = nativeParseJson(configurationJson);
  if (root.at("schema") != "ndnsf-di-native-request-catalog-v1")
    throw std::invalid_argument("unsupported native request catalog schema");
  if (root.contains("legacy_yolo_retired"))
    throw std::runtime_error(
      "DI_NATIVE_LEGACY_YOLO_SPLITTER_RETIRED: legacy_yolo_retired is retired; "
      "use splitter.kind=ONNX_SOURCE without the legacy option");
  NativeCanonicalCatalogEntry entry;
  auto& model = entry.model;
  model.descriptor = NativeModelDescriptor::fromCanonicalJson(nativeCanonicalJson(root.at("model")));
  const auto& split = root.at("splitter");
  if (storedGguf && (split.at("kind") != GGUF_FOLDER_SPLITTER ||
                     model.descriptor.adapterId != GGUF_CHAT_ADAPTER))
    throw std::invalid_argument("DI_GGUF_STORED_CATALOG_ADAPTER");
  if (usesLocalGguf(root)) {
    const auto& localSource = root.at("source");
    if (layouts || !source.modelBytes.empty() || source.initializerBytes ||
        source.initializerRangeSource || source.materialManifest ||
        !source.preparedMetadataJson.empty() || root.contains("kernel_abi") ||
        root.contains("rank_source") || root.contains("node_mapping") ||
        root.contains("request_transfer_profiles") || root.at("input_format") != "OPAQUE" ||
        localSource.contains("file") || localSource.contains("initializer_file") ||
        localSource.contains("initializer_digest") || localSource.contains("initializer_bytes"))
      throw std::invalid_argument("DI_GGUF_PIPELINE_CATALOG_CONFIGURATION");
    auto resources = resourceProfilesFromCatalog(split,
      split.at("roles").get<std::vector<std::string>>(), model.descriptor.adapter.backends);
    const bool adaptiveGguf = [&] {
      const auto found = split.find("adaptive");
      if (found == split.end()) return false;
      if (!found->is_boolean())
        throw std::invalid_argument("splitter.adaptive must be a boolean");
      return found->get<bool>();
    }();
    if (!adaptiveGguf && split.contains("layer_resource_profile"))
      throw std::invalid_argument("layer_resource_profile requires splitter.adaptive=true");
    std::optional<qwen::QwenLayerResourceProfile> ggufProfile;
    if (adaptiveGguf) {
      const auto backendAbi = root.at("recipe").at("backend_abi").get<std::string>();
      if (split.at("kind") != GGUF_FOLDER_SPLITTER || storedGguf ||
          model.descriptor.adapterId != GGUF_FOLDER_ADAPTER ||
          !split.at("roles").is_array() || split.at("roles").size() != 1 ||
          split.contains("cuts") ||
          (backendAbi != GGUF_FOLDER_WHOLE_ABI && backendAbi != GGUF_STRATA_WHOLE_ABI) ||
          !split.contains("layer_resource_profile"))
        throw std::invalid_argument(
          "adaptive GGUF_FOLDER splitter requires a single whole-model folder catalog");
      ggufProfile = qwen::QwenLayerResourceProfile::parse(split.at("layer_resource_profile"));
    }
    const auto descriptorCopy = model.descriptor;
    const auto baseRole = split.at("roles").at(0).get<std::string>();
    const auto baseResources = resources.at(baseRole);
    auto layout = split.at("kind") == GGUF_FOLDER_SPLITTER
      ? buildNativeGgufFolderCatalog(root, std::move(model.descriptor), std::move(resources),
                                    control, storedGguf)
      : deepseek::nativeBuildGgufPipelineCatalogLayout(
          root, std::move(model.descriptor), std::move(resources), control);
    NativeRequestCatalog result;
    result.model = std::move(layout.model);
    std::shared_ptr<const CooperativeModelSplitStrategy> splitter;
    if (adaptiveGguf) {
      const auto totalLayers = static_cast<std::uint64_t>(result.model.graph.nodes.size());
      if (ggufProfile->layers != totalLayers)
        throw std::invalid_argument(
          "adaptive GGUF_FOLDER layer_resource_profile layers disagree with the model");
      // Populate legal cut edges for all interior layer boundaries so every
      // dynamically materialized PP-2 candidate validates against loaded.model.graph.
      const auto wholeAbi = root.at("recipe").at("backend_abi").get<std::string>();
      const bool strataRange = wholeAbi == GGUF_STRATA_WHOLE_ABI;
      const auto folder = openNativeGgufFolder(
        localSource.at("gguf_folder").get<std::string>(),
        result.model.canonicalSourceDigest, control.maxSourceBytes, false,
        [&] { control.requireActive(); });
      if (totalLayers > 1 && folder.architecture == "qwen4exp" &&
          folder.residualStreams == GGUF_STRATA_QWEN4_STREAMS) {
        const std::string tokens = "tokens";
        const auto hWidth = strataRange
          ? static_cast<std::int64_t>(nativeGgufStrataGeometry(folder).verifyWidth)
          : static_cast<std::int64_t>(folder.embeddingWidth);
        const std::int64_t hStreams = strataRange ? 1 : 4;
        auto& graph = result.model.graph;
        for (std::uint64_t cut = 1; cut < totalLayers; ++cut) {
          const auto suffix = "." + std::to_string(cut);
          const std::vector<NativeTensorContract> boundary{
            {"h" + suffix, "float32", {tokens, hStreams, hWidth}, {}},
            {"position_ids" + suffix, "int64", {tokens}, {}},
            {"input_ids" + suffix, "int64", {std::int64_t{1}, tokens}, {}}};
          for (const auto& port : boundary) {
            graph.edges.push_back({port.name, graph.topologicalOrder[cut - 1],
                                   {graph.topologicalOrder[cut]}, port});
            graph.legalCutEdges.push_back(port.name);
          }
        }
      }
      auto adaptiveStrategy = std::make_shared<AdaptiveGgufFolderSplitStrategy>(
        root, descriptorCopy, layout.candidate, layout.roles, *ggufProfile,
        layout.recipeDigest, totalLayers, control.maxSourceBytes);
      layout.candidate.splitter = adaptiveStrategy->identity();
      layout.candidate.candidateDigest = layout.candidate.computedDigest();
      splitter = adaptiveStrategy;
      result.adaptiveSplitter = true;
      result.jointLayerProfile = ggufProfile->toJointProfile();
      result.jointLayerProfile.sourceLimitBytes = result.model.canonicalSourceBytes;
      result.jointLayerProfile.assemblyLimitBytes = 0;
      result.jointLayerProfile.pipelineMemory =
        [baseResources, totalLayers](std::uint64_t begin, std::uint64_t end) {
          // The runner reads the original folder. There is no assembled graph.
          const auto stage = ggufStageResources(baseResources, end - begin, totalLayers);
          return NativeJointLayerResourceProfile::PipelineMemory{
            0, stage.estimatedPeakGpuMemoryBytes().value()};
        };
      result.jointLayerProfile.runtimePeakBytes =
        baseResources.estimatedPeakGpuMemoryBytes().value();
      result.dynamicLayoutMaterializer =
        [adaptiveStrategy] (const NativeDynamicLayoutRequest& request,
                            const NativeRequestControl& requestControl)
        -> std::optional<NativeDynamicLayoutResult> {
          return adaptiveStrategy->materializeLayout(request.layout, requestControl);
        };
    }
    result.preparation = std::shared_ptr<const NativeCanonicalPreparationCatalog>(
      new const NativeCanonicalPreparationCatalog(result.model, layout.candidate.candidateDigest,
        layout.roles, std::move(layout.recipeDigest),
        root.at("max_payload_bytes").get<std::size_t>(), result.dynamicLayoutMaterializer));
    if (!splitter)
      splitter = std::make_shared<PreparedGgufPipelineSplit>(layout.candidate);
    result.cooperativeSplitter = splitter;
    std::vector<NativePreparedPlanningCandidate> candidates;
    candidates.push_back({std::move(layout.candidate), std::move(layout.roles)});
    const auto generation = result.model.descriptor.adapterId == GGUF_CHAT_ADAPTER ? nullptr :
      std::make_shared<const deepseek::DeepSeekV41GenerationFacts>(std::move(layout.generation));
    auto owned = std::shared_ptr<const NativePreparedPlanningTemplate>(
      new const NativePreparedPlanningTemplate(result.preparation->modelRefFor(
        result.model.descriptor), result.cooperativeSplitter, candidates, generation));
    result.planningCache = std::shared_ptr<const NativePreparedPlanningCache>(
      new const NativePreparedPlanningCache(splitter->identity(), std::move(candidates),
        NativeJson::array(), std::move(owned)));
    control.requireActive();
    return result;
  }
  const auto route = parseCatalogRoute(split.at("kind").get<std::string>());
  // The DeepSeek route is versioned on both sides: only adapterId=deepseek-v41
  // may use splitter.kind=DEEPSEEK_V41, and the adapter may not fall back to a
  // legacy Qwen/LLAMA/ONNX_SOURCE/AUTOMATIC route.
  if ((route == CatalogRoute::DEEPSEEK_V41) != (model.descriptor.adapterId == "deepseek-v41"))
    throw std::invalid_argument(
      "splitter.kind and adapterId must agree on the DeepSeek V4.1 catalog route");
  // C15: a quantized DeepSeek catalog must bind the portable kernel ABI; the
  // CPU/FP32 profiles keep the historical catalog without the section.
  std::optional<std::vector<deepseek::DeepSeekV41KernelAbi>> kernelAbi;
  const bool quantized = route == CatalogRoute::DEEPSEEK_V41 &&
    (model.descriptor.quantizationSubtype != "none" &&
     !model.descriptor.quantizationSubtype.empty());
  if (root.contains("kernel_abi")) {
    if (route != CatalogRoute::DEEPSEEK_V41)
      throw std::invalid_argument("kernel_abi is only admitted on the DeepSeek V4.1 route");
    try {
      kernelAbi = deepseek::nativeParseKernelAbiTable(root.at("kernel_abi"));
    }
    catch (const std::exception& error) {
      throw std::invalid_argument(std::string("catalog kernel_abi is invalid: ") + error.what());
    }
  }
  else if (quantized) {
    throw std::invalid_argument(
      "a quantized DeepSeek catalog must declare kernel_abi (C15)");
  }
  if (layouts != nullptr && route != CatalogRoute::ONNX_SOURCE)
    throw std::invalid_argument("tensor layout preflight requires ONNX_SOURCE");
  NativeCandidateBudget preparationBudget{1024, 60'000, 16};
  const bool groupedWan = route == CatalogRoute::ONNX_SOURCE && split.contains("layouts");
  const bool canonicalSteps = route == CatalogRoute::ONNX_SOURCE &&
    (split.contains("step_template_v2") || groupedWan);
  const bool sourceTensor = route == CatalogRoute::ONNX_SOURCE && !canonicalSteps &&
    split.contains("selection_mode") && split.at("selection_mode") == "tensor_parallel";
  std::vector<NativeOnnxNodeLayout> sourceTensorLayouts;
  const bool physicalDeepSeekRanks = root.contains("rank_source");
  if (physicalDeepSeekRanks &&
      (route != CatalogRoute::DEEPSEEK_V41 || quantized || model.descriptor.precision != "fp32"))
    throw std::invalid_argument("rank_source requires a DeepSeek FP32 catalog");
  const bool sourceDefined = route == CatalogRoute::QWEN || route == CatalogRoute::LLAMA;
  const auto alternativeLayouts = split.find("layouts");
  if (groupedWan &&
      (split.size() != 3 || !split.contains("service_name") || !alternativeLayouts->is_array() ||
       alternativeLayouts->size() < 2 || alternativeLayouts->size() > preparationBudget.maxCandidates))
    throw std::invalid_argument("Wan layout set requires one service and bounded alternatives");
  const bool groupedTransformer = !groupedWan && alternativeLayouts != split.end();
  if (groupedTransformer &&
      (route != CatalogRoute::QWEN || !alternativeLayouts->is_array() ||
       split.size() != 2 || root.contains("state_inputs") || root.contains("state_outputs")))
    throw std::invalid_argument("native Qwen layout set requires per-layout contracts");
  // Spec 295 adaptive whole-model splitter: one whole-model Qwen stage plus
  // the layer resource profile the joint coordinator prices stages against.
  // Every other route keeps the historical path byte-for-byte.
  const bool adaptiveRequested = [&] {
    const auto found = split.find("adaptive");
    if (found == split.end()) return false;
    if (!found->is_boolean())
      throw std::invalid_argument("splitter.adaptive must be a boolean");
    return found->get<bool>();
  }();
  if (!adaptiveRequested && split.contains("layer_resource_profile"))
    throw std::invalid_argument("layer_resource_profile requires splitter.adaptive=true");
  std::optional<qwen::QwenLayerResourceProfile> adaptiveProfile;
  if (adaptiveRequested) {
    const auto& degrees = split.at("tensor_degrees");
    const auto& ranges = split.at("layer_ranges");
    const auto unsignedAt = [](const NativeJson& value) {
      return value.is_number_unsigned() ? std::optional<std::uint64_t>(value.get<std::uint64_t>()) :
             value.is_number_integer() && value.get<std::int64_t>() >= 0
               ? std::optional<std::uint64_t>(static_cast<std::uint64_t>(value.get<std::int64_t>()))
               : std::nullopt;
    };
    const bool wholeRange = ranges.is_array() && ranges.size() == 1 &&
      ranges.at(0).is_array() && ranges.at(0).size() == 2;
    const auto wholeBegin = wholeRange ? unsignedAt(ranges.at(0).at(0)) : std::nullopt;
    const auto wholeEnd = wholeRange ? unsignedAt(ranges.at(0).at(1)) : std::nullopt;
    if ((route != CatalogRoute::QWEN && route != CatalogRoute::LLAMA) || groupedTransformer ||
        !split.at("roles").is_array() || split.at("roles").size() != 1 ||
        !split.at("roles").at(0).is_string() || split.at("roles").at(0).get<std::string>().empty() ||
        !degrees.is_array() || degrees.size() != 1 ||
        unsignedAt(degrees.at(0)) != std::optional<std::uint64_t>(1) ||
        !wholeBegin || *wholeBegin != 0 || !wholeEnd || *wholeEnd == 0)
      throw std::invalid_argument(
        "adaptive transformer splitter requires a single whole-model Qwen or Llama catalog");
    if (!split.contains("layer_resource_profile"))
      throw std::invalid_argument("adaptive Qwen splitter requires layer_resource_profile");
    try {
      adaptiveProfile = qwen::QwenLayerResourceProfile::parse(split.at("layer_resource_profile"));
    }
    catch (const std::exception& error) {
      throw std::invalid_argument(std::string("adaptive layer_resource_profile is invalid: ") +
                                  error.what());
    }
    if (adaptiveProfile->layers == 0 || adaptiveProfile->layers > 4096 ||
        adaptiveProfile->layers != *wholeEnd)
      throw std::invalid_argument(
        "adaptive layer_resource_profile layers disagree with the whole-model range");
  }
  using RankArtifacts = std::map<std::string, std::vector<std::string>>;
  const auto rankArtifacts = sourceDefined && !groupedTransformer
    ? split.value("rank_artifact_digests_by_role", RankArtifacts{}) : RankArtifacts{};
  auto resourceProfiles = sourceDefined && !groupedTransformer
    ? resourceProfilesFromCatalog(split, split.at("roles").get<std::vector<std::string>>(),
                                  model.descriptor.adapter.backends)
    : std::map<std::string, NativeRoleResourceRequirement>{};
  std::vector<std::string> deepseekRoles;
  std::map<std::string, NativeRoleResourceRequirement> deepseekResources;
  if (route == CatalogRoute::DEEPSEEK_V41) {
    deepseekRoles = split.at("roles").get<std::vector<std::string>>();
    deepseekResources = resourceProfilesFromCatalog(split, deepseekRoles,
                                                   model.descriptor.adapter.backends);
    if (quantized) {
      // Check placement before hashing large initializer ranges or restoring
      // a prepared graph from its stored manifest.
      for (const auto& [role, requirement] : deepseekResources) {
        if (requirement.backends != std::vector<std::string>{"onnxruntime-cuda"})
          throw std::invalid_argument("DI_DEEPSEEK_QUANTIZED_CUDA_REQUIRED: " + role);
      }
    }
  }
  const auto& sourceConfig = root.at("source");
  std::shared_ptr<const AutomaticOnnxContract> automaticContract;
  std::shared_ptr<const AutomaticOnnxModel> automaticModel;
  const bool referenceOnly = source.modelBytes.empty() && !source.preparedMetadataJson.empty();
  model.canonicalSourceName = sourceConfig.at("data_name").get<std::string>();
  model.canonicalSourceDigest = sourceConfig.at("digest").get<std::string>();
  model.modelManifestDigest = sourceConfig.at("model_manifest_digest").get<std::string>();
  model.canonicalGraphDigest = sourceConfig.at("canonical_graph_digest").get<std::string>();
  if (referenceOnly) {
    if (source.preparedMetadataJson.size() > NATIVE_PREPARED_METADATA_MAX_BYTES)
      throw std::invalid_argument("native prepared metadata exceeds publication bound");
    const auto metadata = nativeParseJson(source.preparedMetadataJson);
    auto decodedMetadata = decodeNativePreparedOnnxMetadata(metadata, control);
    const auto& facts = metadata.at("source");
    if (facts.at("name").get<std::string>() != model.canonicalSourceName ||
        facts.at("digest").get<std::string>() != model.canonicalSourceDigest ||
        facts.at("manifest_digest").get<std::string>() != model.modelManifestDigest ||
        facts.at("graph_digest").get<std::string>() != model.canonicalGraphDigest ||
        metadata.at("descriptor") != nativeParseJson(model.descriptor.canonicalJson()))
      throw std::invalid_argument("native prepared metadata differs from catalog identity");
    model.canonicalSourceBytes = facts.at("bytes").get<std::uint64_t>();
    model.canonicalInitializerBytes = facts.value("initializer_bytes", std::uint64_t{0});
    model.canonicalInitializerObjectDigest = facts.value("initializer_object_digest", std::string{});
    model.canonicalInitializerDigest = facts.value("initializer_digest", std::string{});
    entry.sourceGraphInspection = std::move(decodedMetadata.graph);
    automaticContract = std::move(decodedMetadata.automaticContract);
    sourceTensorLayouts = std::move(decodedMetadata.tensorLayouts);
    if ((sourceTensor && sourceTensorLayouts.empty()) ||
        (!sourceTensor && !sourceTensorLayouts.empty()))
      throw std::invalid_argument("native prepared tensor layout does not match the catalog");
  }
  else {
    model.canonicalSourceBytes = source.modelBytes.size();
    if (nativePlanningDigest(source.modelBytes.data(), source.modelBytes.size()) != model.canonicalSourceDigest)
      throw std::invalid_argument("request source bytes differ from pinned digest");
    if (source.initializerBytes || source.initializerRangeSource) {
      model.canonicalInitializerBytes = nativeCanonicalInitializerByteSize(source);
      model.canonicalInitializerObjectDigest = sourceConfig.at("initializer_digest").get<std::string>();
      if (nativeCanonicalInitializerDigest(source, control) !=
          model.canonicalInitializerObjectDigest)
        throw std::invalid_argument("request initializer bytes differ from pinned digest");
    }
    else if (sourceConfig.contains("initializer_digest"))
      throw std::invalid_argument("pinned initializer object is missing");
    if (model.descriptor.modelFormat == "onnx" && !canonicalSteps &&
        route != CatalogRoute::DEEPSEEK_V41) {
      // Internal initializers live in the model bytes; external ones are pinned
      // above. Both need the normalized initializer identity for prepared
      // metadata and the assembly recipe.
      model.canonicalInitializerDigest = canonicalOnnxSourceIdentity(
        source, control).initializerDigest;
    }
  }
  const auto& recipe = root.at("recipe");
  entry.recipe = {recipe.at("artifact_profile_digest"), recipe.at("assembler_descriptor_digest"),
    recipe.at("backend_abi"), recipe.at("precision"), recipe.at("quantization"), recipe.at("layout"),
    recipe.at("padding"), recipe.at("protection_epoch"), recipe.at("max_source_bytes"),
    recipe.at("max_assembled_bytes"), recipe.at("max_nodes")};
  if (entry.recipe.quantization != model.descriptor.quantizationSubtype)
    throw std::invalid_argument("request recipe quantization differs from model identity");
  if (kernelAbi) {
    // The custom domain is shared by all DeepSeek kernels. Bind the table
    // itself to the portable recipe so a different ABI cannot reuse its role.
    if (entry.recipe.backendAbi.empty())
      throw std::invalid_argument("DeepSeek kernel ABI requires a base backend ABI");
    entry.recipe.backendAbi += ":kernel-abi:" +
      nativePlanningDigest(deepseek::nativeKernelAbiTableJson(*kernelAbi));
  }
  const auto& publication = root.at("publication");
  // Role-scoped material bundles are sealed by the routes that prepare complete
  // per-role assignments: the canonical ONNX step template and the versioned
  // DeepSeek whole-layer layout.
  if (publication.contains("material_bundle_policy") &&
      (!(canonicalSteps || route == CatalogRoute::DEEPSEEK_V41) ||
       publication.at("material_bundle_policy") != "prepared-role-v1"))
    throw std::invalid_argument("native catalog material bundle policy is unsupported");
  if (const auto partBytes = publication.find("stored_part_material_bytes");
      partBytes != publication.end() &&
      (!partBytes->is_number_unsigned() || *partBytes < 3 ||
       partBytes->get<std::uint64_t>() > STORED_MODEL_PART_MATERIAL_LIMIT))
    throw std::invalid_argument("native catalog stored part material budget is out of range");
  entry.publication.artifactRoot = publication.at("artifact_root").get<std::string>();
  entry.publication.packageManifestDigest = publication.value("package_manifest_digest", model.modelManifestDigest);
  if (entry.publication.packageManifestDigest != model.modelManifestDigest)
    throw std::invalid_argument("publication package differs from pinned manifest");
  entry.publication.layerManifestDigests = publication.value("layer_manifest_digests", std::vector<std::string>{});
  entry.publication.maxPublicationBytes = publication.value(
    "max_publication_bytes", std::uint64_t{0});
  // Bind model/source/recipe/split changes while keeping advisory transfer
  // geometry from forcing an identical model publication and assembly again.
  entry.publication.publicationIdentityDigest = nativeCanonicalPublicationIdentity(root);
  entry.nodes = root.value("node_mapping", NativeCanonicalRolePreparer::NodeMap{});
  entry.maxPayloadBytes = root.at("max_payload_bytes").get<std::size_t>();
  const auto format = root.at("input_format").get<std::string>();
  if (format == "JSON") entry.format = NativeCatalogModelAdapter::Format::JsonBytes;
  else if (format == "OPAQUE") entry.format = NativeCatalogModelAdapter::Format::OpaqueBytes;
  else throw std::invalid_argument("unsupported request input format");
  if (root.contains("conversation_input")) {
    const auto& conversationInput = root.at("conversation_input");
    if (!conversationInput.is_object())
      throw std::invalid_argument("unsupported native conversation input encoder");
    const auto kind = conversationInput.value("kind", std::string{});
    if (kind == "OPAQUE_BYTE_TOKEN_IDS") {
      // This operator-pinned fixture contract derives one canonical token from
      // each encoded byte.  Callers cannot supply or replace this encoder; it
      // is captured by the immutable adapter registry during preparation.
      entry.conversationTokenEncoder = [] (const std::vector<std::uint8_t>& bytes) {
        std::vector<std::int64_t> tokens;
        tokens.reserve(bytes.size());
        for (const auto byte : bytes)
          tokens.push_back(static_cast<std::int64_t>(byte));
        return tokens;
      };
    }
    else if (kind == "TENSOR_BUNDLE_TOKEN_IDS") {
      const auto tensorName = conversationInput.value("tensor_name", "input_ids");
      if (tensorName.empty())
        throw std::invalid_argument("tensor-bundle conversation input tensor name is empty");
      // The native request payload is an authenticated tensor bundle.  A
      // tensor-bundle encoder must derive the same token suffix as the
      // execution coordinator, rather than hashing transport framing bytes.
      entry.conversationTokenEncoder = [tensorName] (const std::vector<std::uint8_t>& bytes) {
        if (!isEncodedTensorBundle(bytes))
          throw std::invalid_argument("conversation input is not an encoded tensor bundle");
        const auto tensors = decodeTensorBundle(bytes);
        const auto found = std::find_if(tensors.begin(), tensors.end(),
          [&tensorName] (const auto& tensor) { return tensor.name == tensorName; });
        if (found == tensors.end() || found->elementType != TensorElementType::Int64 ||
            found->shape.empty() || found->payload.empty() ||
            found->payload.size() % sizeof(std::int64_t) != 0)
          throw std::invalid_argument("conversation input token tensor is invalid");
        std::vector<std::int64_t> tokens(found->payload.size() / sizeof(std::int64_t));
        std::memcpy(tokens.data(), found->payload.data(), found->payload.size());
        if (std::any_of(tokens.begin(), tokens.end(), [] (const auto token) { return token < 0; }))
          throw std::invalid_argument("conversation input token ID is negative");
        return tokens;
      };
    }
    else {
      throw std::invalid_argument("unsupported native conversation input encoder");
    }
  }
  NativeRequestCatalog result;
  result.automaticContract = std::move(automaticContract);
  result.kernelAbi = std::move(kernelAbi);
  // Candidates built from a projected plan skip the splitter's per-stage enumeration, so
  // they are collected separately and prepared through the same state binding and role
  // preparation as an enumerated candidate. A projected candidate with empty prepared
  // roles would fail role binding later, which is why it is not pushed alone.
  std::optional<NativeSplitCandidate> projectedCandidate;
  std::optional<deepseek::DeepSeekV41CatalogLayout> deepseekLayout;
  std::optional<deepseek::DeepSeekV41Facts> deepseekFacts;
  std::map<std::string, std::string> sourceRoleByUnit;
  std::shared_ptr<qwen::NativeQwenLayerSplit> transformerStrategy;
  std::vector<qwen::NativeQwenLayerSplit> transformerLayouts;
  if (sourceDefined) {
    const auto modelFamily = route == CatalogRoute::LLAMA ? "llama" : "qwen";
    if (groupedTransformer) {
      NativeCandidateBudget{alternativeLayouts->size()}.validate();
      transformerLayouts.reserve(alternativeLayouts->size());
      for (const auto& layout : *alternativeLayouts) {
        control.requireActive();
        if (!layout.is_object() || layout.contains("tensor_local_mlp_layers") ||
            layout.contains("layouts"))
          throw std::invalid_argument("native Qwen layout definition is invalid");
        transformerLayouts.push_back(transformerLayerSplit(layout, modelFamily));
      }
      transformerStrategy = std::make_shared<qwen::NativeQwenLayerSplit>(transformerLayouts);
    }
    else {
      transformerStrategy = std::make_shared<qwen::NativeQwenLayerSplit>(
        transformerLayerSplit(split, modelFamily));
    }
    // A pipeline cut tensor is priceable only when the source graph supplies its
    // hidden width. Derive that width from the admitted source facts; when no
    // facts are available the width stays symbolic and the dependency stays
    // unknown, which is the maintained behaviour rather than a guess.
    std::optional<std::uint64_t> sourceHidden;
    try {
      const auto& layoutForLayers = groupedTransformer ? alternativeLayouts->front() : split;
      const auto layers = layoutForLayers.at("layer_ranges").back().at(1).get<std::uint64_t>();
      if (!source.modelBytes.empty()) {
        const auto shape = qwen::deriveQwenTpShape(source.modelBytes, layers);
        if (shape.hidden > 0)
          sourceHidden = shape.hidden;
      }
      else if (entry.sourceGraphInspection) {
        const auto shape = qwen::deriveQwenTpShapeFromGraphMetadata(
          entry.sourceGraphInspection->graphMetadataJson, layers,
          entry.sourceGraphInspection->initializerConsumers);
        if (shape.hidden > 0)
          sourceHidden = shape.hidden;
      }
    }
    catch (const std::exception&) {
      // No admitted source fact can price this cut tensor; keep it unknown.
      sourceHidden.reset();
    }
    transformerStrategy->bindSourceHidden(sourceHidden);
    model.graph = transformerStrategy->inspectGraph(
      model.descriptor, model.descriptor.sourceRevision, entry.recipe.maxNodes);
    result.cooperativeSplitter = transformerStrategy;
  }
  else if (canonicalSteps) {
    if (model.descriptor.modelFormat != "onnx" || model.descriptor.adapterId != "wan" ||
        root.contains("conversation_input") ||
        !root.value("state_inputs", NativeJson::object()).empty() ||
        !root.value("state_outputs", NativeJson::object()).empty())
      throw std::invalid_argument("canonical ONNX step graph requires a stateless ONNX source");
    const auto graphWork = detail::nativePhaseStarted();
    if (!referenceOnly) {
      entry.sourceGraphInspection = inspectNativeOnnxPlanningGraph(source, model.descriptor,
                                                                   control);
      // Inspection already derives the normalized identity from the source bytes.
      model.canonicalInitializerDigest =
        entry.sourceGraphInspection->canonicalIdentity.initializerDigest;
    }
    auto& inspection = *entry.sourceGraphInspection;
    if (referenceOnly) {
      if (automaticContract || inspection.canonicalIdentity.graphDigest !=
          model.canonicalGraphDigest || inspection.canonicalIdentity.initializerDigest !=
          model.canonicalInitializerDigest)
        throw std::invalid_argument("prepared canonical ONNX source identity differs");
      auto graph = restoreNativeOnnxPlanningGraph(inspection.graphMetadataJson,
                                                 model.descriptor, control);
      if (graph.graphDigest != inspection.graph.graphDigest ||
          graph.topologicalOrder != inspection.nodeNames)
        throw std::invalid_argument("prepared canonical ONNX node index differs");
      inspection.graph = std::move(graph);
    }
    if (entry.nodes != wan::makeWanMaterialNodeMap(inspection))
      throw std::invalid_argument("canonical ONNX step graph requires exact source node mapping");
    const auto preparationId = "/NDNSF/DI/PREPARE/" + model.canonicalSourceDigest.substr(7);
    detail::logNativeWorkPhase(preparationId, "catalog-graph-inspection", graphWork);
    const auto candidateWork = detail::nativePhaseStarted();
    model.graph = inspection.graph;
    const NativeRequestControl planningControl{
      preparationId, 1, control.deadline,
      [&control] { control.requireActive(); return false; }};
    const auto service = split.at("service_name").get<std::string>();
    std::vector<NativeSplitCandidate> candidates;
    const auto prepare = [&](const NativeJson& record) {
      control.requireActive();
      if (groupedWan && (!record.is_object() || record.size() != 3 ||
          !record.contains("step_template_v2") || !record.contains("dependencies") ||
          !record.contains("resources_by_role")))
        throw std::invalid_argument("Wan layout requires steps, dependencies and role resources");
      wan::OnnxParallelPlan layout;
      layout.plan = nativeCanonicalOnnxStepPlanFromJson(record.at("step_template_v2"),
                                                       record.at("dependencies"));
      const auto ports = [] (const auto& slots) {
        std::vector<NativeAssemblyTensorContractV3> result;
        for (const auto& slot : slots)
          result.push_back({slot.slotId, slot.dtype, slot.shape});
        return result;
      };
      for (const auto& step : layout.plan.steps) {
        if (step.operation != "CALL_SUBGRAPH") continue;
        if (!layout.entries.emplace(step.artifactEntry, wan::OnnxEntryCut{
              step.onnxNodeIndices, ports(step.inputSlots), ports(step.outputSlots)}).second)
          throw std::invalid_argument("canonical ONNX step graph repeats a CALL entry id");
      }
      auto resources = resourceProfilesFromCatalog(record, layout.plan.roles,
                                                   model.descriptor.adapter.backends);
      candidates.push_back(wan::makeWanSplitCandidate(model, inspection, layout, service,
                                                      std::move(resources), planningControl));
    };
    if (groupedWan) {
      for (const auto& record : *alternativeLayouts)
        prepare(record);
    }
    else {
      prepare(split);
    }
    result.cooperativeSplitter =
      std::make_shared<wan::NativeWanSplitStrategy>(std::move(candidates));
    detail::logNativeWorkPhase(preparationId, "catalog-split-candidate", candidateWork);
  }
  else if (route == CatalogRoute::ONNX_SOURCE) {
    if (split.contains("mode"))
      throw std::invalid_argument(
        "ONNX_SOURCE splitter.mode is retired; use selection_mode");
    const auto modeValue = split.find("selection_mode");
    if (modeValue == split.end())
      throw std::invalid_argument("ONNX_SOURCE splitter has no selection mode");
    const auto& modeNode = *modeValue;
    if (!modeNode.is_string())
      throw std::invalid_argument("ONNX_SOURCE selection mode is not a string");
    const auto modeText = modeNode.get<std::string>();
    NativeSourcePartitionMode mode;
    if (modeText == "full") mode = NativeSourcePartitionMode::FULL;
    else if (modeText == "component") mode = NativeSourcePartitionMode::COMPONENT;
    else if (modeText == "hybrid") mode = NativeSourcePartitionMode::HYBRID;
    else if (modeText == "tensor_parallel") mode = NativeSourcePartitionMode::TENSOR_PARALLEL;
    else throw std::invalid_argument("unsupported ONNX_SOURCE mode");
    if (referenceOnly && mode != NativeSourcePartitionMode::COMPONENT && !sourceTensor)
      throw std::invalid_argument("DI_NATIVE_PREPARATION_REFERENCE_RESTORE_UNSUPPORTED");
    auto* inspectedLayouts = sourceTensor ? &sourceTensorLayouts : layouts;
    auto inspection = [&] {
      if (referenceOnly) {
        auto restored = std::move(entry.sourceGraphInspection.value());
        auto graph = restoreNativeOnnxPlanningGraph(restored.graphMetadataJson,
                                                    model.descriptor, control);
        if (graph.graphDigest != restored.graph.graphDigest ||
            graph.topologicalOrder != restored.nodeNames)
          throw std::invalid_argument("prepared ONNX node index differs");
        restored.graph = std::move(graph);
        return restored;
      }
      return inspectedLayouts == nullptr
        ? inspectNativeOnnxPlanningGraph(source, model.descriptor, control)
        : inspectNativeOnnxTensorParallelGraph(source, model.descriptor, control,
                                               *inspectedLayouts);
    }();
    model.graph = inspection.graph;
    if (layouts != nullptr && sourceTensor) *layouts = sourceTensorLayouts;
    NativeSourcePartitionProfile profile;
    profile.mode = mode;
    profile.roles = split.at("roles").get<std::vector<std::string>>();
    profile.boundaryNode = split.value("boundary_node", std::string{});
    const auto componentCuts = split.find("boundary_nodes");
    if (componentCuts != split.end() &&
        (mode != NativeSourcePartitionMode::COMPONENT || split.contains("boundary_node") ||
         !componentCuts->is_array() || componentCuts->empty() ||
         componentCuts->size() >= model.graph.topologicalOrder.size()))
      throw std::invalid_argument("boundary_nodes requires exclusive component cuts in the source graph");
    const auto pipelineCuts = split.find("pipeline_boundaries");
    if (pipelineCuts != split.end()) {
      if (mode != NativeSourcePartitionMode::COMPONENT || split.contains("boundary_node") ||
          componentCuts != split.end() || !pipelineCuts->is_array() ||
          profile.roles.size() < 3 || pipelineCuts->size() != profile.roles.size() - 1 ||
          pipelineCuts->size() >= model.graph.topologicalOrder.size())
        throw std::invalid_argument("pipeline_boundaries requires one ordered cut per handoff");
      profile.pipelineBoundaries = pipelineCuts->get<std::vector<std::string>>();
    }
    profile.inputIngressRole = split.at("input_ingress_role").get<std::string>();
    profile.resultEgressRole = split.at("result_egress_role").get<std::string>();
    profile.postprocessingJson = nativeCanonicalJson(
      split.value("postprocessing", NativeJson::object()));
    profile.inputChannels = split.value("input_channels", std::uint64_t{0});
    profile.convInputAxis = split.value("conv_input_axis", std::string("input-channel"));
    profile.activationShape = split.value("activation_shape", std::vector<std::int64_t>{});
    profile.partialShape = split.value("partial_shape", std::vector<std::int64_t>{});
    profile.activationDtype = split.value("activation_dtype", std::string("float32"));
    profile.activationLayoutDigest = split.value("activation_layout_digest", std::string{});
    profile.convWeightBytes = split.value("conv_weight_bytes", std::uint64_t{0});
    profile.convBiasBytes = split.value("conv_bias_bytes", std::uint64_t{0});
    profile.convInputTensor = split.value("conv_input_tensor", std::string{});
    profile.convWeightInitializer = split.value("conv_weight_initializer", std::string{});
    profile.convBiasInitializer = split.value("conv_bias_initializer", std::string{});
    profile.convOutputTensor = split.value("conv_output_tensor", std::string{});
    profile.convPads = split.value("conv_pads", std::vector<std::int64_t>{});
    profile.convStrides = split.value("conv_strides", std::vector<std::int64_t>{});
    profile.convDilations = split.value("conv_dilations", std::vector<std::int64_t>{});
    std::vector<std::pair<std::string, std::string>> ffnAnchors;
    const auto pairedDown = split.find("ffn_down_node");
    const auto pairedWindows = split.find("ffn_windows");
    const auto attention = split.find("attention_windows");
    const bool blockProgram = attention != split.end();
    if (blockProgram && (mode != NativeSourcePartitionMode::HYBRID ||
        pairedWindows == split.end() || !attention->is_array() ||
        !split.contains("boundary_node") || !split.contains("suffix_node")))
      throw std::invalid_argument("source attention windows require a bounded hybrid block program");
    if (blockProgram) profile.suffixNode = split.at("suffix_node").get<std::string>();
    if (pairedWindows != split.end()) {
      if ((!blockProgram && split.contains("boundary_node")) || pairedDown != split.end() ||
          !pairedWindows->is_array() || pairedWindows->size() < 2)
        throw std::invalid_argument("ffn_windows requires at least two exclusive window declarations");
      for (const auto& window : *pairedWindows) {
        if (!window.is_object() || window.size() != 2 ||
            !window.contains("up_node") || !window.contains("down_node"))
          throw std::invalid_argument("paired FFN window requires up_node and down_node");
        ffnAnchors.emplace_back(window.at("up_node").get<std::string>(),
                                window.at("down_node").get<std::string>());
      }
      if (!blockProgram) profile.boundaryNode = ffnAnchors.front().first;
    }
    else if (pairedDown != split.end()) {
      ffnAnchors.emplace_back(profile.boundaryNode, pairedDown->get<std::string>());
    }
    if (!ffnAnchors.empty() && mode != NativeSourcePartitionMode::HYBRID)
      throw std::invalid_argument("paired FFN window requires source hybrid mode");
    const auto metadata = nativeParseJson(inspection.graphMetadataJson);
    const auto& tensors = metadata.at("tensors");
    const auto initializerBytes = [&] (const std::string& name) {
      const auto& size = tensors.at(name).at("sizeBytes");
      if (!size.is_number_unsigned())
        throw std::invalid_argument("ONNX_SOURCE initializer memory is unknown");
      return size.get<std::uint64_t>();
    };
    if (mode == NativeSourcePartitionMode::TENSOR_PARALLEL) {
      if (profile.roles.size() != 2 || !profile.boundaryNode.empty() || !ffnAnchors.empty())
        throw std::invalid_argument("tensor_parallel needs two source-derived roles without a cut");
      profile.tensorPlan = std::make_shared<NativeOnnxTensorStepPlan>(
        buildNativeOnnxTensorStepPlan(inspection, sourceTensorLayouts,
          {profile.roles[0], profile.roles[1]}, model.descriptor.modelName));
      for (const auto& step : profile.tensorPlan->plan.steps) {
        auto& total = profile.denseWeightBytesByRole[step.unitId];
        for (const auto& [name, users] : inspection.initializerConsumers) {
          control.requireActive();
          if (std::none_of(users.begin(), users.end(), [&] (auto ordinal) {
                return ordinal >= step.sourceLayers.first && ordinal < step.sourceLayers.second;
              }))
            continue;
          const auto bytes = initializerBytes(name);
          if (bytes > std::numeric_limits<std::uint64_t>::max() - total)
            throw std::overflow_error("tensor source role initializer bound overflows");
          total += bytes;
        }
      }
    }
    else if (mode == NativeSourcePartitionMode::HYBRID) {
      const auto& order = model.graph.topologicalOrder;
      const auto boundary = std::find(order.begin(), order.end(), profile.boundaryNode);
      if (boundary == order.end())
        throw std::invalid_argument("hybrid source boundary is absent from the graph");
      auto suffixStart = std::next(boundary);
      if (!ffnAnchors.empty()) {
        if ((!blockProgram && model.graph.modelInputs.size() != 1) ||
            model.graph.modelOutputs.size() != 1 || profile.roles.size() != 4 || profile.inputIngressRole != profile.roles.front() ||
            profile.resultEgressRole != profile.roles.back() || boundary == order.begin())
          throw std::invalid_argument("paired FFN source ports need prefix and suffix owners");
        onnx::ModelProto original;
        if (source.modelBytes.size() > std::numeric_limits<int>::max() ||
            !original.ParseFromArray(source.modelBytes.data(),
                                     static_cast<int>(source.modelBytes.size())))
          throw std::invalid_argument("paired FFN source graph does not match its inspection");
        const auto& graph = original.graph();
        auto next = boundary;
        for (const auto& [upId, downId] : ffnAnchors) {
          control.requireActive();
          const auto upPosition = blockProgram ? std::find(next, order.end(), upId) : next;
          if (upPosition == order.end() || *upPosition != upId)
            throw std::invalid_argument("paired FFN windows must be contiguous and ordered");
          const auto downPosition = std::find(std::next(upPosition), order.end(), downId);
          const auto distance = std::distance(upPosition, downPosition);
          if (downPosition == order.end() || (distance != 2 && distance != 3))
            throw std::invalid_argument("paired FFN must delimit a closed middle window");
          const auto start = inspection.canonicalNodeIndices.at(*upPosition);
          const auto finish = inspection.canonicalNodeIndices.at(*downPosition);
          if (finish >= static_cast<std::uint64_t>(graph.node_size()) ||
              finish < start || finish - start != static_cast<std::uint64_t>(distance))
            throw std::invalid_argument("paired FFN source graph does not match its inspection");
          next = std::next(downPosition);
          const auto& up = graph.node(static_cast<int>(start));
          const auto& down = graph.node(static_cast<int>(finish));
          const auto requireOp = [] (const auto& node, std::string_view op, int inputs) {
            if (!node.domain().empty() || node.op_type() != op || node.input_size() != inputs ||
                node.output_size() != 1 || (op != "Gelu" && node.attribute_size() != 0))
              throw std::invalid_argument("paired FFN window has an unsupported source operator");
          };
          const auto upShape = inspectNativeOnnxLinearProjection(original, up);
          const auto downShape = inspectNativeOnnxLinearProjection(original, down);
          auto activationInput = up.output(0);
          NativeSourceFfnWindow window;
          auto& pair = window.transform;
          pair.kind = "ffn-pair-partial";
          pair.node = *upPosition;
          pair.downNode = *downPosition;
          pair.axis = "ffn-channel";
          pair.input = up.input(0);
          pair.weight = up.input(1);
          pair.downWeight = down.input(1);
          pair.output = down.output(0);
          if (finish - start == 3) {
            const auto& add = graph.node(static_cast<int>(start + 1));
            requireOp(add, "Add", 2);
            if (add.input(0) == activationInput) pair.bias = add.input(1);
            else if (add.input(1) == activationInput) pair.bias = add.input(0);
            else throw std::invalid_argument("paired FFN bias is not fed by the up projection");
            activationInput = add.output(0);
          }
          const auto& gelu = graph.node(static_cast<int>(finish - 1));
          requireOp(gelu, "Gelu", 1);
          if (gelu.input(0) != activationInput || down.input(0) != gelu.output(0))
            throw std::invalid_argument("paired FFN projections do not share their activation");
          const auto floatShape = [&] (const std::string& name) {
            const auto& tensor = tensors.at(name);
            if (tensor.at("dtype") != "float32" || !tensor.at("sizeBytes").is_number_unsigned())
              throw std::invalid_argument("paired FFN requires static FP32 tensors");
            auto shape = tensor.at("shape").get<std::vector<std::int64_t>>();
            if (shape.empty() || std::any_of(shape.begin(), shape.end(), [](auto n) { return n <= 0; }))
              throw std::invalid_argument("paired FFN requires positive source dimensions");
            return shape;
          };
          window.inputShape = floatShape(pair.input);
          window.outputShape = floatShape(pair.output);
          if (upShape.n < 2 || upShape.n != downShape.k || window.inputShape.size() < 2 ||
              window.inputShape.size() != window.outputShape.size() ||
              !std::equal(window.inputShape.begin(), window.inputShape.end() - 1,
                          window.outputShape.begin()) ||
              window.inputShape.back() != upShape.k || window.outputShape.back() != downShape.n ||
              (!pair.bias.empty() && floatShape(pair.bias) != std::vector<std::int64_t>{upShape.n}))
            throw std::invalid_argument("paired FFN source shapes do not contract");
          if (downShape.packed && upShape.n % (2 * downShape.blockSize) != 0)
            throw std::invalid_argument("paired FFN rank boundary splits a packed K block");
          for (const auto& [name, owner] :
               {std::make_pair(pair.weight, start), std::make_pair(pair.downWeight, finish),
                std::make_pair(pair.bias, start + 1),
                std::make_pair(upShape.packed ? up.input(2) : std::string{}, start),
                std::make_pair(downShape.packed ? down.input(2) : std::string{}, finish)}) {
            if (name.empty()) continue;
            const auto users = inspection.initializerConsumers.find(name);
            if (users == inspection.initializerConsumers.end() ||
                users->second != std::vector<std::uint64_t>{owner})
              throw std::invalid_argument("paired FFN initializer has foreign consumers");
            const auto bytes = initializerBytes(name);
            if (bytes > std::numeric_limits<std::uint64_t>::max() - window.weightBytes)
              throw std::overflow_error("paired FFN initializer bytes exceed uint64");
            window.weightBytes += bytes;
          }
          pair.extent = static_cast<std::uint64_t>(upShape.n);
          pair.end = pair.extent / 2 + pair.extent % 2;
          pair.validate();
          window.nodes.assign(upPosition, next);
          if (!blockProgram && !profile.ffnWindows.empty()) {
            const auto& previous = profile.ffnWindows.back();
            if (previous.transform.output != pair.input || previous.outputShape != window.inputShape)
              throw std::invalid_argument("paired FFN windows do not share an exact activation");
          }
          profile.ffnWindows.push_back(std::move(window));
        }
        if (next == order.end())
          throw std::invalid_argument("paired FFN windows leave no suffix");
        if (blockProgram) {
          buildNativeSourceBlockEntries(profile, *attention, inspection, model.graph,
                                        metadata, original, control);
          suffixStart = std::find(next, order.end(), profile.suffixNode);
        }
        else {
          suffixStart = next;
          const auto& first = profile.ffnWindows.front();
          profile.activationShape = first.inputShape;
          profile.partialShape = profile.ffnWindows.back().outputShape;
          profile.inputChannels = first.transform.extent;
          profile.activationDtype = "float32";
          profile.convBiasBytes = 0;
          const auto start = inspection.canonicalNodeIndices.at(*boundary);
          const auto last = inspection.canonicalNodeIndices.at(profile.ffnWindows.back().nodes.back());
          const auto& sourceInput = model.graph.modelInputs.front().name;
          const auto& sourceOutput = model.graph.modelOutputs.front().name;
          bool suffixProducesOutput = false;
          for (auto i = start; i < static_cast<std::uint64_t>(graph.node_size()); ++i) {
            const auto& node = graph.node(static_cast<int>(i));
            if (std::find(node.input().begin(), node.input().end(), sourceInput) != node.input().end())
              throw std::invalid_argument("paired FFN source input has users outside the prefix");
            if (i > last &&
                std::find(node.output().begin(), node.output().end(), sourceOutput) != node.output().end())
              suffixProducesOutput = true;
          }
          if (!suffixProducesOutput)
            throw std::invalid_argument("paired FFN source suffix does not own terminal output");
          std::uint64_t prefixBytes = 0;
          for (const auto& [name, users] : inspection.initializerConsumers) {
            if (std::none_of(users.begin(), users.end(), [start](auto node) { return node < start; }))
              continue;
            const auto bytes = initializerBytes(name);
            if (bytes > std::numeric_limits<std::uint64_t>::max() - prefixBytes)
              throw std::overflow_error("paired FFN prefix initializer bytes exceed uint64");
            prefixBytes += bytes;
          }
          profile.ffnPrefixWeightBytes = prefixBytes;
        }
      }
      else {
        profile.convWeightBytes = initializerBytes(profile.convWeightInitializer);
        profile.convBiasBytes = profile.convBiasInitializer.empty() ? 0 :
          initializerBytes(profile.convBiasInitializer);
      }
      std::set<std::uint64_t> suffixNodes;
      for (auto node = suffixStart; node != order.end(); ++node)
        suffixNodes.insert(inspection.canonicalNodeIndices.at(*node));
      std::uint64_t suffixBytes = profile.convBiasBytes;
      for (const auto& [name, users] : inspection.initializerConsumers) {
        if ((profile.ffnWindows.empty() && name == profile.convBiasInitializer) ||
            std::none_of(users.begin(), users.end(),
                         [&] (auto node) { return suffixNodes.count(node) != 0; }))
          continue;
        const auto bytes = initializerBytes(name);
        if (bytes > std::numeric_limits<std::uint64_t>::max() - suffixBytes)
          throw std::overflow_error("ONNX_SOURCE suffix initializer memory exceeds uint64");
        suffixBytes += bytes;
      }
      profile.suffixWeightBytes = suffixBytes;
    }
    else {
      const auto& order = model.graph.topologicalOrder;
      if (profile.roles.empty())
        throw std::invalid_argument("source partition has no roles");
      const auto denseWeightsForCut = [&](const std::vector<std::string>& boundaries) {
        const auto regions = mapNativeSourceRegions(order, boundaries,
                                                   [&] { control.requireActive(); });
        std::map<std::uint64_t, std::size_t> regionByNode;
        for (const auto& [node, region] : regions) {
          control.requireActive();
          regionByNode.emplace(inspection.canonicalNodeIndices.at(node), region);
        }
        std::map<std::string, std::uint64_t> weights;
        for (const auto& role : profile.roles) weights.emplace(role, 0);
        for (const auto& [name, users] : inspection.initializerConsumers) {
          control.requireActive();
          std::set<std::size_t> regions;
          for (const auto user : users) regions.insert(regionByNode.at(user));
          for (const auto region : regions) {
            auto& total = weights.at(profile.roles.at(region));
            const auto bytes = initializerBytes(name);
            if (bytes > std::numeric_limits<std::uint64_t>::max() - total)
              throw std::overflow_error("ONNX_SOURCE dense initializer memory exceeds uint64");
            total += bytes;
          }
        }
        return weights;
      };
      if (mode == NativeSourcePartitionMode::FULL) {
        profile.denseWeightBytesByRole = denseWeightsForCut({});
      }
      else if (pipelineCuts != split.end()) {
        profile.denseWeightBytesByRole = denseWeightsForCut(profile.pipelineBoundaries);
      }
      else {
        if (profile.roles.size() != 2)
          throw std::invalid_argument("component source boundary does not cover two regions");
        if (componentCuts != split.end()) {
          const auto names = componentCuts->get<std::vector<std::string>>();
          const std::set<std::string> unique(names.begin(), names.end());
          if (unique.size() != names.size())
            throw std::invalid_argument("component boundaries are duplicated");
          profile.boundaryNode = names.front();
          for (auto cut = std::next(names.begin()); cut != names.end(); ++cut)
            profile.additionalComponentCuts.push_back({*cut, denseWeightsForCut({*cut})});
        }
        profile.denseWeightBytesByRole = denseWeightsForCut({profile.boundaryNode});
      }
    }
    if (mode == NativeSourcePartitionMode::COMPONENT || sourceTensor)
      entry.sourceGraphInspection = std::move(inspection);
    auto strategy = std::make_shared<NativeSourcePartitionStrategy>(std::move(profile));
    result.cooperativeSplitter = std::move(strategy);
  }
  else if (route == CatalogRoute::DEEPSEEK_V41) {
    // C1: an independent DeepSeek branch. The pinned source/weight digests and
    // the descriptor were already checked above; the versioned facts section is
    // parsed only after the source graph identity is proven.
    if (model.descriptor.modelFormat != "onnx")
      throw std::invalid_argument("DEEPSEEK_V41 requires an inspected ONNX source");
    const auto graphWork = detail::nativePhaseStarted();
    if (referenceOnly) {
      // C6: rebuild the exact same planning graph from the sealed source-free
      // catalog. The prepared metadata carries the recorded graph facts; a
      // missing, tampered or contradictory record is rejected instead of being
      // completed by a compatibility default.
      if (!entry.sourceGraphInspection)
        throw std::invalid_argument(
          "prepared deepseek source graph facts are missing from the sealed metadata");
      auto& restored = *entry.sourceGraphInspection;
      if (restored.canonicalIdentity.graphDigest != model.canonicalGraphDigest ||
          restored.canonicalIdentity.initializerDigest != model.canonicalInitializerDigest)
        throw std::invalid_argument(
          "prepared deepseek source identity differs from the pinned catalog");
      auto graph = restoreNativeOnnxPlanningGraphFacts(restored.graphMetadataJson,
        model.descriptor.adapter.descriptorDigest(), control);
      if (graph.graphDigest != restored.graph.graphDigest ||
          graph.topologicalOrder != restored.nodeNames)
        throw std::invalid_argument(
          "prepared deepseek node index differs from the sealed graph record");
      restored.graph = std::move(graph);
      if (sourceConfig.contains("initializer_digest") &&
          sourceConfig.at("initializer_digest").get<std::string>() !=
            model.canonicalInitializerObjectDigest)
        throw std::invalid_argument(
          "prepared deepseek initializer object differs from the sealed catalog");
    }
    else {
      entry.sourceGraphInspection = inspectNativeOnnxSourceGraph(source, model.descriptor, control);
      // DeepSeek always inspects the graph below. Reuse the inspection's
      // canonical initializer identity without indexing the weights again.
      const auto& identity = entry.sourceGraphInspection->canonicalIdentity;
      model.canonicalInitializerDigest = identity.initializerDigest;
      if (identity.graphDigest != model.canonicalGraphDigest)
        throw std::invalid_argument("deepseek source graph digest differs from the pinned catalog");
      if (physicalDeepSeekRanks)
        deepseek::recordDeepSeekV41RankNodeFacts(*entry.sourceGraphInspection,
                                                source.modelBytes, control);
    }
    // The semantic planning graph is a projection of this verified source graph,
    // so it keeps the source graph identity instead of accepting a second,
    // unverified planning digest from the catalog descriptor.
    if (model.descriptor.graphDigest != model.canonicalGraphDigest)
      throw std::invalid_argument(
        "deepseek plan graph digest must equal the pinned canonical source graph digest");
    const auto factsSection = root.find("deepseek_v41");
    if (factsSection == root.end() || !factsSection->is_object())
      throw std::invalid_argument(
        "DEEPSEEK_V41 catalog requires a versioned deepseek_v41 facts section");
    NativeStateTensorMapping mapping;
    mapping.inputs = root.value("state_inputs", NativeStateTensorMapping::Roles{});
    mapping.outputs = root.value("state_outputs", NativeStateTensorMapping::Roles{});
    const std::string preparationId =
      "/NDNSF/DI/PREPARE/" + model.canonicalSourceDigest.substr(7);
    const NativeRequestControl layoutControl{
      preparationId, 1, control.deadline,
      [&control] { control.requireActive(); return false; }};
    deepseekLayout = deepseek::buildDeepSeekV41CatalogLayout(
      model.descriptor, entry.sourceGraphInspection->graph,
      entry.sourceGraphInspection->graphMetadataJson, split, *factsSection, entry.nodes,
      std::move(deepseekResources), mapping, layoutControl);
    if (physicalDeepSeekRanks) {
      std::vector<std::pair<std::string, std::uint64_t>> ends;
      if (deepseekRoles.size() == 2)
        ends.emplace_back(deepseekRoles.front(), split.at("layer_cut").get<std::uint64_t>());
      ends.emplace_back(deepseekRoles.back(), deepseekLayout->facts.layerCount);
      deepseek::expandDeepSeekV41RankCatalogLayout(*deepseekLayout, model.canonicalSourceDigest,
        *entry.sourceGraphInspection, root.at("rank_source"), ends, layoutControl);
    }
    model.graph = deepseekLayout->graph;
    entry.nodes = deepseekLayout->nodeMapping;
    detail::logNativeWorkPhase(preparationId, "catalog-deepseek-layout", graphWork);
  }
  else {
    if (referenceOnly)
      throw std::invalid_argument("DI_NATIVE_PREPARATION_AUTOMATIC_SOURCE_UNSUPPORTED");
    const auto initializerFile = sourceConfig.value("initializer_file", std::string{});
    OpenedAutomaticOnnxSource opened;
    opened.source = source;
    opened.modelDigest = nativePlanningDigest(opened.source.modelBytes.data(),
                                              opened.source.modelBytes.size());
    if (sourceConfig.contains("initializer_files") || source.externalFileRanges.size() > 1) {
      if (!initializerFile.empty() || !sourceConfig.contains("initializer_files") ||
          source.externalFileRanges.empty())
        throw std::invalid_argument("automatic external initializer configuration is inconsistent");
      opened.externalFiles = automaticOnnxExternalInventory(source, control);
      if (automaticOnnxExternalFilesJson(opened.externalFiles) != sourceConfig.at("initializer_files"))
        throw std::invalid_argument("automatic external initializer inventory differs from catalog");
    }
    else if (source.initializerBytes || source.initializerRangeSource) {
      if (initializerFile.empty() || entry.model.canonicalInitializerObjectDigest.empty() ||
          entry.model.canonicalInitializerBytes == 0)
        throw std::invalid_argument("automatic external initializer identity is incomplete");
      // Preserve the legacy pinned single-sidecar identity.
      opened.externalFiles.push_back(AutomaticOnnxSourceFile{
        std::filesystem::path(initializerFile).filename().string(),
        entry.model.canonicalInitializerBytes,
        entry.model.canonicalInitializerObjectDigest});
    }
    else if (!initializerFile.empty() || !source.externalFileRanges.empty())
      throw std::invalid_argument("pinned automatic initializer object is missing");
    opened.sourceDigest = automaticOnnxSourceDigest(opened.modelDigest,
                                                    opened.externalFiles, control);
    auto automatic = inspectAutomaticOnnxModel(std::move(opened), control);
    automaticModel = std::make_shared<const AutomaticOnnxModel>(std::move(automatic));
    auto strategy = std::make_shared<AutomaticOnnxSplitStrategy>(automaticModel);
    model.graph = strategy->inspectGraph(model.descriptor, model.descriptor.sourceRevision,
                                         entry.recipe.maxNodes);
    // result.automaticContract was already assigned (empty) before this branch;
    // set it here as well so the automatic catalog carries its contract.
    result.automaticContract = std::make_shared<const AutomaticOnnxContract>(
      automaticModel->contract);
    result.cooperativeSplitter = std::move(strategy);
  }
  result.stateMapping.inputs = root.value("state_inputs", NativeStateTensorMapping::Roles{});
  result.stateMapping.outputs = root.value("state_outputs", NativeStateTensorMapping::Roles{});
  result.model = model;
  if (!referenceOnly) {
    // The automatic splitter's planning graph is the automatic inspection's
    // source graph. Reusing it keeps the role preparer's source/planning
    // identity check meaningful without an explicit ONNX node mapping.
    if (route == CatalogRoute::AUTOMATIC && automaticModel)
      entry.sourceGraphInspection = automaticModel->inspection;
    else if (!entry.sourceGraphInspection)
      entry.sourceGraphInspection = inspectNativeOnnxSourceGraph(source, model.descriptor, control);
    // Only adapters with a reference-only restore contract publish this
    // metadata. Unsupported adapters remain on the source-backed path and
    // therefore cannot create a receipt that a later prepare cannot restore.
    // C6: the DeepSeek route publishes the same prepared graph facts as the
    // source-defined and canonical-step routes so a source-free reopen can
    // rebuild its layout/candidate without the original ONNX bytes.
    if (sourceDefined || canonicalSteps || route == CatalogRoute::DEEPSEEK_V41 || sourceTensor ||
        (route == CatalogRoute::ONNX_SOURCE && split.at("selection_mode") == "component"))
      source.preparedMetadataJson = encodeNativePreparedOnnxMetadata(
        model, *entry.sourceGraphInspection, nullptr, control, sourceTensorLayouts);
    else if (route == CatalogRoute::AUTOMATIC) {
      if (!automaticModel)
        throw std::logic_error("automatic source model was released before metadata");
      // The automatic inspection owns the source graph facts that back the
      // automatic contract. The legacy source-graph pass derives a different
      // graph digest for the same bytes, so reuse the automatic inspection
      // rather than comparing two representations of one source.
      source.preparedMetadataJson = encodeNativePreparedOnnxMetadata(
        model, automaticModel->inspection, automaticModel.get(), control);
    }
  }
  // The projected-plan branch runs after the source is moved into the catalog entry, so
  // the bytes the shape derivation needs are captured here. `deriveQwenTpShape` parses
  // the serialized graph, which only exists before the move.
  const auto projection = tensorProjection(split);
  const bool fullK = projection != qwen::QwenTpProjection::PARTIAL_SUM;
  if (split.contains("tensor_projection") && route != CatalogRoute::QWEN)
    throw std::invalid_argument("unsupported tensor projection mode");
  // Reject the removed field instead of silently accepting work this build does not run.
  if (split.contains("tensor_local_mlp_layers"))
    throw std::invalid_argument("tensor_local_mlp_layers is not supported");
  const bool legacyQwen = route == CatalogRoute::QWEN && !groupedTransformer;
  std::optional<qwen::QwenTpShape> tensorShape;
  const bool groupedTensorPlan = groupedTransformer &&
    std::any_of(alternativeLayouts->begin(), alternativeLayouts->end(), hasTensorRanks);
  if ((legacyQwen && hasTensorRanks(split)) || groupedTensorPlan || adaptiveRequested) {
    const auto& ranges = groupedTensorPlan ? alternativeLayouts->front().at("layer_ranges")
                                          : split.at("layer_ranges");
    const auto& last = ranges.back();
    const auto layers = last.at(1).get<std::uint64_t>();
    if (!source.modelBytes.empty()) {
      tensorShape = qwen::deriveQwenTpShape(source.modelBytes, layers);
    }
    else {
      if (!entry.sourceGraphInspection)
        throw std::invalid_argument("Qwen tensor planning requires inspected graph facts");
      const auto& facts = *entry.sourceGraphInspection;
      tensorShape = qwen::deriveQwenTpShapeFromGraphMetadata(
        facts.graphMetadataJson, layers, facts.initializerConsumers);
    }
  }
  // Mixed attention needs both state families and explicit head ranges, including
  // a single equal-weight tensor stage. The V1 projection carries neither.
  // The adaptive splitter keeps the whole-model plan unsharded; its tensor shape
  // and inspected graph facts exist only for lowering dynamic joint layouts.
  const bool sourceBoundTensorPlan = legacyQwen && !adaptiveRequested && tensorShape &&
    (split.at("roles").size() > 1 || split.contains("tensor_rank_weights_by_role") || fullK ||
     !tensorShape->linear.layers.empty());
  if (fullK && !sourceBoundTensorPlan)
    throw std::invalid_argument("full-K projection requires a source-bound tensor plan");
  const auto rankWeights = tensorRankWeights(split, sourceBoundTensorPlan);
  const auto planningGraphInspection = tensorShape ? entry.sourceGraphInspection
                                                   : std::optional<NativeOnnxGraphInspection>{};
  const bool shareLegacyQwenEmbedding = legacyQwen && !sourceBoundTensorPlan &&
    split.at("tensor_degrees").at(0).get<std::uint64_t>() > 1 &&
    entry.sourceGraphInspection && qwen::supportsQwenSharedInitEmbedding(
      *entry.sourceGraphInspection, split.at("layer_ranges").at(0).at(1).get<std::uint64_t>());
  // The catalog groups non-layer weights in embedding_bytes. Move only
  // initializers used exclusively by the final stage out of the ingress
  // estimate. Tied weights stay in the shared budget. Exact admission still
  // uses each materialized role's consumed initializer set.
  std::uint64_t headBytes = 0;
  std::uint64_t tiedHeadBytes = 0;
  if (adaptiveRequested && adaptiveProfile && adaptiveProfile->embeddingBytes > 0 &&
      planningGraphInspection && entry.nodes.count("final-norm-head")) {
    const auto& indices = entry.nodes.at("final-norm-head");
    const std::set<std::uint64_t> head(indices.begin(), indices.end());
    const auto metadata = nativeParseJson(planningGraphInspection->graphMetadataJson);
    bool headOverflow = false;
    for (const auto& [name, users] : planningGraphInspection->initializerConsumers) {
      if (users.empty() || !std::any_of(users.begin(), users.end(),
            [&] (auto node) { return head.count(node) > 0; }))
        continue;
      const auto& size = metadata.at("tensors").at(name).at("sizeBytes");
      if (!size.is_number_unsigned())
        continue;
      const auto bytes = size.get<std::uint64_t>();
      const bool exclusive = std::all_of(users.begin(), users.end(),
        [&] (auto node) { return head.count(node) > 0; });
      if (exclusive) {
        if (!headOverflow) {
          if (bytes > adaptiveProfile->embeddingBytes - headBytes) {
            // A legacy profile may cover the embedding alone.
            headBytes = 0;
            headOverflow = true;
          }
          else {
            headBytes += bytes;
          }
        }
      }
      else if (bytes <= std::numeric_limits<std::uint64_t>::max() - tiedHeadBytes) {
        // Tied embedding/lm_head weight shared between head and non-head nodes.
        tiedHeadBytes += bytes;
      }
    }
  }
  // Derived layouts carry a copy of the whole-model budget. Hand-authored
  // layouts retain their explicit per-stage requirements.
  const auto derivedPipeline = [] (const NativeJson& layout) {
    return layout.value("resources_from_whole_model", false);
  };
  std::shared_ptr<const PipelineWeights> pipeline;
  const bool derived = groupedTransformer
    ? std::any_of(alternativeLayouts->begin(), alternativeLayouts->end(), derivedPipeline)
    : derivedPipeline(split);
  if (adaptiveRequested || derived) {
    if (!sourceDefined || !entry.sourceGraphInspection || (derived && adaptiveRequested))
      throw std::invalid_argument("pipeline accounting requires a transformer source");
    const auto& layout = groupedTransformer ? alternativeLayouts->front() : split;
    const auto layers = layout.at("layer_ranges").back().at(1).get<std::uint64_t>();
    pipeline = std::make_shared<const PipelineWeights>(
      layers, entry.nodes, *entry.sourceGraphInspection, control,
      adaptiveRequested && model.descriptor.adapterId == "qwen" ? &tensorShape.value() : nullptr);
    if (derived && !groupedTransformer)
      pipeline->apply(split, resourceProfiles);
  }
  entry.source = std::move(source);
  const auto assemblyByteLimit = entry.recipe.maxAssembledBytes;
  std::vector<NativeCanonicalCatalogEntry> entries;
  entries.push_back(std::move(entry));
  const auto materialWork = detail::nativePhaseStarted();
  result.preparation = std::make_shared<const NativeCanonicalPreparationCatalog>(
    std::move(entries), control,
    sourceDefined ? NativeStateContractBinding::SOURCE : NativeStateContractBinding::DECLARED);
  if (deepseekLayout) {
    // C15: carry the sealed kernel ABI's custom domains into the candidate so
    // every expanded role and Provider session knows which library it needs.
    if (result.kernelAbi.has_value()) {
      deepseekLayout->candidate.customOpDomains =
        deepseek::nativeRequiredCustomOpDomains(*result.kernelAbi);
      // The candidate was sealed before the kernel ABI was attached; recompute
      // its digest so the identity covers the required custom domains.
      deepseekLayout->candidate.candidateDigest =
        deepseekLayout->candidate.computedDigest();
    }
    // C1/C3: full-form strategy. The region port is the production role
    // preparer bound to the exact owned model and catalog; the closure keeps the
    // immutable preparation alive instead of borrowing a stack object.
    std::shared_ptr<const NativeInspectedModel> ownedModel =
      result.preparation->modelRefFor(result.model.descriptor);
    std::shared_ptr<const NativeCanonicalPreparationCatalog> preparation = result.preparation;
    auto strategy = std::make_shared<deepseek::DeepSeekV41SplitStrategy>(
      std::move(deepseekLayout->candidate), deepseekLayout->facts,
      [preparation, ownedModel] (const std::vector<std::string>& nodeIds,
                                 const std::vector<std::string>& additionalOutputs,
                                 const NativeRequestControl& regionControl) {
        return preparation->sourceRegion(*ownedModel, nodeIds, additionalOutputs, regionControl);
      });
    result.cooperativeSplitter = strategy;
    deepseekFacts = deepseekLayout->facts;
    result.stateMapping = std::move(deepseekLayout->stateMapping);
    deepseekLayout.reset();
  }

  // Freeze the graph-dependent planning facts at prepare time.  The request
  // planner still rechecks the candidate/roles and performs all request-bound
  // admission, placement, grant, and projection work, but it no longer walks
  // the ONNX semantic graph after ACK closure.
  NativeRequestControl planningControl{
    "/NDNSF/DI/PREPARE/" + result.model.canonicalSourceDigest.substr(7), 1,
    control.deadline, [&control] { control.requireActive(); return false; }};
  detail::logNativeWorkPhase(planningControl.requestId, "catalog-material-preparation", materialWork);
  const auto rolesWork = detail::nativePhaseStarted();
  ExtensionControl extensionControl{
    control.deadline, [&control] { control.requireActive(); return false; }};
  // C12: the adaptive splitter keeps the whole-model fallback for requests that
  // never reach the joint coordinator (recovery, trained, pinned conversation),
  // and exposes one catalog-owned materializer that lowers a dynamic joint
  // layout with the exclusive source facts captured here. The materializer
  // copies these immutable owners instead of borrowing catalog stack state.
  if (adaptiveRequested) {
    if (!adaptiveProfile || !tensorShape || !planningGraphInspection ||
        resourceProfiles.size() != 1)
      throw std::invalid_argument(
        "adaptive Qwen splitter requires inspected source shape, graph facts and one stage profile");
    const auto& baseRole = split.at("roles").at(0).get<std::string>();
    const auto prefix = baseRole.substr(0, baseRole.rfind('/') + 1);
    if (prefix.empty() || baseRole.rfind('/') == std::string::npos)
      throw std::invalid_argument("adaptive Qwen base role has no stage prefix");
    const auto baseArtifact =
      split.at("artifact_digests_by_role").at(baseRole).get<std::string>();
    const auto baseWeightBytes =
      split.at("weight_bytes_by_role").at(baseRole).get<std::uint64_t>();
    const auto artifactProfileDigest =
      root.at("recipe").at("artifact_profile_digest").get<std::string>();
    const auto contentDigest = result.model.descriptor.contentDigest;
    const auto profile = *adaptiveProfile;
    const auto totalLayers = profile.layers;
    const auto shape = *tensorShape;
    const auto inspection = *planningGraphInspection;
    const auto baseMapping = result.stateMapping;
    const auto baseResources = resourceProfiles.at(baseRole);
    auto roleIdentity = std::make_shared<NativeStrategyIdentity>();
    const auto adaptiveFamily = std::string(route == CatalogRoute::LLAMA ? "llama" : "qwen");
    const auto tensorRequirement =
      [baseResources, totalLayers, pipeline, shape]
      (std::uint64_t begin, std::uint64_t finish, const std::vector<std::uint64_t>& weights)
      -> std::optional<NativeRoleResourceRequirement> {
        auto stageReq = baseResources;
        const std::uint64_t span = finish - begin;
        const auto ranges = qwen::resolveQwenTpRankRanges(
          shape, weights, !shape.linear.layers.empty());
        if (stageReq.kvBytes) {
          // Attention and recurrent state follow the resolved head groups. Either axis
          // can own the largest share after rounding to whole groups.
          const auto bytes = scaleUp(*stageReq.kvBytes, span, totalLayers);
          std::uint64_t largest = 0;
          for (const auto& r : ranges) {
            largest = std::max(largest, scaleUp(bytes, r.kvEnd - r.kvBegin, shape.kvHeads));
            if (r.linearEnd > r.linearBegin)
              largest = std::max(largest, scaleUp(bytes, r.linearEnd - r.linearBegin,
                                                   shape.linear.keyHeads));
          }
          stageReq.kvBytes = largest;
        }
        if (stageReq.weightBytes && *stageReq.weightBytes > 0) {
          const auto rank = pipeline->rankBytes(shape, begin, finish, ranges);
          if (rank > *stageReq.weightBytes) return std::nullopt;
          stageReq.weightBytes = std::max<std::uint64_t>(1, rank);
        }
        return stageReq;
      };
    auto materializer =
      [preparation = result.preparation,
       ownedModel = result.preparation->modelRefFor(result.model.descriptor),
       shape, inspection, contentDigest, artifactProfileDigest, baseRole, prefix, baseArtifact,
       baseWeightBytes, baseResources, baseMapping, totalLayers, roleIdentity, adaptiveFamily,
       tensorRequirement, pipeline]
      (const NativeJson& layout, const NativeRequestControl& requestControl)
      -> std::optional<NativeDynamicLayoutResult> {
        requestControl.requireActive();
        if (!layout.is_object() ||
            layout.value("schema", std::string{}) != "ndnsf-di-joint-layout-v1") {
          return std::nullopt;
        }
        const auto stageLayers = layout.find("stage_layers");
        const auto degrees = layout.find("tensor_degrees");
        const auto weightRows = layout.find("rank_weights");
        if (stageLayers == layout.end() || !stageLayers->is_array() || stageLayers->empty() ||
            stageLayers->size() > 4 ||
            degrees == layout.end() || !degrees->is_array() ||
            degrees->size() != stageLayers->size() ||
            weightRows == layout.end() || !weightRows->is_array() ||
            weightRows->size() != stageLayers->size()) {
          return std::nullopt;
        }
        const auto rolePrefix = prefix;
        const auto base = baseRole;
        const auto unsignedValue = [](const NativeJson& value) -> std::optional<std::uint64_t> {
          if (value.is_number_unsigned()) return value.get<std::uint64_t>();
          if (value.is_number_integer() && value.get<std::int64_t>() >= 0)
            return static_cast<std::uint64_t>(value.get<std::int64_t>());
          return std::nullopt;
        };
        std::vector<qwen::NativeQwenLayerSplit::LayerRange> ranges;
        std::vector<std::string> stageRoles;
        std::vector<std::uint64_t> stageDegrees;
        std::map<std::string, std::string> artifacts;
        std::map<std::string, std::vector<std::string>> rankArtifacts;
        std::map<std::string, std::uint64_t> weightBytes;
        std::map<std::string, NativeRoleResourceRequirement> stageResources;
        std::map<std::string, std::vector<std::uint64_t>> rankWeights;
        NativeStateTensorMapping stageMapping;
        std::uint64_t expectedBegin = 0;
        for (std::size_t index = 0; index < stageLayers->size(); ++index) {
          const auto& range = stageLayers->at(index);
          const auto& degreeValue = degrees->at(index);
          const auto& weightRow = weightRows->at(index);
          if (!range.is_array() || range.size() != 2 || !weightRow.is_array()) {
            return std::nullopt;
          }
          const auto begin = unsignedValue(range.at(0));
          const auto finish = unsignedValue(range.at(1));
          const auto degree = unsignedValue(degreeValue);
          if (!begin || !finish || !degree || *begin != expectedBegin || *finish <= *begin ||
              *finish > totalLayers || *degree == 0 || *degree > 4) {
            return std::nullopt;
          }
          const std::uint64_t d = *degree;
          const auto role = rolePrefix + std::to_string(index);
          stageRoles.push_back(role);
          ranges.emplace_back(*begin, *finish);
          stageDegrees.push_back(d);
          if (d == 1) {
            if (!weightRow.empty()) return std::nullopt;
          }
          else {
            if (weightRow.size() != d) return std::nullopt;
            std::vector<std::uint64_t> weights;
            for (const auto& weight : weightRow) {
              const auto value = unsignedValue(weight);
              if (!value || *value == 0) return std::nullopt;
              weights.push_back(*value);
            }
            rankWeights.emplace(role, std::move(weights));
          }
          const auto binding = nativeCanonicalJson(NativeJson::array(
            {contentDigest, baseArtifact, artifactProfileDigest, *begin, *finish, d, weightRow}));
          const bool whole = d == 1 && *begin == 0 && *finish == totalLayers;
          artifacts.emplace(role, whole ? baseArtifact : nativePlanningDigest(binding));
          if (d > 1) {
            std::vector<std::string> digests;
            for (std::uint64_t rank = 0; rank < d; ++rank)
              digests.push_back(nativePlanningDigest(binding + "#" + std::to_string(rank)));
            rankArtifacts.emplace(role, std::move(digests));
          }
          weightBytes.emplace(role, baseWeightBytes);
          auto stageReq = baseResources;
          if (d == 1) {
            stageReq = pipeline->requirement(baseResources, *begin, *finish).first;
          }
          else {
            auto requirement = tensorRequirement(*begin, *finish, rankWeights.at(role));
            if (!requirement) return std::nullopt;
            stageReq = std::move(*requirement);
          }
          stageResources.emplace(role, std::move(stageReq));
          const auto baseInputs = baseMapping.inputs.find(base);
          const auto baseOutputs = baseMapping.outputs.find(base);
          if (baseInputs == baseMapping.inputs.end() ||
              baseOutputs == baseMapping.outputs.end()) {
            return std::nullopt;
          }
          auto& mappedInputs = stageMapping.inputs[role];
          auto& mappedOutputs = stageMapping.outputs[role];
          for (auto layer = *begin; layer < *finish; ++layer) {
            for (const auto* kind : {"key", "value"}) {
              const auto suffix = std::string(kind) + "." + std::to_string(layer);
              const auto input = baseInputs->second.find("past_" + suffix);
              const auto output = baseOutputs->second.find("present_" + suffix);
              if (input == baseInputs->second.end() || input->second.empty() ||
                  output == baseOutputs->second.end() || output->second.empty()) {
                return std::nullopt;
              }
              mappedInputs.emplace("past_" + suffix, input->second);
              mappedOutputs.emplace("present_" + suffix, output->second);
            }
          }
          expectedBegin = *finish;
        }
        if (expectedBegin != totalLayers) return std::nullopt;
        const bool sharded = std::any_of(stageDegrees.begin(), stageDegrees.end(),
          [](std::uint64_t degree) { return degree > 1; });
        const ExtensionControl extension{requestControl.deadline, requestControl.cancelled};
        if (stageRoles.empty()) return std::nullopt;
        qwen::NativeQwenLayerSplit splitter(ranges, artifacts, weightBytes, stageRoles,
          stageDegrees, stageRoles.front(), stageRoles.back(), adaptiveFamily, rankArtifacts);
        NativeSplitCandidate candidate;
        NativeStateTensorMapping mapping;
        if (sharded) {
          const qwen::QwenTpSourceRegionPort region = [&](const auto& nodes, const auto& outputs) {
            return preparation->sourceRegion(*ownedModel, nodes, outputs, requestControl);
          };
          try {
            auto [lowered, unitStages] = splitter.lowerSourceHybrid(
              ownedModel->descriptor, ownedModel->graph, shape, stageResources, inspection,
              region, stageMapping, extension, rankWeights, qwen::QwenTpProjection::PARTIAL_SUM);
            candidate = std::move(lowered);
            mapping = detail::remapNativeStateRoles(stageMapping, unitStages);
          }
          catch (const std::exception& exc) {
            logRuntimeEvidence("NDNSF_DI_ADAPTIVE_MATERIALIZE_SKIPPED stage=lower-hybrid error=" +
              std::string(exc.what()));
            return std::nullopt;
          }
        }
        else {
          try {
            auto candidates = splitter.enumerate(ownedModel->descriptor, ownedModel->graph,
              NativeCandidateBudget{1}, extension);
            if (candidates.size() != 1) return std::nullopt;
            candidate = std::move(candidates.front());
          }
          catch (const std::exception& exc) {
            logRuntimeEvidence("NDNSF_DI_ADAPTIVE_MATERIALIZE_SKIPPED stage=enumerate error=" +
              std::string(exc.what()));
            return std::nullopt;
          }
          candidate.requirementsByRole = stageResources;
          mapping = std::move(stageMapping);
        }
        try {
          candidate.splitter = *roleIdentity;
          candidate.candidateDigest = candidate.computedDigest();
          auto bound = preparation->bindCatalogStateContracts(
            *ownedModel, candidate, mapping, requestControl);
          auto roles = preparation->prepareRoles(*ownedModel, bound, requestControl);
          if (roles.empty()) return std::nullopt;
          NativeDynamicLayoutResult result;
          result.candidate = std::move(bound);
          result.roles = std::move(roles);
          return result;
        }
        catch (const std::exception& exc) {
          logRuntimeEvidence("NDNSF_DI_ADAPTIVE_MATERIALIZE_SKIPPED stage=bind-prepare error=" +
            std::string(exc.what()));
          return std::nullopt;
        }
      };
    auto adaptiveStrategy = std::make_shared<qwen::NativeAdaptiveQwenSplitStrategy>(
      profile, contentDigest, transformerStrategy, materializer, adaptiveFamily);
    *roleIdentity = adaptiveStrategy->identity();
    result.cooperativeSplitter = adaptiveStrategy;
    result.adaptiveSplitter = true;
    result.jointLayerProfile = profile.toJointProfile();
    result.jointLayerProfile.tensorUnits = shape.kvHeads;
    result.jointLayerProfile.tensorSlices = [shape](const auto& weights) {
      std::vector<std::uint64_t> cuts;
      for (const auto& range : qwen::resolveQwenTpRankRanges(
             shape, weights, !shape.linear.layers.empty())) {
        cuts.insert(cuts.end(), {range.kvEnd, range.ffnEnd, range.linearEnd});
      }
      return cuts;
    };
    result.jointLayerProfile.tensorMemory =
      [pipeline, tensorRequirement, linear = shape.linear.layers](
        auto begin, auto end, const auto& weights) {
        if (!linear.empty()) {
          const auto count = std::distance(linear.lower_bound(begin), linear.lower_bound(end));
          if (!count || static_cast<std::uint64_t>(count) == end - begin)
            throw std::invalid_argument("mixed attention stage needs both axes");
        }
        const auto stage = tensorRequirement(begin, end, weights);
        if (!stage) throw std::invalid_argument("invalid rank weights");
        return NativeJointLayerResourceProfile::PipelineMemory{
          pipeline->bytes(begin, end), stage->estimatedPeakGpuMemoryBytes().value()};
      };
    result.jointLayerProfile.pipelineBytesPerToken = pipeline->boundaryBytes();
    result.jointLayerProfile.pipelineMemory =
      [pipeline, baseResources] (std::uint64_t begin, std::uint64_t end) {
        const auto [stage, consumed] = pipeline->requirement(baseResources, begin, end);
        return NativeJointLayerResourceProfile::PipelineMemory{
          consumed, stage.estimatedPeakGpuMemoryBytes().value()};
      };
    result.jointLayerProfile.embeddingBytes -= headBytes;
    result.jointLayerProfile.headBytes = headBytes;
    result.jointLayerProfile.tiedHeadBytes = tiedHeadBytes;
    result.jointLayerProfile.sourceLimitBytes = recipe.at("max_source_bytes");
    result.jointLayerProfile.assemblyLimitBytes = recipe.at("max_assembled_bytes");
    result.jointLayerProfile.runtimePeakBytes =
      baseResources.estimatedPeakGpuMemoryBytes().value();
    {
      const auto addOpt = [](std::uint64_t& dst, const std::optional<std::uint64_t>& src) {
        if (src && *src <= std::numeric_limits<std::uint64_t>::max() - dst)
          dst += *src;
      };
      std::uint64_t fixedDev = 0;
      addOpt(fixedDev, baseResources.activationBytes);
      addOpt(fixedDev, baseResources.workspaceBytes);
      addOpt(fixedDev, baseResources.transientBytes);
      result.jointLayerProfile.runtimeFixedDeviceBytes = fixedDev;
      if (std::isfinite(baseResources.safetyMargin) && baseResources.safetyMargin >= 1.0)
        result.jointLayerProfile.deviceHeadroomFactor = baseResources.safetyMargin;
    }
    result.dynamicLayoutMaterializer =
      [adaptiveStrategy](const NativeDynamicLayoutRequest& request,
                         const NativeRequestControl& requestControl)
      -> std::optional<NativeDynamicLayoutResult> {
        return adaptiveStrategy->materializeLayout(request.layout, requestControl);
      };
    extensionControl.allowPlacementBudgetFallback = false;
  }
  std::vector<NativePreparedPlanningCandidate> preparedCandidates;
  // A sharded Qwen catalog produces a projected plan rather than a pipeline candidate.
  // The stage list still describes the topology, but each stage's ranks are separate
  // units with their own plan, so the candidate is built from the projection instead of
  // from the splitter's per-stage enumeration.
  if (tensorShape && !groupedTransformer && !adaptiveRequested) {
    // Keep V1 for ordinary single-stage catalogs without explicit shard axes.
    const auto& degrees = split.at("tensor_degrees");
    const auto& stageRoles = split.at("roles");
    if (!planningGraphInspection)
      throw std::invalid_argument("Qwen tensor catalog requires inspected source port facts");
    if (sourceBoundTensorPlan) {
      const qwen::QwenTpSourceRegionPort region = [&] (const auto& nodes, const auto& outputs) {
        return result.preparation->sourceRegion(result.model, nodes, outputs, planningControl);
      };
      auto [candidate, unitStages] = transformerStrategy->lowerSourceHybrid(
        result.model.descriptor, result.model.graph, *tensorShape, resourceProfiles,
        *planningGraphInspection, region, result.stateMapping, extensionControl, rankWeights,
        projection);
      projectedCandidate = std::move(candidate);
      sourceRoleByUnit = std::move(unitStages);
    }
    else {
    const auto degree = degrees.at(0).get<std::uint64_t>();
    const auto stageRole = stageRoles.at(0).get<std::string>();
    const auto& shape = *tensorShape;

    const auto ranked = rankArtifacts.find(stageRole);
    if (ranked == rankArtifacts.end() || ranked->second.size() != degree) {
      throw std::invalid_argument(
        "sharded Qwen catalog needs one artifact digest per rank");
    }
    const auto profile = resourceProfiles.find(stageRole);
    if (profile == resourceProfiles.end()) {
      throw std::invalid_argument(
        "sharded Qwen catalog has no resource profile for its stage");
    }

    std::vector<qwen::QwenTpUnit> units;
    std::map<std::string, std::string> artifactByUnit;
    std::map<std::string, NativeRoleResourceRequirement> requirementByUnit;
    for (std::uint64_t rank = 0; rank < degree; ++rank) {
      qwen::QwenTpUnit unit;
      // The role name decides the prepared role's kind: a name with no stage or rank
      // component is treated as a component set, and a component set is not given a layer
      // range. A sharded unit does cover a layer range, so the name says so.
      unit.roleId = stageRole + "/Tensor/Rank/" + std::to_string(rank);
      unit.rank = rank;
      // Every unit covers every layer: a shard is a weight slice, not a layer slice.
      unit.layerBegin = 0;
      unit.layerEnd = shape.layers;
      artifactByUnit[unit.roleId] = ranked->second.at(rank);
      requirementByUnit[unit.roleId] = profile->second;
      sourceRoleByUnit.emplace(unit.roleId, stageRole);
      units.push_back(std::move(unit));
    }
    // The head lives on exactly one unit, and which one is configuration, not convention: the
    // catalog's `result_egress_role` names the role that owns the terminal response, and the
    // projection derives `terminalResponseOwner` from it. Picking the last unit instead made the
    // head's owner a function of the member count, so adding a rank would silently move it --
    // and C6, which says rank 0 samples, disagreed with both. The configured role is the one
    // authority here; the last unit is accepted only when the configured value names a role the
    // plan does not contain, which is a configuration error and is reported as one.
    const auto egress = split.value("result_egress_role", std::string{});
    if (egress.empty())
      throw std::invalid_argument("sharded Qwen catalog has no result egress role");
    // The configured value may name the unit outright, or name the stage -- which is what the
    // maintained catalogs do, and which maps to that stage's last rank because a stage's egress
    // is the rank that owns its head. Both forms resolve here rather than one being assumed, so a
    // catalog that names a rank explicitly is honoured and one that names a stage keeps working.
    const auto egressMember = std::find_if(units.begin(), units.end(),
      [&egress] (const auto& unit) { return unit.roleId == egress; });
    const auto egressUnit = egressMember != units.end()
      ? egressMember->roleId
      : [&] {
          const auto stagePrefix = egress + "/";
          std::optional<std::string> lastOfStage;
          std::string known;
          for (const auto& unit : units) {
            if (!known.empty()) known += ',';
            known += unit.roleId;
            if (unit.roleId.rfind(stagePrefix, 0) == 0) lastOfStage = unit.roleId;
          }
          if (!lastOfStage)
            throw std::invalid_argument(
              "sharded Qwen catalog names a result egress role the plan does not contain: " +
              egress + " (known: " + known + ")");
          return *lastOfStage;
        }();
    projectedCandidate = qwen::buildQwenTpCandidate(
      result.model.graph, shape, units, "entry", egressUnit, result.model.descriptor,
      artifactByUnit, requirementByUnit, shareLegacyQwenEmbedding);
    // V1 uses logical step slots. The ONNX runner preserves the original
    // graph name inside each bundle, including its length on the wire.
    const auto entriesByRank = qwen::describeQwenTpEntryContracts(
      *planningGraphInspection, shape.layers, units, 0, shape.layers, egressUnit);
    std::map<std::string, std::string> partialByEntry;
    for (const auto& contract : entriesByRank) {
      for (const auto& [name, slot] : contract.outputSlotByGraphName) {
        if (slot == "partial" && !partialByEntry.emplace(contract.entryId, name).second)
          throw std::invalid_argument("ambiguous Qwen tensor contribution");
      }
    }
    for (auto& edge : projectedCandidate->executionPlan.dependencies) {
      if (edge.operationKind == "TENSOR_PARTIAL")
        edge.tensors = {partialByEntry.at(edge.producerStepId)};
    }
    // The candidate belongs to the strategy that built it, and the planner compares that
    // identity against the registered strategy before it places anything. A projected
    // candidate carries its own builder name, which is not the registered strategy, so the
    // request was refused at ACK_CLOSED as a foreign identity. Adopt the catalog's identity
    // here, where the candidate is produced under that strategy.
    projectedCandidate->splitter = result.cooperativeSplitter->identity();
    }
  }
  if (groupedTransformer) {
    preparedCandidates.reserve(transformerLayouts.size());
    const qwen::QwenTpSourceRegionPort region = [&] (const auto& nodes, const auto& outputs) {
      return result.preparation->sourceRegion(result.model, nodes, outputs, planningControl);
    };
    for (std::size_t index = 0; index < transformerLayouts.size(); ++index) {
      extensionControl.requireActive();
      const auto& layout = alternativeLayouts->at(index);
      const auto stageRoles = layout.at("roles").get<std::vector<std::string>>();
      auto resources = resourceProfilesFromCatalog(layout, stageRoles,
        result.model.descriptor.adapter.backends);
      NativeStateTensorMapping mapping{
        layout.at("state_inputs").get<NativeStateTensorMapping::Roles>(),
        layout.at("state_outputs").get<NativeStateTensorMapping::Roles>()};
      if (derivedPipeline(layout))
        pipeline->apply(layout, resources);
      const auto mode = tensorProjection(layout);
      const bool sharded = hasTensorRanks(layout);
      const auto weights = tensorRankWeights(layout, sharded);
      NativeSplitCandidate candidate;
      if (sharded) {
        if (!planningGraphInspection || !tensorShape)
          throw std::invalid_argument("sharded Qwen layout requires inspected source port facts");
        auto [projected, unitStages] = transformerLayouts[index].lowerSourceHybrid(
          result.model.descriptor, result.model.graph, *tensorShape, resources,
          *planningGraphInspection, region, mapping, extensionControl, weights, mode);
        candidate = std::move(projected);
        mapping = detail::remapNativeStateRoles(mapping, unitStages);
      }
      else {
        if (mode != qwen::QwenTpProjection::PARTIAL_SUM)
          throw std::invalid_argument("full-K projection requires a source-bound tensor plan");
        auto candidates = transformerLayouts[index].enumerate(
          result.model.descriptor, result.model.graph, preparationBudget, extensionControl);
        candidate = std::move(candidates.front());
        candidate.requirementsByRole = std::move(resources);
      }
      candidate.splitter = transformerStrategy->identity();
      candidate.candidateDigest = candidate.computedDigest();
      auto bound = result.preparation->bindCatalogStateContracts(
        result.model, candidate, mapping, planningControl);
      auto roles = result.preparation->prepareRoles(result.model, bound, planningControl);
      preparedCandidates.push_back({std::move(bound), std::move(roles)});
    }
  }
  const auto enumerated = projectedCandidate || groupedTransformer
    ? std::vector<NativeSplitCandidate>{}
    : result.cooperativeSplitter->enumerate(
        result.model.descriptor, result.model.graph, preparationBudget, extensionControl);
  if (route == CatalogRoute::AUTOMATIC && !enumerated.empty() &&
      result.stateMapping.inputs.empty()) {
    // The catalog did not declare a state map; derive it from the checked
    // automatic projection instead of inventing one.
    const auto familyMap = [] (const auto& byRole) {
      // One mapping entry per declared state contract: the semantic name is the
      // contract name and the value is its physical tensor (usually itself).
      NativeStateTensorMapping::Roles result;
      for (const auto& [role, tensors] : byRole) {
        auto& entry = result[role];
        for (const auto& tensor : tensors) entry[tensor.name] = {tensor.name};
      }
      return result;
    };
    result.stateMapping.inputs = familyMap(enumerated.front().roleStateInputsByRole);
    result.stateMapping.outputs = familyMap(enumerated.front().roleStateOutputsByRole);
  }
  // The automatic splitter may return many cuts with different state covers.
  // Preparation binds one state map, so it prepares the first (lowest-transfer)
  // candidate only instead of mixing maps across candidates.
  const std::vector<NativeSplitCandidate> selectedCandidates =
    route == CatalogRoute::AUTOMATIC && enumerated.size() > 1 ?
      std::vector<NativeSplitCandidate>{enumerated.front()} : enumerated;
  preparedCandidates.reserve(preparedCandidates.size() + selectedCandidates.size());
  for (auto candidate : selectedCandidates) {
    if (route == CatalogRoute::AUTOMATIC) {
      // The assembly budget is an explicit upper bound, not a measurement:
      // ORT workspace and activation peaks stay within it or preparation fails
      // at the actual stage owner. Transient memory is declared inapplicable
      // for this CPU profile instead of being treated as free.
      for (auto& [role, requirement] : candidate.requirementsByRole) {
        if (!requirement.workspaceBytes)
          requirement.workspaceBytes = assemblyByteLimit;
        if (!requirement.transientBytes) requirement.transientBytes = std::uint64_t{0};
        if (!requirement.activationBytes)
          requirement.activationBytes = assemblyByteLimit;
      }
      candidate.candidateDigest = candidate.computedDigest();
    }
    if (sourceDefined) {
      candidate.requirementsByRole = resourceProfiles;
      candidate.candidateDigest = candidate.computedDigest();
    }
    // A declared stateless candidate has no tensor-to-source mapping to bind.
    // prepareRoles below still validates the candidate and its source boundary.
    const bool needsStateBinding = sourceDefined || !result.stateMapping.inputs.empty() ||
      !result.stateMapping.outputs.empty() || !candidate.roleStateInputsByRole.empty() ||
      !candidate.roleStateOutputsByRole.empty();
    auto bound = needsStateBinding
      ? result.preparation->bindCatalogStateContracts(
          result.model, candidate, result.stateMapping, planningControl)
      : std::move(candidate);
    auto roles = result.preparation->prepareRoles(result.model, bound, planningControl);
    if (route == CatalogRoute::DEEPSEEK_V41 && !physicalDeepSeekRanks) {
      // C4/C5: seal the facts-derived state contract and the V2 per-role step
      // plan into the prepared receipt.  The plan is part of the candidate
      // identity, so it is recomputed after the step-bound dependencies exist.
      if (!deepseekFacts)
        throw std::logic_error("deepseek facts were released before planning");
      const auto& facts = *deepseekFacts;
      deepseek::validateDeepSeekV41StateContract(facts, bound,
                                                 result.stateMapping, roles);
      auto sealed = deepseek::buildDeepSeekV41ExecutionPlan(
        facts, bound, roles, bound.executionPlan.modelName.empty()
          ? result.model.descriptor.modelName : bound.executionPlan.modelName,
        &result.stateMapping);
      bound.executionPlan = std::move(sealed.plan);
      bound.candidateDigest = bound.computedDigest();
      bound.validate(result.model.graph);
    }
    if (physicalDeepSeekRanks) {
      deepseek::validateDeepSeekV41StateContract(*deepseekFacts, bound, result.stateMapping, roles);
      bound.executionPlan.stateInitialValues =
        deepseek::buildDeepSeekV41StateContract(*deepseekFacts, bound, roles).stateInitialValues;
      bound.candidateDigest = bound.computedDigest();
      bound.validate(result.model.graph);
      deepseek::validateDeepSeekV41RequestInputBytes(*deepseekFacts, bound, roles);
      NativeRequestPreparation::validateRoles(result.model, bound, roles);
    }
    preparedCandidates.push_back({std::move(bound), std::move(roles)});
  }
  if (projectedCandidate) {
    auto candidate = std::move(*projectedCandidate);
    // Every unit inherits only its logical stage's source tensors. The role preparer
    // still validates these names and their shapes against the actual source boundary.
    if (sourceRoleByUnit.size() != candidate.executionPlan.roles.size() ||
        std::any_of(candidate.executionPlan.roles.begin(), candidate.executionPlan.roles.end(),
          [&] (const auto& unit) { return sourceRoleByUnit.count(unit) != 1; }))
      throw std::invalid_argument("native state role expansion has an incomplete unit cover");
    result.stateMapping = detail::remapNativeStateRoles(result.stateMapping, sourceRoleByUnit);
    // No resource override here. `resourceProfiles` is keyed by the catalog's stage
    // roles, while this candidate's roles are the expanded unit names, so assigning it
    // would replace a complete per-unit cover with a per-stage one and the candidate
    // would be refused for an incomplete role cover. The unit requirements were derived
    // from each stage's profile when the units were built.
    candidate.candidateDigest = candidate.computedDigest();
    auto bound = result.preparation->bindCatalogStateContracts(
      result.model, candidate, result.stateMapping, planningControl);
    auto roles = result.preparation->prepareRoles(result.model, bound, planningControl);
    preparedCandidates.push_back({std::move(bound), std::move(roles)});
  }
  if (preparedCandidates.empty())
    throw std::runtime_error("DI_NATIVE_PREPARATION_NO_PLANNING_CANDIDATE");
  detail::logNativeWorkPhase(planningControl.requestId, "catalog-role-preparation", rolesWork);
  auto transferProfiles = root.value("request_transfer_profiles", NativeJson::array());
  if (!transferProfiles.is_array() || transferProfiles.size() > 8)
    throw std::invalid_argument("invalid request transfer profile collection");
  for (auto& profile : transferProfiles) {
    if (!profile.is_object() ||
        profile.value("schema", std::string{}) != "ndnsf-di-request-transfer-profile-v1" ||
        profile.value("source_digest", std::string{}) != result.model.canonicalSourceDigest ||
        !profile.value("initial_context", false) ||
        !profile.contains("dependencies") || !profile.at("dependencies").is_array() ||
        profile.at("dependencies").size() > 64)
      throw std::invalid_argument("request transfer profile differs from pinned source");
    // Layouts use the same stage names. Resolve the catalog index only after
    // binding the native state contracts that contribute to candidate identity.
    const auto scopeRows = [&](NativeJson& rows) {
      if (!rows.is_array() || rows.size() > 64)
        throw std::invalid_argument("invalid transfer profile dimensions");
      for (auto& row : rows) {
        if (!row.contains("layout_index")) continue;
        const auto& index = row.at("layout_index");
        if ((!groupedTransformer && !groupedWan && preparedCandidates.size() != 1) ||
            !index.is_number_unsigned() || index.get<std::uint64_t>() >= preparedCandidates.size() ||
            row.contains("candidate_digest"))
          throw std::invalid_argument("invalid transfer profile layout index");
        row["candidate_digest"] =
          preparedCandidates.at(index.get<std::size_t>()).candidate.candidateDigest;
        row.erase("layout_index");
      }
    };
    scopeRows(profile.at("dependencies"));
    if (profile.contains("shape_template"))
      scopeRows(profile.at("shape_template").at("dependencies"));
  }
  auto ownedTemplate = std::shared_ptr<const NativePreparedPlanningTemplate>(
    new const NativePreparedPlanningTemplate(
      result.preparation->modelRefFor(result.model.descriptor), result.cooperativeSplitter,
      preparedCandidates));
  result.planningCache = std::shared_ptr<const NativePreparedPlanningCache>(
    new const NativePreparedPlanningCache(result.cooperativeSplitter->identity(),
      std::move(preparedCandidates), std::move(transferProfiles), std::move(ownedTemplate)));
  control.requireActive();
  return result;
}
} // namespace ndnsf::di
