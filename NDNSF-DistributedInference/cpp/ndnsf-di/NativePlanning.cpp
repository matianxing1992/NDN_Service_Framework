#include "NativeExecutionPlanJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeObservedOfferV3.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-source-transform.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-entry-runner.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <openssl/sha.h>
#include <set>
#include <stdexcept>
#include <string_view>
#include <type_traits>

namespace ndnsf::di {
namespace {

void requireDigest(const std::string& value, const char* field)
{
  if (value.size() != 71 || value.compare(0, 7, "sha256:") != 0 ||
      !std::all_of(value.begin() + 7, value.end(), [] (char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
      })) {
    throw std::invalid_argument(std::string(field) + " must be a lowercase sha256 digest");
  }
}

bool isDigest(const std::string& value)
{
  return value.size() == 71 && value.compare(0, 7, "sha256:") == 0 &&
    std::all_of(value.begin() + 7, value.end(), [] (char c) {
      return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

bool isCanonicalName(const std::string& value)
{
  if (value.size() < 2 || value.front() != '/')
    return false;
  for (std::size_t i = 0; i < value.size(); ++i) {
    const auto c = static_cast<unsigned char>(value[i]);
    if (c < 0x21 || c == 0x7f || (c == '/' &&
        (i + 1 == value.size() || value[i + 1] == '/')))
      return false;
  }
  return true;
}

bool contains(const std::vector<std::string>& values, const std::string& value)
{
  return std::find(values.begin(), values.end(), value) != values.end();
}

bool canPlaceRole(const NativeProviderPlanningView& offer, const std::string& role,
                  const NativeRoleResourceRequirement& requirement,
                  const std::vector<std::string>& required)
{
  if (!std::all_of(required.begin(), required.end(),
      [&offer] (const auto& capability) { return contains(offer.capabilities, capability); }))
    return false;
  if (!nativeProviderAcceptsRole(offer.acceptedRoles, offer.capabilities, role) ||
      std::none_of(requirement.backends.begin(), requirement.backends.end(),
                   [&offer] (const auto& backend) { return contains(offer.backends, backend); })) {
    return false;
  }
  const auto peak = requirement.estimatedPeakGpuMemoryBytes();
  return peak && *peak <= offer.freeBytes;
}

NativeJson redistributionJson(const RedistributionSpec& edge)
{
  return NativeJson{{"producer_ranks", edge.producerRanks}, {"consumer_ranks", edge.consumerRanks},
    {"tensor", edge.tensor}, {"operation", edge.operation}, {"epoch", edge.epoch},
    {"integrity_digest", edge.integrityDigest}, {"source_layout_digest", edge.sourceLayoutDigest},
    {"target_layout_digest", edge.targetLayoutDigest}, {"temporary_memory_bytes", edge.temporaryMemoryBytes},
    {"complete_output", edge.completeOutput}, {"axis", edge.axis}};
}

NativeJson tensorJson(const NativeTensorContract& tensor)
{
  tensor.validate();
  auto shape = NativeJson::array();
  for (const auto& dimension : tensor.shape)
    std::visit([&](const auto& value) { shape.push_back(value); }, dimension);
  return NativeJson{{"name", tensor.name}, {"dtype", tensor.dtype}, {"shape", shape},
    {"estimated_bytes", tensor.estimatedBytes ? NativeJson(*tensor.estimatedBytes) : NativeJson(nullptr)}};
}

} // namespace

NativeJson
parseNativeTensorShardV1(const std::string& wire)
{
  if (wire.empty() || wire.size() > 2048)
    throw std::invalid_argument("invalid tensor_shard_v1 size");
  auto shard = nativeParseJson(wire);
  if (!shard.is_object() || shard.size() != 2 ||
      !shard.contains("stage_layout_digest") || !shard.at("stage_layout_digest").is_string() ||
      !shard.contains("axes") || !shard.at("axes").is_array() ||
      shard.at("axes").empty() || shard.at("axes").size() > 8 ||
      nativeCanonicalJson(shard) != wire)
    throw std::invalid_argument("noncanonical tensor_shard_v1");
  requireDigest(shard.at("stage_layout_digest").get<std::string>(), "tensor stage layout");
  std::string previous;
  for (const auto& axis : shard.at("axes")) {
    if (!axis.is_object() || axis.size() != 4 ||
        !axis.contains("axis") || !axis.at("axis").is_string() ||
        !axis.contains("begin") || !axis.at("begin").is_number_unsigned() ||
        !axis.contains("end") || !axis.at("end").is_number_unsigned() ||
        !axis.contains("extent") || !axis.at("extent").is_number_unsigned())
      throw std::invalid_argument("invalid tensor shard axis");
    const auto id = axis.at("axis").get<std::string>();
    if (id <= previous || id.size() > 64 ||
        axis.at("begin") >= axis.at("end") || axis.at("end") > axis.at("extent"))
      throw std::invalid_argument("invalid tensor shard axis order or interval");
    previous = id;
  }
  return shard;
}

std::string
nativeTensorStageLayoutDigest(const std::string& adapter, const std::string& graphDigest,
                              const std::string& stage, const std::string& sourceRegionDigest,
                              const NativeJson& rankedAxes)
{
  return nativePlanningDigest(nativeCanonicalJson(NativeJson{
    {"schema", "ndnsf-di-tensor-stage-layout-v1"}, {"adapter", adapter},
    {"graph_digest", graphDigest}, {"stage", stage}, {"source_region_digest", sourceRegionDigest},
    {"ranks", rankedAxes}}));
}

void ExtensionControl::requireActive() const
{
  if (cancelled && cancelled())
    throw std::runtime_error("cooperative extension cancelled");
  if (deadline != std::chrono::steady_clock::time_point{} &&
      std::chrono::steady_clock::now() >= deadline)
    throw std::runtime_error("cooperative extension deadline exceeded");
}

void NativeStrategyIdentity::validate() const
{
  if (name.empty() || version.empty()) throw std::invalid_argument("strategy identity is incomplete");
  requireDigest(configurationDigest, "strategy configurationDigest");
}

void NativeRoleResourceRequirement::validate() const
{
  if (backends.empty() || !std::isfinite(safetyMargin) || safetyMargin < 1.0)
    throw std::invalid_argument("invalid role resource requirement");
}

std::string NativeRoleResourceRequirement::canonicalJson() const
{
  validate();
  const auto value = [](const auto& bytes) { return bytes ? NativeJson(*bytes) : NativeJson(nullptr); };
  NativeJson json{
    {"backends", backends}, {"weight_bytes", value(weightBytes)},
    {"workspace_bytes", value(workspaceBytes)}, {"kv_bytes", value(kvBytes)},
    {"activation_bytes", value(activationBytes)}, {"transient_bytes", value(transientBytes)},
    {"safety_margin", safetyMargin}};
  // The v2 fields are optional and only rendered when declared, so a legacy
  // profile keeps its historical canonical bytes and identity.
  if (hostModuleBytes)
    json["host_module_bytes"] = *hostModuleBytes;
  if (collectiveBytes)
    json["collective_bytes"] = *collectiveBytes;
  if (nicBytesPerSecond != 0)
    json["nic_bytes_per_second"] = nicBytesPerSecond;
  return nativeCanonicalJson(json);
}

std::optional<std::uint64_t> NativeRoleResourceRequirement::estimatedPeakGpuMemoryBytes() const
{
  validate();
  const auto values = {weightBytes, workspaceBytes, kvBytes, activationBytes, transientBytes};
  if (std::any_of(values.begin(), values.end(), [](const auto& value) { return !value; }))
    return std::nullopt;
  std::uint64_t sum = 0;
  for (const auto& value : values) {
    if (*value > std::numeric_limits<std::uint64_t>::max() - sum)
      throw std::overflow_error("role memory budget exceeds uint64");
    sum += *value;
  }
  // Python converts the exact integer sum to binary64 before multiplication,
  // then truncates to an integer. Do not substitute long-double or ceil here.
  const double peak = static_cast<double>(sum) * safetyMargin;
  if (!std::isfinite(peak) || peak >= std::ldexp(1.0, 64))
    throw std::overflow_error("role memory peak exceeds uint64");
  return static_cast<std::uint64_t>(peak);
}

std::optional<std::uint64_t> NativeRoleResourceRequirement::estimatedPeakDeviceBytesWithCollectives() const
{
  validate();
  const auto values = {weightBytes, workspaceBytes, kvBytes, activationBytes, transientBytes};
  if (std::any_of(values.begin(), values.end(), [](const auto& value) { return !value; }) ||
      !collectiveBytes)
    return std::nullopt;
  std::uint64_t sum = 0;
  for (const auto& value : values) {
    if (*value > std::numeric_limits<std::uint64_t>::max() - sum)
      throw std::overflow_error("role memory budget exceeds uint64");
    sum += *value;
  }
  if (*collectiveBytes > std::numeric_limits<std::uint64_t>::max() - sum)
    throw std::overflow_error("role memory budget exceeds uint64");
  sum += *collectiveBytes;
  const double peak = static_cast<double>(sum) * safetyMargin;
  if (!std::isfinite(peak) || peak >= std::ldexp(1.0, 64))
    throw std::overflow_error("role memory peak exceeds uint64");
  return static_cast<std::uint64_t>(peak);
}

std::optional<std::uint64_t> NativeRoleResourceRequirement::estimatedHostModuleBytes() const
{
  validate();
  return hostModuleBytes;
}

NativeRoleResourceRequirement
nativeRoleResourceRequirementFromJson(const NativeJson& entry, const std::string& context,
                                      const std::vector<std::string>& allowedBackends)
{
  if (!entry.is_object())
    throw std::invalid_argument(context + " resource profile is not an object");
  const bool hasHost = entry.contains("host_module_bytes");
  const bool hasCollective = entry.contains("collective_bytes");
  const bool hasNic = entry.contains("nic_bytes_per_second");
  if (hasHost != hasCollective ||
      entry.size() != (hasHost ? 9U : 7U) + hasNic ||
      !entry.contains("backends") || !entry.at("backends").is_array() ||
      !entry.contains("safety_margin") || !entry.at("safety_margin").is_number())
    throw std::invalid_argument(context + " role resource profile is incomplete");
  NativeRoleResourceRequirement profile;
  for (const auto& backend : entry.at("backends")) {
    if (!backend.is_string())
      throw std::invalid_argument(context + " resource backend must be a string");
    const auto name = backend.get<std::string>();
    if (name.empty() ||
        std::find(allowedBackends.begin(), allowedBackends.end(), name) == allowedBackends.end() ||
        std::find(profile.backends.begin(), profile.backends.end(), name) != profile.backends.end())
      throw std::invalid_argument(context + " resource backend is unsupported or repeated");
    profile.backends.push_back(name);
  }
  const auto bytes = [&](const char* key) {
    const auto value = entry.find(key);
    if (value == entry.end() || !value->is_number_unsigned())
      throw std::invalid_argument(context + " role resource budget is unknown or not uint64");
    return value->get<std::uint64_t>();
  };
  profile.weightBytes = bytes("weight_bytes");
  profile.workspaceBytes = bytes("workspace_bytes");
  profile.kvBytes = bytes("kv_bytes");
  profile.activationBytes = bytes("activation_bytes");
  profile.transientBytes = bytes("transient_bytes");
  profile.safetyMargin = entry.at("safety_margin").get<double>();
  if (hasHost) {
    profile.hostModuleBytes = bytes("host_module_bytes");
    profile.collectiveBytes = bytes("collective_bytes");
  }
  if (hasNic) {
    profile.nicBytesPerSecond = bytes("nic_bytes_per_second");
    if (profile.nicBytesPerSecond == 0)
      throw std::invalid_argument(context + " NIC reservation must be positive");
  }
  if (!profile.estimatedPeakGpuMemoryBytes())
    throw std::invalid_argument(context + " role resource peak is unknown");
  return profile;
}

std::vector<NativeStageResourceSummary>
nativeSummarizeStageResources(const std::map<std::string, std::vector<std::string>>& rolesByStage,
                              const std::map<std::string, NativeRoleResourceRequirement>& profiles)
{
  std::vector<NativeStageResourceSummary> result;
  for (const auto& [stage, roles] : rolesByStage) {
    if (stage.empty() || roles.empty())
      throw std::invalid_argument("stage resource summary requires a named non-empty stage");
    NativeStageResourceSummary summary;
    summary.stage = stage;
    summary.ranks = roles.size();
    for (const auto& role : roles) {
      const auto profile = profiles.find(role);
      if (profile == profiles.end())
        throw std::invalid_argument("stage " + stage + " names a role without a resource profile");
      const auto device = profile->second.estimatedPeakDeviceBytesWithCollectives()
        ? profile->second.estimatedPeakDeviceBytesWithCollectives()
        : profile->second.estimatedPeakGpuMemoryBytes();
      if (!device)
        throw std::invalid_argument("stage " + stage + " role peak is unknown");
      summary.worstDeviceBytes = std::max(summary.worstDeviceBytes, *device);
      if (profile->second.hostModuleBytes)
        summary.hostModuleBytes = std::max(summary.hostModuleBytes,
                                           *profile->second.hostModuleBytes);
    }
    result.push_back(std::move(summary));
  }
  return result;
}

void NativeAdapterDescriptor::validate() const
{
  if (name.empty() || version.empty() || abi.empty() || modelFormats.empty() ||
      tasks.empty() || backends.empty() || precisions.empty())
    throw std::invalid_argument("model adapter descriptor is incomplete");
  for (const auto* value : {&stateDigest, &inputSchemaDigest, &optionsSchemaDigest,
                            &resultSchemaDigest, &graphSchemaDigest, &splitSchemaDigest, &stateSchemaDigest})
    requireDigest(*value, "adapter schema/state digest");
}

std::string NativeAdapterDescriptor::canonicalJson() const
{
  validate();
  return nativeCanonicalJson(NativeJson{
    {"name", name}, {"version", version}, {"state_digest", stateDigest}, {"abi", abi},
    {"model_formats", modelFormats}, {"tasks", tasks}, {"backends", backends}, {"precisions", precisions},
    {"input_schema_digest", inputSchemaDigest}, {"options_schema_digest", optionsSchemaDigest},
    {"result_schema_digest", resultSchemaDigest}, {"graph_schema_digest", graphSchemaDigest},
    {"split_schema_digest", splitSchemaDigest}, {"state_schema_digest", stateSchemaDigest},
    {"graph_inspectable", graphInspectable}, {"splittable", splittable},
    {"deterministic_analysis", deterministicAnalysis}});
}

std::string NativeAdapterDescriptor::descriptorDigest() const
{
  return nativePlanningDigest(canonicalJson());
}

NativeModelDescriptor NativeModelDescriptor::fromCanonicalJson(const std::string& json)
{
  if (json.size() > 1024 * 1024) throw std::invalid_argument("model descriptor exceeds limit");
  const auto root = nativeParseJson(json);
  const auto& a = root.at("adapter");
  NativeModelDescriptor model;
  model.modelName = root.at("model_name").get<std::string>();
  model.contentDigest = root.at("content_digest").get<std::string>();
  model.semanticsDigest = root.at("semantics_digest").get<std::string>();
  model.graphDigest = root.at("graph_digest").get<std::string>();
  model.modelFormat = root.at("model_format").get<std::string>();
  model.precision = root.at("precision").get<std::string>();
  model.sourceRevision = root.at("source_revision").get<std::string>();
  model.quantizationSubtype = root.value("quantization_subtype", "none");
  auto& adapter = model.adapter;
  adapter.name = a.at("name").get<std::string>();
  adapter.version = a.at("version").get<std::string>();
  adapter.stateDigest = a.at("state_digest").get<std::string>();
  adapter.abi = a.at("abi").get<std::string>();
  adapter.modelFormats = a.at("model_formats").get<std::vector<std::string>>();
  adapter.tasks = a.at("tasks").get<std::vector<std::string>>();
  adapter.backends = a.at("backends").get<std::vector<std::string>>();
  adapter.precisions = a.at("precisions").get<std::vector<std::string>>();
  adapter.inputSchemaDigest = a.at("input_schema_digest").get<std::string>();
  adapter.optionsSchemaDigest = a.at("options_schema_digest").get<std::string>();
  adapter.resultSchemaDigest = a.at("result_schema_digest").get<std::string>();
  adapter.graphSchemaDigest = a.at("graph_schema_digest").get<std::string>();
  adapter.splitSchemaDigest = a.at("split_schema_digest").get<std::string>();
  adapter.stateSchemaDigest = a.at("state_schema_digest").get<std::string>();
  adapter.graphInspectable = a.at("graph_inspectable").get<bool>();
  adapter.splittable = a.at("splittable").get<bool>();
  adapter.deterministicAnalysis = a.at("deterministic_analysis").get<bool>();
  model.adapterId = adapter.name; model.adapterVersion = adapter.version;
  model.validate();
  if (nativeCanonicalJson(root) != model.canonicalJson())
    throw std::invalid_argument("model descriptor contains unknown or lossy fields");
  return model;
}

std::string NativeModelDescriptor::intentDigest() const
{
  validate();
  return nativePlanningDigest(nativeCanonicalJson(NativeJson{
    {"model_name", modelName}, {"content_digest", contentDigest},
    {"semantics_digest", semanticsDigest},
    {"source_revision", sourceRevision.empty() ? NativeJson(nullptr) : NativeJson(sourceRevision)}}));
}

void NativeModelDescriptor::validate() const
{
  if (modelName.empty() || modelFormat.empty() || precision.empty() ||
      adapterId.empty() || adapterVersion.empty() || quantizationSubtype.empty()) {
    throw std::invalid_argument("model descriptor is incomplete");
  }
  if (quantizationSubtype != "none" && quantizationSubtype != "weight_only_int8" &&
      quantizationSubtype != "weight_only_int4" && quantizationSubtype != "dynamic_int8")
    throw std::invalid_argument("unsupported model quantization subtype");
  requireDigest(contentDigest, "model contentDigest");
  requireDigest(semanticsDigest, "model semanticsDigest");
  requireDigest(graphDigest, "model graphDigest");
  adapter.validate();
  if (adapterId != adapter.name || adapterVersion != adapter.version ||
      std::find(adapter.modelFormats.begin(), adapter.modelFormats.end(), modelFormat) == adapter.modelFormats.end() ||
      std::find(adapter.precisions.begin(), adapter.precisions.end(), precision) == adapter.precisions.end())
    throw std::invalid_argument("model descriptor is incompatible with its adapter");
}

void NativeModelArtifactReference::validate() const
{
  if (schemaVersion != 1 || !isCanonicalName(repoNamespace) || !isCanonicalName(objectName) ||
      objectBytes == 0 || protectionEpoch.empty() || protectionEpoch == "plaintext-v1" ||
      !isCanonicalName(authorizationScope) ||
      !isDigest(manifestDigest) || !isDigest(objectDigest) || !isDigest(graphDigest) ||
      !isDigest(recipeDigest))
    throw std::invalid_argument("model artifact reference is incomplete or invalid");
}

std::string NativeModelArtifactReference::canonicalJson() const
{
  validate();
  return nativeCanonicalJson(NativeJson{
    {"schema", "ndnsf-di-model-artifact-reference-v1"},
    {"schema_version", schemaVersion}, {"repo_namespace", repoNamespace},
    {"object_name", objectName}, {"manifest_digest", manifestDigest},
    {"object_digest", objectDigest}, {"object_bytes", objectBytes},
    {"graph_digest", graphDigest}, {"protection_epoch", protectionEpoch},
    {"authorization_scope", authorizationScope}, {"recipe_digest", recipeDigest}});
}

std::string NativeModelDescriptor::canonicalJson() const
{
  validate();
  auto result = NativeJson{
    {"model_name", modelName}, {"content_digest", contentDigest}, {"semantics_digest", semanticsDigest},
    {"graph_digest", graphDigest}, {"model_format", modelFormat}, {"precision", precision},
    {"adapter", nativeParseJson(adapter.canonicalJson())}, {"source_revision", sourceRevision}};
  if (quantizationSubtype != "none")
    result["quantization_subtype"] = quantizationSubtype;
  return nativeCanonicalJson(result);
}

std::string NativeModelDescriptor::modelDigest() const
{
  return nativePlanningDigest(canonicalJson());
}

void NativeTensorContract::validate() const
{
  if (name.empty() || dtype.empty()) throw std::invalid_argument("incomplete tensor contract");
  // Preserve the graph owner's integer/symbolic representation. Assembly and
  // runtime shape contracts apply their constraints at their own boundaries.
}

void NativeGraphSnapshot::validate(const NativeModelDescriptor& model) const
{
  requireDigest(graphDigest, "graph graphDigest");
  if (graphDigest != model.graphDigest || nodes.empty() ||
      topologicalOrder.size() != nodes.size()) {
    throw std::invalid_argument("graph snapshot identity or topological order is invalid");
  }
  // This request-local index checks uniqueness and later resolves edges;
  // avoid building a second ordered container for the same node identities.
  // These local keys borrow the const snapshot; no views escape validation.
  std::map<std::string_view, std::size_t> position;
  for (std::size_t i = 0; i < nodes.size(); ++i) {
    if (nodes[i].id.empty() || nodes[i].opType.empty() || !position.emplace(nodes[i].id, i).second ||
        nodes[i].ordinal != i || topologicalOrder[i] != nodes[i].id) {
      throw std::invalid_argument("graph node order or identity is invalid");
    }
  }
  std::set<std::string_view> cuts(legalCutEdges.begin(), legalCutEdges.end());
  if (cuts.size() != legalCutEdges.size()) throw std::invalid_argument("duplicate graph cut edge");
  for (const auto& tensor : modelInputs) tensor.validate();
  for (const auto& tensor : modelOutputs) tensor.validate();
  std::set<std::string_view> edgeIds;
  for (const auto& edge : edges) {
    if (edge.id.empty() || !edgeIds.insert(edge.id).second || edge.tensor.name != edge.id ||
        !position.count(edge.producer) || edge.consumers.empty())
      throw std::invalid_argument("invalid graph tensor edge identity or producer");
    edge.tensor.validate();
    std::set<std::string_view> consumers;
    for (const auto& consumer : edge.consumers) {
      if (!position.count(consumer) || !consumers.insert(consumer).second ||
          position.at(consumer) <= position.at(edge.producer))
        throw std::invalid_argument("invalid graph tensor consumer or topological direction");
    }
  }
  for (const auto& cut : cuts) {
    if (!edgeIds.count(cut)) throw std::invalid_argument("graph cut does not refer to a tensor edge");
  }
}

void NativeCandidateBudget::validate() const
{
  if (maxCandidates == 0 || maxCandidates > 1024 || maxPolicyMs == 0 ||
      maxPolicyMs > 60'000 || maxReentries > 16) {
    throw std::invalid_argument("native candidate budget is out of range");
  }
}

void NativeProviderPlanningView::validate() const
{
  if (provider.empty() || !preparationAccepted || !executionAllowed ||
      !isDigest(offerDigest) || resourceSequence == 0 || backends.empty() ||
      std::any_of(residencyDigests.begin(), residencyDigests.end(),
                  [] (const auto& value) { return !isDigest(value); })) {
    throw std::invalid_argument("provider planning view is not executable");
  }
}

void NativePlanningSnapshot::validate() const
{
  model.validate();
  graph.validate(model);
  if (requestId.empty() || attempt == 0 || ackClosedDigest.empty() || offers.empty()) {
    throw std::invalid_argument("planning snapshot is incomplete");
  }
  std::set<std::string> providers;
  for (const auto& offer : offers) {
    offer.validate();
    if (!providers.insert(offer.provider).second) {
      throw std::invalid_argument("planning snapshot contains duplicate Provider offers");
    }
  }
  if (deadline <= std::chrono::steady_clock::now()) {
    throw std::invalid_argument("planning snapshot deadline has expired");
  }
}

void NativeHybridPlan::validate() const
{
  if (!stages || tensorDegrees.size() != stages)
    throw std::invalid_argument("hybrid plan stage cover is incomplete");
  std::uint64_t count = 0;
  for (const auto degree : tensorDegrees) {
    if (!degree || degree > std::numeric_limits<std::uint64_t>::max() - count)
      throw std::invalid_argument("hybrid plan rank count is invalid");
    count += degree;
  }
  if (count != rankLabels.size()) throw std::invalid_argument("hybrid plan rank cover is incomplete");
  std::vector<std::size_t> stageOfRank;
  std::vector<std::uint64_t> offsets;
  for (std::size_t stage = 0; stage < tensorDegrees.size(); ++stage) {
    offsets.push_back(stageOfRank.size());
    for (std::uint64_t rank = 0; rank < tensorDegrees[stage]; ++rank) {
      if (rankLabels[stageOfRank.size()] != "S" + std::to_string(stage) + "R" + std::to_string(rank))
        throw std::invalid_argument("hybrid plan rank labels are not canonical");
      stageOfRank.push_back(stage);
    }
  }
  std::set<std::string> identities;
  std::set<std::size_t> boundaries;
  for (const auto& edge : redistributions) {
    const auto p = edge.producerRanks.size(), c = edge.consumerRanks.size();
    const bool operationMatches =
      (p == 1 && c > 1 && edge.operation == "SCATTER") ||
      (p > 1 && c == 1 && edge.operation == "GATHER") ||
      (p > 1 && c > 1 && edge.operation == "RESHARD") ||
      (p == 1 && c == 1 && edge.operation == "RESHARD" && edge.sourceLayoutDigest != edge.targetLayoutDigest);
    if (!operationMatches || edge.tensor.empty() || edge.epoch.empty() || !edge.completeOutput ||
        edge.axis < -16 || edge.axis >= 16)
      throw std::invalid_argument("invalid hybrid redistribution edge");
    requireDigest(edge.integrityDigest, "redistribution integrity");
    requireDigest(edge.sourceLayoutDigest, "redistribution source layout");
    requireDigest(edge.targetLayoutDigest, "redistribution target layout");
    const auto stageFor = [&](const auto& ranks) {
      std::set<std::uint64_t> unique(ranks.begin(), ranks.end());
      if (unique.empty() || unique.size() != ranks.size() || *unique.rbegin() >= count)
        throw std::invalid_argument("invalid redistribution rank set");
      const auto stage = stageOfRank[*unique.begin()];
      if (unique.size() != tensorDegrees[stage] || *unique.begin() != offsets[stage] ||
          *unique.rbegin() != offsets[stage] + tensorDegrees[stage] - 1)
        throw std::invalid_argument("redistribution stage rank cover is incomplete");
      return stage;
    };
    const auto producerStage = stageFor(edge.producerRanks);
    if (stageFor(edge.consumerRanks) != producerStage + 1)
      throw std::invalid_argument("redistribution must follow an adjacent stage boundary");
    auto identity = redistributionJson(edge);
    for (const auto* field : {"source_layout_digest", "target_layout_digest", "temporary_memory_bytes",
                              "complete_output", "axis"}) identity.erase(field);
    if (!identities.insert(nativeCanonicalJson(identity)).second)
      throw std::invalid_argument("duplicate redistribution edge");
    boundaries.insert(producerStage);
  }
  for (std::size_t stage = 0; stage + 1 < tensorDegrees.size(); ++stage)
    if (tensorDegrees[stage] != tensorDegrees[stage + 1] && !boundaries.count(stage))
      throw std::invalid_argument("degree-changing boundary omits redistribution");
}

std::string NativeHybridPlan::canonicalJson() const
{
  validate();
  auto edges = NativeJson::array();
  for (const auto& edge : redistributions) edges.push_back(redistributionJson(edge));
  return nativeCanonicalJson(NativeJson{{"stages", stages}, {"tensor_degrees", tensorDegrees},
    {"rank_labels", rankLabels}, {"redistributions", edges}});
}

std::string NativeSplitCandidate::canonicalJson() const
{
  splitter.validate();
  auto dependencies = NativeJson::array();
  // RoleExecutionPlan is model planning data. Runtime transport attributes are
  // sealed later and are intentionally outside the maintained candidate schema.
  for (const auto& edge : executionPlan.dependencies)
    for (const auto& producer : edge.producers)
      for (const auto& consumer : edge.consumers) {
        auto entry = NativeJson{{"producer", producer}, {"consumer", consumer},
                                {"tensor_edges", edge.tensors}};
        // A step-bound dependency carries more identity than its endpoints: the
        // dependency id, the step/slot pair on both sides and the operation kind
        // all change what the edge means. Without them, two candidates that bind
        // the same producer/consumer/tensor to different steps would digest
        // identically, so the sealed plan could not tell them apart. The extra
        // fields appear only for step-bound edges, which keeps every pipeline
        // candidate's canonical bytes unchanged.
        if (!edge.producerStepId.empty() || !edge.consumerStepId.empty()) {
          entry["dependency_id"] = edge.dependencyId;
          entry["operation_kind"] = edge.operationKind;
          entry["producer_step_id"] = edge.producerStepId;
          entry["producer_slot_id"] = edge.producerSlotId;
          entry["consumer_step_id"] = edge.consumerStepId;
          entry["consumer_slot_id"] = edge.consumerSlotId;
          entry["use_ndnsf_data_v1"] = edge.useNdnsfDataV1;
        }
        dependencies.push_back(std::move(entry));
      }
  auto resources = NativeJson::object();
  for (const auto& role : requirementsByRole) resources[role.first] = nativeParseJson(role.second.canonicalJson());
  auto costs = NativeJson::object();
  for (const auto& item : estimatedCosts)
    std::visit([&](const auto& value) {
      if constexpr (std::is_same_v<std::decay_t<decltype(value)>, std::monostate>) costs[item.first] = nullptr;
      else costs[item.first] = value;
    }, item.second);
  const auto states = [](const auto& roles) {
    auto result = NativeJson::object();
    for (const auto& role : roles) {
      auto tensors = NativeJson::array();
      for (const auto& tensor : role.second) tensors.push_back(tensorJson(tensor));
      result[role.first] = std::move(tensors);
    }
    return result;
  };
  const auto postprocessing = nativeParseJson(postprocessingJson);
  if (!postprocessing.is_object()) throw std::invalid_argument("candidate postprocessing must be an object");
  // A step template is planning data that changes what the request means, so it
  // must be bound into the candidate identity: two templates that partition the
  // same roles differently must not digest identically. Legacy pipeline plans
  // carry no steps, so their canonical bytes stay exactly as before.
  auto executionPlanJson = NativeJson{{"roles", executionPlan.roles},
                                      {"dependencies", dependencies},
                                      {"node_roles", nodeRoles}};
  // Only present when declared, so every existing candidate's canonical bytes are
  // unchanged and its digest does not move.
  if (!roleNodeIdsByRole.empty())
    executionPlanJson["role_node_ids"] = roleNodeIdsByRole;
  if (!tensorIdentityByRole.empty()) {
    auto identities = NativeJson::object();
    for (const auto& item : tensorIdentityByRole) {
      identities[item.first] = NativeJson{{"degree", item.second.degree},
                                          {"rank", item.second.rank}};
      if (!item.second.tensorShardV1.empty())
        identities[item.first]["tensor_shard_v1"] = item.second.tensorShardV1;
    }
    executionPlanJson["tensor_identity"] = identities;
  }
  if (!sourceTransformByRole.empty()) {
    auto transforms = NativeJson::object();
    for (const auto& item : sourceTransformByRole)
      transforms[item.first] = nativeParseJson(item.second);
    executionPlanJson["source_transform_by_role"] = transforms;
  }
  if (!executionPlan.steps.empty()) {
    auto steps = NativeJson::array();
    for (const auto& step : executionPlan.steps) {
      const auto slots = [] (const auto& values) {
        auto result = NativeJson::array();
        for (const auto& slot : values) {
          auto shape = NativeJson::array();
          for (const auto& dim : slot.shape) {
            std::visit([&shape] (const auto& item) { shape.push_back(item); }, dim);
          }
          result.push_back(NativeJson{{"slot_id", slot.slotId}, {"dtype", slot.dtype},
                                      {"shape", shape}, {"layout_digest", slot.layoutDigest},
                                      {"source", slot.source},
                                      {"producer_step_id", slot.producerStepId},
                                      {"producer_slot_id", slot.producerSlotId}});
        }
        return result;
      };
      NativeJson value{{"step_id", step.stepId}, {"unit_id", step.unitId},
                                 {"operation", step.operation},
                                 {"artifact_entry", step.artifactEntry},
                                 {"input_slots", slots(step.inputSlots)},
                                 {"output_slots", slots(step.outputSlots)},
                                 {"local_state_slots", step.localStateSlots}};
      if (step.sourceLayers.second != 0) value["source_layers"] = step.sourceLayers;
      if (!step.onnxNodeIndices.empty()) value["onnx_node_indices"] = step.onnxNodeIndices;
      steps.push_back(std::move(value));
    }
    executionPlanJson["steps"] = std::move(steps);
    executionPlanJson["step_plan_version"] = executionPlan.stepPlanVersion;
    executionPlanJson["tensor_degree"] = executionPlan.tensorDegree;
    // Only a v2 plan carries stages, so every v1 candidate's canonical bytes and digest
    // stay exactly as they were.
    if (!executionPlan.stageLayout.empty()) {
      auto stages = NativeJson::array();
      for (const auto& stage : executionPlan.stageLayout) {
        stages.push_back(NativeJson{{"stage_id", stage.stageId},
                                    {"source_region_digest", stage.sourceRegionDigest},
                                    {"unit_role_ids", stage.unitRoleIds}});
      }
      executionPlanJson["stage_layout"] = std::move(stages);
    }
  }
  // A sealed training template changes what the request means, so it is bound
  // into the candidate identity. Only a training candidate carries one, so every
  // existing candidate's canonical bytes and digest stay exactly as before.
  if (executionPlan.training)
    executionPlanJson["training_template"] = nativeTrainingPlanJson(*executionPlan.training);
  auto value = NativeJson{
    {"source", source}, {"splitter", {{"name", splitter.name}, {"version", splitter.version},
      {"state_digest", splitter.configurationDigest}, {"deterministic", splitter.deterministic}}},
    {"model", nativeParseJson(model.canonicalJson())}, {"graph_digest", graphDigest},
    {"execution_plan", std::move(executionPlanJson)},
    {"fragments_by_role", fragmentsByRole}, {"artifacts_by_role", artifactsByRole},
    {"requirements_by_role", resources}, {"cross_partition_tensors", crossPartitionTensors},
    {"estimated_costs", costs}, {"tensor_degrees_by_role", tensorDegreesByRole},
    {"rank_artifact_digests_by_role", rankArtifactDigestsByRole},
    {"role_state_inputs_by_role", states(roleStateInputsByRole)},
    {"role_state_outputs_by_role", states(roleStateOutputsByRole)},
    {"hybrid_plan", hybridPlan ? nativeParseJson(hybridPlan->canonicalJson()) : NativeJson(nullptr)},
    {"selection_priority", selectionPriority}, {"input_ingress_role", inputIngressRole},
    {"result_egress_role", resultEgressRole}, {"merge_kind", mergeKind}, {"postprocessing", postprocessing}};
  // Two catalogs that bind different sealed kernel ABIs differ in what the
  // Provider must load even when every other planning field matches, so the
  // required custom domains are part of the candidate identity.
  if (!customOpDomains.empty()) {
    std::set<std::string> domains;
    for (const auto& domain : customOpDomains) {
      if (domain.empty() || !domains.insert(domain).second)
        throw std::invalid_argument("split candidate has an invalid custom op domain");
    }
    value["custom_op_domains"] = std::vector<std::string>(domains.begin(), domains.end());
  }
  return nativeCanonicalJson(value);
}

std::string NativeSplitCandidate::computedDigest() const
{
  return nativePlanningDigest(canonicalJson());
}

void NativeSplitCandidate::validate(const NativeGraphSnapshot& graph) const
{
  validateImpl(graph, false);
}

void NativeSplitCandidate::validateImpl(const NativeGraphSnapshot& graph,
                                      bool reuseCheckedGraph) const
{
  splitter.validate();
  model.validate();
  if (!reuseCheckedGraph) {
    graph.validate(model);
  }
  else if (graph.graphDigest != model.graphDigest) {
    // The caller checked graph structure with its inspected descriptor. Keep
    // the candidate model's independent binding to that exact graph.
    throw std::invalid_argument("graph snapshot identity or topological order is invalid");
  }
  if ((source != "PRE_SPLIT" && source != "GENERATED") || selectionPriority < 0 ||
      (mergeKind != "" && mergeKind != "NATIVE_POSTPROCESS" && mergeKind != "ONNX_MERGE_GRAPH"))
    throw std::invalid_argument("invalid split candidate source, priority or merge kind");
  if (graphDigest != graph.graphDigest || executionPlan.roles.empty() ||
      !isDigest(candidateDigest)) {
    throw std::invalid_argument("split candidate identity is incomplete");
  }
  std::set<std::string> roles(executionPlan.roles.begin(), executionPlan.roles.end());
  if (roles.size() != executionPlan.roles.size() || roles.empty() ||
      fragmentsByRole.size() != roles.size() || artifactsByRole.size() != roles.size() ||
      requirementsByRole.size() != roles.size()) {
    throw std::invalid_argument("split candidate role cover is incomplete");
  }
  // A training candidate carries no step template, no state values and no stage
  // layout, and every role is a full replica of the same source graph.
  const bool training = executionPlan.training.has_value();
  if (training) {
    if (!executionPlan.steps.empty() || !executionPlan.stepPlanVersion.empty() ||
        !executionPlan.stageLayout.empty() || !executionPlan.stateInitialValues.empty() ||
        executionPlan.tensorDegree != 1) {
      throw std::invalid_argument("training candidate cannot carry a step or state template");
    }
    if (executionPlan.roles != executionPlan.training->roles()) {
      throw std::invalid_argument("training candidate roles differ from its sealed template");
    }
    std::set<std::string> nodeIds;
    for (const auto& node : graph.nodes) nodeIds.insert(node.id);
    if (roleNodeIdsByRole.size() != roles.size()) {
      throw std::invalid_argument("training candidate role cover is incomplete");
    }
    for (const auto& role : roles) {
      const auto found = roleNodeIdsByRole.find(role);
      if (found == roleNodeIdsByRole.end()) {
        throw std::invalid_argument("training candidate role has no node cover");
      }
      const std::set<std::string> cover(found->second.begin(), found->second.end());
      if (found->second.size() != nodeIds.size() || cover != nodeIds) {
        throw std::invalid_argument("training candidate role is not a full graph replica");
      }
    }
  }
  // Every declared source transform must bind an existing role and carry a
  // complete, self-consistent bounded descriptor. A malformed transform would
  // otherwise reach the assembler as an arbitrary lowering instruction.
  for (const auto& [role, wire] : sourceTransformByRole) {
    if (roles.count(role) == 0)
      throw std::invalid_argument("source transform names an undeclared role");
    const auto transform = nativeParseJson(wire);
    if (transform.is_object() &&
        transform.value("schema", std::string{}) == NATIVE_SOURCE_ENTRY_PROGRAM_V1) {
      const auto program = NativeOnnxSourceEntryProgramV1::parse(wire);
      const auto identity = tensorIdentityByRole.find(role);
      // A source entry program belongs to a sharded role, so it needs a rank identity and
      // its shard description. The exact degree is checked against the plan by
      // validateRank, which compares the rank to the stage's own degree; repeating "2"
      // here would reject a shard count the splitter produced exactly.
      if (identity == tensorIdentityByRole.end() || identity->second.degree < 2 ||
          identity->second.tensorShardV1.empty())
        throw std::invalid_argument("source entry program requires a sharded rank identity");
      program.validateRank(executionPlan, role, identity->second.rank);
      const auto covered = program.sourceNodeCover();
      const auto region = roleNodeIdsByRole.find(role);
      if (region == roleNodeIdsByRole.end() || covered != region->second)
        throw std::invalid_argument("source entry program does not cover the ordered source region");
      continue;
    }
    if (!transform.is_object() ||
        transform.value("schema", std::string{}) != "source_transform_v1")
      throw std::invalid_argument("source transform schema is unsupported");
    const auto kind = transform.value("kind", std::string{});
    if (kind == "conv-input-channel-partial") {
      if (!transform.contains("begin") || !transform.contains("end") ||
          !transform.contains("extent") || !transform.contains("node") ||
          transform.at("node").get<std::string>().empty() ||
          transform.value("input", std::string{}).empty() ||
          transform.value("weight", std::string{}).empty() ||
          transform.value("output", std::string{}).empty())
        throw std::invalid_argument("channel-partial transform is incomplete");
      const auto begin = transform.at("begin").get<std::uint64_t>();
      const auto end = transform.at("end").get<std::uint64_t>();
      const auto extent = transform.at("extent").get<std::uint64_t>();
      if (begin >= end || end > extent || extent < 2)
        throw std::invalid_argument("channel-partial transform range is invalid");
    }
    else if (kind == "add-conv-bias") {
      if (transform.value("sourceConv", std::string{}).empty() ||
          transform.value("bias", std::string{}).empty() ||
          transform.value("partial", std::string{}).empty())
        throw std::invalid_argument("conv-bias transform is incomplete");
    }
    else if (kind == "ffn-pair-partial") {
      const auto pair = NativeOnnxSourceTransformV1::parse(wire);
      const auto identity = tensorIdentityByRole.find(role);
      if (identity == tensorIdentityByRole.end() || identity->second.degree != 2 ||
          identity->second.rank >= 2 || identity->second.tensorShardV1.empty())
        throw std::invalid_argument("paired FFN requires a two-rank shard identity");
      const auto ranges = nativeConvInputChannelRanges(pair.extent, 2);
      if (ranges[identity->second.rank] != std::make_pair(pair.begin, pair.end))
        throw std::invalid_argument("paired FFN transform range differs from rank identity");
    }
    else if (!kind.empty()) {
      throw std::invalid_argument("source transform kind is unsupported");
    }
  }
  for (const auto& role : roles) {
    if (fragmentsByRole.count(role) == 0 || artifactsByRole.count(role) == 0 ||
        requirementsByRole.count(role) == 0) {
      throw std::invalid_argument("split candidate role cover contains foreign roles");
    }
    if (role.empty() || !isDigest(fragmentsByRole.at(role)) || artifactsByRole.at(role).empty() ||
        requirementsByRole.at(role).backends.empty()) {
      throw std::invalid_argument("split candidate role has no artifact or backend");
    }
    requirementsByRole.at(role).validate();
    if (std::any_of(artifactsByRole.at(role).begin(), artifactsByRole.at(role).end(),
                    [] (const auto& digest) { return !isDigest(digest); })) {
      throw std::invalid_argument("split candidate artifact or resource requirement is invalid");
    }
  }
  if (training) {
    // A training plan has no source ingress role, and the coordinator is the
    // only terminal response owner.
    if (!inputIngressRole.empty() ||
        resultEgressRole != executionPlan.training->coordinatorRole()) {
      throw std::invalid_argument("split candidate ingress/egress role is undeclared");
    }
  }
  else if (inputIngressRole.empty() != resultEgressRole.empty() ||
      (!inputIngressRole.empty() && (!roles.count(inputIngressRole) || !roles.count(resultEgressRole)))) {
    throw std::invalid_argument("split candidate ingress/egress role is undeclared");
  }
  std::set<std::string> ownedRoles;
  if (nodeRoles.size() != graph.nodes.size())
    throw std::invalid_argument("split candidate does not partition every graph node");
  for (const auto& node : graph.nodes) {
    const auto owner = nodeRoles.find(node.id);
    if (owner == nodeRoles.end() || !roles.count(owner->second))
      throw std::invalid_argument("split candidate node owner is absent or undeclared");
    ownedRoles.insert(owner->second);
  }
  // With a step template, a unit that owns every layer's shard legitimately owns no
  // graph node: both ranks execute the same layers and the steps say which unit runs
  // which subgraph, so ownership of the source graph no longer has to cover the role
  // set. What must still hold is that every node has exactly one declared owner, which
  // the loop above checks. Without steps the original cover rule is unchanged, so a
  // pipeline candidate still cannot declare a role that owns nothing. A training
  // candidate keeps `nodeRoles` single-valued and pointing at the coordinator; its
  // per-role full replica cover is `roleNodeIdsByRole`, checked above, so the
  // single-valued owner cover is not required to reach every role.
  if (!training && executionPlan.steps.empty()) {
    if (ownedRoles != roles)
      throw std::invalid_argument("split candidate has a role without graph nodes");
  }
  else if (!training && !std::includes(roles.begin(), roles.end(),
                                       ownedRoles.begin(), ownedRoles.end())) {
    // A node owner must be one of the candidate's roles; `roles` is a set here.
    throw std::invalid_argument("split candidate node owner is undeclared");
  }
  const auto stateValid = [&](const auto& contracts) {
    if (contracts.size() != roles.size())
      throw std::invalid_argument("split candidate state I/O role cover is incomplete");
    for (const auto& role : roles) {
      const auto tensors = contracts.find(role);
      if (tensors == contracts.end() ||
          (tensors->second.empty() && executionPlan.stepPlanVersion != NATIVE_STEP_PLAN_VERSION_V2))
        throw std::invalid_argument("split candidate state I/O is empty or has foreign roles");
      std::set<std::string> names;
      for (const auto& tensor : tensors->second) {
        tensor.validate();
        if (!names.insert(tensor.name).second)
          throw std::invalid_argument("split candidate state tensor names are duplicate");
      }
    }
  };
  if (!roleStateInputsByRole.empty() || !roleStateOutputsByRole.empty()) {
    stateValid(roleStateInputsByRole);
    stateValid(roleStateOutputsByRole);
    for (const auto& role : roles) {
      if (roleStateInputsByRole.at(role).empty() != roleStateOutputsByRole.at(role).empty())
        throw std::invalid_argument("split candidate has one-sided stateless state I/O");
      if (roleStateInputsByRole.at(role).empty() &&
          std::any_of(executionPlan.steps.begin(), executionPlan.steps.end(),
            [&role] (const auto& step) {
              return step.unitId == role && !step.localStateSlots.empty();
            }))
        throw std::invalid_argument("split candidate stateless role declares local state slots");
    }
  }
  const std::set<std::string> cuts(crossPartitionTensors.begin(), crossPartitionTensors.end());
  const std::set<std::string> legal(graph.legalCutEdges.begin(), graph.legalCutEdges.end());
  if (cuts.size() != crossPartitionTensors.size() ||
      !std::includes(legal.begin(), legal.end(), cuts.begin(), cuts.end()))
    throw std::invalid_argument("split candidate has duplicate or illegal cut tensors");
  std::set<std::string> dependencyTensors;
  std::map<std::string, std::set<std::string>> outgoing;
  std::map<std::string, std::size_t> incoming;
  for (const auto& role : roles) incoming[role] = 0;
  for (const auto& dependency : executionPlan.dependencies) {
    if (dependency.producers.empty() || dependency.consumers.empty() || dependency.tensors.empty())
      throw std::invalid_argument("split candidate dependency is incomplete");
    for (const auto& role : dependency.producers)
      if (!roles.count(role)) throw std::invalid_argument("split candidate dependency producer is undeclared");
    for (const auto& role : dependency.consumers)
      if (!roles.count(role)) throw std::invalid_argument("split candidate dependency consumer is undeclared");
    dependencyTensors.insert(dependency.tensors.begin(), dependency.tensors.end());
    for (const auto& producer : dependency.producers)
      for (const auto& consumer : dependency.consumers)
        if (outgoing[producer].insert(consumer).second) ++incoming.at(consumer);
  }
  // Source-cut ownership and derived step edges are different things. A
  // pipeline dependency carries a tensor that really is a source-graph cut, so
  // its tensor set must equal the declared cuts. A step-bound tensor-parallel
  // dependency instead carries a partial produced inside a step, which has no
  // source-graph edge at all; requiring it to be a legal cut would reject every
  // valid TP plan. Source cuts stay validated as a subset of legal cuts above.
  // A training plan declares no source cut at all: its dependencies are the
  // sealed training edge classes, not source-graph cuts.
  if (training) {
    if (!crossPartitionTensors.empty())
      throw std::invalid_argument("training candidate declares a source cut");
  }
  else if (executionPlan.steps.empty() && dependencyTensors != cuts) {
    throw std::invalid_argument("split candidate dependency tensors do not match its cuts");
  }
  // A step template legitimately makes the coarse role graph cyclic: two
  // tensor-parallel units exchange partials in both directions while the
  // token-local step DAG stays acyclic. When the plan carries steps, that DAG
  // is the authority; otherwise the original role-level check still applies
  // unchanged. Training edge classes are legitimately cyclic too, so the sealed
  // training template is the authority for a training plan.
  if (training) {
    executionPlan.validateSteps();
  }
  else if (executionPlan.steps.empty()) {
    std::vector<std::string> ready;
    for (const auto& role : incoming) if (!role.second) ready.push_back(role.first);
    std::size_t visited = 0;
    while (!ready.empty()) {
      const auto role = ready.back(); ready.pop_back(); ++visited;
      for (const auto& consumer : outgoing[role])
        if (--incoming.at(consumer) == 0) ready.push_back(consumer);
    }
    if (visited != roles.size()) throw std::invalid_argument("split candidate role dependencies are cyclic");
  }
  else {
    executionPlan.validateSteps();
  }
  if (training) {
    // Every training role is one degree-one full replica, so it carries no
    // per-rank artifact list of its own.
    if (tensorDegreesByRole.size() != roles.size() || !rankArtifactDigestsByRole.empty())
      throw std::invalid_argument("training candidate rank metadata cover is incomplete");
    for (const auto& role : roles) {
      const auto found = tensorDegreesByRole.find(role);
      if (found == tensorDegreesByRole.end() || found->second != 1)
        throw std::invalid_argument("training candidate role is not a degree-one replica");
    }
  }
  else if (!tensorDegreesByRole.empty() || !rankArtifactDigestsByRole.empty()) {
    if (tensorDegreesByRole.size() != roles.size() || rankArtifactDigestsByRole.size() != roles.size())
      throw std::invalid_argument("split candidate rank metadata cover is incomplete");
    for (const auto& role : roles) {
      if (!tensorDegreesByRole.count(role) || !rankArtifactDigestsByRole.count(role))
        throw std::invalid_argument("split candidate rank metadata has foreign roles");
      const auto degree = tensorDegreesByRole.at(role);
      const auto& artifacts = rankArtifactDigestsByRole.at(role);
      const std::set<std::string> unique(artifacts.begin(), artifacts.end());
      if (!degree || artifacts.size() != degree || unique.size() != artifacts.size())
        throw std::invalid_argument("split candidate rank artifacts are incomplete or duplicate");
      for (const auto& artifact : artifacts)
        if (std::find(artifactsByRole.at(role).begin(), artifactsByRole.at(role).end(), artifact) == artifactsByRole.at(role).end())
          throw std::invalid_argument("split candidate rank artifact is absent from its role");
    }
  }
  // A unit's geometry is sealed twice: the recipe reads `tensorIdentityByRole`, the worker
  // reads the stage layout. If the two disagree, one of them executes a shard it never
  // assembled, so the candidate is refused here rather than at the Provider.
  for (const auto& stage : executionPlan.stageLayout) {
    auto rankedAxes = NativeJson::array();
    std::string layoutDigest;
    for (std::size_t index = 0; index < stage.unitRoleIds.size(); ++index) {
      const auto& unit = stage.unitRoleIds.at(index);
      const auto identity = tensorIdentityByRole.find(unit);
      if (identity == tensorIdentityByRole.end()) {
        if (stage.degree() > 1)
          throw std::invalid_argument("sharded unit has no tensor identity: " + unit);
        continue;
      }
      if (identity->second.degree != stage.degree())
        throw std::invalid_argument(
          "unit tensor degree disagrees with its stage: " + unit);
      if (identity->second.rank != index)
        throw std::invalid_argument(
          "unit tensor rank disagrees with its stage member index: " + unit);
      if (identity->second.tensorShardV1.empty())
        continue;
      const auto shard = parseNativeTensorShardV1(identity->second.tensorShardV1);
      const auto digest = shard.at("stage_layout_digest").get<std::string>();
      if (index == 0) layoutDigest = digest;
      if (digest != layoutDigest)
        throw std::invalid_argument("tensor shards disagree with their stage layout");
      const auto& axes = shard.at("axes");
      if (index != 0 && rankedAxes.back().at("axes").size() != axes.size())
        throw std::invalid_argument("tensor shards disagree on the stage axes");
      for (std::size_t i = 0; i < axes.size(); ++i) {
        const auto& axis = axes[i];
        const auto& before = index == 0 ? axis : rankedAxes.back().at("axes")[i];
        if (axis.at("axis") != before.at("axis") || axis.at("extent") != before.at("extent") ||
            (index == 0 ? axis.at("begin") != 0 : axis.at("begin") != before.at("end")) ||
            (index + 1 == stage.degree() && axis.at("end") != axis.at("extent")))
          throw std::invalid_argument("tensor shard axes do not cover the stage");
      }
      rankedAxes.push_back({{"role", unit}, {"axes", axes}});
    }
    if (!rankedAxes.empty() &&
        (stage.degree() < 2 || rankedAxes.size() != stage.degree() ||
         layoutDigest != nativeTensorStageLayoutDigest(model.adapter.descriptorDigest(), graphDigest,
           stage.stageId, stage.sourceRegionDigest, rankedAxes)))
      throw std::invalid_argument("incomplete or misbound tensor stage layout");
  }
  if (hybridPlan) {
    hybridPlan->validate();
    std::vector<std::uint64_t> degrees;
    for (const auto& role : executionPlan.roles) {
      if (!tensorDegreesByRole.count(role)) throw std::invalid_argument("hybrid plan requires tensor degrees");
      degrees.push_back(tensorDegreesByRole.at(role));
    }
    if (degrees != hybridPlan->tensorDegrees)
      throw std::invalid_argument("hybrid candidate degree vector mismatches its plan");
  }
  else if (std::any_of(tensorDegreesByRole.begin(), tensorDegreesByRole.end(),
                       [](const auto& role) { return role.second != 1; }))
    throw std::invalid_argument("hybrid candidate requires a sealed hybrid plan");
  if (candidateDigest != computedDigest())
    throw std::invalid_argument("split candidate digest does not bind its complete contract");
}

void NativePlacementProposal::validate(const NativePlanningSnapshot& snapshot,
                                       const NativeSplitCandidate& candidate) const
{
  if (requestId != snapshot.requestId || attempt != snapshot.attempt ||
      modelDigest != snapshot.model.contentDigest || graphDigest != snapshot.graph.graphDigest ||
      candidateDigest != candidate.candidateDigest || executionPlan.roles != candidate.executionPlan.roles) {
    throw std::invalid_argument("placement proposal is not bound to the planning snapshot");
  }
  strategy.validate();
  candidate.validate(snapshot.graph);
  if (assignment.providerByRole.size() != executionPlan.roles.size()) {
    throw std::invalid_argument("placement proposal does not cover every role");
  }
  std::map<std::string, std::uint64_t> reservedBytes;
  for (const auto& role : executionPlan.roles) {
    const auto it = assignment.providerByRole.find(role);
    if (it == assignment.providerByRole.end() || it->second.empty()) {
      throw std::invalid_argument("placement proposal has an unassigned role");
    }
    const auto offer = std::find_if(snapshot.offers.begin(), snapshot.offers.end(),
      [&it] (const auto& view) { return view.provider == it->second; });
    const auto peak = candidate.requirementsByRole.at(role).estimatedPeakGpuMemoryBytes();
    const auto reserved = reservedBytes.find(it->second);
    const auto alreadyReserved = reserved == reservedBytes.end() ? 0 : reserved->second;
    if (offer == snapshot.offers.end() || !peak || alreadyReserved > offer->freeBytes ||
        *peak > offer->freeBytes - alreadyReserved ||
        !canPlaceRole(*offer, role, candidate.requirementsByRole.at(role),
                      nativePlanRequiredCapabilities(candidate))) {
      throw std::invalid_argument("placement proposal requires feasible Providers");
    }
    if (alreadyReserved > std::numeric_limits<std::uint64_t>::max() - *peak)
      throw std::overflow_error("placement Provider memory reservation overflows uint64");
    reservedBytes[it->second] = alreadyReserved + *peak;
  }
}

std::vector<std::string>
nativePlanRequiredCapabilities(const NativeExecutionPlan& plan)
{
  // A training template never combines with a step template, so it requires
  // exactly the training capability and the manifest-protected tensor profile.
  if (plan.training)
    return {NATIVE_TRAINING_CAPABILITY_V1, "tensor-ecdsa-manifest-v1"};
  // A plan without a step template needs nothing beyond the legacy path, so an
  // old Provider stays admissible for ordinary pipeline execution.
  if (plan.steps.empty()) return {};
  const auto stepCapability = plan.stepPlanVersion == NATIVE_STEP_PLAN_VERSION_V2
    ? NATIVE_STEP_PLAN_CAPABILITY_V2 : NATIVE_STEP_PLAN_CAPABILITY_V1;
  std::vector<std::string> required{stepCapability};
  // SUM is a distinct local operation: declaring the DAG alone does not imply
  // the provider can also reduce partials.
  if (std::any_of(plan.steps.begin(), plan.steps.end(),
                  [] (const auto& step) { return step.operation == "SUM"; })) {
    required.emplace_back(NATIVE_SUM_CAPABILITY_V1);
  }
  if (std::any_of(plan.steps.begin(), plan.steps.end(),
                  [] (const auto& step) { return !step.onnxNodeIndices.empty(); })) {
    required.emplace_back(NATIVE_ONNX_ENTRY_CAPABILITY_V1);
    if (std::any_of(plan.steps.begin(), plan.steps.end(), [] (const auto& step) {
          return !step.onnxNodeIndices.empty() && !step.localStateSlots.empty();
        }))
      required.emplace_back(NATIVE_ONNX_STATEFUL_ENTRY_CAPABILITY_V1);
  }
  return required;
}

std::vector<std::string>
nativePlanRequiredCapabilities(const NativeSplitCandidate& candidate)
{
  if (candidate.executionPlan.training)
    return {NATIVE_TRAINING_CAPABILITY_V1, "tensor-ecdsa-manifest-v1"};
  auto required = nativePlanRequiredCapabilities(candidate.executionPlan);
  if (std::any_of(candidate.tensorIdentityByRole.begin(), candidate.tensorIdentityByRole.end(),
                  [] (const auto& item) { return !item.second.tensorShardV1.empty(); })) {
    required.emplace_back(NATIVE_TENSOR_SHARD_CAPABILITY_V1);
  }
  if (!candidate.sourceTransformByRole.empty())
    required.emplace_back(NATIVE_SOURCE_TRANSFORM_CAPABILITY_V1);
  bool ffnPair = false;
  bool sourceProgram = false;
  bool attentionEntry = false;
  bool tensorLayout = false;
  for (const auto& [role, wire] : candidate.sourceTransformByRole) {
    const auto transform = nativeParseJson(wire);
    if (transform.value("schema", std::string{}) == NATIVE_SOURCE_ENTRY_PROGRAM_V1) {
      sourceProgram = true;
      tensorLayout |= transform.contains("tensorLayouts");
      for (const auto& entry : transform.at("entries")) {
        const auto kind = entry.at("transform").at("kind").get<std::string>();
        ffnPair |= kind == "ffn-pair-partial";
        attentionEntry |= kind == "attention-qkv" || kind == "attention-heads" ||
                          kind == "attention-rms-stat" || kind == "attention-rms-normalize" ||
                          kind == "attention-source-component";
      }
    }
    else {
      ffnPair |= transform.value("kind", std::string{}) == "ffn-pair-partial";
    }
  }
  if (ffnPair) required.emplace_back(NATIVE_FFN_PAIR_CAPABILITY_V1);
  if (sourceProgram) required.emplace_back(NATIVE_SOURCE_ENTRY_PROGRAM_CAPABILITY_V1);
  if (attentionEntry) required.emplace_back(NATIVE_SOURCE_ATTENTION_ENTRY_CAPABILITY_V1);
  if (tensorLayout) required.emplace_back(NATIVE_SOURCE_TENSOR_LAYOUT_CAPABILITY_V1);
  return required;
}

std::vector<std::pair<std::string, std::string>>
nativeDistinctProviderPairs(const NativeSplitCandidate& candidate)
{
  if (candidate.executionPlan.training) {
    // Every training role is a full replica of the same program, so each pair of
    // distinct roles must execute on distinct admitted Providers. The sealed
    // role order (`trainer-0 .. trainer-{replicas-1}`) fixes the pair order.
    const auto roles = candidate.executionPlan.training->roles();
    std::vector<std::pair<std::string, std::string>> pairs;
    for (std::size_t left = 0; left < roles.size(); ++left)
      for (std::size_t right = left + 1; right < roles.size(); ++right)
        pairs.emplace_back(roles[left], roles[right]);
    return pairs;
  }
  std::set<std::string> unbound;
  for (const auto& [id, transform] : candidate.sourceTransformByRole) {
    const auto recipe = nativeParseJson(transform);
    if (recipe.value("kind", std::string{}) == "ffn-pair-partial" ||
        recipe.value("schema", std::string{}) == NATIVE_SOURCE_ENTRY_PROGRAM_V1)
      unbound.insert(id);
  }
  std::vector<std::pair<std::string, std::string>> pairs;
  for (const auto& stage : candidate.executionPlan.stageLayout) {
    std::size_t bound = 0;
    for (const auto& id : stage.unitRoleIds)
      bound += unbound.erase(id);
    if (bound == 0) continue;
    if (stage.degree() != 2 || bound != 2)
      throw std::invalid_argument("paired FFN source stage requires exactly two transformed ranks");
    const auto& leftWire = candidate.sourceTransformByRole.at(stage.unitRoleIds[0]);
    const auto& rightWire = candidate.sourceTransformByRole.at(stage.unitRoleIds[1]);
    const auto isProgram = [] (const auto& wire) {
      return nativeParseJson(wire).value("schema", std::string{}) == NATIVE_SOURCE_ENTRY_PROGRAM_V1;
    };
    if (isProgram(leftWire) != isProgram(rightWire))
      throw std::invalid_argument("source stage mixes single-entry and multi-entry ranks");
    if (isProgram(leftWire)) {
      auto left = NativeOnnxSourceEntryProgramV1::parse(leftWire);
      const auto right = NativeOnnxSourceEntryProgramV1::parse(rightWire);
      if (!left.tensorLayouts.empty() || !right.tensorLayouts.empty()) {
        if (left.tensorLayouts.empty() || right.tensorLayouts.empty() ||
            nativeParseJson(leftWire).at("tensorLayouts") !=
              nativeParseJson(rightWire).at("tensorLayouts"))
          throw std::invalid_argument("source peers bind different whole-model tensor layouts");
        left.validateRank(candidate.executionPlan, stage.unitRoleIds[0], 0);
        right.validateRank(candidate.executionPlan, stage.unitRoleIds[1], 1);
        pairs.emplace_back(stage.unitRoleIds[0], stage.unitRoleIds[1]);
        continue;
      }
      const bool hasRankZeroEpilogue = left.entries.size() == right.entries.size() + 1 &&
        !right.entries.empty() &&
        right.entries.back().transform.kind == "ffn-pair-partial" &&
        left.entries.back().transform.kind == "attention-source-component" &&
        std::any_of(right.entries.begin(), right.entries.end(), [] (const auto& entry) {
          return entry.transform.kind == "attention-heads";
        });
      if (left.entries.size() != right.entries.size() && !hasRankZeroEpilogue)
        throw std::invalid_argument("source peer programs carry different numbers of entries");
      for (std::size_t index = 0; index < right.entries.size(); ++index) {
        auto& a = left.entries[index];
        const auto& b = right.entries[index];
        a.transform.begin = b.transform.begin;
        a.transform.end = b.transform.end;
        if (a.sourceNodes != b.sourceNodes || a.inputPorts != b.inputPorts ||
            a.outputPorts != b.outputPorts ||
            a.transform.canonicalJson() != b.transform.canonicalJson())
          throw std::invalid_argument("source peer programs carry different transformation facts");
      }
    }
    pairs.emplace_back(stage.unitRoleIds[0], stage.unitRoleIds[1]);
  }
  if (!unbound.empty())
    throw std::invalid_argument("paired FFN source role has no stage");
  return pairs;
}

bool
nativeProviderCanExecute(const NativeProviderPlanningView& offer,
                         const NativeExecutionPlan& plan)
{
  const auto required = nativePlanRequiredCapabilities(plan);
  return std::all_of(required.begin(), required.end(),
    [&offer] (const auto& capability) {
      return contains(offer.capabilities, capability);
    });
}

std::string nativePlanningDigest(const std::string& canonical)
{
  return nativePlanningDigest(reinterpret_cast<const std::uint8_t*>(canonical.data()), canonical.size());
}

std::string nativePlanningDigest(const std::uint8_t* data, std::size_t size)
{
  if (!data && size) throw std::invalid_argument("native digest source is null");
  unsigned char digest[SHA256_DIGEST_LENGTH];
  SHA256(data, size, digest);
  static constexpr char HEX[] = "0123456789abcdef";
  std::string out = "sha256:";
  out.reserve(out.size() + 2 * sizeof(digest));
  for (const auto byte : digest) {
    out += HEX[byte >> 4];
    out += HEX[byte & 0x0f];
  }
  return out;
}

NativePreSplitFirstPlacement::NativePreSplitFirstPlacement(NativeStrategyIdentity identity)
  : m_identity(std::move(identity))
{
  m_identity.validate();
}

NativeStrategyIdentity NativePreSplitFirstPlacement::identity() const
{
  return m_identity;
}

NativePlacementProposal
NativePreSplitFirstPlacement::propose(const NativePlanningSnapshot& snapshot,
                                      const NativeSplitCandidate& candidate) const
{
  snapshot.validate();
  candidate.validate(snapshot.graph);
  if (candidate.executionPlan.roles.empty()) throw std::invalid_argument("candidate has no roles");

  NativePlacementProposal result;
  result.requestId = snapshot.requestId;
  result.attempt = snapshot.attempt;
  result.modelDigest = snapshot.model.contentDigest;
  result.graphDigest = snapshot.graph.graphDigest;
  result.candidateDigest = candidate.candidateDigest;
  result.strategy = m_identity;
  result.executionPlan = candidate.executionPlan;
  std::set<std::string> usedProviders;
  std::map<std::string, std::uint64_t> reservedBytes;
  const auto requiredCapabilities = nativePlanRequiredCapabilities(candidate);
  auto roles = candidate.executionPlan.roles;
  std::sort(roles.begin(), roles.end());
  for (const auto& role : roles) {
    std::vector<const NativeProviderPlanningView*> eligible;
    std::vector<const NativeProviderPlanningView*> distinct;
    const auto peak = candidate.requirementsByRole.at(role).estimatedPeakGpuMemoryBytes();
    for (const auto& offer : snapshot.offers) {
      const auto reserved = reservedBytes.find(offer.provider);
      const auto alreadyReserved = reserved == reservedBytes.end() ? 0 : reserved->second;
      const bool fits = peak && alreadyReserved <= offer.freeBytes &&
        *peak <= offer.freeBytes - alreadyReserved;
      if (fits && canPlaceRole(offer, role, candidate.requirementsByRole.at(role),
                               requiredCapabilities)) {
        eligible.push_back(&offer);
        if (!usedProviders.count(offer.provider)) distinct.push_back(&offer);
      }
    }
    // Spread roles when possible, but permit a smaller deployment to
    // co-locate roles on one capable Provider.
    if (!distinct.empty()) eligible.swap(distinct);
    if (eligible.empty()) {
      throw std::runtime_error("no feasible Provider for native role " + role);
    }
    // Digest hints rank canonical availability only, never device-ready reuse.
    const auto hasArtifacts = [&candidate, &role] (const auto* offer) {
      const auto& artifacts = candidate.artifactsByRole.at(role);
      return std::all_of(artifacts.begin(), artifacts.end(), [&offer] (const auto& digest) {
        return contains(offer->residencyDigests, digest);
      });
    };
    std::sort(eligible.begin(), eligible.end(), [&hasArtifacts] (auto left, auto right) {
      const bool leftHit = hasArtifacts(left), rightHit = hasArtifacts(right);
      if (leftHit != rightHit) return leftHit;
      if (left->freeBytes != right->freeBytes) return left->freeBytes > right->freeBytes;
      return left->provider < right->provider;
    });
    result.assignment.providerByRole.emplace(role, eligible.front()->provider);
    usedProviders.insert(eligible.front()->provider);
    const auto selectedPeak = candidate.requirementsByRole.at(role).estimatedPeakGpuMemoryBytes();
    if (selectedPeak) {
      const auto provider = eligible.front()->provider;
      const auto reserved = reservedBytes.find(provider);
      const auto alreadyReserved = reserved == reservedBytes.end() ? 0 : reserved->second;
      if (alreadyReserved > std::numeric_limits<std::uint64_t>::max() - *selectedPeak)
        throw std::overflow_error("placement Provider memory reservation overflows uint64");
      reservedBytes[provider] = alreadyReserved + *selectedPeak;
    }
  }
  result.validate(snapshot, candidate);
  return result;
}

void NativeAdapterRegistry::replaceAdapter(
  std::shared_ptr<const NativeModelAdapter> adapter)
{
  if (m_frozen) throw std::logic_error("native adapter registry is frozen");
  if (!adapter || adapter->adapterId().empty())
    throw std::invalid_argument("invalid native adapter");
  const auto id = adapter->adapterId();
  const auto it = m_adapters.find(id);
  if (it == m_adapters.end())
    throw std::out_of_range("native adapter is not registered: " + id);
  it->second = std::move(adapter);
}

void NativePlacementStrategyRegistry::registerStrategy(
  std::string id, std::shared_ptr<const CooperativePlacementStrategy> strategy)
{
  if (m_frozen) throw std::logic_error("placement strategy registry is frozen");
  if (id.empty() || !strategy)
    throw std::invalid_argument("invalid cooperative placement strategy");
  const auto identity = strategy->identity();
  identity.validate();
  if (id != identity.name)
    throw std::invalid_argument("placement strategy registry id does not match identity");
  if (!m_strategies.emplace(std::move(id), std::move(strategy)).second)
    throw std::invalid_argument("placement strategy is already registered");
}

void NativePlacementStrategyRegistry::replaceStrategy(
  std::string id, std::shared_ptr<const CooperativePlacementStrategy> strategy)
{
  if (m_frozen) throw std::logic_error("placement strategy registry is frozen");
  if (id.empty() || !strategy)
    throw std::invalid_argument("invalid cooperative placement strategy");
  const auto identity = strategy->identity();
  identity.validate();
  if (id != identity.name)
    throw std::invalid_argument("placement strategy registry id does not match identity");
  const auto it = m_strategies.find(id);
  if (it == m_strategies.end())
    throw std::out_of_range("placement strategy is not registered: " + id);
  it->second = std::move(strategy);
}

void NativePlacementStrategyRegistry::freeze()
{
  m_frozen = true;
}

std::shared_ptr<const CooperativePlacementStrategy>
NativePlacementStrategyRegistry::find(const std::string& id) const
{
  const auto it = m_strategies.find(id);
  return it == m_strategies.end() ? nullptr : it->second;
}

void NativeAdapterRegistry::registerAdapter(std::shared_ptr<const NativeModelAdapter> adapter)
{
  if (m_frozen) throw std::logic_error("native adapter registry is frozen");
  if (!adapter || adapter->adapterId().empty()) throw std::invalid_argument("invalid native adapter");
  auto [it, inserted] = m_adapters.emplace(adapter->adapterId(), std::move(adapter));
  if (!inserted) throw std::invalid_argument("native adapter is already registered");
}

void NativeAdapterRegistry::freeze()
{
  // Latching an empty registry is legal: a consumer may hold no concrete
  // adapter yet (the spec182 installed-library boundary at T002-A). Callers
  // that need at least one adapter enforce it at the use site via find().
  m_frozen = true;
}

std::shared_ptr<const NativeModelAdapter>
NativeAdapterRegistry::find(const std::string& adapterId) const
{
  const auto it = m_adapters.find(adapterId);
  return it == m_adapters.end() ? nullptr : it->second;
}

namespace {

/** A coordinate is an atom or the explicit word for a fact the preparation did not establish. */
std::string
modelPathFact(const std::string& value)
{
  if (value.empty())
    return "unspecified";
  for (const char c : value) {
    const auto byte = static_cast<unsigned char>(c);
    const bool atom = (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
      (byte >= '0' && byte <= '9') || c == '-' || c == '.' || c == '=';
    if (!atom)
      throw std::invalid_argument("model path fact is not an atom: " + value);
  }
  return value;
}

} // namespace

NativeModelPathFacts
nativeModelPathFacts(const std::string& modelName, const std::string& sourceRevision,
                     const std::string& family, const std::string& quantization)
{
  NativeModelPathFacts facts;
  facts.family = modelPathFact(family);
  // Match the verified model family against the registered model label,
  // including catalog repository labels such as Qwen/Qwen3-0.6B.
  auto label = modelName.substr(modelName.find_last_of('/') + 1);
  std::transform(label.begin(), label.end(), label.begin(), [](char byte) {
    return byte >= 'A' && byte <= 'Z' ? static_cast<char>(byte - 'A' + 'a') : byte;
  });
  facts.size = "unspecified";
  const auto dash = label.find('-');
  const auto digit = [](char byte) { return byte >= '0' && byte <= '9'; };
  const auto versionCharacter = [&](char byte) { return digit(byte) || byte == '.'; };
  if (facts.family != "unspecified" && dash != std::string::npos && dash >= facts.family.size() &&
      std::all_of(label.begin() + facts.family.size(), label.begin() + dash, versionCharacter) &&
      label.compare(0, facts.family.size(), facts.family) == 0) {
    const auto modelSize = label.substr(dash + 1);
    if (modelSize.size() >= 2 && modelSize.back() == 'b' &&
        digit(modelSize.front()) && digit(modelSize[modelSize.size() - 2]) &&
        std::all_of(modelSize.begin(), modelSize.end() - 1, versionCharacter) &&
        std::count(modelSize.begin(), modelSize.end(), '.') <= 1)
      facts.size = modelSize;
  }
  if (quantization == "weight_only_int4")
    facts.quantization = "int4";
  else if (quantization == "weight_only_int8")
    facts.quantization = "int8";
  else if (quantization == "dynamic_int8")
    facts.quantization = "dynamic-int8";
  else
    facts.quantization = modelPathFact(quantization);
  facts.revisionLabel = modelPathFact(sourceRevision);
  return facts;
}

NativeModelPathFacts
nativeModelPathFacts(const NativeModelDescriptor& descriptor, const std::string& family,
                     const std::string& quantization)
{
  const auto& modelQuantization = descriptor.quantizationSubtype == "none"
    ? quantization : descriptor.quantizationSubtype;
  return nativeModelPathFacts(descriptor.modelName, descriptor.sourceRevision, family,
                              modelQuantization);
}

NativeExecutionPlan
composeNativeStagePlans(const std::vector<NativeExecutionPlan>& stages)
{
  if (stages.empty())
    throw std::invalid_argument("a hybrid plan needs at least one stage");
  NativeExecutionPlan merged;
  std::set<std::string> stageIds;
  std::set<std::string> unitIds;
  for (const auto& stage : stages) {
    if (stage.stepPlanVersion != NATIVE_STEP_PLAN_VERSION_V2 ||
        stage.stageLayout.size() != 1) {
      throw std::invalid_argument(
        "every hybrid stage must be a single-window version-two plan");
    }
    const auto& layout = stage.stageLayout.front();
    if (!stageIds.insert(layout.stageId).second)
      throw std::invalid_argument("hybrid stages share a stage id: " + layout.stageId);
    for (const auto& unit : layout.unitRoleIds) {
      if (!unitIds.insert(unit).second)
        throw std::invalid_argument("hybrid stages share a unit: " + unit);
    }
    merged.roles.insert(merged.roles.end(), stage.roles.begin(), stage.roles.end());
    merged.steps.insert(merged.steps.end(), stage.steps.begin(), stage.steps.end());
    merged.dependencies.insert(merged.dependencies.end(), stage.dependencies.begin(),
                               stage.dependencies.end());
    merged.stageLayout.push_back(layout);
    merged.tensorDegree = std::max(merged.tensorDegree, stage.tensorDegree);
  }
  merged.stepPlanVersion = NATIVE_STEP_PLAN_VERSION_V2;
  merged.streamingOperationStride = merged.dependencies.size();
  merged.validateSteps();
  merged.modelFamily = stages.front().modelFamily;
  merged.plannerKind = stages.front().plannerKind;
  merged.serviceName = stages.front().serviceName;
  merged.modelName = stages.front().modelName;
  return merged;
}

} // namespace ndnsf::di
