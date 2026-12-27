#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-gguf-folder.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/NativeOnnxAssemblyWorker.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-kv-restore.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-source-transform.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/FixedAssignmentWork.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativePhaseTiming.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeGenerationLimits.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanProjectionBuilder.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-plan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/training-bindings.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/RuntimeTiming.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/request-work-statistics.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeSelectionJsonValues.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-step-template-json.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-generation-feedback.hpp"
#include <ndn-cxx/encoding/tlv.hpp>
#include "ndn-service-framework/ProtectedBlobManifest.hpp"
#include "ndn-service-framework/ProducerDataNaming.hpp"
#include "ndn-service-framework/segment-manifest.hpp"

#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>
#include <zlib.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <iterator>
#include <initializer_list>
#include <locale>
#include <future>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>

namespace ndnsf::di {

namespace {
NativeRoleDataflowContractV3 bindFixedTemplateDataflow(
  const NativeJson& bindings, const NativeSelectionProjectionV3& context,
  const NativeFixedExecutionTemplateV1& fixed);
std::vector<NativeDependencySpec> bindFixedTemplateDependencies(
  const NativeJson& bindings, const NativeFixedExecutionTemplateV1& fixed);
void requireOnlyBindingKeys(const NativeJson& value, std::initializer_list<const char*> keys);
std::vector<NativeExecutionStepSpec> nativeStepsFromJson(const boost::property_tree::ptree& root);
std::vector<NativeExecutionStepSpec> nativeStepsFromTypedJson(const NativeJson& value);
NativeJson nativeStepsJson(const std::vector<NativeExecutionStepSpec>& steps);
bool hasCanonicalOnnxEntries(const NativeFixedExecutionTemplateV1& execution);

NativeJson jsonValue(const NativeAssemblyTensorContractV3& value);
NativeJson jsonValue(const NativeSelectionRoleV3& value);
NativeJson jsonValue(const NativeExecutionRoleV3& value);
NativeJson jsonValue(const NativeTensorEndpointV3& value, bool includeNamingBinding = true);
NativeJson jsonValue(const NativeReadinessPredicateV3& value);
NativeJson jsonValue(const NativeRoleDataflowContractV3& value);
NativeJson jsonValue(const NativeDeviceBindingV3& value);
NativeJson jsonValue(const NativeGenerationExecutionContractV1& value);
NativeJson jsonValue(const RedistributionSpec& value);
NativeJson jsonValue(const NativeStepSlotSpec& value);
NativeJson jsonValue(const NativeExecutionStepSpec& value);
NativeJson jsonValue(const NativeDependencySpec& value);
NativeJson jsonValue(const ConversationStateReferenceV1& value);
NativeJson jsonValue(const ConversationTurnBindingV1& value);

NativeJson jsonValue(const NativeGrantLeaseScope& value)
{
  return NativeJson{{"schema", "ndnsf-di-grant-lease-scope-v1"}, {"version", 1},
    {"conversation_id", value.conversationId}, {"requester_identity", value.requesterIdentity},
    {"service_name", value.serviceName}, {"request_id", value.requestId},
    {"attempt", value.attempt}, {"plan_core_digest", value.planCoreDigest},
    {"scope_digest", value.scopeDigest},
    {"security_policy_snapshot_digest", value.securityPolicySnapshotDigest},
    {"protection_epoch", value.protectionEpoch}, {"expires_at_ms", value.expiresAtMs},
    {"provider_by_role", value.providerByRole}};
}

template<typename T>
NativeJson jsonArray(const std::vector<T>& values)
{
  auto result = NativeJson::array();
  for (const auto& value : values) result.push_back(jsonValue(value));
  return result;
}

NativeJson jsonValue(const NativeAssemblyTensorContractV3& value)
{
  auto result = NativeJson::object();
  result["name"] = value.name;
  result["dtype"] = value.dtype;
  result["shape"] = NativeJson::array();
  for (const auto& dimension : value.shape) {
    std::visit([&result] (const auto& item) { result["shape"].push_back(item); }, dimension);
  }
  return result;
}

bool
validCustomOpDomains(const std::vector<std::string>& domains)
{
  std::set<std::string> unique;
  for (const auto& domain : domains) {
    if (domain.empty() || !unique.insert(domain).second) return false;
    if (domain.find('.') == std::string::npos) return false;
  }
  return true;
}

template<typename Sink>
void visitRoleFields(const NativeSelectionRoleV3& value, Sink&& sink)
{
  if (!validCustomOpDomains(value.customOpDomains))
    throw std::invalid_argument("selection role has an invalid custom op domain");
  sink("role", value.role);
  sink("rank", value.rank);
  sink("layer_begin", value.layerBegin);
  sink("layer_end", value.layerEnd);
  sink("backend", value.backend);
  sink("device_set", value.deviceSet);
  sink("required_device_memory_mb", value.requiredDeviceMemoryMb);
  if (value.nicBytesPerSecond != 0)
    sink("nic_bytes_per_second", value.nicBytesPerSecond);
  sink("artifact_digest", value.artifactDigest);
  sink("recipe_digest", value.recipeDigest);
  if (!value.automaticContractDigest.empty())
    sink("automatic_contract_digest", value.automaticContractDigest);
  sink("role_kind", value.roleKind);
  sink("adapter_id", value.adapterId);
  sink("adapter_version", value.adapterVersion);
  sink("model_manifest_digest", value.modelManifestDigest);
  sink("artifact_profile_digest", value.artifactProfileDigest);
  sink("graph_digest", value.graphDigest);
  sink("canonical_initializer_digest", value.canonicalInitializerDigest);
  if (!value.ggufMaterialIndexDigest.empty())
    sink("gguf_material_index_digest", value.ggufMaterialIndexDigest);
  sink("adapter_descriptor_digest", value.adapterDescriptorDigest);
  sink("assembler_descriptor_digest", value.assemblerDescriptorDigest);
  sink("backend_abi", value.backendAbi);
  if (!value.customOpDomains.empty())
    sink("custom_op_domains", value.customOpDomains);
  sink("node_indices", value.nodeIndices);
  sink("expected_inputs", value.expectedInputs);
  sink("expected_outputs", value.expectedOutputs);
  sink("precision", value.precision);
  sink("quantization", value.quantization);
  sink("layout", value.layout);
  sink("padding", value.padding);
  sink("protection_epoch", value.protectionEpoch);
  // Tensor-parallel rank identity. Only emitted when the role actually is a TP
  // rank, so every legacy role keeps its exact wire bytes and digest.
  if (value.tensorParallelDegree != 0) {
    sink("tensor_parallel_degree", value.tensorParallelDegree);
    sink("tensor_parallel_rank", value.tensorParallelRank);
  }
  if (!value.tensorShardV1.empty())
    sink("tensor_shard_v1", value.tensorShardV1);
  if (!value.artifactCoordinate.empty())
    sink("artifact_coordinate", value.artifactCoordinate);
  if (!value.sourceTransformV1.empty())
    sink("source_transform_v1", value.sourceTransformV1);
  sink("merge_kind", value.mergeKind);
  sink("postprocess_identity", value.postprocessIdentity);
  sink("postprocess_output_name", value.postprocessOutputName);
  sink("postprocess_confidence_threshold", value.postprocessConfidenceThreshold);
  sink("postprocess_sort", value.postprocessSort);
  // Training role view. Omitted for every inference role so legacy bytes and
  // digests stay identical; bound by plan/spec digest when present.
  if (value.trainingBinding)
    sink("training_binding", *value.trainingBinding);
}

template<typename T>
NativeJson roleFieldJson(const T& value) { return NativeJson(value); }
NativeJson roleFieldJson(const std::vector<NativeAssemblyTensorContractV3>& value)
{ return jsonArray(value); }
NativeJson roleFieldJson(const NativeTrainingRoleBindingV1& value)
{ return nativeParseJson(value.canonicalJson()); }

NativeJson jsonValue(const NativeSelectionRoleV3& value)
{
  ++detail::fixedAssignmentWork().roleEncodes;
  auto result = NativeJson::object();
  visitRoleFields(value, [&](const char* key, const auto& field) {
    result[key] = roleFieldJson(field);
  });
  result["resource_envelope"] = NativeJson::object();
  if (value.maxSourceBytes || value.maxAssembledBytes || value.maxNodes) {
    result["resource_envelope"] = {{"maxSourceBytes", value.maxSourceBytes},
      {"maxAssembledBytes", value.maxAssembledBytes}, {"maxNodes", value.maxNodes}};
  }
  return result;
}

template<typename T>
bool roleFieldMatches(const NativeJson& json, const T& value)
{
  const NativeJson expected(value);
  if (json.is_number_float() != expected.is_number_float()) return false;
  // JSON signed/unsigned equality alone can alias a negative integer to a
  // large unsigned value, although their canonical wire spellings differ.
  if (json.is_number_integer() && expected.is_number_integer() &&
      json.is_number_unsigned() != expected.is_number_unsigned()) {
    const auto& signedValue = json.is_number_unsigned() ? expected : json;
    if (signedValue.template get<std::int64_t>() < 0) return false;
  }
  if (json.is_number_float() &&
      std::signbit(json.template get<double>()) != std::signbit(expected.template get<double>()))
    return false;
  return json == expected;
}

bool roleFieldMatches(const NativeJson& json, const NativeAssemblyTensorContractV3& value)
{
  if (!json.is_object() || json.size() != 3 || !json.contains("name") ||
      !json.contains("dtype") || !json.contains("shape") ||
      !roleFieldMatches(json.at("name"), value.name) ||
      !roleFieldMatches(json.at("dtype"), value.dtype)) return false;
  const auto& shape = json.at("shape");
  if (!shape.is_array() || shape.size() != value.shape.size()) return false;
  for (std::size_t i = 0; i < value.shape.size(); ++i)
    if (!std::visit([&](const auto& item) { return roleFieldMatches(shape[i], item); }, value.shape[i]))
      return false;
  return true;
}

template<typename T>
bool roleFieldMatches(const NativeJson& json, const std::vector<T>& value)
{
  if (!json.is_array() || json.size() != value.size()) return false;
  for (std::size_t i = 0; i < value.size(); ++i)
    if (!roleFieldMatches(json[i], value[i])) return false;
  return true;
}

bool roleFieldMatches(const NativeJson& json, const NativeTrainingRoleBindingV1& value)
{
  try {
    return json.is_object() &&
      nativeCanonicalJson(json) == value.canonicalJson();
  }
  catch (const std::exception&) {
    return false;
  }
}

bool assemblyJsonMatches(const NativeSelectionRoleV3& role, const NativeJson& value)
{
  // Preserve the canonical scalar renderer's finite/rounding failure
  // behavior, while avoiding a complete role object or wire encoding.
  (void)nativeCanonicalJson(NativeJson(role.postprocessConfidenceThreshold));
  if (!value.is_object()) return false;
  bool matches = true;
  std::size_t fields = 1; // resource_envelope
  visitRoleFields(role, [&](const char* key, const auto& field) {
    ++fields;
    const auto found = value.find(key);
    matches = matches && found != value.end() && roleFieldMatches(*found, field);
  });
  const auto envelope = value.find("resource_envelope");
  if (!matches || value.size() != fields || envelope == value.end() || !envelope->is_object())
    return false;
  if (!role.maxSourceBytes && !role.maxAssembledBytes && !role.maxNodes) return envelope->empty();
  return envelope->size() == 3 && envelope->contains("maxSourceBytes") &&
    envelope->contains("maxAssembledBytes") && envelope->contains("maxNodes") &&
    roleFieldMatches(envelope->at("maxSourceBytes"), role.maxSourceBytes) &&
    roleFieldMatches(envelope->at("maxAssembledBytes"), role.maxAssembledBytes) &&
    roleFieldMatches(envelope->at("maxNodes"), role.maxNodes);
}

NativeJson jsonValue(const NativeExecutionRoleV3& value)
{
  auto result = NativeJson::object();
  result["role_id"] = value.roleId;
  result["stage_id"] = value.stageId;
  result["rank"] = value.rank;
  result["layer_begin"] = value.layerBegin;
  result["layer_end"] = value.layerEnd;
  result["backend"] = value.backend;
  result["adapter_id"] = value.adapterId;
  result["adapter_version"] = value.adapterVersion;
  return result;
}

/** The one two-field shape shared by every manifest geometry serializer.
 *
 * A discovered geometry seals only an upper bound, so it uses the explicit
 * `max_source_segments` spelling. Fixed geometry keeps the historical
 * `source_segments` bytes unchanged.
 */
NativeJson tensorSegmentManifestJson(const TensorSegmentManifestGeometry& geometry)
{
  auto result = NativeJson::object();
  result[geometry.discoverSourceSegments ? "max_source_segments" : "source_segments"] =
    geometry.sourceSegments;
  result["segment_payload_bytes"] = geometry.segmentPayloadBytes;
  if (!geometry.discoverSourceSegments && geometry.memberBytes)
    result["member_bytes"] = geometry.memberBytes;
  return result;
}

// Keep identity fields in canonical key order so the digest can consume them
// directly. Full Selection JSON and serial projections share this field list.
template<typename Emit>
void
visitTensorIdentity(const NativeTensorEndpointV3& value, bool includeNamingBinding, Emit emit)
{
  emit("attempt", value.attempt);
  emit("bundle_tensor_names", value.bundleTensorNames);
  emit("consumer_roles", value.consumerRoles);
  if (value.continuationSegmentManifest)
    emit("continuation_segment_manifest_v1",
         tensorSegmentManifestJson(*value.continuationSegmentManifest));
  emit("group_epoch", value.groupEpoch);
  emit("group_id", value.groupId);
  emit("hard_deadline_ms", value.hardDeadlineMs);
  if (value.inlineFirstSegment)
    emit("inline_first_segment", true);
  emit("layout_digest", value.layoutDigest);
  emit("manifest_digest", value.manifestDigest);
  emit("microbatch", value.microbatch);
  if (includeNamingBinding && !value.namingCapabilityDigest.empty())
    emit("naming_capability_digest", value.namingCapabilityDigest);
  if (!value.namingStepId.empty()) {
    emit("naming_layer_begin", value.namingLayerBegin);
    emit("naming_layer_end", value.namingLayerEnd);
  }
  emit("naming_operation_stride", value.namingOperationStride);
  if (!value.namingStepId.empty()) {
    emit("naming_port_id", value.namingPortId);
    emit("naming_step_id", value.namingStepId);
  }
  emit("no_progress_deadline_ms", value.noProgressDeadlineMs);
  emit("operation", value.operation);
  emit("plan_digest", value.planDigest);
  if (value.prefetchBundleBytes != 0 || value.prefetchSegmentBytes != 0) {
    emit("prefetch_bundle_bytes", value.prefetchBundleBytes);
    emit("prefetch_segment_bytes", value.prefetchSegmentBytes);
  }
  if (value.prefillTailSegmentManifest)
    emit("prefill_tail_segment_manifest_v1",
         tensorSegmentManifestJson(*value.prefillTailSegmentManifest));
  if (value.prefillTokenCount != 0)
    emit("prefill_token_count_v1", value.prefillTokenCount);
  emit("producer_namespace", value.producerNamespace);
  emit("producer_rank", value.producerRank);
  emit("producer_role", value.producerRole);
  if (includeNamingBinding && !value.publicRequestId.empty())
    emit("public_request_id", value.publicRequestId);
  emit("request_id", value.requestId);
  emit("requester", value.requester);
  emit("round", value.round);
  emit("security_profile", value.securityProfile);
  emit("segment_count", value.segmentCount);
  if (value.segmentManifest)
    emit("segment_manifest_v1", tensorSegmentManifestJson(*value.segmentManifest));
  emit("source_kind", value.sourceKind);
  emit("target_layout_digest", value.targetLayoutDigest);
  emit("tensor_digest", value.tensorDigest);
  emit("tensor_id", value.tensorId);
}

NativeJson
tensorIdentityJson(const NativeTensorEndpointV3& value, bool includeNamingBinding)
{
  auto result = NativeJson::object();
  visitTensorIdentity(value, includeNamingBinding, [&](const char* key, auto&& field) {
    result[key] = std::forward<decltype(field)>(field);
  });
  return result;
}

NativeJson jsonValue(const NativeTensorEndpointV3& value, bool includeNamingBinding)
{
  auto result = tensorIdentityJson(value, includeNamingBinding);
  // The local dependency key and recipient view differ between peers.
  // Neither participates in the shared endpoint identity.
  if (!value.dependencyId.empty()) result["dependency_id"] = value.dependencyId;
  result["consumer_role"] = value.consumerRole;
  result["endpoint_digest"] = value.endpointDigest;
  return result;
}

NativeJson jsonValue(const NativeReadinessPredicateV3& value)
{
  auto result = NativeJson::object();
  result["mode"] = value.mode;
  result["endpoint_digests"] = value.endpointDigests;
  result["quorum"] = value.quorum;
  return result;
}

void appendDataflowNamingBinding(NativeJson& result, const NativeRoleDataflowContractV3& value)
{
  const std::string* digest = nullptr;
  const std::string* publicRequestId = nullptr;
  for (const auto* endpoints : {&value.mayPublish, &value.mustFetch}) {
    for (const auto& endpoint : *endpoints) {
      if (publicRequestId && *publicRequestId != endpoint.publicRequestId)
        throw std::invalid_argument("role dataflow spans different public requests");
      publicRequestId = &endpoint.publicRequestId;
      if (endpoint.sourceKind != "ROLE") continue;
      if (digest && *digest != endpoint.namingCapabilityDigest)
        throw std::invalid_argument("role dataflow spans different naming capabilities");
      digest = &endpoint.namingCapabilityDigest;
    }
  }
  if (digest && !digest->empty()) result["naming_capability_digest"] = *digest;
  if (publicRequestId && !publicRequestId->empty()) result["public_request_id"] = *publicRequestId;
}

NativeJson jsonValue(const NativeRoleDataflowContractV3& value)
{
  auto result = NativeJson::object();
  result["request_id"] = value.requestId;
  result["attempt"] = value.attempt;
  result["plan_digest"] = value.planDigest;
  result["role"] = value.role;
  const auto endpointArray = [](const auto& endpoints) {
    auto result = NativeJson::array();
    for (const auto& endpoint : endpoints)
      result.push_back(jsonValue(endpoint, false));
    return result;
  };
  result["may_publish"] = endpointArray(value.mayPublish);
  result["must_fetch"] = endpointArray(value.mustFetch);
  appendDataflowNamingBinding(result, value);
  result["wait_for"] = jsonArray(value.waitFor);
  result["terminal_response_owner"] = value.terminalResponseOwner;
  result["dataflow_digest"] = value.dataflowDigest;
  if (value.endpointRange) {
    result["endpoint_range"] = {{"epoch_count", value.endpointRange->epochCount},
                                {"operation_stride", value.endpointRange->operationStride}};
  }
  return result;
}

NativeJson jsonValue(const NativeDeviceBindingV3& value)
{
  auto result = NativeJson::object();
  result["mode"] = value.mode;
  result["provider"] = value.provider;
  result["role"] = value.role;
  result["offer_digest"] = value.offerDigest;
  result["topology_profile_digest"] = value.topologyProfileDigest;
  result["resource_snapshot_digest"] = value.resourceSnapshotDigest;
  result["resource_sequence"] = value.resourceSequence;
  result["offer_scoped_device_handle"] = value.offerScopedDeviceHandle;
  result["sharing_policy"] = value.sharingPolicy;
  return result;
}

NativeJson jsonValue(const NativeGenerationExecutionContractV1& value)
{
  auto result = NativeJson::object();
  result["mode"] = value.mode;
  result["max_generated_tokens"] = value.maxGeneratedTokens;
  result["token_input_name"] = value.tokenInputName;
  result["state_input_names"] = value.stateInputNames;
  result["state_output_names"] = value.stateOutputNames;
  if (!value.stateSuccessorMap.empty())
    result["state_successor_map"] = value.stateSuccessorMap;
  if (!value.positionInputPolicy.empty())
    result["position_input_policy"] = value.positionInputPolicy;
  if (!value.attentionMaskInputName.empty())
    result["attention_mask_input_name"] = value.attentionMaskInputName;
  if (!value.positionIdsInputName.empty())
    result["position_ids_input_name"] = value.positionIdsInputName;
  if (!value.cachePositionInputName.empty())
    result["cache_position_input_name"] = value.cachePositionInputName;
  result["eos_token_ids"] = value.eosTokenIds;
  result["sampling_digest"] = value.samplingDigest;
  result["tokenizer_digest"] = value.tokenizerDigest;
  result["sampling_mode"] = value.samplingMode;
  result["sampling_temperature"] = value.samplingTemperature;
  result["sampling_top_k"] = value.samplingTopK;
  result["sampling_top_p"] = value.samplingTopP;
  result["sampling_repetition_penalty"] = value.samplingRepetitionPenalty;
  result["sampling_seed"] = value.samplingSeed;
  result["stop_strings"] = value.stopStrings;
  result["generation_id"] = value.generationId;
  result["committed_prefix_token_ids"] = value.committedPrefixTokenIds;
  result["streaming_operation_stride"] = value.streamingOperationStride;
  if (value.generationId.empty()) result.erase("generation_id");
  return result;
}

NativeJson jsonValue(const RedistributionSpec& value)
{
  auto result = NativeJson::object();
  result["producerRanks"] = value.producerRanks;
  result["consumerRanks"] = value.consumerRanks;
  result["tensor"] = value.tensor;
  result["operation"] = value.operation;
  result["epoch"] = value.epoch;
  result["integrityDigest"] = value.integrityDigest;
  result["sourceLayoutDigest"] = value.sourceLayoutDigest;
  result["targetLayoutDigest"] = value.targetLayoutDigest;
  result["axis"] = value.axis;
  result["temporaryMemoryBytes"] = value.temporaryMemoryBytes;
  result["completeOutput"] = value.completeOutput;
  return result;
}

NativeJson jsonValue(const NativeDependencySpec& value)
{
  auto result = NativeJson::object();
  result["tensors"] = value.tensors;
  result["producers"] = value.producers;
  result["consumers"] = value.consumers;
  result["key_scope"] = value.keyScope;
  result["topic_prefix"] = value.topicPrefix;
  result["object_name_template"] = value.objectNameTemplate;
  result["expected_segments"] = value.expectedSegments;
  result["expected_bytes"] = value.expectedBytes;
  result["operationKind"] = value.operationKind;
  result["collectiveOperationIndex"] = value.collectiveOperationIndex;
  result["collectiveProducerRank"] = value.collectiveProducerRank;
  result["collectiveSourceLayoutDigest"] = value.collectiveSourceLayoutDigest;
  result["collectiveTargetLayoutDigest"] = value.collectiveTargetLayoutDigest;
  result["collectiveTensorDigest"] = value.collectiveTensorDigest;
  result["redistributions"] = jsonArray(value.redistributions);
  result["transportProfile"] = value.useNdnsfDataV1 ? "NDNSF_DATA_V1" : "COLLAB_LARGE_V1";
  // Step binding is emitted only when sealed; legacy pipeline dependencies keep
  // their original byte-identical object so old wire round-trips do not change.
  if (!value.dependencyId.empty()) result["dependency_id"] = value.dependencyId;
  if (!value.producerStepId.empty() || !value.producerSlotId.empty() ||
      !value.consumerStepId.empty() || !value.consumerSlotId.empty()) {
    result["producer_step_id"] = value.producerStepId;
    result["producer_slot_id"] = value.producerSlotId;
    result["consumer_step_id"] = value.consumerStepId;
    result["consumer_slot_id"] = value.consumerSlotId;
  }
  return result;
}

NativeJson jsonValue(const ConversationStateReferenceV1& value)
{
  auto result = NativeJson::object();
  result["conversation_id"] = value.conversationId;
  result["context_epoch"] = value.contextEpoch;
  result["service_name"] = value.serviceName;
  result["plan_role_map_digest"] = value.planRoleMapDigest;
  result["checkpoint_digest"] = value.checkpointDigest;
  result["role_name"] = value.roleName;
  result["role_receipt_digest"] = value.roleReceiptDigest;
  result["expires_at_ms"] = value.expiresAtMs;
  result["schema"] = "ndnsf-di-conversation-state-reference-v1";
  result["version"] = 1;
  return result;
}

NativeJson jsonValue(const ConversationTurnBindingV1& value)
{
  auto result = NativeJson::object();
  result["conversation_id"] = value.conversationId;
  result["parent_context_epoch"] = value.parentContextEpoch;
  result["successor_context_epoch"] = value.successorContextEpoch;
  result["service_name"] = value.serviceName;
  result["plan_role_map_digest"] = value.planRoleMapDigest;
  result["request_contract_digest"] = value.requestContractDigest;
  result["retention_deadline_ms"] = value.retentionDeadlineMs;
  result["parent_checkpoint_digest"] = value.parentCheckpointDigest;
  result["schema"] = "ndnsf-di-conversation-turn-binding-v1";
  result["version"] = 1;
  return result;
}

} // namespace

NativeJson nativeAssemblyJson(const NativeSelectionRoleV3& role) { return jsonValue(role); }
bool nativeAssemblyJsonMatches(const NativeSelectionRoleV3& role, const NativeJson& value)
{ return assemblyJsonMatches(role, value); }
NativeJson nativeDependenciesJson(const std::vector<NativeDependencySpec>& values) { return jsonArray(values); }
NativeJson nativeGenerationJson(const NativeGenerationExecutionContractV1& value) { return jsonValue(value); }
NativeJson nativeEndpointJson(const NativeTensorEndpointV3& value) { return jsonValue(value); }
NativeJson nativeDataflowJson(const NativeRoleDataflowContractV3& value) { return jsonValue(value); }
NativeJson nativeDeviceBindingJson(const NativeDeviceBindingV3& value) { return jsonValue(value); }


std::vector<std::string>
stringArrayFromJson(const boost::property_tree::ptree& node, const std::string& key)
{
  std::vector<std::string> values;
  const auto child = node.get_child_optional(key);
  if (!child) {
    return values;
  }
  for (const auto& item : child.get()) {
    values.push_back(item.second.get_value<std::string>());
  }
  return values;
}

namespace {

std::vector<std::uint64_t>
uintArrayFromJson(const boost::property_tree::ptree& node, const std::string& key)
{
  std::vector<std::uint64_t> values;
  const auto child = node.get_child_optional(key);
  if (!child) {
    return values;
  }
  for (const auto& item : *child) {
    values.push_back(item.second.get_value<std::uint64_t>());
  }
  return values;
}

std::vector<std::int64_t>
int64ArrayFromJson(const boost::property_tree::ptree& node, const std::string& key)
{
  std::vector<std::int64_t> values;
  const auto child = node.get_child_optional(key);
  if (!child) {
    return values;
  }
  for (const auto& item : *child) {
    values.push_back(item.second.get_value<std::int64_t>());
  }
  return values;
}

bool
validStateSuccessorMap(const std::string& encoded,
                        const std::vector<std::string>& stateInputs,
                        const std::vector<std::string>& stateOutputs)
{
  if (encoded.empty()) {
    return true;
  }
  std::set<std::string> inputs;
  std::set<std::string> outputs;
  std::size_t start = 0;
  while (start < encoded.size()) {
    const auto end = encoded.find(',', start);
    const auto item = encoded.substr(start, end == std::string::npos
      ? std::string::npos : end - start);
    const auto separator = item.find('=');
    if (separator == std::string::npos || separator == 0 ||
        separator + 1 >= item.size() || item.find('=', separator + 1) != std::string::npos ||
        !inputs.insert(item.substr(0, separator)).second ||
        !outputs.insert(item.substr(separator + 1)).second) {
      return false;
    }
    start = end == std::string::npos ? encoded.size() : end + 1;
  }
  return inputs.size() == stateInputs.size() && outputs.size() == stateOutputs.size() &&
    std::set<std::string>(stateInputs.begin(), stateInputs.end()) == inputs &&
    std::set<std::string>(stateOutputs.begin(), stateOutputs.end()) == outputs;
}

void
validateAssemblyTensorContract(const NativeAssemblyTensorContractV3& value)
{
  if (value.name.empty() || value.dtype.empty()) {
    throw std::invalid_argument("invalid V3 assembly tensor contract");
  }
}

std::vector<NativeAssemblyTensorContractV3>
assemblyTensorContractsFromJson(const boost::property_tree::ptree& node,
                                const std::string& key)
{
  std::vector<NativeAssemblyTensorContractV3> values;
  const auto child = node.get_child_optional(key);
  if (!child) {
    return values;
  }
  for (const auto& item : *child) {
    NativeAssemblyTensorContractV3 value;
    value.name = item.second.get<std::string>("name", "");
    value.dtype = item.second.get<std::string>("dtype", "");
    for (const auto& dimension : stringArrayFromJson(item.second, "shape")) {
      value.shape.emplace_back(dimension);
    }
    validateAssemblyTensorContract(value);
    values.push_back(std::move(value));
  }
  return values;
}

bool
sameAssemblyTensorContracts(
  const std::vector<NativeAssemblyTensorContractV3>& left,
  const std::vector<NativeAssemblyTensorContractV3>& right)
{
  if (left.size() != right.size()) {
    return false;
  }
  for (std::size_t index = 0; index < left.size(); ++index) {
    if (left[index].name != right[index].name ||
        left[index].dtype != right[index].dtype ||
        left[index].shape != right[index].shape) {
      return false;
    }
  }
  return true;
}

bool
isSha256Digest(const std::string& value)
{
  return value.size() == 71 && value.rfind("sha256:", 0) == 0 &&
         std::all_of(value.begin() + 7, value.end(), [] (unsigned char ch) {
           return std::isxdigit(ch) != 0;
         });
}

bool
isGenerationId(const std::string& value)
{
  return value.size() == 32 &&
         std::all_of(value.begin(), value.end(), [] (unsigned char ch) {
           return (ch >= '0' && ch <= '9') ||
                  (ch >= 'a' && ch <= 'f');
         });
}

bool
hasCompleteAdapterIdentity(const std::string& adapterId,
                           const std::string& adapterVersion)
{
  return adapterId.empty() == adapterVersion.empty();
}

bool
isCpuBackend(const std::string& backend)
{
  return backend == "cpu" ||
         (backend.size() > 4 &&
          backend.compare(backend.size() - 4, 4, "-cpu") == 0);
}

void
validateSelectionRoleFields(const NativeSelectionRoleV3& role,
                            double decodedConfidence, bool allowUnplacedDevice = false)
{
  const bool hasAssemblyIdentity =
    !role.modelManifestDigest.empty() || !role.artifactProfileDigest.empty() ||
    !role.graphDigest.empty() || !role.canonicalInitializerDigest.empty() ||
    !role.adapterDescriptorDigest.empty() ||
    !role.assemblerDescriptorDigest.empty() || !role.backendAbi.empty();
  const bool completeAssemblyIdentity =
    isSha256Digest(role.modelManifestDigest) &&
    isSha256Digest(role.artifactProfileDigest) &&
    isSha256Digest(role.graphDigest) &&
    isSha256Digest(role.canonicalInitializerDigest) &&
    isSha256Digest(role.adapterDescriptorDigest) &&
    isSha256Digest(role.assemblerDescriptorDigest) && !role.backendAbi.empty();
  const bool orderedUniqueNodes = std::adjacent_find(role.nodeIndices.begin(), role.nodeIndices.end(),
    [](std::uint64_t left, std::uint64_t right) { return left >= right; }) == role.nodeIndices.end();
  const bool completeAssemblyRecipe =
    !role.nodeIndices.empty() && orderedUniqueNodes &&
    !role.expectedInputs.empty() && !role.expectedOutputs.empty() &&
    !role.precision.empty() && !role.quantization.empty() &&
    !role.layout.empty() && !role.padding.empty() &&
    role.maxSourceBytes > 0 && role.maxAssembledBytes > 0 && role.maxNodes > 0;
  const bool componentSet = role.roleKind == "COMPONENT_SET";
  const bool hasPostprocessMetadata =
    !role.mergeKind.empty() || !role.postprocessIdentity.empty() ||
    !role.postprocessOutputName.empty() || decodedConfidence != 0.0 ||
    !role.postprocessSort.empty();
  const bool validNativePostprocess =
    role.mergeKind == "NATIVE_POSTPROCESS" && componentSet &&
    !role.postprocessIdentity.empty() && !role.postprocessOutputName.empty() &&
    role.postprocessSort == "confidence-desc,class-asc,xyxy-asc" &&
    std::isfinite(decodedConfidence) &&
    decodedConfidence >= 0.0 &&
    decodedConfidence <= 1.0;
  const bool validMergeKind = role.mergeKind.empty() ||
    role.mergeKind == "ONNX_MERGE_GRAPH" || validNativePostprocess;
  const bool validRoleCover = componentSet
    ? (role.layerBegin == 0 && role.layerEnd == 0 && !role.nodeIndices.empty())
    : role.layerEnd > role.layerBegin;
  if (role.role.empty() || role.selectedRole.empty() ||
      !validRoleCover || role.backend.empty() ||
      (isCpuBackend(role.backend) && !role.deviceSet.empty()) ||
      (!isCpuBackend(role.backend) && role.deviceSet.size() != 1 &&
       !(allowUnplacedDevice && role.deviceSet.empty())) ||
      !isSha256Digest(role.artifactDigest) ||
      !isSha256Digest(role.recipeDigest) ||
      (role.roleKind != "PIPELINE_RANGE" &&
       role.roleKind != "TENSOR_RANK" &&
       role.roleKind != "HYBRID_RANK" &&
       role.roleKind != "COMPONENT_SET") ||
      !hasCompleteAdapterIdentity(role.adapterId, role.adapterVersion) ||
      role.protectionEpoch.empty() || !validMergeKind ||
      (!role.mergeKind.empty() && !validNativePostprocess &&
       role.mergeKind != "ONNX_MERGE_GRAPH") ||
      (role.mergeKind.empty() && hasPostprocessMetadata)) {
    throw std::invalid_argument(
      "V3 Selection projection contains an incomplete local role");
  }
  const bool completeNativeIdentity = isSha256Digest(role.modelManifestDigest) &&
    isSha256Digest(role.artifactProfileDigest) && isSha256Digest(role.graphDigest) &&
    isSha256Digest(role.adapterDescriptorDigest);
  const bool ggufFolder = isGgufFolderBackend(role.backend);
  const bool ggufChat = role.backend == GGUF_CHAT_CPU_BACKEND;
  const bool ggufStrata = role.backend == GGUF_STRATA_CUDA_BACKEND;
  const bool ggufBackend = ggufFolder || ggufChat || role.backend == "deepseek-v41-gguf-cpu" ||
                           role.backend == "deepseek-v41-gguf-cuda";
  const auto matchesChatPort = [] (const auto& ports, const auto& name, const auto& dimension) {
    return ports.size() == 1 && ports.front().name == name && ports.front().dtype == "uint8" &&
      ports.front().shape.size() == 1 &&
      ports.front().shape.front() == std::variant<std::int64_t, std::string>(std::string(dimension));
  };
  if (ggufBackend || !role.ggufMaterialIndexDigest.empty()) {
    if (!isSha256Digest(role.ggufMaterialIndexDigest) || !completeNativeIdentity ||
        role.adapterId != (ggufChat ? GGUF_CHAT_ADAPTER :
                          (ggufFolder ? GGUF_FOLDER_ADAPTER : "deepseek-v41")) ||
        role.roleKind != "PIPELINE_RANGE" ||
        (ggufChat && (role.backendAbi != GGUF_CHAT_ABI || role.layerBegin != 0 ||
                     !matchesChatPort(role.expectedInputs, "chat_request", "request_bytes") ||
                     !matchesChatPort(role.expectedOutputs, "chat_response", "response_bytes"))) ||
        (ggufStrata && role.backendAbi != GGUF_STRATA_RANGE_ABI &&
         (role.backendAbi != GGUF_STRATA_WHOLE_ABI || role.layerBegin != 0)) ||
        (ggufFolder && !ggufStrata && role.backendAbi != GGUF_FOLDER_RANGE_ABI &&
         (role.backendAbi != GGUF_FOLDER_WHOLE_ABI || role.layerBegin != 0)) ||
        role.rank != 0 || role.tensorParallelDegree != 0 || role.tensorParallelRank != 0 ||
        !ggufBackend ||
        role.backendAbi.empty() || role.expectedInputs.empty() || role.expectedOutputs.empty() ||
        role.maxSourceBytes == 0 || role.maxAssembledBytes != 0 || role.maxNodes != 0 ||
        !role.nodeIndices.empty() || !role.canonicalInitializerDigest.empty() ||
        !role.assemblerDescriptorDigest.empty() || !role.customOpDomains.empty() ||
        !role.sourceTransformV1.empty() || !role.tensorShardV1.empty() ||
        !role.automaticContractDigest.empty() || !role.artifactCoordinate.empty() ||
        !role.mergeKind.empty()) {
      throw std::invalid_argument("DI_GGUF_PIPELINE_SELECTION_CONTRACT");
    }
    return;
  }
  if (!role.automaticContractDigest.empty() &&
      (!isSha256Digest(role.automaticContractDigest) || validNativePostprocess ||
       !completeAssemblyIdentity || !completeAssemblyRecipe))
    throw std::invalid_argument("automatic role has an incomplete ONNX contract identity");
  if (validNativePostprocess &&
      (!isCpuBackend(role.backend) || role.expectedInputs.empty() ||
       role.expectedOutputs.size() != 1 ||
       role.expectedOutputs.front().name != role.postprocessOutputName ||
       role.expectedOutputs.front().dtype != "float32"))
    throw std::invalid_argument("V3 native postprocess role has invalid CPU or tensor contracts");
  if (!role.artifactCoordinate.empty()) {
    if (validNativePostprocess || role.artifactCoordinate.size() > 512)
      throw std::invalid_argument("invalid assembled artifact coordinate");
    const ndn::Name coordinate(role.artifactCoordinate);
    if (coordinate.size() < 6 || coordinate.toUri(ndn::name::UriFormat::ALTERNATE) !=
        role.artifactCoordinate || coordinate[-4] != ndn::name::Component("entry") ||
        coordinate[-3] != ndn::name::Component("region") ||
        coordinate[-2] != ndn::name::Component("profile") ||
        std::any_of(coordinate.begin(), coordinate.end(), [](const auto& component) {
          return component.type() != ndn::tlv::GenericNameComponent || component.value_size() == 0;
        }))
      throw std::invalid_argument("invalid assembled artifact coordinate");
  }
  if (hasAssemblyIdentity && (validNativePostprocess ? !completeNativeIdentity :
      (!completeAssemblyIdentity || !completeAssemblyRecipe))) {
    throw std::invalid_argument(
      "V3 Selection projection contains an incomplete assembly identity");
  }
  if (role.trainingBinding) {
    const auto& binding = *role.trainingBinding;
    binding.validate();
    if (!role.automaticContractDigest.empty() || validNativePostprocess ||
        !role.mergeKind.empty() || !role.tensorShardV1.empty() ||
        !role.sourceTransformV1.empty() || !role.ggufMaterialIndexDigest.empty() ||
        role.rank != 0 || role.tensorParallelDegree != 0 || role.tensorParallelRank != 0 ||
        role.role != "trainer-" + std::to_string(binding.roleIndex))
      throw std::invalid_argument("training role carries a conflicting inference contract");
  }
}

NativeTrainingRoleBindingV1
trainingBindingFromLegacyTree(const boost::property_tree::ptree& node)
{
  // PropertyTree cannot retain scalar JSON types. Rebuild the exact typed
  // value from the fixed binding schema and then require canonical bytes.
  std::set<std::string> keys{"schema", "program_digest", "layout_digest",
    "initializer_digest", "frozen_base_digest", "training_source_digest",
    "training_graph_digest", "spec_digest", "plan_digest", "role_index",
    "replicas", "mode", "accumulation", "optimizer", "checkpoint_every", "shards",
    "geometry", "training_host_bytes", "training_staging_bytes"};
  if (node.get_child_optional("restore_bytes"))
    keys.insert("restore_bytes");
  if (node.get_child_optional("hierarchical"))
    keys.insert("hierarchical");
  if (node.size() != keys.size())
    throw std::invalid_argument("training role binding field cover is invalid");
  // `shards` and `geometry` are the only structured members; every other field
  // must be a scalar leaf so a nested value cannot smuggle extra identity.
  const std::set<std::string> structured{"shards", "geometry"};
  for (const auto& item : node) {
    if (keys.count(item.first) == 0 ||
        (structured.count(item.first) == 0 && !item.second.empty()))
      throw std::invalid_argument("training role binding carries an unknown or nested field");
  }
  const auto child = [&node] (const char* key) -> const boost::property_tree::ptree& {
    const auto found = node.get_child_optional(key);
    if (!found)
      throw std::invalid_argument("training role binding omits a field");
    return *found;
  };
  const auto text = [&child] (const char* key) -> std::string {
    return child(key).get_value<std::string>();
  };
  const auto number = [&child] (const char* key) -> std::uint64_t {
    const auto& value = child(key).get_value<std::string>();
    std::size_t consumed = 0;
    if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos)
      throw std::invalid_argument("training role binding integer is not canonical");
    const auto parsed = std::stoull(value, &consumed);
    if (consumed != value.size())
      throw std::invalid_argument("training role binding integer is not canonical");
    return parsed;
  };
  auto shards = NativeJson::array();
  const auto& shardNode = child("shards");
  if (shardNode.empty())
    throw std::invalid_argument("training role binding shards are missing");
  for (const auto& entry : shardNode) {
    // A canonical shard row is a JSON array element: PropertyTree keeps its key
    // empty, and the row itself must carry exactly the three scalar identities.
    if (!entry.first.empty() || entry.second.size() != 3)
      throw std::invalid_argument("training role binding shard entry is invalid");
    for (const auto& field : entry.second)
      if (!field.second.empty())
        throw std::invalid_argument("training role binding shard entry is invalid");
    shards.push_back(NativeJson{{"id", entry.second.get<std::string>("id")},
      {"version", entry.second.get<std::string>("version")},
      {"digest", entry.second.get<std::string>("digest")}});
  }
  const auto& geometryNode = child("geometry");
  if (geometryNode.size() != 4)
    throw std::invalid_argument("training role binding geometry is invalid");
  for (const auto& field : geometryNode)
    if (!field.second.empty())
      throw std::invalid_argument("training role binding geometry is invalid");
  const auto geometryNumber = [&geometryNode] (const char* key) -> std::uint64_t {
    // ptree::empty() reports "no children", so a scalar leaf is empty by
    // definition. Nested geometry members are already refused above; here the
    // member only has to exist and carry a canonical unsigned integer.
    const auto found = geometryNode.get_child_optional(key);
    if (!found)
      throw std::invalid_argument("training role binding geometry is incomplete");
    const auto value = found->get_value<std::string>();
    if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos)
      throw std::invalid_argument("training role binding geometry integer is not canonical");
    return std::stoull(value);
  };
  auto value = NativeJson{{"schema", text("schema")},
    {"program_digest", text("program_digest")}, {"layout_digest", text("layout_digest")},
    {"initializer_digest", text("initializer_digest")},
    {"frozen_base_digest", text("frozen_base_digest")},
    {"training_source_digest", text("training_source_digest")},
    {"training_graph_digest", text("training_graph_digest")},
    {"spec_digest", text("spec_digest")}, {"plan_digest", text("plan_digest")},
    {"role_index", number("role_index")}, {"replicas", number("replicas")},
    {"mode", text("mode")}, {"accumulation", number("accumulation")},
    {"optimizer", text("optimizer")}, {"checkpoint_every", number("checkpoint_every")},
    {"shards", std::move(shards)},
    {"geometry", NativeJson{{"parameter_count", geometryNumber("parameter_count")},
      {"sample_capacity", geometryNumber("sample_capacity")},
      {"feature_width", geometryNumber("feature_width")},
      {"label_width", geometryNumber("label_width")}}},
    {"training_host_bytes", number("training_host_bytes")},
    {"training_staging_bytes", number("training_staging_bytes")}};
  if (keys.count("restore_bytes"))
    value["restore_bytes"] = number("restore_bytes");
  if (keys.count("hierarchical")) {
    if (text("hierarchical") != "true")
      throw std::invalid_argument("invalid training hierarchy flag");
    value["hierarchical"] = true;
  }
  return NativeTrainingRoleBindingV1::fromCanonicalJson(nativeCanonicalJson(value));
}

NativeSelectionRoleV3
selectionRoleFromV3Json(const boost::property_tree::ptree& node,
                        const std::string& selectedRole)
{
  NativeSelectionRoleV3 role;
  role.role = node.get<std::string>("role", "");
  role.selectedRole = selectedRole;
  role.rank = node.get<std::uint64_t>("rank", 0);
  role.layerBegin = node.get<std::uint64_t>("layer_begin", 0);
  role.layerEnd = node.get<std::uint64_t>("layer_end", 0);
  role.backend = node.get<std::string>("backend", "");
  role.deviceSet = stringArrayFromJson(node, "device_set");
  role.requiredDeviceMemoryMb =
    node.get<std::uint64_t>("required_device_memory_mb", 0);
  role.nicBytesPerSecond = node.get<std::uint64_t>("nic_bytes_per_second", 0);
  role.artifactDigest = node.get<std::string>("artifact_digest", "");
  role.recipeDigest = node.get<std::string>("recipe_digest", "");
  role.automaticContractDigest = node.get<std::string>("automatic_contract_digest", "");
  role.roleKind = node.get<std::string>("role_kind", "");
  role.adapterId = node.get<std::string>("adapter_id", "");
  role.adapterVersion = node.get<std::string>("adapter_version", "");
  role.modelManifestDigest = node.get<std::string>("model_manifest_digest", "");
  role.artifactProfileDigest = node.get<std::string>("artifact_profile_digest", "");
  role.graphDigest = node.get<std::string>("graph_digest", "");
  role.canonicalInitializerDigest = node.get<std::string>(
    "canonical_initializer_digest", "");
  if (const auto digest = node.get_optional<std::string>("gguf_material_index_digest")) {
    if (!isSha256Digest(*digest))
      throw std::invalid_argument("DI_GGUF_PIPELINE_SELECTION_CONTRACT");
    role.ggufMaterialIndexDigest = *digest;
  }
  role.adapterDescriptorDigest = node.get<std::string>(
    "adapter_descriptor_digest", "");
  role.assemblerDescriptorDigest = node.get<std::string>(
    "assembler_descriptor_digest", "");
  role.backendAbi = node.get<std::string>("backend_abi", "");
  role.customOpDomains = stringArrayFromJson(node, "custom_op_domains");
  if (!validCustomOpDomains(role.customOpDomains))
    throw std::invalid_argument("V3 Selection role has an invalid custom op domain");
  role.nodeIndices = uintArrayFromJson(node, "node_indices");
  role.expectedInputs = assemblyTensorContractsFromJson(node, "expected_inputs");
  role.expectedOutputs = assemblyTensorContractsFromJson(node, "expected_outputs");
  role.precision = node.get<std::string>("precision", "");
  role.quantization = node.get<std::string>("quantization", "");
  role.layout = node.get<std::string>("layout", "");
  role.padding = node.get<std::string>("padding", "");
  role.protectionEpoch = node.get<std::string>(
    "protection_epoch", "plaintext-v1");
  role.tensorParallelDegree = node.get<std::uint64_t>("tensor_parallel_degree", 0);
  role.tensorParallelRank = node.get<std::uint64_t>("tensor_parallel_rank", 0);
  role.tensorShardV1 = node.get<std::string>("tensor_shard_v1", "");
  role.artifactCoordinate = node.get<std::string>("artifact_coordinate", "");
  role.sourceTransformV1 = node.get<std::string>("source_transform_v1", "");
  role.mergeKind = node.get<std::string>("merge_kind", "");
  role.postprocessIdentity = node.get<std::string>(
    "postprocess_identity", "");
  role.postprocessOutputName = node.get<std::string>(
    "postprocess_output_name", "");
  role.postprocessConfidenceThreshold = node.get<double>(
    "postprocess_confidence_threshold", 0.0);
  role.postprocessSort = node.get<std::string>("postprocess_sort", "");
  if (const auto envelope = node.get_child_optional("resource_envelope")) {
    role.maxSourceBytes = envelope->get<std::uint64_t>("maxSourceBytes", 0);
    role.maxAssembledBytes = envelope->get<std::uint64_t>("maxAssembledBytes", 0);
    role.maxNodes = envelope->get<std::uint64_t>("maxNodes", 0);
  }
  if (const auto binding = node.get_child_optional("training_binding"))
    role.trainingBinding = trainingBindingFromLegacyTree(*binding);
  validateSelectionRoleFields(role, role.postprocessConfidenceThreshold);
  return role;
}

bool
sameAssembly(const NativeSelectionRoleV3& left,
             const NativeSelectionRoleV3& right, bool compareManifest = true, bool compareRecipe = true)
{
  return left.role == right.role && left.selectedRole == right.selectedRole &&
         left.rank == right.rank && left.layerBegin == right.layerBegin &&
         left.layerEnd == right.layerEnd && left.backend == right.backend &&
         left.deviceSet == right.deviceSet &&
         left.protectionEpoch == right.protectionEpoch &&
         left.requiredDeviceMemoryMb == right.requiredDeviceMemoryMb &&
         left.nicBytesPerSecond == right.nicBytesPerSecond &&
         left.artifactDigest == right.artifactDigest &&
         left.tensorParallelDegree == right.tensorParallelDegree &&
         left.tensorParallelRank == right.tensorParallelRank &&
         left.tensorShardV1 == right.tensorShardV1 &&
         left.artifactCoordinate == right.artifactCoordinate &&
         left.sourceTransformV1 == right.sourceTransformV1 &&
         left.automaticContractDigest == right.automaticContractDigest &&
          (!compareRecipe || left.recipeDigest == right.recipeDigest) &&
         left.roleKind == right.roleKind && left.adapterId == right.adapterId &&
         left.adapterVersion == right.adapterVersion &&
          (!compareManifest || left.modelManifestDigest == right.modelManifestDigest) &&
         left.artifactProfileDigest == right.artifactProfileDigest &&
         left.graphDigest == right.graphDigest &&
         left.canonicalInitializerDigest == right.canonicalInitializerDigest &&
         left.ggufMaterialIndexDigest == right.ggufMaterialIndexDigest &&
         left.adapterDescriptorDigest == right.adapterDescriptorDigest &&
         left.assemblerDescriptorDigest == right.assemblerDescriptorDigest &&
         left.backendAbi == right.backendAbi &&
         left.customOpDomains == right.customOpDomains &&
         left.nodeIndices == right.nodeIndices &&
         sameAssemblyTensorContracts(left.expectedInputs, right.expectedInputs) &&
         sameAssemblyTensorContracts(left.expectedOutputs, right.expectedOutputs) &&
         left.precision == right.precision &&
         left.quantization == right.quantization && left.layout == right.layout &&
         left.padding == right.padding &&
         left.mergeKind == right.mergeKind &&
         left.postprocessIdentity == right.postprocessIdentity &&
          left.postprocessOutputName == right.postprocessOutputName &&
          std::isfinite(left.postprocessConfidenceThreshold) &&
          std::isfinite(right.postprocessConfidenceThreshold) &&
          left.postprocessConfidenceThreshold == right.postprocessConfidenceThreshold &&
          std::signbit(left.postprocessConfidenceThreshold) ==
            std::signbit(right.postprocessConfidenceThreshold) &&
         left.postprocessSort == right.postprocessSort &&
         left.maxSourceBytes == right.maxSourceBytes &&
         left.maxAssembledBytes == right.maxAssembledBytes &&
         left.maxNodes == right.maxNodes &&
         left.trainingBinding.has_value() == right.trainingBinding.has_value() &&
         (!left.trainingBinding ||
          left.trainingBinding->canonicalJson() == right.trainingBinding->canonicalJson());
}

NativeExecutionRoleV3
executionRoleFromV3Json(const boost::property_tree::ptree& node)
{
  NativeExecutionRoleV3 role;
  role.roleId = node.get<std::string>("role_id", "");
  role.stageId = node.get<std::string>("stage_id", "");
  role.rank = node.get<std::uint64_t>("rank", 0);
  role.layerBegin = node.get<std::uint64_t>("layer_begin", 0);
  role.layerEnd = node.get<std::uint64_t>("layer_end", 0);
  role.backend = node.get<std::string>("backend", "");
  role.adapterId = node.get<std::string>("adapter_id", "");
  role.adapterVersion = node.get<std::string>("adapter_version", "");
  // COMPONENT_SET roles deliberately carry no layer interval.  The selected
  // role/assembly parser below validates the role kind and exact node cover;
  // this execution-role object must therefore accept the same canonical 0..0
  // representation as the Python V3 sealer.
  const bool componentSet = role.layerBegin == 0 && role.layerEnd == 0;
  if (role.roleId.empty() || role.stageId.empty() ||
      (!componentSet && role.layerEnd <= role.layerBegin) ||
      role.backend.empty() ||
      !hasCompleteAdapterIdentity(role.adapterId, role.adapterVersion)) {
    throw std::invalid_argument("invalid V3 execution role");
  }
  return role;
}

TensorSegmentManifestGeometry
makeSegmentManifestGeometry(uint64_t sourceSegments, uint64_t segmentPayloadBytes,
                            bool discoverSourceSegments = false, uint64_t memberBytes = 0)
{
  using ndn_service_framework::SegmentManifestVerifier;
  // The upper bound in discovery mode is still a signed packet count, so the
  // same minimum, ceiling and chunk-byte checks apply.
  if (sourceSegments < (memberBytes ? 1U : 2U) ||
      sourceSegments > SegmentManifestVerifier::MAX_SOURCE_PACKETS ||
      segmentPayloadBytes == 0 || segmentPayloadBytes > ndn::MAX_NDN_PACKET_SIZE ||
      (memberBytes && (discoverSourceSegments ||
                       1 + (memberBytes - 1) / segmentPayloadBytes != sourceSegments))) {
    throw std::invalid_argument("invalid V3 manifest-authenticated tensor geometry");
  }
  return {static_cast<uint32_t>(sourceSegments), static_cast<uint32_t>(segmentPayloadBytes),
          discoverSourceSegments, memberBytes};
}

void validateNativeTensorEndpointV3(const NativeTensorEndpointV3& endpoint)
{
  if (!endpoint.publicRequestId.empty())
    (void)ndn_service_framework::makePublicNamingLabelComponent(endpoint.publicRequestId);
  if (!endpoint.namingCapabilityDigest.empty() &&
      (endpoint.sourceKind != "ROLE" || !isSha256Digest(endpoint.namingCapabilityDigest)))
    throw std::invalid_argument("invalid tensor naming capability digest");
  if (endpoint.inlineFirstSegment && endpoint.sourceKind != "ROLE")
    throw std::invalid_argument("inline first segment requires a ROLE endpoint");
  const bool chunkedPrefill = endpoint.prefillTokenCount != 0;
  for (const auto* geometry : {&endpoint.segmentManifest, &endpoint.continuationSegmentManifest}) {
    if (!*geometry) continue;
    (void)makeSegmentManifestGeometry((*geometry)->sourceSegments,
                                      (*geometry)->segmentPayloadBytes,
                                      (*geometry)->discoverSourceSegments,
                                      (*geometry)->memberBytes);
    if ((*geometry)->memberBytes &&
        endpoint.operation != "TENSOR_PARTIAL" &&
        (endpoint.consumerRoles.size() != 1 ||
         (endpoint.operation != "PIPELINE" && endpoint.operation != "ACTIVATION"))) {
      throw std::invalid_argument("exact members require TP or a single pipeline receiver");
    }
    if (endpoint.sourceKind != "ROLE" || endpoint.consumerRoles.empty() ||
        (endpoint.namingOperationStride == 0 && endpoint.consumerRoles.size() != 1) ||
        (*geometry)->sourceSegments > endpoint.segmentCount ||
        (geometry == &endpoint.segmentManifest && endpoint.inlineFirstSegment) ||
        (chunkedPrefill && (endpoint.operation != "PIPELINE" ||
                            endpoint.consumerRoles.size() != 1 ||
                            geometry == &endpoint.continuationSegmentManifest)) ||
        (!chunkedPrefill && endpoint.namingOperationStride != 0 &&
         endpoint.operation != "TENSOR_PARTIAL" &&
         (endpoint.operation != "PIPELINE" || endpoint.consumerRoles.size() != 1 ||
          endpoint.round >= endpoint.namingOperationStride ||
          geometry == &endpoint.continuationSegmentManifest)) ||
        (geometry == &endpoint.continuationSegmentManifest &&
         (endpoint.namingOperationStride == 0 || endpoint.round >= endpoint.namingOperationStride))) {
      throw std::invalid_argument("invalid V3 manifest-authenticated tensor endpoint");
    }
  }
  if (chunkedPrefill) {
    const auto chunks =
      NativePlanProjectionBuilder::prefillChunkCount(endpoint.prefillTokenCount);
    if (endpoint.sourceKind != "ROLE" || endpoint.operation != "PIPELINE" ||
        endpoint.namingOperationStride == 0 ||
        endpoint.round >= endpoint.namingOperationStride ||
        endpoint.consumerRoles.size() != 1 || endpoint.microbatch >= chunks ||
        !endpoint.segmentManifest || endpoint.inlineFirstSegment ||
        endpoint.continuationSegmentManifest || chunks < 2) {
      throw std::invalid_argument("invalid bounded prefill tensor endpoint");
    }
    const auto tail = endpoint.prefillTokenCount % NATIVE_PREFILL_CHUNK_TOKENS_V1;
    if (tail == 0) {
      if (endpoint.prefillTailSegmentManifest)
        throw std::invalid_argument("prefill endpoint declares an unused tail geometry");
    }
    else {
      if (!endpoint.prefillTailSegmentManifest)
        throw std::invalid_argument("prefill endpoint lacks its tail geometry");
      (void)makeSegmentManifestGeometry(
        endpoint.prefillTailSegmentManifest->sourceSegments,
        endpoint.prefillTailSegmentManifest->segmentPayloadBytes,
        endpoint.prefillTailSegmentManifest->discoverSourceSegments,
        endpoint.prefillTailSegmentManifest->memberBytes);
      if (endpoint.prefillTailSegmentManifest->sourceSegments > endpoint.segmentCount ||
          endpoint.prefillTailSegmentManifest->segmentPayloadBytes !=
            endpoint.segmentManifest->segmentPayloadBytes)
        throw std::invalid_argument("prefill tail geometry differs from its base slice");
    }
  }
  else if (endpoint.prefillTailSegmentManifest) {
    throw std::invalid_argument("prefill tail geometry requires a prefill token count");
  }
  if ((endpoint.prefetchBundleBytes == 0) != (endpoint.prefetchSegmentBytes == 0) ||
      endpoint.prefetchSegmentBytes > ndn::MAX_NDN_PACKET_SIZE ||
      (endpoint.prefetchBundleBytes != 0 &&
       (endpoint.sourceKind != "ROLE" ||
        1 + (endpoint.prefetchBundleBytes - 1) / endpoint.prefetchSegmentBytes >
          endpoint.segmentCount)))
    throw std::invalid_argument("invalid V3 tensor prefetch sizing");
  const std::set<std::string> bundleTensorNames(
    endpoint.bundleTensorNames.begin(), endpoint.bundleTensorNames.end());
  if (bundleTensorNames.size() != endpoint.bundleTensorNames.size() ||
      std::any_of(endpoint.bundleTensorNames.begin(), endpoint.bundleTensorNames.end(),
                  [] (const auto& name) { return name.empty(); })) {
    throw std::invalid_argument("invalid V3 bundle tensor names");
  }
  const bool roleSource = endpoint.sourceKind == "ROLE";
  const bool applicationInput = endpoint.sourceKind == "APPLICATION_INPUT";
  if (endpoint.namingOperationStride > (1U << 20) ||
      (applicationInput && (endpoint.namingOperationStride != 0 ||
        endpoint.round != 0 || endpoint.producerRank != 0 ||
        endpoint.operation != "APPLICATION_INPUT" ||
        ndn::Name(endpoint.producerNamespace) != ndn::Name(endpoint.requester))))
    throw std::invalid_argument("tensor naming stride or application input owner is invalid");
  if (endpoint.producerNamespace.empty() ||
      endpoint.producerNamespace.front() != '/' || endpoint.requester.empty() ||
      endpoint.requester.front() != '/' || endpoint.requestId.empty() ||
      endpoint.attempt == 0 || !isSha256Digest(endpoint.planDigest) ||
      endpoint.groupId.empty() || endpoint.groupEpoch.empty() ||
      endpoint.operation.empty() || (!roleSource && !applicationInput) ||
      (roleSource && endpoint.producerRole.empty()) ||
      (applicationInput && !endpoint.producerRole.empty()) ||
      endpoint.consumerRole.empty() || endpoint.consumerRoles.empty() ||
      std::find(endpoint.consumerRoles.begin(), endpoint.consumerRoles.end(),
                endpoint.consumerRole) == endpoint.consumerRoles.end() ||
      std::set<std::string>(endpoint.consumerRoles.begin(),
                            endpoint.consumerRoles.end()).size() !=
        endpoint.consumerRoles.size() || endpoint.tensorId.empty() ||
      !isSha256Digest(endpoint.tensorDigest) ||
      !isSha256Digest(endpoint.layoutDigest) ||
      !isSha256Digest(endpoint.targetLayoutDigest) ||
      endpoint.segmentCount == 0 ||
      !isSha256Digest(endpoint.manifestDigest) ||
      endpoint.securityProfile.empty() || endpoint.noProgressDeadlineMs == 0 ||
      endpoint.hardDeadlineMs == 0 ||
      !isSha256Digest(endpoint.endpointDigest)) {
    throw std::invalid_argument("invalid V3 tensor endpoint");
  }
}

NativeTensorEndpointV3
tensorEndpointFromV3Json(const boost::property_tree::ptree& node, const std::string& namingCapability,
                         const std::string& publicRequestId)
{
  if (node.get_child_optional("naming_capability_digest") ||
      node.get_child_optional("public_request_id"))
    throw std::invalid_argument("tensor naming binding must be declared by its role dataflow");
  NativeTensorEndpointV3 endpoint;
  endpoint.producerNamespace =
    node.get<std::string>("producer_namespace", "");
  endpoint.requester = node.get<std::string>("requester", "");
  endpoint.requestId = node.get<std::string>("request_id", "");
  endpoint.publicRequestId = publicRequestId;
  endpoint.attempt = node.get<std::uint64_t>("attempt", 0);
  endpoint.planDigest = node.get<std::string>("plan_digest", "");
  endpoint.groupId = node.get<std::string>("group_id", "");
  endpoint.groupEpoch = node.get<std::string>("group_epoch", "");
  endpoint.operation = node.get<std::string>("operation", "");
  endpoint.round = node.get<std::uint64_t>("round", 0);
  endpoint.dependencyId = node.get<std::string>("dependency_id", "");
  endpoint.namingOperationStride = node.get<std::uint64_t>("naming_operation_stride");
  endpoint.namingStepId = node.get<std::string>("naming_step_id", "");
  endpoint.namingLayerBegin = node.get<std::uint64_t>("naming_layer_begin", 0);
  endpoint.namingLayerEnd = node.get<std::uint64_t>("naming_layer_end", 0);
  endpoint.namingPortId = node.get<std::string>("naming_port_id", "");
  endpoint.sourceKind = node.get<std::string>("source_kind", "");
  endpoint.producerRole = node.get<std::string>("producer_role", "");
  endpoint.producerRank = node.get<std::uint64_t>("producer_rank", 0);
  endpoint.consumerRole = node.get<std::string>("consumer_role", "");
  endpoint.consumerRoles = stringArrayFromJson(node, "consumer_roles");
  if (endpoint.consumerRoles.empty() && !endpoint.consumerRole.empty()) {
    endpoint.consumerRoles = {endpoint.consumerRole};
  }
  endpoint.tensorId = node.get<std::string>("tensor_id", "");
  endpoint.bundleTensorNames = stringArrayFromJson(node, "bundle_tensor_names");
  endpoint.tensorDigest = node.get<std::string>("tensor_digest", "");
  endpoint.layoutDigest = node.get<std::string>("layout_digest", "");
  endpoint.targetLayoutDigest = node.get<std::string>(
    "target_layout_digest", endpoint.layoutDigest);
  endpoint.microbatch = node.get<std::uint64_t>("microbatch", 0);
  endpoint.segmentCount = node.get<std::size_t>("segment_count", 0);
  endpoint.prefetchBundleBytes = node.get<std::uint64_t>("prefetch_bundle_bytes", 0);
  endpoint.prefetchSegmentBytes = node.get<std::uint64_t>("prefetch_segment_bytes", 0);
  endpoint.inlineFirstSegment = node.get<bool>("inline_first_segment", false);
  const auto readManifestGeometry = [&](const char* key)
    -> std::optional<TensorSegmentManifestGeometry> {
    const auto shape = node.get_child_optional(key);
    if (!shape) return std::nullopt;
    const auto fixedCount = shape->count("source_segments");
    const auto boundedCount = shape->count("max_source_segments");
    const auto memberBytes = shape->get<uint64_t>("member_bytes", 0);
    if (node.count(key) != 1 || !shape->data().empty() ||
        shape->size() != (memberBytes ? 3U : 2U) ||
        (memberBytes && !shape->get_child("member_bytes").empty()) ||
        shape->count("segment_payload_bytes") != 1 ||
        fixedCount + boundedCount != 1) {
      throw std::invalid_argument("invalid tensor segment manifest endpoint fields");
    }
    const char* countKey = fixedCount == 1 ? "source_segments" : "max_source_segments";
    if (!shape->get_child(countKey).empty() ||
        !shape->get_child("segment_payload_bytes").empty()) {
      throw std::invalid_argument("invalid tensor segment manifest endpoint fields");
    }
    return makeSegmentManifestGeometry(shape->get<uint64_t>(countKey),
      shape->get<uint64_t>("segment_payload_bytes"), fixedCount != 1, memberBytes);
  };
  endpoint.segmentManifest = readManifestGeometry("segment_manifest_v1");
  endpoint.continuationSegmentManifest = readManifestGeometry("continuation_segment_manifest_v1");
  endpoint.prefillTailSegmentManifest =
    readManifestGeometry("prefill_tail_segment_manifest_v1");
  const auto prefillTokenCount = node.get<std::uint64_t>("prefill_token_count_v1", 0);
  if (prefillTokenCount > std::numeric_limits<std::uint32_t>::max())
    throw std::invalid_argument("invalid V3 prefill token count");
  endpoint.prefillTokenCount = static_cast<std::uint32_t>(prefillTokenCount);
  if (endpoint.sourceKind == "ROLE")
    endpoint.namingCapabilityDigest = namingCapability;
  endpoint.manifestDigest = node.get<std::string>("manifest_digest", "");
  endpoint.securityProfile = node.get<std::string>("security_profile", "");
  endpoint.noProgressDeadlineMs =
    node.get<std::uint64_t>("no_progress_deadline_ms", 0);
  endpoint.hardDeadlineMs =
    node.get<std::uint64_t>("hard_deadline_ms", 0);
  endpoint.endpointDigest = node.get<std::string>("endpoint_digest", "");
  validateNativeTensorEndpointV3(endpoint);
  return endpoint;
}

std::vector<NativeTensorEndpointV3>
tensorEndpointArrayFromV3Json(const boost::property_tree::ptree& node,
                              const std::string& key, const std::string& namingCapability,
                              const std::string& publicRequestId)
{
  std::vector<NativeTensorEndpointV3> endpoints;
  const auto child = node.get_child_optional(key);
  if (!child) {
    return endpoints;
  }
  for (const auto& item : *child) {
    endpoints.push_back(tensorEndpointFromV3Json(item.second, namingCapability, publicRequestId));
  }
  return endpoints;
}

void validateNativeReadinessPredicateV3(const NativeReadinessPredicateV3& readiness)
{
  const std::set<std::string> unique(
    readiness.endpointDigests.begin(), readiness.endpointDigests.end());
  if ((readiness.mode != "ALL" && readiness.mode != "ANY" &&
       readiness.mode != "QUORUM") || readiness.endpointDigests.empty() ||
      unique.size() != readiness.endpointDigests.size() ||
      std::any_of(readiness.endpointDigests.begin(),
                  readiness.endpointDigests.end(),
                  [] (const std::string& value) {
                    return !isSha256Digest(value);
                  }) ||
      (readiness.mode == "QUORUM" &&
       (readiness.quorum == 0 ||
        readiness.quorum > readiness.endpointDigests.size())) ||
      (readiness.mode != "QUORUM" && readiness.quorum != 0)) {
    throw std::invalid_argument("invalid V3 readiness predicate");
  }
}

NativeReadinessPredicateV3
readinessFromV3Json(const boost::property_tree::ptree& node)
{
  NativeReadinessPredicateV3 readiness;
  readiness.mode = node.get<std::string>("mode", "");
  readiness.endpointDigests = stringArrayFromJson(node, "endpoint_digests");
  readiness.quorum = node.get<std::size_t>("quorum", 0);
  validateNativeReadinessPredicateV3(readiness);
  return readiness;
}

} // namespace

void
validateNativeRoleDataflowContractV3(const NativeRoleDataflowContractV3& dataflow)
{
  if (dataflow.requestId.empty() || dataflow.attempt == 0 ||
      !isSha256Digest(dataflow.planDigest) || dataflow.role.empty() ||
      !isSha256Digest(dataflow.dataflowDigest)) {
    throw std::invalid_argument("invalid V3 role dataflow contract");
  }

  if (dataflow.endpointRange) {
    const auto& range = *dataflow.endpointRange;
    if (range.epochCount < 2 || range.epochCount > MAX_NATIVE_GENERATED_TOKENS + 1 ||
        range.operationStride == 0 || range.operationStride > (1U << 20))
      throw std::invalid_argument("invalid compact generation endpoint range");
    for (const auto* endpoints : {&dataflow.mayPublish, &dataflow.mustFetch}) {
      // Compact roles retain one base endpoint per port. Epochs are derived
      // on demand. The transport separately bounds the logical operation count.
      if (endpoints->size() > (1U << 20) / 128)
        throw std::invalid_argument("generation endpoint template exceeds wire bounds");
      for (const auto& endpoint : *endpoints) {
        if (endpoint.sourceKind == "ROLE" &&
            (endpoint.namingOperationStride != range.operationStride ||
             endpoint.round >= range.operationStride || range.epochCount - 1 >
               (std::numeric_limits<std::uint64_t>::max() - endpoint.round) /
                 range.operationStride))
          throw std::invalid_argument("generation base endpoint exceeds its range");
        const auto certified = NativePlanProjectionBuilder::deriveGenerationEndpoint(
          endpoint, range, 0);
        if (certified.endpointDigest != endpoint.endpointDigest ||
            certified.manifestDigest != endpoint.manifestDigest) {
          std::string diff;
          const auto original = nativeEndpointJson(endpoint);
          const auto derived = nativeEndpointJson(certified);
          for (auto it = original.begin(); it != original.end(); ++it)
            if (!derived.contains(it.key()) || derived.at(it.key()) != it.value())
              diff += it.key() + ";";
          for (auto it = derived.begin(); it != derived.end(); ++it)
            if (!original.contains(it.key())) diff += "+" + it.key() + ";";
          throw std::invalid_argument(
            "generation base endpoint digest mismatch: round=" +
            std::to_string(endpoint.round) +
            " stride=" + std::to_string(endpoint.namingOperationStride) +
            " rangeStride=" + std::to_string(range.operationStride) +
            " epochs=" + std::to_string(range.epochCount) +
            " source=" + endpoint.sourceKind + " op=" + endpoint.operation +
            " digestEqual=" + (certified.endpointDigest == endpoint.endpointDigest ? "1" : "0") +
            " manifestEqual=" + (certified.manifestDigest == endpoint.manifestDigest ? "1" : "0") +
            " diff=" + diff);
        }
        if (endpoint.prefillTokenCount != 0) {
          const auto chunks = NativePlanProjectionBuilder::prefillChunkCount(
            endpoint.prefillTokenCount);
          if (chunks < 2)
            throw std::invalid_argument("prefill base endpoint has no bounded slices");
          std::set<std::string> sliceDigests{endpoint.endpointDigest};
          for (std::uint32_t ordinal = 1; ordinal < chunks; ++ordinal) {
            const auto slice = NativePlanProjectionBuilder::derivePrefillChunkEndpoint(
              endpoint, ordinal);
            if (slice.microbatch != ordinal ||
                slice.prefillTokenCount != endpoint.prefillTokenCount ||
                slice.round != endpoint.round || slice.operation != endpoint.operation ||
                slice.consumerRoles != endpoint.consumerRoles ||
                !sliceDigests.insert(slice.endpointDigest).second)
              throw std::invalid_argument("prefill slice derivation is not ordered or exact");
          }
        }
      }
    }
    auto recipe = jsonValue(dataflow);
    recipe.erase("dataflow_digest");
    // `dependency_id` is a local binding key the compact transport does not carry, so it
    // cannot be part of the contract digest either: the two sides would describe the same
    // contract with different bytes. Both computations strip it, which keeps one definition.
    for (const auto* list : {"may_publish", "must_fetch"}) {
      for (auto& endpoint : recipe.at(list)) endpoint.erase("dependency_id");
    }
    if (nativePlanningDigest(nativeCanonicalJson(recipe)) != dataflow.dataflowDigest) {
      // Report where the two views differ, so a mismatch names the endpoint instead of the
      // whole contract.
      std::string diff;
      for (const auto* list : {"may_publish", "must_fetch"}) {
        const auto& endpoints = recipe.at(list);
        diff += std::string(list) + "=" + std::to_string(endpoints.size()) + ";";
      }
      diff += "range=" + std::to_string(dataflow.endpointRange->epochCount) + "/" +
              std::to_string(dataflow.endpointRange->operationStride) + ";";
      diff += "wait=" + std::to_string(dataflow.waitFor.size()) + ";";
      throw std::invalid_argument("compact generation dataflow digest mismatch: " + diff);
    }
  }
  std::set<std::string> endpointDigests;
  for (const auto& endpoint : dataflow.mayPublish) {
    validateNativeTensorEndpointV3(endpoint);
    if (!endpointDigests.insert(endpoint.endpointDigest).second ||
        endpoint.requestId != dataflow.requestId ||
        endpoint.attempt != dataflow.attempt ||
        endpoint.planDigest != dataflow.planDigest ||
        endpoint.producerRole != dataflow.role) {
      throw std::invalid_argument("invalid V3 mayPublish endpoint binding");
    }
  }
  std::set<std::string> mustFetchDigests;
  for (const auto& endpoint : dataflow.mustFetch) {
    validateNativeTensorEndpointV3(endpoint);
    if (!endpointDigests.insert(endpoint.endpointDigest).second ||
        !mustFetchDigests.insert(endpoint.endpointDigest).second ||
        endpoint.requestId != dataflow.requestId ||
        endpoint.attempt != dataflow.attempt ||
        endpoint.planDigest != dataflow.planDigest ||
        endpoint.consumerRole != dataflow.role) {
      throw std::invalid_argument("invalid V3 mustFetch endpoint binding");
    }
  }
  for (const auto& readiness : dataflow.waitFor) {
    validateNativeReadinessPredicateV3(readiness);
    for (const auto& endpointDigest : readiness.endpointDigests) {
      const auto endpoint = std::find_if(dataflow.mustFetch.begin(), dataflow.mustFetch.end(),
        [&](const auto& item) { return item.endpointDigest == endpointDigest; });
      if (endpoint != dataflow.mustFetch.end() && endpoint->operation == "TOKEN_FEEDBACK")
        throw std::invalid_argument("TOKEN_FEEDBACK cannot be an initial readiness dependency");
      if (mustFetchDigests.count(endpointDigest) == 0) {
        throw std::invalid_argument(
          "V3 waitFor references an undeclared mustFetch endpoint");
      }
    }
  }
}

namespace {

void validateTensorNamingStrideContract(const NativeRoleDataflowContractV3& flow,
  const NativeGenerationExecutionContractV1& generation, bool boundEpochs = true)
{
  if (flow.endpointRange && (!generation.enabled ||
      generation.maxGeneratedTokens == 0 ||
      generation.maxGeneratedTokens > MAX_NATIVE_GENERATED_TOKENS ||
      flow.endpointRange->epochCount != generation.maxGeneratedTokens + 1 ||
      flow.endpointRange->operationStride != generation.streamingOperationStride))
    throw std::invalid_argument("endpoint range differs from its signed generation contract");
  for (const auto* endpoints : {&flow.mayPublish, &flow.mustFetch}) {
    for (const auto& endpoint : *endpoints) {
      const bool role = endpoint.sourceKind == "ROLE";
      const auto expected = role && generation.enabled ? generation.streamingOperationStride : 0;
      if (endpoint.namingOperationStride != expected ||
          (role && generation.enabled && (!expected || expected > (1U << 20) ||
            (boundEpochs && endpoint.round / expected > generation.maxGeneratedTokens))))
        throw std::invalid_argument("tensor naming stride differs from its signed generation contract");
    }
  }
}

NativeRoleDataflowContractV3
dataflowFromV3Json(const boost::property_tree::ptree& node)
{
  NativeRoleDataflowContractV3 dataflow;
  dataflow.requestId = node.get<std::string>("request_id", "");
  dataflow.attempt = node.get<std::uint64_t>("attempt", 0);
  dataflow.planDigest = node.get<std::string>("plan_digest", "");
  dataflow.role = node.get<std::string>("role", "");
  const auto namingCapability = node.get<std::string>("naming_capability_digest", "");
  const auto publicRequestId = node.get<std::string>("public_request_id", "");
  dataflow.mayPublish = tensorEndpointArrayFromV3Json(node, "may_publish",
                                                     namingCapability, publicRequestId);
  dataflow.mustFetch = tensorEndpointArrayFromV3Json(node, "must_fetch",
                                                   namingCapability, publicRequestId);
  if (const auto waitFor = node.get_child_optional("wait_for")) {
    for (const auto& item : *waitFor) {
      dataflow.waitFor.push_back(readinessFromV3Json(item.second));
    }
  }
  dataflow.terminalResponseOwner =
    node.get<bool>("terminal_response_owner", false);
  dataflow.dataflowDigest = node.get<std::string>("dataflow_digest", "");
  if (const auto range = node.get_child_optional("endpoint_range")) {
    if (range->size() != 2 || !range->get_child_optional("epoch_count") ||
        !range->get_child_optional("operation_stride"))
      throw std::invalid_argument("invalid compact endpoint range fields");
    dataflow.endpointRange = NativeGenerationEndpointRangeV1{
      range->get<std::uint64_t>("epoch_count"), range->get<std::uint64_t>("operation_stride")};
  }
  if (!dataflow.endpointRange) {
    for (const auto* endpoints : {&dataflow.mayPublish, &dataflow.mustFetch}) {
      if (std::any_of(endpoints->begin(), endpoints->end(), [] (const auto& endpoint) {
            return endpoint.prefillTokenCount != 0;
          }))
        throw std::invalid_argument(
          "serialized bounded prefill slices require a compact generation range");
    }
  }
  validateNativeRoleDataflowContractV3(dataflow);
  return dataflow;
}

NativeDeviceBindingV3
deviceBindingFromV3Json(const boost::property_tree::ptree& node)
{
  NativeDeviceBindingV3 binding;
  binding.mode = node.get<std::string>("mode", "");
  binding.provider = node.get<std::string>("provider", "");
  binding.role = node.get<std::string>("role", "");
  binding.offerDigest = node.get<std::string>("offer_digest", "");
  binding.topologyProfileDigest =
    node.get<std::string>("topology_profile_digest", "");
  binding.resourceSnapshotDigest =
    node.get<std::string>("resource_snapshot_digest", "");
  binding.resourceSequence = node.get<std::uint64_t>("resource_sequence", 0);
  binding.offerScopedDeviceHandle =
    node.get<std::string>("offer_scoped_device_handle", "");
  binding.sharingPolicy = node.get<std::string>("sharing_policy", "");
  if ((binding.mode != "CPU" && binding.mode != "SINGLE_DEVICE") ||
      binding.provider.empty() || binding.role.empty() ||
      !isSha256Digest(binding.offerDigest) ||
      !isSha256Digest(binding.topologyProfileDigest) ||
      !isSha256Digest(binding.resourceSnapshotDigest) ||
      binding.resourceSequence == 0 || binding.sharingPolicy.empty() ||
      (binding.mode == "CPU" && !binding.offerScopedDeviceHandle.empty()) ||
      (binding.mode == "SINGLE_DEVICE" &&
       binding.offerScopedDeviceHandle.empty())) {
    throw std::invalid_argument("invalid V3 device binding");
  }
  return binding;
}

bool
sameTensorEndpoint(const NativeTensorEndpointV3& left,
                   const NativeTensorEndpointV3& right)
{
  return left.producerNamespace == right.producerNamespace &&
         left.requester == right.requester && left.requestId == right.requestId &&
         left.attempt == right.attempt && left.planDigest == right.planDigest &&
         left.groupId == right.groupId && left.groupEpoch == right.groupEpoch &&
         left.operation == right.operation && left.round == right.round &&
         left.sourceKind == right.sourceKind &&
         left.producerRole == right.producerRole &&
         left.producerRank == right.producerRank &&
         left.consumerRoles == right.consumerRoles &&
         left.tensorId == right.tensorId &&
         left.bundleTensorNames == right.bundleTensorNames &&
         left.tensorDigest == right.tensorDigest &&
         left.layoutDigest == right.layoutDigest &&
         left.targetLayoutDigest == right.targetLayoutDigest &&
         left.microbatch == right.microbatch &&
         left.segmentCount == right.segmentCount &&
         left.prefetchBundleBytes == right.prefetchBundleBytes &&
         left.prefetchSegmentBytes == right.prefetchSegmentBytes &&
         left.inlineFirstSegment == right.inlineFirstSegment &&
         left.segmentManifest == right.segmentManifest &&
         left.continuationSegmentManifest == right.continuationSegmentManifest &&
         left.prefillTokenCount == right.prefillTokenCount &&
         left.prefillTailSegmentManifest == right.prefillTailSegmentManifest &&
         left.manifestDigest == right.manifestDigest &&
         left.securityProfile == right.securityProfile &&
         left.noProgressDeadlineMs == right.noProgressDeadlineMs &&
         left.hardDeadlineMs == right.hardDeadlineMs &&
         left.endpointDigest == right.endpointDigest;
}

RedistributionSpec
redistributionFromV3Json(const boost::property_tree::ptree& node)
{
  RedistributionSpec spec;
  spec.producerRanks = uintArrayFromJson(node, "producerRanks");
  spec.consumerRanks = uintArrayFromJson(node, "consumerRanks");
  spec.tensor = node.get<std::string>("tensor", "");
  spec.operation = node.get<std::string>("operation", "");
  spec.epoch = node.get<std::string>("epoch", "");
  spec.integrityDigest = node.get<std::string>("integrityDigest", "");
  spec.sourceLayoutDigest = node.get<std::string>("sourceLayoutDigest", "");
  spec.targetLayoutDigest = node.get<std::string>("targetLayoutDigest", "");
  spec.axis = node.get<std::int64_t>("axis", -1);
  spec.temporaryMemoryBytes =
    node.get<std::size_t>("temporaryMemoryBytes", 0);
  spec.completeOutput = node.get<bool>("completeOutput", false);

  const std::set<std::uint64_t> producers(
    spec.producerRanks.begin(), spec.producerRanks.end());
  const std::set<std::uint64_t> consumers(
    spec.consumerRanks.begin(), spec.consumerRanks.end());
  std::vector<std::uint64_t> overlap;
  std::set_intersection(producers.begin(), producers.end(),
                        consumers.begin(), consumers.end(),
                        std::back_inserter(overlap));
  const bool duplicateRank = producers.size() != spec.producerRanks.size() ||
                             consumers.size() != spec.consumerRanks.size();
  const bool validOperationForRankShape =
    (spec.producerRanks.size() == 1 && spec.consumerRanks.size() > 1 &&
     spec.operation == "SCATTER") ||
    (spec.producerRanks.size() > 1 && spec.consumerRanks.size() == 1 &&
     spec.operation == "GATHER") ||
    (spec.producerRanks.size() > 1 && spec.consumerRanks.size() > 1 &&
     spec.operation == "RESHARD") ||
    (spec.producerRanks.size() == 1 && spec.consumerRanks.size() == 1 &&
     spec.sourceLayoutDigest != spec.targetLayoutDigest &&
     spec.operation == "RESHARD");
  if (spec.producerRanks.empty() || spec.consumerRanks.empty() ||
      duplicateRank || !overlap.empty() || spec.tensor.empty() ||
      (spec.operation != "GATHER" && spec.operation != "SCATTER" &&
       spec.operation != "RESHARD") || !validOperationForRankShape ||
      spec.epoch.empty() ||
      !isSha256Digest(spec.integrityDigest) ||
      !isSha256Digest(spec.sourceLayoutDigest) ||
      !isSha256Digest(spec.targetLayoutDigest) || spec.axis < -16 ||
      spec.axis >= 16 || !spec.completeOutput) {
    throw std::invalid_argument("invalid V3 redistribution edge");
  }
  return spec;
}

std::string
redistributionIdentity(const RedistributionSpec& spec)
{
  std::ostringstream key;
  key << spec.tensor << '\n' << spec.operation << '\n' << spec.epoch << '\n'
      << spec.integrityDigest << '\n' << spec.sourceLayoutDigest << '\n'
      << spec.targetLayoutDigest << '\n';
  for (const auto rank : spec.producerRanks) {
    key << 'p' << rank << ',';
  }
  key << '\n';
  for (const auto rank : spec.consumerRanks) {
    key << 'c' << rank << ',';
  }
  return key.str();
}

NativeDependencySpec
dependencyFromV3Json(const boost::property_tree::ptree& dep, bool trainingEdge = false)
{
  NativeDependencySpec spec;
  spec.producers = stringArrayFromJson(dep, "producers");
  spec.consumers = stringArrayFromJson(dep, "consumers");
  spec.keyScope = dep.get<std::string>("key_scope", "");
  spec.topicPrefix = dep.get<std::string>("topic_prefix", "");
  spec.objectNameTemplate = dep.get<std::string>("object_name_template", "");
  spec.expectedSegments = dep.get<std::size_t>("expected_segments", 0);
  spec.expectedBytes = dep.get<std::size_t>("expected_bytes", 0);
  spec.tensors = stringArrayFromJson(dep, "tensors");
  spec.operationKind = dep.get<std::string>("operationKind",
                                             dep.get<std::string>("operation_kind", ""));
  spec.useNdnsfDataV1 =
    dep.get<std::string>("transportProfile", "COLLAB_LARGE_V1") ==
    "NDNSF_DATA_V1";
  spec.collectiveOperationIndex =
    dep.get<std::uint64_t>("collectiveOperationIndex", 0);
  spec.collectiveProducerRank =
    dep.get<std::string>("collectiveProducerRank", "");
  spec.collectiveSourceLayoutDigest =
    dep.get<std::string>("collectiveSourceLayoutDigest", "");
  spec.collectiveTargetLayoutDigest =
    dep.get<std::string>("collectiveTargetLayoutDigest", "");
  spec.collectiveTensorDigest =
    dep.get<std::string>("collectiveTensorDigest", "");
  // The same encoder emits these for a step-bound dependency, so the decoder
  // must read them back or a fixed template silently loses its step binding.
  spec.dependencyId = dep.get<std::string>("dependency_id", "");
  spec.producerStepId = dep.get<std::string>("producer_step_id", "");
  spec.producerSlotId = dep.get<std::string>("producer_slot_id", "");
  spec.consumerStepId = dep.get<std::string>("consumer_step_id", "");
  spec.consumerSlotId = dep.get<std::string>("consumer_slot_id", "");
  if (const auto redistributions = dep.get_child_optional("redistributions")) {
    std::set<std::string> redistributionIdentities;
    for (const auto& item : *redistributions) {
      auto redistribution = redistributionFromV3Json(item.second);
      if (!redistributionIdentities.insert(
            redistributionIdentity(redistribution)).second) {
        throw std::invalid_argument(
          "V3 Selection dependency has duplicate redistribution");
      }
      spec.redistributions.push_back(std::move(redistribution));
    }
  }
  if (spec.producers.empty() || spec.consumers.empty() ||
      spec.keyScope.empty() || spec.topicPrefix.empty() ||
      spec.objectNameTemplate.empty()) {
    throw std::invalid_argument("V3 Selection dependency is incomplete");
  }
  if (!spec.redistributions.empty() && !spec.useNdnsfDataV1) {
    throw std::invalid_argument(
      "V3 redistribution requires NDNSF_DATA_V1 transport");
  }
  for (const auto& redistribution : spec.redistributions) {
    const bool tensorDeclared = std::find(
      spec.tensors.begin(), spec.tensors.end(), redistribution.tensor) !=
      spec.tensors.end();
    const bool sourceLayoutBound =
      spec.collectiveSourceLayoutDigest.empty() ||
      redistribution.sourceLayoutDigest == spec.collectiveSourceLayoutDigest;
    const bool targetLayoutBound =
      spec.collectiveTargetLayoutDigest.empty() ||
      redistribution.targetLayoutDigest == spec.collectiveTargetLayoutDigest;
    if (redistribution.producerRanks.size() != spec.producers.size() ||
        redistribution.consumerRanks.size() != spec.consumers.size() ||
        !tensorDeclared || !sourceLayoutBound || !targetLayoutBound) {
      throw std::invalid_argument(
        "V3 redistribution does not bind the dependency rank/layout contract");
    }
  }
  // A training edge is a broadcast: the writer publishes one immutable object
  // per bucket and every sealed reader fetches that same object, so a fan-out
  // needs no redistribution. A training plan cannot carry one either, so the
  // degree rule does not apply to it.
  const bool degreeChanges = spec.producers.size() != spec.consumers.size() &&
                             !isSharedTensorPartial(spec) && !trainingEdge;
  const bool layoutChanges =
    !spec.collectiveSourceLayoutDigest.empty() &&
    !spec.collectiveTargetLayoutDigest.empty() &&
    spec.collectiveSourceLayoutDigest != spec.collectiveTargetLayoutDigest;
  if ((degreeChanges || layoutChanges) && spec.redistributions.empty()) {
    throw std::invalid_argument(
      "V3 Selection dependency requires explicit redistribution");
  }
  return spec;
}

SegmentNamingSpec
segmentNamingFromJson(const boost::property_tree::ptree& dependency,
                      std::size_t expectedSegments)
{
  SegmentNamingSpec spec;
  spec.staticSegmentCount = expectedSegments;
  spec.dynamicFallback = expectedSegments == 0;

  const auto segmentNaming = dependency.get_child_optional("segmentNaming");
  if (!segmentNaming) {
    return spec;
  }

  spec.mode = segmentNaming->get<std::string>("mode", spec.mode);
  spec.staticSegmentCount =
    segmentNaming->get<std::size_t>("staticSegmentCount", spec.staticSegmentCount);
  spec.dynamicFallback =
    segmentNaming->get<bool>("dynamicFallback", spec.dynamicFallback);
  if (spec.staticSegmentCount == 0) {
    spec.dynamicFallback = true;
  }
  return spec;
}

} // namespace

namespace {

bool
isShortTensorNamingCoordinate(const std::string& id)
{
  return !id.empty() && id.size() <= 64 &&
    std::all_of(id.begin(), id.end(), [] (unsigned char c) { return c > 0x20 && c < 0x7f; });
}

} // namespace

std::string
detail::nativeTensorNamingCoordinate(const std::string& id)
{
  return isShortTensorNamingCoordinate(id) ? id : nativePlanningDigest(id);
}

NativeTensorEndpointV3
detail::decodeStandaloneTensorEndpoint(const std::string& wire)
{
  std::istringstream input(wire);
  boost::property_tree::ptree root;
  boost::property_tree::read_json(input, root);
  return tensorEndpointFromV3Json(root, {}, {});
}

void
detail::validateTensorNamingFields(const NativeTensorEndpointV3& endpoint)
{
  validateNativeTensorEndpointV3(endpoint);
  if (!endpoint.namingStepId.empty()) {
    // Long graph IDs use the digest coordinate. Both forms encode one component.
    const auto valid = [] (const std::string& id) {
      return isShortTensorNamingCoordinate(id) || isSha256Digest(id);
    };
    if (!valid(endpoint.namingStepId) || !valid(endpoint.namingPortId))
      throw std::invalid_argument("tensor naming step or port is not an atom");
    if (endpoint.namingLayerEnd != 0 && endpoint.namingLayerBegin >= endpoint.namingLayerEnd)
      throw std::invalid_argument("tensor naming layer interval must be non-empty");
  }
}

NativeJson
detail::tensorEndpointIdentity(const NativeTensorEndpointV3& endpoint)
{
  return tensorIdentityJson(endpoint, true);
}

std::string
detail::tensorEndpointDigest(const NativeTensorEndpointV3& endpoint)
{
  std::string wire;
  wire.reserve(1536);
  wire += '{';
  visitTensorIdentity(endpoint, true, [&](std::string_view key, const auto& field) {
    // Field names are fixed ASCII literals. Values follow the same canonical
    // encoding as the Selection tree, including escaped strings and arrays.
    if (wire.size() != 1)
      wire += ',';
    wire += '"';
    wire += key;
    wire += "\":";
    using Field = std::decay_t<decltype(field)>;
    if constexpr (std::is_same_v<Field, std::string>) {
      if (!canonical_json_detail::appendUnescapedAsciiString(wire, field))
        canonical_json_detail::append(wire, field);
    }
    else if constexpr (std::is_integral_v<Field> && !std::is_same_v<Field, bool>) {
      canonical_json_detail::appendInteger(wire, field);
    }
    else {
      canonical_json_detail::append(wire, field);
    }
  });
  wire += '}';
  return nativePlanningDigest(wire);
}

void
detail::validateTensorEndpointForNaming(const NativeTensorEndpointV3& endpoint)
{
  validateTensorNamingFields(endpoint);
  if (endpoint.endpointDigest != tensorEndpointDigest(endpoint))
    throw std::invalid_argument("tensor endpoint binding digest mismatch");
}

std::map<std::string, NativeExecutionPlan>
nativeExecutionPlansByServiceFromJson(std::istream& input)
{
  boost::property_tree::ptree root;
  boost::property_tree::read_json(input, root);
  const auto version = root.get<int>("version", 0);
  if (version != 1 && version != 2) {
    throw std::invalid_argument("unsupported native execution plan version");
  }

  std::map<std::string, NativeExecutionPlan> plans;
  const auto services = root.get_child_optional("services");
  if (!services) {
    throw std::invalid_argument("native execution plan missing services");
  }

  for (const auto& serviceNode : services.get()) {
    const auto& service = serviceNode.second;
    const auto serviceName = service.get<std::string>("service", "");
    if (serviceName.empty()) {
      throw std::invalid_argument("native execution plan service missing name");
    }

    NativeExecutionPlan plan;
    plan.version = version;
    plan.serviceName = serviceName;
    plan.modelName = service.get<std::string>("model", "");
    plan.modelFamily = service.get<std::string>("modelFamily", "generic-onnx");
    plan.modelFormat = service.get<std::string>("modelFormat", "unknown");
    plan.plannerKind = service.get<std::string>("plannerKind", "onnx-dag");
    plan.executionPolicy = service.get<std::string>(
      "executionPolicy", "DATA_DRIVEN_V2");
    plan.streamingOperationStride = service.get<std::uint64_t>(
      "streamingOperationStride", service.get<std::uint64_t>(
        "streaming_operation_stride", 0));
    if (plan.executionPolicy != "DATA_DRIVEN_V2" &&
        plan.executionPolicy != "LEGACY_READY_SET_V1") {
      throw std::invalid_argument(
        "unsupported native execution plan executionPolicy");
    }
    plan.roles = stringArrayFromJson(service, "roles");
    plan.stepPlanVersion = service.get<std::string>("stepPlanVersion",
      service.get<std::string>("step_plan_version", ""));
    plan.tensorDegree = service.get<std::uint64_t>("tensorDegree",
      service.get<std::uint64_t>("tensor_degree", 1));
    if (const auto steps = service.get_child_optional("steps"))
      plan.steps = nativeStepsFromJson(*steps);
    if (const auto stages = service.get_child_optional("stage_layout")) {
      for (const auto& entry : *stages) {
        NativeStageLayout stage;
        stage.stageId = entry.second.get<std::string>("stage_id");
        stage.sourceRegionDigest = entry.second.get<std::string>("source_region_digest", "");
        stage.unitRoleIds = stringArrayFromJson(entry.second, "unit_role_ids");
        plan.stageLayout.push_back(std::move(stage));
      }
    }
    const auto dependencies = service.get_child_optional("dependencies");
    if (dependencies) {
      for (const auto& depNode : dependencies.get()) {
        const auto& dep = depNode.second;
        NativeDependencySpec spec;
        spec.producers = stringArrayFromJson(dep, "producers");
        spec.consumers = stringArrayFromJson(dep, "consumers");
        spec.keyScope = dep.get<std::string>("keyScope", "");
        spec.topicPrefix = dep.get<std::string>("topicPrefix", "");
        spec.objectNameTemplate = dep.get<std::string>("objectNameTemplate", "");
        spec.expectedSegments = dep.get<std::size_t>("expectedSegments", 0);
        spec.expectedBytes = dep.get<std::size_t>("expectedBytes", 0);
        spec.useNdnsfDataV1 =
          dep.get<std::string>("transportProfile", "COLLAB_LARGE_V1") ==
          "NDNSF_DATA_V1";
        spec.collectiveOperationIndex =
          dep.get<std::uint64_t>("collectiveOperationIndex", 0);
        spec.collectiveProducerRank =
          dep.get<std::string>("collectiveProducerRank", "");
        spec.collectiveSourceLayoutDigest =
          dep.get<std::string>("collectiveSourceLayoutDigest", "");
        spec.collectiveTargetLayoutDigest =
          dep.get<std::string>("collectiveTargetLayoutDigest", "");
        spec.collectiveTensorDigest =
          dep.get<std::string>("collectiveTensorDigest", "");
        spec.operationKind = dep.get<std::string>("operationKind",
                                                   dep.get<std::string>("operation_kind", ""));
        if (const auto redistributions = dep.get_child_optional("redistributions")) {
          for (const auto& item : *redistributions) {
            spec.redistributions.push_back(redistributionFromV3Json(item.second));
          }
        }
        if (!spec.redistributions.empty() && !spec.useNdnsfDataV1) {
          throw std::invalid_argument(
            "native execution plan redistribution requires NDNSF_DATA_V1");
        }
        spec.tensors = stringArrayFromJson(dep, "tensors");
        spec.segmentNaming = segmentNamingFromJson(dep, spec.expectedSegments);
        spec.dependencyId = dep.get<std::string>("dependency_id",
          dep.get<std::string>("dependencyId", ""));
        spec.producerStepId = dep.get<std::string>("producer_step_id",
          dep.get<std::string>("producerStepId", ""));
        spec.producerSlotId = dep.get<std::string>("producer_slot_id",
          dep.get<std::string>("producerSlotId", ""));
        spec.consumerStepId = dep.get<std::string>("consumer_step_id",
          dep.get<std::string>("consumerStepId", ""));
        spec.consumerSlotId = dep.get<std::string>("consumer_slot_id",
          dep.get<std::string>("consumerSlotId", ""));
        if (spec.keyScope.empty()) {
          throw std::invalid_argument(
            "native execution plan dependency missing keyScope");
        }
        plan.dependencies.push_back(std::move(spec));
      }
    }
    plan.validateSteps();
    plans.emplace(serviceName, std::move(plan));
  }
  return plans;
}

NativeExecutionPlan
nativeExecutionPlanForServiceFromJson(std::istream& input, const std::string& serviceName)
{
  auto plans = nativeExecutionPlansByServiceFromJson(input);
  const auto found = plans.find(serviceName);
  if (found == plans.end()) {
    throw std::out_of_range("native execution plan has no service: " + serviceName);
  }
  return found->second;
}

NativeJson
nativeV2StepTemplateJson(const NativeExecutionPlan& plan)
{
  if (plan.stepPlanVersion != NATIVE_STEP_PLAN_VERSION_V2)
    throw std::invalid_argument("v2 step commitment requires a v2 plan");
  plan.validateSteps();
  auto stages = NativeJson::array();
  for (const auto& stage : plan.stageLayout)
    stages.push_back(nativeParseJson(stage.canonicalJson()));
  NativeJson result{{"step_plan_version", plan.stepPlanVersion},
    {"tensor_degree", plan.tensorDegree}, {"stage_layout", std::move(stages)},
    {"steps", nativeStepsJson(plan.steps)}};
  // A plan without a declared epoch-zero state keeps its exact bytes.  When the
  // adapter seals one fact per state input, the values travel with the plan so
  // the Provider can construct the first epoch instead of assuming all zeros.
  if (!plan.stateInitialValues.empty()) {
    NativeJson values = NativeJson::object();
    for (const auto& [name, value] : plan.stateInitialValues) {
      if (name.empty())
        throw std::invalid_argument("v2 state initial value has an empty tensor name");
      values[name] = nativeStateInitialValueSpelling(value);
    }
    result["state_initial_values"] = std::move(values);
  }
  return result;
}

namespace {
// Reproduce read_json's tree from an owned JSON value. Scalar text must use
// the same canonical spelling as the wire, including bool/null and floats.
void fillLegacyTreeFromValue(const NativeJson& value, boost::property_tree::ptree& root)
{
  if (value.is_object()) {
    for (auto it = value.begin(); it != value.end(); ++it) {
      const auto child = root.push_back({it.key(), {}});
      fillLegacyTreeFromValue(it.value(), child->second);
    }
  }
  else if (value.is_array()) {
    for (const auto& item : value) {
      const auto child = root.push_back({"", {}});
      fillLegacyTreeFromValue(item, child->second);
    }
  }
  else if (value.is_string()) {
    root.data() = value.get<std::string>();
  }
  else {
    root.data() = nativeCanonicalJson(value);
  }
}

boost::property_tree::ptree legacyTreeFromValue(const NativeJson& value)
{
  boost::property_tree::ptree root;
  fillLegacyTreeFromValue(value, root);
  return root;
}

NativeJson nativeStepsJson(const std::vector<NativeExecutionStepSpec>& steps)
{
  auto slots = [] (const std::vector<NativeStepSlotSpec>& values) {
    auto result = NativeJson::array();
    for (const auto& value : values) {
      auto shape = NativeJson::array();
      for (const auto& dim : value.shape) {
        std::visit([&shape] (const auto& item) { shape.push_back(item); }, dim);
      }
      auto entry = NativeJson{{"slot_id", value.slotId}, {"dtype", value.dtype},
                              {"shape", std::move(shape)},
                              {"layout_digest", value.layoutDigest},
                              {"source", value.source}};
      if (!value.producerStepId.empty()) entry["producer_step_id"] = value.producerStepId;
      if (!value.producerSlotId.empty()) entry["producer_slot_id"] = value.producerSlotId;
      result.push_back(std::move(entry));
    }
    return result;
  };
  auto result = NativeJson::array();
  for (const auto& step : steps) {
    auto entry = NativeJson{{"step_id", step.stepId}, {"unit_id", step.unitId},
                            {"operation", step.operation},
                            {"input_slots", slots(step.inputSlots)},
                            {"output_slots", slots(step.outputSlots)},
                            {"local_state_slots", step.localStateSlots}};
    if (step.iterations > 1)
      entry["iterations"] = step.iterations;
    if (!step.artifactEntry.empty()) entry["artifact_entry"] = step.artifactEntry;
    if (step.sourceLayers.second != 0) entry["source_layers"] = step.sourceLayers;
    if (!step.onnxNodeIndices.empty()) entry["onnx_node_indices"] = step.onnxNodeIndices;
    result.push_back(std::move(entry));
  }
  return result;
}

std::vector<NativeExecutionStepSpec> nativeStepsFromJson(const boost::property_tree::ptree& root)
{
  std::vector<NativeExecutionStepSpec> steps;
  for (const auto& stepNode : root) {
    const auto& step = stepNode.second;
    if (step.get_child_optional("onnx_node_indices"))
      throw std::invalid_argument("canonical ONNX step nodes require a typed Selection template");
    NativeExecutionStepSpec spec;
    spec.stepId = step.get<std::string>("step_id", "");
    spec.unitId = step.get<std::string>("unit_id", "");
    spec.operation = step.get<std::string>("operation", "");
    spec.artifactEntry = step.get<std::string>("artifact_entry", "");
    const auto slotsOf = [] (const boost::property_tree::ptree& value, const char* key) {
      std::vector<NativeStepSlotSpec> slots;
      const auto children = value.get_child_optional(key);
      if (!children) return slots;
      for (const auto& child : *children) {
        const auto& slot = child.second;
        NativeStepSlotSpec parsed;
        parsed.slotId = slot.get<std::string>("slot_id", "");
        parsed.dtype = slot.get<std::string>("dtype", "");
        parsed.layoutDigest = slot.get<std::string>("layout_digest", "");
        parsed.source = slot.get<std::string>("source", "");
        parsed.producerStepId = slot.get<std::string>("producer_step_id", "");
        parsed.producerSlotId = slot.get<std::string>("producer_slot_id", "");
        if (const auto shape = slot.get_child_optional("shape")) {
          for (const auto& dim : *shape) {
            const auto text = dim.second.get_value<std::string>();
            if (text.empty()) continue;
            // Numeric dimensions parse as positive integers; any other
            // spelling stays a symbolic dimension.
            std::size_t consumed = 0;
            long long number = 0;
            try {
              number = std::stoll(text, &consumed);
            }
            catch (const std::exception&) {
              consumed = 0;
            }
            if (consumed == text.size() && !text.empty()) {
              parsed.shape.push_back(static_cast<std::int64_t>(number));
            }
            else {
              parsed.shape.push_back(text);
            }
          }
        }
        slots.push_back(std::move(parsed));
      }
      return slots;
    };
    spec.inputSlots = slotsOf(step, "input_slots");
    spec.outputSlots = slotsOf(step, "output_slots");
    spec.localStateSlots = stringArrayFromJson(step, "local_state_slots");
    spec.iterations = static_cast<std::uint32_t>(step.get<std::uint64_t>("iterations", 1));
    if (const auto layers = step.get_child_optional("source_layers")) {
      if (layers->size() != 2 ||
          std::any_of(layers->begin(), layers->end(), [](const auto& item) {
            return !item.first.empty() || !item.second.empty();
          }))
        throw std::invalid_argument("step source layers require two unsigned endpoints");
      spec.sourceLayers = {layers->begin()->second.get_value<std::uint64_t>(),
                           std::next(layers->begin())->second.get_value<std::uint64_t>()};
      if (spec.sourceLayers.first >= spec.sourceLayers.second)
        throw std::invalid_argument("step source layers must form a non-empty interval");
    }
    steps.push_back(std::move(spec));
  }
  return steps;
}

std::vector<NativeExecutionStepSpec>
nativeStepsFromTypedJson(const NativeJson& value)
{
  auto legacy = legacyTreeFromValue(value);
  for (auto& item : legacy) item.second.erase("onnx_node_indices");
  auto steps = nativeStepsFromJson(legacy);
  for (std::size_t index = 0; index < steps.size(); ++index) {
    const auto& step = value.at(index);
    const auto field = step.find("onnx_node_indices");
    if (field == step.end()) continue;
    if (!field->is_array() || field->empty() ||
        std::any_of(field->begin(), field->end(),
                    [](const auto& node) { return !node.is_number_unsigned(); }))
      throw std::invalid_argument("canonical ONNX step nodes require unsigned source indices");
    steps[index].onnxNodeIndices = field->get<std::vector<std::uint64_t>>();
  }
  return steps;
}

bool sameGeneratedJson(const NativeJson& left, const NativeJson& right)
{
  if (left.type() != right.type()) return false;
  if (left.is_object() || left.is_array()) {
    if (left.size() != right.size()) return false;
    auto l = left.begin();
    auto r = right.begin();
    for (; l != left.end(); ++l, ++r) {
      if (left.is_object() && l.key() != r.key()) return false;
      if (!sameGeneratedJson(l.value(), r.value())) return false;
    }
    return true;
  }
  if (left.is_number_float()) {
    const auto l = left.get<double>();
    const auto r = right.get<double>();
    return l == r && std::signbit(l) == std::signbit(r);
  }
  return left == right;
}

NativeSelectionRoleV3 checkedGeneratedRole(const NativeSelectionRoleV3& source,
                                         const NativeJson& node,
                                         const std::string& planRole,
                                          bool generatedHere)
{
  if (!generatedHere && !sameGeneratedJson(nativeAssemblyJson(source), node)) {
    throw std::invalid_argument("generated Selection role does not match its JSON value");
  }
  auto role = source;
  role.selectedRole = planRole;
  role.materializedRole = false;
  for (const auto& tensor : role.expectedInputs) validateAssemblyTensorContract(tensor);
  for (const auto& tensor : role.expectedOutputs) validateAssemblyTensorContract(tensor);
  role.postprocessConfidenceThreshold =
    legacyTreeFromValue(node.at("postprocess_confidence_threshold")).get_value<double>(0.0);
  validateSelectionRoleFields(role, role.postprocessConfidenceThreshold);
  return role;
}

void restoreSelectionRoleShapes(NativeSelectionRoleV3& role, const NativeJson& node)
{
    if (node.contains("tensor_shard_v1") &&
        (!node.at("tensor_shard_v1").is_string() || role.tensorShardV1.empty()))
      throw std::invalid_argument("missing or invalid typed tensor_shard_v1");
    if (node.contains("artifact_coordinate") &&
        (!node.at("artifact_coordinate").is_string() || role.artifactCoordinate.empty()))
      throw std::invalid_argument("invalid typed assembled artifact coordinate");
    const auto restore = [&node] (auto& contracts, const char* key) {
      if (contracts.empty()) return;
      if (!node.contains(key) || !node.at(key).is_array() ||
          node.at(key).size() != contracts.size()) {
        throw std::invalid_argument("invalid typed assembly tensor contracts");
      }
      for (std::size_t i = 0; i < contracts.size(); ++i) {
        const auto& tensor = node.at(key).at(i);
        if (!tensor.contains("shape") || !tensor.at("shape").is_array()) {
          throw std::invalid_argument("invalid typed assembly tensor shape");
        }
        contracts[i].shape.clear();
        for (const auto& dimension : tensor.at("shape")) {
          if (dimension.is_string()) contracts[i].shape.emplace_back(dimension.get<std::string>());
          else if (dimension.is_number_integer() &&
                   (!dimension.is_number_unsigned() ||
                    dimension.get<std::uint64_t>() <= static_cast<std::uint64_t>(INT64_MAX))) {
            contracts[i].shape.emplace_back(dimension.get<std::int64_t>());
          }
          else throw std::invalid_argument("assembly dimension must be int64 or string");
        }
      }
    };
    restore(role.expectedInputs, "expected_inputs");
    restore(role.expectedOutputs, "expected_outputs");
}

std::string
automaticInvocationEncoding(const NativeJson& value)
{
  if (value.value("schema", std::string{}) != "ndnsf-di-selection-invocation-v4") {
    if (value.contains("binding_encoding") ||
        (value.contains("automatic_shape_seed") &&
         value.value("schema", std::string{}) != "ndnsf-di-selection-v4"))
      throw std::invalid_argument("legacy Selection cannot carry automatic invocation encoding");
    return {};
  }
  if (!value.contains("schema_version") || !value.at("schema_version").is_number_integer() ||
      value.at("schema_version") != NativeJson(4) ||
      !value.contains("binding_encoding") || !value.at("binding_encoding").is_string() ||
      !value.contains("automatic_shape_seed"))
    throw std::invalid_argument("automatic invocation version or encoding is incomplete");
  const auto encoding = value.at("binding_encoding").get<std::string>();
  if (encoding != "explicit" && encoding != "compact" && encoding != "range")
    throw std::invalid_argument("unsupported automatic invocation encoding");
  const auto seed = nativeAutomaticShapeSeedFromJson(value.at("automatic_shape_seed"));
  if (!value.contains("request_contract_digest") ||
      !value.at("request_contract_digest").is_string() ||
      !isSha256Digest(value.at("request_contract_digest").get<std::string>()))
    throw std::invalid_argument("automatic invocation has no request contract identity");
  const auto generation = value.find("generation_contract");
  if (generation == value.end()) {
    if (seed.maxNewTokens != 0)
      throw std::invalid_argument("automatic invocation omits its generation budget");
  }
  else if (!generation->is_object() || !generation->contains("max_generated_tokens") ||
           !generation->at("max_generated_tokens").is_number_integer() ||
           (!generation->at("max_generated_tokens").is_number_unsigned() &&
            generation->at("max_generated_tokens").get<std::int64_t>() < 0) ||
           generation->at("max_generated_tokens").get<std::uint64_t>() == 0 ||
           generation->at("max_generated_tokens").get<std::uint64_t>() > MAX_NATIVE_GENERATED_TOKENS ||
           generation->at("max_generated_tokens").get<std::uint64_t>() != seed.maxNewTokens)
    throw std::invalid_argument("automatic invocation has inconsistent generation budgets");
  return encoding;
}

std::vector<NativeStageLayout>
nativeStageLayoutsFromJson(const NativeJson& rows)
{
  if (!rows.is_array()) throw std::invalid_argument("stage layout must be an array");
  std::vector<NativeStageLayout> result;
  for (const auto& row : rows) {
    NativeStageLayout stage;
    stage.stageId = row.at("stage_id").get<std::string>();
    stage.sourceRegionDigest = row.at("source_region_digest").get<std::string>();
    stage.unitRoleIds = row.at("unit_role_ids").get<std::vector<std::string>>();
    stage.validate();
    result.push_back(std::move(stage));
  }
  return result;
}

void
readV2StepTemplate(const NativeJson& value, NativeExecutionPlan& plan)
{
  requireOnlyBindingKeys(value, {"step_plan_version", "tensor_degree", "stage_layout",
                                 "steps", "state_initial_values"});
  if (value.at("step_plan_version") != NATIVE_STEP_PLAN_VERSION_V2 ||
      !value.at("tensor_degree").is_number_integer() ||
      value.at("tensor_degree") <= 0 || !value.at("steps").is_array())
    throw std::invalid_argument("v2 step template metadata is invalid");
  plan.stepPlanVersion = NATIVE_STEP_PLAN_VERSION_V2;
  plan.tensorDegree = value.at("tensor_degree").get<std::uint64_t>();
  plan.steps = nativeStepsFromTypedJson(value.at("steps"));
  plan.stageLayout = nativeStageLayoutsFromJson(value.at("stage_layout"));
  if (const auto initials = value.find("state_initial_values");
      initials != value.end()) {
    if (!initials->is_object() || initials->empty() || initials->size() > 4096)
      throw std::invalid_argument("v2 state initial values are not a bounded object");
    for (const auto& item : initials->items()) {
      if (item.key().empty() || item.key().size() > 1024 || !item.value().is_string())
        throw std::invalid_argument("v2 state initial value has an invalid tensor name or value");
      plan.stateInitialValues.emplace(item.key(), nativeStateInitialValueFromSpelling(
        item.value().get<std::string>()));
    }
  }
}

NativeSelectionProjectionV3 decodeSelectionProjectionV3(
  const NativeJson& typedRoot, const boost::property_tree::ptree& root,
  const std::string& selectedRole,
  const NativeSelectionProjectionV3* generated = nullptr,
  bool generatedHere = false,
  const NativeFixedRoleAssignmentV1* fixedAssignment = nullptr,
  bool allowCompactProjection = false)
{
  const auto schema = typedRoot.value("schema", std::string{});
  const bool explicitShard = schema == NATIVE_TENSOR_SHARD_SELECTION_SCHEMA;
  const bool automatic = schema == "ndnsf-di-selection-v4" ||
    schema == "ndnsf-di-selection-invocation-v4";
  if (automatic && (!typedRoot.contains("schema_version") ||
      !typedRoot.at("schema_version").is_number_integer() || typedRoot.at("schema_version") != 4))
    throw std::invalid_argument("automatic Selection version is invalid");
  const auto encoding = automaticInvocationEncoding(typedRoot);
  if (typedRoot.contains("automatic_shape_seed") != automatic || encoding == "compact")
    throw std::invalid_argument("Selection automatic metadata or expanded encoding mismatch");
  if (!automatic) {
    if (typedRoot.contains("assembly") && typedRoot.at("assembly").is_object() &&
        typedRoot.at("assembly").contains("automatic_contract_digest"))
      throw std::invalid_argument("legacy Selection cannot carry an automatic assembly field");
    if (typedRoot.contains("roles") && typedRoot.at("roles").is_array()) {
      for (const auto& role : typedRoot.at("roles"))
        if (role.is_object() && role.contains("automatic_contract_digest"))
          throw std::invalid_argument("legacy Selection cannot carry automatic role fields");
    }
  }
  const bool lazyRange = schema == "ndnsf-di-selection-invocation-v5";
  const bool rangeInvocation = lazyRange || schema == "ndnsf-di-selection-invocation-v3" ||
                               encoding == "range";
  const auto invocationVersion = automatic ? 4 : lazyRange ? 5 : rangeInvocation ? 3 : 1;
  if (fixedAssignment) {
    if (automatic != !fixedAssignment->roleOwner()->automaticContractDigest.empty())
      throw std::invalid_argument("invocation version differs from its fixed automatic role");
    validateNativeSelectionInvocationBindingShapeV1(typedRoot);
    if (!typedRoot.contains("fixed_role_ref") ||
        !typedRoot.at("fixed_role_ref").is_string() ||
        typedRoot.at("fixed_role_ref").get<std::string>() != fixedAssignment->digest() ||
        !typedRoot.contains("schema_version") ||
        !typedRoot.at("schema_version").is_number_integer() ||
        typedRoot.at("schema_version") != NativeJson(invocationVersion) ||
        typedRoot.contains("roles") || typedRoot.contains("assembly") ||
        typedRoot.contains("assembly_same_as_role")) {
      throw std::invalid_argument("invalid cached role invocation reference");
    }
  }
  else if (typedRoot.contains("fixed_role_ref")) {
    throw std::invalid_argument("cached role invocation requires its validated owner");
  }
  if (!fixedAssignment && !allowCompactProjection &&
      root.get_child_optional("dataflow.endpoint_range"))
    throw std::invalid_argument("compact endpoint ranges require a V3 fixed invocation");
  if (typedRoot.contains("assembly_same_as_role")) {
    const auto& marker = typedRoot.at("assembly_same_as_role");
    if (!marker.is_boolean() || !marker.get<bool>() || typedRoot.contains("assembly") ||
        !typedRoot.contains("roles") || !typedRoot.at("roles").is_array() ||
        typedRoot.at("roles").size() != 1)
      throw std::invalid_argument("invalid compact Selection assembly alias");
    auto expanded = typedRoot;
    expanded.erase("assembly_same_as_role");
    expanded["assembly"] = expanded.at("roles").at(0);
    auto expandedTree = root;
    expandedTree.erase("assembly_same_as_role");
    const auto roles = expandedTree.get_child_optional("roles");
    if (!roles || roles->size() != 1)
      throw std::invalid_argument("compact Selection has no unique legacy role");
    expandedTree.put_child("assembly", roles->front().second);
    auto projection = decodeSelectionProjectionV3(expanded, expandedTree,
      selectedRole, generated, generatedHere, fixedAssignment, allowCompactProjection);
    projection.compactAssembly = true;
    return projection;
  }
  if (root.get<std::string>("schema", "") !=
        (automatic ? (fixedAssignment ? "ndnsf-di-selection-invocation-v4" : "ndnsf-di-selection-v4") :
         fixedAssignment ? (lazyRange ? "ndnsf-di-selection-invocation-v5" :
                            rangeInvocation ? "ndnsf-di-selection-invocation-v3" :
                                             "ndnsf-di-selection-invocation-v1") :
         explicitShard ? NATIVE_TENSOR_SHARD_SELECTION_SCHEMA : "ndnsf-di-selection-v3") ||
      root.get<int>("schema_version", 0) != (automatic ? 4 : fixedAssignment ? invocationVersion :
        explicitShard ? NATIVE_TENSOR_SHARD_SELECTION_VERSION : 3)) {
    throw std::invalid_argument("V3 Selection projection schema mismatch");
  }

  NativeSelectionProjectionV3 projection;
  if (automatic)
    projection.automaticShapeSeed = nativeAutomaticShapeSeedFromJson(
      typedRoot.at("automatic_shape_seed"));
  projection.provider = root.get<std::string>("provider", "");
  if (fixedAssignment && projection.provider != fixedAssignment->provider()) {
    throw std::invalid_argument("cached role invocation Provider mismatch");
  }
  projection.requestId = root.get<std::string>("request_id", "");
  projection.attempt = root.get<std::uint64_t>("attempt", 0);
  projection.planCoreDigest = root.get<std::string>("plan_core_digest", "");
  projection.planDigest = root.get<std::string>("plan_digest", "");
  projection.ackClosedDigest =
    root.get<std::string>("ack_closed_digest", "");
  projection.offerDigest = root.get<std::string>("offer_digest", "");
  projection.securityPolicySnapshotDigest =
    root.get<std::string>("security_policy_snapshot_digest", "");
  projection.requestContractDigest =
    root.get<std::string>("request_contract_digest", "");
  projection.deadlineMs = root.get<std::uint64_t>("deadline_ms", 0);
  projection.groupCapabilityV1 =
    root.get<std::string>("group_capability_v1", "");
  if (projection.provider.empty() || projection.requestId.empty() ||
      projection.attempt == 0 || projection.deadlineMs == 0 ||
      !isSha256Digest(projection.planCoreDigest) ||
      !isSha256Digest(projection.planDigest) ||
      !isSha256Digest(projection.ackClosedDigest) ||
      !isSha256Digest(projection.offerDigest) ||
      !isSha256Digest(projection.securityPolicySnapshotDigest) ||
      (!projection.requestContractDigest.empty() &&
       !isSha256Digest(projection.requestContractDigest))) {
    throw std::invalid_argument("V3 Selection projection binding is incomplete");
  }

  projection.plan.version = 3;
  projection.plan.executionPolicy = "DATA_DRIVEN_V2";
  if (!fixedAssignment && typedRoot.contains("step_template_v2"))
    readV2StepTemplate(typedRoot.at("step_template_v2"), projection.plan);
  if (typedRoot.contains("training_template")) {
    if (typedRoot.contains("step_template_v2")) {
      throw std::invalid_argument(
        "training Selection cannot combine a training template with a step template");
    }
    projection.plan.training = nativeTrainingPlanFromJson(typedRoot.at("training_template"));
  }
  std::set<std::string> roleSet;
  const auto appendRole = [&] (const std::string& role) {
    if (!role.empty() && roleSet.insert(role).second) {
      projection.plan.roles.push_back(role);
    }
  };

  if (fixedAssignment) {
    projection.plan.dependencies = bindFixedTemplateDependencies(
      typedRoot.at("dependencies"), *fixedAssignment->executionTemplate());
    bindFixedTemplateSteps(projection.plan, *fixedAssignment->executionTemplate());
    roleSet.insert(projection.plan.roles.begin(), projection.plan.roles.end());
    for (const auto& dependency : projection.plan.dependencies) {
      for (const auto& role : dependency.producers) appendRole(role);
      for (const auto& role : dependency.consumers) appendRole(role);
    }
  }
  else if (const auto dependencies = root.get_child_optional("dependencies")) {
    for (const auto& item : *dependencies) {
      auto dependency = dependencyFromV3Json(item.second,
                                             projection.plan.training.has_value());
      for (const auto& role : dependency.producers) {
        appendRole(role);
      }
      for (const auto& role : dependency.consumers) {
        appendRole(role);
      }
      projection.plan.dependencies.push_back(std::move(dependency));
    }
  }

  // A sealed template names its units, and those units are the plan's roles. Deriving roles
  // only from dependencies leaves a template whose edges are all self feedback with an empty
  // role list -- every step then belongs to an "undeclared unit", which is exactly what
  // validateSteps reported for a degree-two plan.
  for (const auto& step : projection.plan.steps) appendRole(step.unitId);
  if (projection.plan.stepPlanVersion == NATIVE_STEP_PLAN_VERSION_V2)
    projection.plan.validateSteps();

  if (const auto generation = root.get_child_optional("generation_contract")) {
    auto& contract = projection.generationContract;
    if (fixedAssignment) {
      if (!fixedAssignment->executionTemplate()->generation.enabled)
        throw std::invalid_argument("invocation cannot enable generation outside its fixed template");
      requireOnlyBindingKeys(typedRoot.at("generation_contract"),
        {"max_generated_tokens", "sampling_digest", "sampling_mode", "sampling_temperature", "sampling_top_k",
         "sampling_top_p", "sampling_repetition_penalty", "sampling_seed", "stop_strings", "generation_id",
         "committed_prefix_token_ids"});
      contract = fixedAssignment->executionTemplate()->generation;
    }
    contract.enabled = true;
    contract.maxGeneratedTokens = generation->get<std::size_t>(
      "max_generated_tokens", 0);
    if (!fixedAssignment) {
      contract.mode = generation->get<std::string>("mode", "");
      contract.tokenInputName = generation->get<std::string>(
        "token_input_name", "");
      contract.stateInputNames = stringArrayFromJson(
        *generation, "state_input_names");
      contract.stateOutputNames = stringArrayFromJson(
        *generation, "state_output_names");
      contract.stateSuccessorMap = generation->get<std::string>(
        "state_successor_map", generation->get<std::string>("kv_tensor_map", ""));
      contract.positionInputPolicy = generation->get<std::string>(
        "position_input_policy", "");
      contract.attentionMaskInputName = generation->get<std::string>(
        "attention_mask_input_name", "");
      contract.positionIdsInputName = generation->get<std::string>(
        "position_ids_input_name", "");
      contract.cachePositionInputName = generation->get<std::string>(
        "cache_position_input_name", "");
      contract.eosTokenIds = int64ArrayFromJson(*generation, "eos_token_ids");
      contract.tokenizerDigest = generation->get<std::string>("tokenizer_digest", "");
      contract.streamingOperationStride = generation->get<std::uint64_t>("streaming_operation_stride", 0);
    }
    contract.samplingDigest = generation->get<std::string>(
      "sampling_digest", "");
    contract.samplingMode = generation->get<std::string>(
      "sampling_mode", "Greedy");
    contract.samplingTemperature = generation->get<double>(
      "sampling_temperature", 0.0);
    contract.samplingTopK = generation->get<std::uint64_t>(
      "sampling_top_k", 1);
    contract.samplingTopP = generation->get<double>(
      "sampling_top_p", 1.0);
    contract.samplingRepetitionPenalty = generation->get<double>(
      "sampling_repetition_penalty", 1.0);
    contract.samplingSeed = generation->get<std::uint64_t>(
      "sampling_seed", 1'750'001);
    contract.stopStrings = stringArrayFromJson(*generation, "stop_strings");
    contract.generationId = generation->get<std::string>(
      "generation_id", "");
    contract.committedPrefixTokenIds = int64ArrayFromJson(
      *generation, "committed_prefix_token_ids");
    const std::set<std::string> uniqueInputs(
      contract.stateInputNames.begin(), contract.stateInputNames.end());
    const std::set<std::string> uniqueOutputs(
      contract.stateOutputNames.begin(), contract.stateOutputNames.end());
    if (!validStateSuccessorMap(contract.stateSuccessorMap,
                                contract.stateInputNames,
                                contract.stateOutputNames)) {
      throw std::invalid_argument(
        "V3 Selection generation successor map is incomplete");
    }
    const auto planUnitCount = [&projection] {
      std::set<std::string> units;
      for (const auto& step : projection.plan.steps) units.insert(step.unitId);
      return units.empty() ? projection.plan.roles.size() : units.size();
    };
    const auto feedbackCount = std::count_if(
      projection.plan.dependencies.begin(), projection.plan.dependencies.end(),
      [] (const auto& dependency) {
        return dependency.operationKind == "TOKEN_FEEDBACK";
      });
    // C6 requires one feedback edge per receiving unit, and a sharded unit feeds itself its
    // next-epoch token -- so self feedback is legitimate whenever every role owns exactly one,
    // not only in a single-role local plan. A partial cover would leave a unit without its
    // next-epoch input while its peers ran, which is what this refuses.
    const auto& roles = projection.plan.roles;
    std::set<std::string> selfFeedback;
    std::size_t selfFeedbackEdges = 0;
    for (const auto& dependency : projection.plan.dependencies) {
      if (dependency.operationKind != "TOKEN_FEEDBACK" ||
          dependency.producers.size() != 1 ||
          dependency.producers != dependency.consumers)
        continue;
      ++selfFeedbackEdges;
      selfFeedback.insert(dependency.producers.front());
    }
    // Each projection describes one role, so the cover is checked per projection: every
    // self feedback edge must name a role this projection declares. Requiring the projection
    // to list every unit would demand the whole plan in each of its per-role views.
    const std::set<std::string> roleSet(roles.begin(), roles.end());
    if (roles.size() != 1 && selfFeedbackEdges != 0 &&
        !std::includes(roleSet.begin(), roleSet.end(),
                       selfFeedback.begin(), selfFeedback.end()))
      throw std::invalid_argument("self feedback requires the authenticated single-role local plan");
    const bool validSamplingMode =
      contract.samplingMode == "Greedy" ||
      contract.samplingMode == "SeededTopKTopP";
    const bool validSampling = validSamplingMode &&
      std::isfinite(contract.samplingTemperature) &&
      std::isfinite(contract.samplingTopP) &&
      std::isfinite(contract.samplingRepetitionPenalty) &&
      contract.samplingTopK > 0 &&
      contract.samplingTopP > 0.0 && contract.samplingTopP <= 1.0 &&
      contract.samplingRepetitionPenalty >= 0.1 &&
      contract.samplingRepetitionPenalty <= 2.0 &&
      ((contract.samplingMode == "Greedy" &&
        contract.samplingTemperature == 0.0) ||
       (contract.samplingMode == "SeededTopKTopP" &&
        contract.samplingTemperature > 0.0 &&
        contract.samplingTemperature <= 5.0));
    const bool validStops = contract.stopStrings.size() <= 16 &&
      std::all_of(contract.stopStrings.begin(), contract.stopStrings.end(),
                  [] (const auto& value) {
                    return !value.empty() && value.size() <= 256;
                  });
    if ((contract.mode != "TOKEN_STREAMING" && contract.mode != "TOKEN_FINAL") ||
        (contract.mode == "TOKEN_FINAL" &&
         (contract.generationId.empty() || !contract.committedPrefixTokenIds.empty())) ||
        contract.maxGeneratedTokens == 0 || contract.maxGeneratedTokens > MAX_NATIVE_GENERATED_TOKENS ||
        contract.tokenInputName.empty() || contract.stateInputNames.empty() ||
        contract.stateInputNames.size() != contract.stateOutputNames.size() ||
        uniqueInputs.size() != contract.stateInputNames.size() ||
        uniqueOutputs.size() != contract.stateOutputNames.size() ||
        contract.eosTokenIds.empty() ||
        std::any_of(contract.eosTokenIds.begin(), contract.eosTokenIds.end(),
                    [] (std::int64_t value) { return value < 0; }) ||
        !isSha256Digest(contract.samplingDigest) ||
        !isSha256Digest(contract.tokenizerDigest) ||
        !validSampling || !validStops ||
        (!contract.generationId.empty() &&
         !isGenerationId(contract.generationId)) ||
        contract.streamingOperationStride < projection.plan.dependencies.size() ||
        contract.streamingOperationStride > (1U << 20) ||
        contract.committedPrefixTokenIds.size() >= contract.maxGeneratedTokens ||
        std::any_of(
          contract.committedPrefixTokenIds.begin(),
          contract.committedPrefixTokenIds.end(),
          [&contract] (std::int64_t value) {
            return value < 0 || std::find(
              contract.eosTokenIds.begin(), contract.eosTokenIds.end(), value) !=
              contract.eosTokenIds.end();
          }) ||
        // Preserve legacy feedback counts. V2 checks exact token consumers after dataflow
        // restoration, including the legitimate two-receiver/three-unit hybrid layout.
        (projection.plan.stepPlanVersion != NATIVE_STEP_PLAN_VERSION_V2 &&
         feedbackCount != 1 &&
         feedbackCount != (projection.plan.steps.empty()
           ? projection.plan.roles.size() : planUnitCount()))) {
      throw std::invalid_argument(
        "V3 Selection generation contract is incomplete");
    }
    projection.plan.streamingOperationStride =
      contract.streamingOperationStride;
  }
  else if (std::any_of(
             projection.plan.dependencies.begin(),
             projection.plan.dependencies.end(),
             [] (const auto& dependency) {
               return dependency.operationKind == "TOKEN_FEEDBACK";
             })) {
    throw std::invalid_argument(
      "V3 Selection TOKEN_FEEDBACK requires a generation contract");
  }

  const auto roles = root.get_child_optional("roles");
  if (fixedAssignment && fixedAssignment->executionTemplate()->generation.enabled != projection.generationContract.enabled)
    throw std::invalid_argument("invocation generation mode differs from its fixed template");
  if (!fixedAssignment && (!roles || roles->size() != 1)) {
    throw std::invalid_argument(
      "V3 Selection projection must contain exactly one local role");
  }
  boost::property_tree::ptree fixedRoleNode;
  if (fixedAssignment) {
    fixedRoleNode.put("role", fixedAssignment->roleOwner()->role);
    fixedRoleNode.put("rank", fixedAssignment->roleOwner()->rank);
  }
  const auto& roleNode = fixedAssignment ? fixedRoleNode : roles->front().second;
  const auto logicalRole = roleNode.get<std::string>("role", "");
  const auto rank = roleNode.get<std::uint64_t>("rank", 0);
  const auto rankedRole = logicalRole + "#" + std::to_string(rank);
  const auto planRole = roleSet.count(logicalRole) != 0
    ? logicalRole
    : roleSet.count(rankedRole) != 0
      ? rankedRole
      : rank == 0 ? logicalRole : rankedRole;
  if (!selectedRole.empty() && selectedRole != logicalRole &&
      selectedRole != planRole) {
    throw std::invalid_argument(
      "V3 Selection projection does not contain the requested role");
  }
  if (fixedAssignment && fixedAssignment->roleOwner()->selectedRole != planRole) {
    throw std::invalid_argument("cached role invocation role identity mismatch");
  }
  if (fixedAssignment) {
    projection.fixedRoleOwner = fixedAssignment->roleOwner();
    projection.fixedExecutionTemplateOwner = fixedAssignment->executionTemplate();
    projection.fixedRoleReference = fixedAssignment->digest();
  }
  else {
    projection.selectedRole = generated
      ? checkedGeneratedRole(generated->selectedRoleContract(), typedRoot.at("roles").at(0), planRole, generatedHere)
      : selectionRoleFromV3Json(roleNode, planRole);
  }
  appendRole(planRole);

  const auto executionRole = root.get_child_optional("execution_role");
  const auto assembly = root.get_child_optional("assembly");
  const auto dataflow = root.get_child_optional("dataflow");
  const auto deviceBinding = root.get_child_optional("device_binding");
  if (!executionRole || (!fixedAssignment && !assembly) || !dataflow || !deviceBinding) {
    throw std::invalid_argument(
      "V3 Selection projection is missing its complete role contract");
  }
  // PropertyTree loses scalar JSON types. Validate optional prefetch numbers
  // from the already parsed typed root before translating the endpoint.
  const auto& typedDataflow = typedRoot.at("dataflow");
  if (typedDataflow.contains("public_request_id"))
    (void)ndn_service_framework::makePublicNamingLabelComponent(
      typedDataflow.at("public_request_id").get<std::string>());
  if (typedDataflow.contains("naming_capability_digest") &&
      (!typedDataflow.at("naming_capability_digest").is_string() ||
       !isSha256Digest(typedDataflow.at("naming_capability_digest").get<std::string>())))
    throw std::invalid_argument("invalid role dataflow naming capability digest");
  for (const auto* key : {"may_publish", "must_fetch"}) {
    if (!typedDataflow.contains(key)) continue;
    for (const auto& endpoint : typedDataflow.at(key)) {
      if (!fixedAssignment && (!endpoint.contains("naming_operation_stride") ||
          !endpoint.at("naming_operation_stride").is_number_unsigned()))
        throw std::invalid_argument("missing or invalid signed tensor naming stride");
      if (endpoint.contains("inline_first_segment") &&
          !endpoint.at("inline_first_segment").is_boolean())
        throw std::invalid_argument("invalid typed inline first segment flag");
      const bool bytes = endpoint.contains("prefetch_bundle_bytes");
      const bool chunk = endpoint.contains("prefetch_segment_bytes");
      if (bytes != chunk || (bytes &&
          (!endpoint.at("prefetch_bundle_bytes").is_number_unsigned() ||
           !endpoint.at("prefetch_segment_bytes").is_number_unsigned() ||
           endpoint.at("prefetch_bundle_bytes").get<std::uint64_t>() == 0 ||
           endpoint.at("prefetch_segment_bytes").get<std::uint64_t>() == 0)))
        throw std::invalid_argument("invalid typed V3 tensor prefetch sizing");
    }
  }
  if (fixedAssignment) {
    const auto& routingRole = typedRoot.at("execution_role");
    if (!routingRole.is_object() || routingRole.size() != 1 ||
        !routingRole.contains("role_id") || !routingRole.at("role_id").is_string() ||
        routingRole.at("role_id").get<std::string>() != fixedAssignment->executionRole().roleId)
      throw std::invalid_argument("cached execution role routing identity mismatch");
    projection.executionRole = fixedAssignment->executionRole();
  }
  else {
    projection.executionRole = executionRoleFromV3Json(*executionRole);
  }
  // Reuse only an exactly equal parsed tree. Restore each side's typed shapes
  // independently below: PropertyTree equality alone loses scalar JSON types.
  if (!fixedAssignment) {
    projection.assembly = generated
      ? checkedGeneratedRole(generated->assemblyContract(), typedRoot.at("assembly"), planRole, generatedHere)
      : roleNode == *assembly
        ? projection.selectedRole
        : selectionRoleFromV3Json(*assembly, planRole);
  }
  // PropertyTree is retained for existing semantic checks, but cannot retain
  // scalar JSON types. Restore typed dimensions before same-assembly checks.

  // Generated roles already own typed dimensions copied after exact JSON
  // equality checks. Only PropertyTree-decoded roles need type restoration.
  if (!generated && !fixedAssignment) {
    restoreSelectionRoleShapes(projection.selectedRole, typedRoot.at("roles").at(0));
    restoreSelectionRoleShapes(projection.assembly, typedRoot.at("assembly"));
  }
  if (!fixedAssignment &&
      (explicitShard != !projection.selectedRoleContract().tensorShardV1.empty() ||
       explicitShard != !projection.assemblyContract().tensorShardV1.empty()))
    throw std::invalid_argument("Selection tensor shard version mismatch");
  if (!fixedAssignment)
    validateNativeQwenTensorAssembly(projection.assemblyContract(), projection.plan.stageLayout);
  const auto& sourceRecipe = projection.assemblyContract().sourceTransformV1;
  if (!sourceRecipe.empty() && nativeParseJson(sourceRecipe).value("schema", std::string{}) ==
      NATIVE_SOURCE_ENTRY_PROGRAM_V1) {
    const auto& assembly = projection.assemblyContract();
    const auto program = NativeOnnxSourceEntryProgramV1::parse(sourceRecipe);
    if (projection.generationContract.enabled)
      throw std::invalid_argument("source entry program requires stateless execution");
    program.validateRank(projection.plan, assembly.selectedRole, assembly.tensorParallelRank);
  }
  projection.dataflow = fixedAssignment
    ? bindFixedTemplateDataflow(typedDataflow, projection, *fixedAssignment->executionTemplate())
    : dataflowFromV3Json(*dataflow);
  validateTensorNamingStrideContract(projection.dataflow, projection.generationContract);
  projection.deviceBinding = deviceBindingFromV3Json(*deviceBinding);

  if (projection.generationContract.enabled &&
      projection.plan.stepPlanVersion == NATIVE_STEP_PLAN_VERSION_V2) {
    std::set<std::string> producers;
    std::set<std::string> consumers;
    for (const auto& edge : projection.plan.dependencies) {
      if (edge.operationKind != "TOKEN_FEEDBACK") continue;
      if (edge.producers.size() != 1 || edge.consumers.size() != 1 ||
          edge.tensors != std::vector<std::string>{projection.generationContract.tokenInputName} ||
          !consumers.insert(edge.consumers.front()).second)
        throw std::invalid_argument("V3 v2 feedback owner or consumer is ambiguous");
      producers.insert(edge.producers.front());
    }
    if (producers.size() != 1)
      throw std::invalid_argument("V3 v2 feedback requires one result owner");
    const auto topology = nativeGenerationFeedbackTopology(projection.plan, *producers.begin(),
      projection.generationContract.tokenInputName);
    const std::set<std::string> expected(topology.consumerRoles.begin(), topology.consumerRoles.end());
    if (consumers != expected ||
        ((topology.producerRole == projection.executionRole.roleId) !=
         projection.dataflow.terminalResponseOwner))
      throw std::invalid_argument("V3 v2 feedback differs from token ports or result ownership");
  }

  if (const auto stateReference =
        root.get_child_optional("conversation_state_reference")) {
    ConversationStateReferenceV1 reference;
    reference.conversationId = stateReference->get<std::string>(
      "conversation_id", "");
    reference.contextEpoch = stateReference->get<std::uint64_t>(
      "context_epoch", 0);
    reference.serviceName = stateReference->get<std::string>(
      "service_name", "");
    reference.planRoleMapDigest = stateReference->get<std::string>(
      "plan_role_map_digest", "");
    reference.checkpointDigest = stateReference->get<std::string>(
      "checkpoint_digest", "");
    reference.roleName = stateReference->get<std::string>(
      "role_name", "");
    reference.roleReceiptDigest = stateReference->get<std::string>(
      "role_receipt_digest", "");
    reference.expiresAtMs = stateReference->get<std::uint64_t>(
      "expires_at_ms", 0);
    if (stateReference->get<std::string>("schema", "") !=
          "ndnsf-di-conversation-state-reference-v1" ||
        stateReference->get<int>("version", 0) != 1) {
      throw std::invalid_argument(
        "V3 Selection conversation state reference schema mismatch");
    }
    reference.validate();
    projection.conversationStateReference = std::move(reference);
  }

  if (const auto turnBinding =
        root.get_child_optional("conversation_turn_binding")) {
    if (turnBinding->get<std::string>("schema", "") !=
          "ndnsf-di-conversation-turn-binding-v1" ||
        turnBinding->get<int>("version", 0) != 1) {
      throw std::invalid_argument(
        "V3 Selection conversation turn binding schema mismatch");
    }
    ConversationTurnBindingV1 binding;
    binding.conversationId = turnBinding->get<std::string>(
      "conversation_id", "");
    binding.parentContextEpoch = turnBinding->get<std::uint64_t>(
      "parent_context_epoch", 0);
    binding.successorContextEpoch = turnBinding->get<std::uint64_t>(
      "successor_context_epoch", 0);
    binding.serviceName = turnBinding->get<std::string>(
      "service_name", "");
    binding.planRoleMapDigest = turnBinding->get<std::string>(
      "plan_role_map_digest", "");
    binding.requestContractDigest = turnBinding->get<std::string>(
      "request_contract_digest", "");
    binding.retentionDeadlineMs = turnBinding->get<std::uint64_t>(
      "retention_deadline_ms", 0);
    binding.parentCheckpointDigest = turnBinding->get<std::string>(
      "parent_checkpoint_digest", "");
    binding.validate();
    if (projection.requestContractDigest.empty() ||
        binding.requestContractDigest != projection.requestContractDigest) {
      throw std::invalid_argument(
        "V3 Selection conversation/request contract mismatch");
    }
    projection.conversationTurnBinding = std::move(binding);
  }
  if (typedRoot.contains("protected_kv_restore"))
    projection.protectedKvRestore = typedRoot.at("protected_kv_restore");
  if (typedRoot.contains("model_object_keys"))
    projection.modelObjectKeys = typedRoot.at("model_object_keys");
  if (typedRoot.contains("model_key_path")) {
    const auto& path = typedRoot.at("model_key_path");
    if (!projection.modelObjectKeys || !path.is_array() || path.size() != 4 ||
        !std::all_of(path.begin(), path.end(), [](const auto& component) {
          return component.is_string();
        }))
      throw std::invalid_argument("invalid Selection model key path");
    ndn_service_framework::PublishedContentName content;
    content.kind = ndn_service_framework::ContentDataKind::ModelFile;
    content.semanticRole = ndn_service_framework::ContentSemanticRole::ModelManifest;
    content.modelFamily = path[0].get<std::string>();
    content.modelSize = path[1].get<std::string>();
    content.quantization = path[2].get<std::string>();
    content.sourceRevisionLabel = path[3].get<std::string>();
    (void)content.modelPathComponents();
    projection.modelKeyPath = NativeModelPathFacts{
      content.modelFamily, content.modelSize, content.quantization, content.sourceRevisionLabel};
  }
  if (projection.conversationStateReference) {
    if (!projection.conversationTurnBinding ||
        projection.conversationStateReference->conversationId !=
          projection.conversationTurnBinding->conversationId ||
        projection.conversationStateReference->contextEpoch !=
          projection.conversationTurnBinding->parentContextEpoch ||
        projection.conversationStateReference->serviceName !=
          projection.conversationTurnBinding->serviceName ||
        (!projection.protectedKvRestore &&
         projection.conversationStateReference->planRoleMapDigest !=
           projection.conversationTurnBinding->planRoleMapDigest) ||
        projection.conversationStateReference->checkpointDigest !=
          projection.conversationTurnBinding->parentCheckpointDigest) {
      throw std::invalid_argument(
        "V3 Selection conversation parent/turn binding mismatch");
    }
  }
  if (projection.conversationTurnBinding &&
      projection.conversationTurnBinding->parentContextEpoch > 0 &&
      !projection.conversationStateReference) {
    throw std::invalid_argument(
      "V3 Selection append turn is missing its role-local parent state");
  }

  const auto grantBinding = root.get_child_optional("grant_binding");
  const bool isProtected =
    projection.selectedRoleContract().protectionEpoch != "plaintext-v1";
  if (isProtected && !grantBinding) {
    throw std::invalid_argument(
      "protected V3 Selection requires its Provider grant binding");
  }
  if (!isProtected && grantBinding) {
    throw std::invalid_argument(
      "plaintext V3 Selection must not carry a grant binding");
  }
  if (grantBinding) {
    projection.hasGrantBinding = true;
    projection.grantName = grantBinding->get<std::string>("grant_name", "");
    projection.grantDigest = grantBinding->get<std::string>("grant_digest", "");
    const auto grantProvider =
      grantBinding->get<std::string>("provider", "");
    const auto grantRequestId =
      grantBinding->get<std::string>("request_id", "");
    const auto grantAttempt =
      grantBinding->get<std::uint64_t>("attempt", 0);
    const auto grantPlanCoreDigest =
      grantBinding->get<std::string>("plan_core_digest", "");
    const auto grantPolicyDigest = grantBinding->get<std::string>(
      "security_policy_snapshot_digest", "");
    const auto grantProtectionEpoch =
      grantBinding->get<std::string>("protection_epoch", "");
    if (const auto lease = grantBinding->get_child_optional("lease_scope")) {
      NativeGrantLeaseScope scope;
      scope.conversationId = lease->get<std::string>("conversation_id", "");
      scope.requesterIdentity = lease->get<std::string>("requester_identity", "");
      scope.serviceName = lease->get<std::string>("service_name", "");
      scope.requestId = lease->get<std::string>("request_id", "");
      scope.attempt = lease->get<std::uint64_t>("attempt", 0);
      scope.planCoreDigest = lease->get<std::string>("plan_core_digest", "");
      scope.scopeDigest = lease->get<std::string>("scope_digest", "");
      scope.securityPolicySnapshotDigest = lease->get<std::string>(
        "security_policy_snapshot_digest", "");
      scope.protectionEpoch = lease->get<std::string>("protection_epoch", "");
      scope.expiresAtMs = lease->get<std::uint64_t>("expires_at_ms", 0);
      if (lease->get<std::string>("schema", "") !=
            "ndnsf-di-grant-lease-scope-v1" || lease->get<int>("version", 0) != 1) {
        throw std::invalid_argument("V3 Selection grant lease scope schema mismatch");
      }
      if (const auto providers = lease->get_child_optional("provider_by_role")) {
        for (const auto& item : *providers)
          scope.providerByRole.emplace(item.first, item.second.get_value<std::string>());
      }
      const auto assigned = projection.selectedRoleContract().selectedRole.empty()
        ? projection.selectedRoleContract().role : projection.selectedRoleContract().selectedRole;
      if (scope.conversationId.empty() || scope.requesterIdentity.empty() ||
          scope.serviceName.empty() || scope.requestId.empty() || scope.attempt == 0 ||
          !isSha256Digest(scope.planCoreDigest) || !isSha256Digest(scope.scopeDigest) ||
          !isSha256Digest(scope.securityPolicySnapshotDigest) || scope.protectionEpoch.empty() ||
          scope.expiresAtMs < projection.deadlineMs ||
          scope.providerByRole.find(assigned) == scope.providerByRole.end() ||
          scope.providerByRole.at(assigned) != projection.provider) {
        throw std::invalid_argument("V3 Selection grant lease scope is incomplete or misbound");
      }
      projection.grantLeaseScope = std::move(scope);
    }
    if (projection.grantName.empty() || projection.grantName.front() != '/' ||
        !isSha256Digest(projection.grantDigest) ||
        grantProvider != projection.provider ||
        grantRequestId != projection.requestId ||
        grantAttempt != projection.attempt ||
        grantPlanCoreDigest != projection.planCoreDigest ||
        grantPolicyDigest != projection.securityPolicySnapshotDigest ||
        grantProtectionEpoch != projection.selectedRoleContract().protectionEpoch) {
      throw std::invalid_argument(
        "V3 Selection Provider grant binding mismatch");
    }
  }

  if (projection.plan.training) {
    // Every role this projection carries must bind the sealed training template
    // exactly; a role without a binding or with a foreign one is rejected here.
    const detail::TrainingRoleBindings bindings(*projection.plan.training);
    const auto validateRole = [&](const NativeSelectionRoleV3& contract) {
      if (!contract.trainingBinding) {
        throw std::invalid_argument("training Selection role has no training binding");
      }
      bindings.validate(*contract.trainingBinding, planRole);
    };
    const auto& selected = projection.selectedRoleContract();
    const auto& assemblyRole = projection.assemblyContract();
    validateRole(selected);
    if (&assemblyRole != &selected)
      validateRole(assemblyRole);
  }
  if (!sameAssembly(projection.selectedRoleContract(), projection.assemblyContract()) ||
      projection.executionRole.roleId != planRole ||
      projection.executionRole.stageId != projection.selectedRoleContract().role ||
      projection.executionRole.rank != projection.selectedRoleContract().rank ||
      projection.executionRole.layerBegin != projection.selectedRoleContract().layerBegin ||
      projection.executionRole.layerEnd != projection.selectedRoleContract().layerEnd ||
      projection.executionRole.backend != projection.selectedRoleContract().backend ||
      projection.executionRole.adapterId != projection.selectedRoleContract().adapterId ||
      projection.executionRole.adapterVersion !=
        projection.selectedRoleContract().adapterVersion ||
      projection.dataflow.requestId != projection.requestId ||
      projection.dataflow.attempt != projection.attempt ||
      projection.dataflow.planDigest != projection.planDigest ||
      projection.dataflow.role != planRole ||
      projection.deviceBinding.provider != projection.provider ||
      projection.deviceBinding.role != planRole ||
      projection.deviceBinding.offerDigest != projection.offerDigest ||
      (projection.conversationStateReference &&
       projection.conversationStateReference->roleName != planRole) ||
      (isCpuBackend(projection.selectedRoleContract().backend) &&
       projection.deviceBinding.mode != "CPU") ||
      (!isCpuBackend(projection.selectedRoleContract().backend) &&
       (projection.deviceBinding.mode != "SINGLE_DEVICE" ||
        projection.selectedRoleContract().deviceSet.front() !=
          projection.deviceBinding.offerScopedDeviceHandle))) {
    throw std::invalid_argument(
      "V3 Selection role/assembly/dataflow/device binding mismatch");
  }
  validateNativeOnnxEntrySelection(projection.plan, projection.assemblyContract());
  if (projection.protectedKvRestore) {
    const auto saved = nativeReadSavedKvRole(projection.protectedKvRestore->at("savedRole"));
    (void)nativeReadKvRestore(*projection.protectedKvRestore, projection,
      saved.protection.ownerIdentity, ndn::Name(saved.receipt.serviceName), 0);
  }
  validateNativeAutomaticSelectionBinding(projection);
  return projection;
}

} // namespace

NativeExecutionPlan
nativeCanonicalOnnxStepPlanFromJson(const NativeJson& steps, const NativeJson& dependencies)
{
  NativeExecutionPlan plan;
  readV2StepTemplate(steps, plan);
  for (const auto& stage : plan.stageLayout)
    plan.roles.insert(plan.roles.end(), stage.unitRoleIds.begin(), stage.unitRoleIds.end());
  if (!dependencies.is_array())
    throw std::invalid_argument("canonical ONNX plan dependencies must be an array");
  for (const auto& item : dependencies)
    plan.dependencies.push_back(dependencyFromV3Json(legacyTreeFromValue(item)));
  if (nativeV2StepTemplateJson(plan) != steps || nativeDependenciesJson(plan.dependencies) !=
      dependencies || std::any_of(plan.steps.begin(), plan.steps.end(), [](const auto& step) {
        return step.operation == "CALL_SUBGRAPH" && step.onnxNodeIndices.empty();
      }))
    throw std::invalid_argument("canonical ONNX plan differs from its exact V2 encoding");
  return plan;
}

NativeSelectionProjectionV3
nativeSelectionProjectionV3FromJson(std::istream& input,
                                    const std::string& selectedRole)
{
  const std::string wire{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
  const auto typedRoot = nativeParseJson(wire, 64);
  std::istringstream legacyInput(wire);
  boost::property_tree::ptree root;
  boost::property_tree::read_json(legacyInput, root);
  return decodeSelectionProjectionV3(typedRoot, root, selectedRole);
}

NativeSelectionProjectionV3 detail::decodeNativeSelectionProjectionV3WithLegacyTree(
  const std::string& wire, const boost::property_tree::ptree& root,
  const std::string& selectedRole)
{
  const auto typedRoot = nativeParseJson(wire, 64);
  return decodeSelectionProjectionV3(typedRoot, root, selectedRole);
}

namespace {
boost::property_tree::ptree
legacySelectionTree(const NativeJson& value, bool generatedHere)
{
  boost::property_tree::ptree root;
  for (auto it = value.begin(); it != value.end(); ++it) {
    // The decoder reads and validates the full training template only from typedRoot.
    if (generatedHere && it.key() == "training_template")
      continue;
    const auto child = root.push_back({it.key(), {}});
    if (it.key() == "roles" && it.value().is_array()) {
      for (const auto& role : it.value()) {
        const auto stub = child->second.push_back({"", {}});
        for (const auto* field : {"role", "rank"}) {
          if (role.contains(field)) {
            const auto entry = stub->second.push_back({field, {}});
            fillLegacyTreeFromValue(role.at(field), entry->second);
          }
        }
      }
    }
    else if (it.key() != "assembly") {
      fillLegacyTreeFromValue(it.value(), child->second);
    }
  }
  return root;
}

// Only the local serializer constructs a root and validates it with generatedHere.
// External value validation always retains the exact typed JSON comparison.
void validateGeneratedSelectionValue(
  const NativeJson& value, const NativeSelectionProjectionV3& generated, bool generatedHere)
{
  if (std::locale() != std::locale::classic()) {
    decodeSelectionProjectionV3(value, legacyTreeFromValue(value), generated.executionRole.roleId,
      nullptr, false, nullptr, generated.dataflow.endpointRange.has_value());
    return;
  }
  const auto root = legacySelectionTree(value, generatedHere);
  decodeSelectionProjectionV3(value, root, generated.executionRole.roleId, &generated, generatedHere,
    nullptr, generated.dataflow.endpointRange.has_value());
}

} // namespace

void detail::validateNativeSelectionProjectionV3Value(
  const NativeJson& value, const NativeSelectionProjectionV3& generated)
{
  validateGeneratedSelectionValue(value, generated, false);
}

const std::map<std::string, std::string>& NativeSelectionProjectionV3::providerOwnership() const
{
  return fixedProviderByRole.empty() && fixedExecutionTemplateOwner
    ? fixedExecutionTemplateOwner->providerByRole : fixedProviderByRole;
}

std::shared_ptr<const NativeSelectionRoleV3>
NativeSelectionProjectionV3::shareFixedRoleStorage()
{
  if (!fixedRoleOwner) {
    if (!sameAssembly(selectedRole, assembly)) {
      throw std::invalid_argument("fixed role storage requires an identical assembly contract");
    }
    fixedRoleOwner = std::make_shared<const NativeSelectionRoleV3>(std::move(selectedRole));
    selectedRole = {};
    assembly = {};
  }
  return fixedRoleOwner;
}

namespace {
const std::string& fixedTemplateDigestPlaceholder()
{
  static const std::string value = "sha256:" + std::string(64, '0');
  return value;
}

NativeJson fixedGenerationJson(const NativeGenerationExecutionContractV1& value)
{
  if (!value.enabled) return nullptr;
  return NativeJson{{"mode", value.mode}, {"token_input_name", value.tokenInputName},
    {"state_input_names", value.stateInputNames}, {"state_output_names", value.stateOutputNames},
    {"state_successor_map", value.stateSuccessorMap}, {"position_input_policy", value.positionInputPolicy},
    {"attention_mask_input_name", value.attentionMaskInputName}, {"position_ids_input_name", value.positionIdsInputName},
    {"cache_position_input_name", value.cachePositionInputName}, {"eos_token_ids", value.eosTokenIds},
    {"tokenizer_digest", value.tokenizerDigest}, {"streaming_operation_stride", value.streamingOperationStride}};
}

NativeJson fixedDependenciesJson(const std::vector<NativeDependencySpec>& dependencies)
{
  auto result = NativeJson::array();
  for (const auto& dependency : dependencies) {
    auto value = jsonValue(dependency);
    value["segment_naming"] = {{"mode", dependency.segmentNaming.mode},
      {"static_segment_count", dependency.segmentNaming.staticSegmentCount},
      {"dynamic_fallback", dependency.segmentNaming.dynamicFallback}};
    result.push_back(std::move(value));
  }
  return result;
}

NativeJson fixedTemplateJson(const NativeFixedExecutionTemplateV1& value)
{
  auto result = NativeJson{{"provider_by_role", value.providerByRole},
    {"dependencies", fixedDependenciesJson(value.dependencies)},
    {"dataflow", jsonValue(value.dataflow)}, {"generation_interface", fixedGenerationJson(value.generation)},
    {"expand_role_epochs", value.expandRoleEpochs}};
  // Legacy templates carry no steps and must keep their exact bytes, so the
  // step keys appear only when a template actually seals a step plan.
  if (!value.steps.empty()) {
    result["steps"] = nativeStepsJson(value.steps);
    result["step_plan_version"] = value.stepPlanVersion;
    result["tensor_degree"] = value.tensorDegree;
    if (!value.stateInitialValues.empty()) {
      NativeJson initials = NativeJson::object();
      for (const auto& [name, initial] : value.stateInitialValues) {
        if (name.empty())
          throw std::invalid_argument("fixed template state initial value has an empty name");
        initials[name] = nativeStateInitialValueSpelling(initial);
      }
      result["state_initial_values"] = std::move(initials);
    }
    // Only a v2 template has stages, so v1 bytes stay identical.
    if (!value.stageLayout.empty()) {
      auto stages = NativeJson::array();
      for (const auto& stage : value.stageLayout) {
        stages.push_back(NativeJson{{"stage_id", stage.stageId},
                                    {"source_region_digest", stage.sourceRegionDigest},
                                    {"unit_role_ids", stage.unitRoleIds}});
      }
      result["stage_layout"] = std::move(stages);
    }
  }
  return result;
}

bool sameFixedGeneration(const NativeGenerationExecutionContractV1& left,
                         const NativeGenerationExecutionContractV1& right)
{
  return std::tie(left.enabled, left.mode, left.tokenInputName, left.stateInputNames, left.stateOutputNames,
    left.stateSuccessorMap, left.positionInputPolicy, left.attentionMaskInputName, left.positionIdsInputName,
    left.cachePositionInputName, left.eosTokenIds, left.tokenizerDigest, left.streamingOperationStride) ==
    std::tie(right.enabled, right.mode, right.tokenInputName, right.stateInputNames, right.stateOutputNames,
    right.stateSuccessorMap, right.positionInputPolicy, right.attentionMaskInputName, right.positionIdsInputName,
    right.cachePositionInputName, right.eosTokenIds, right.tokenizerDigest, right.streamingOperationStride);
}

void validateFixedTemplateProviderCover(const NativeFixedExecutionTemplateV1& fixed,
                                       const std::string& role, const std::string& provider)
{
  const auto local = fixed.providerByRole.find(role);
  if (local == fixed.providerByRole.end() || local->second != provider || fixed.dataflow.role != role)
    throw std::invalid_argument("fixed execution template local Provider ownership mismatch");
  for (const auto& [name, owner] : fixed.providerByRole)
    if (name.empty() || owner.empty() || owner.front() != '/')
      throw std::invalid_argument("fixed execution template Provider cover is invalid");
  const auto requireOwner = [&](const std::string& name) {
    if (!fixed.providerByRole.count(name)) throw std::invalid_argument("fixed execution template Provider owner is missing");
  };
  for (const auto& dependency : fixed.dependencies) {
    for (const auto& name : dependency.producers) requireOwner(name);
    for (const auto& name : dependency.consumers) requireOwner(name);
  }
  for (const auto* endpoints : {&fixed.dataflow.mayPublish, &fixed.dataflow.mustFetch})
    for (const auto& endpoint : *endpoints) {
      if (endpoint.sourceKind == "ROLE") requireOwner(endpoint.producerRole);
      for (const auto& consumer : endpoint.consumerRoles) requireOwner(consumer);
    }
}

bool sameFixedDependency(const NativeDependencySpec& left, const NativeDependencySpec& right)
{
  if (std::tie(left.producers, left.consumers, left.topicPrefix, left.objectNameTemplate, left.tensors,
      left.operationKind, left.useNdnsfDataV1, left.collectiveOperationIndex, left.collectiveProducerRank,
      left.collectiveSourceLayoutDigest, left.collectiveTargetLayoutDigest, left.collectiveTensorDigest,
      left.segmentNaming.mode, left.segmentNaming.staticSegmentCount, left.segmentNaming.dynamicFallback) !=
      std::tie(right.producers, right.consumers, right.topicPrefix, right.objectNameTemplate, right.tensors,
      right.operationKind, right.useNdnsfDataV1, right.collectiveOperationIndex, right.collectiveProducerRank,
      right.collectiveSourceLayoutDigest, right.collectiveTargetLayoutDigest, right.collectiveTensorDigest,
      right.segmentNaming.mode, right.segmentNaming.staticSegmentCount, right.segmentNaming.dynamicFallback) ||
      (left.operationKind != "TOKEN_FEEDBACK" && left.keyScope != right.keyScope) ||
      left.dependencyId != right.dependencyId ||
      left.producerStepId != right.producerStepId ||
      left.producerSlotId != right.producerSlotId ||
      left.consumerStepId != right.consumerStepId ||
      left.consumerSlotId != right.consumerSlotId ||
      left.redistributions.size() != right.redistributions.size()) return false;
  for (std::size_t index = 0; index < left.redistributions.size(); ++index) {
    const auto& l = left.redistributions[index];
    const auto& r = right.redistributions[index];
    if (std::tie(l.producerRanks, l.consumerRanks, l.tensor, l.operation, l.epoch, l.integrityDigest,
        l.sourceLayoutDigest, l.targetLayoutDigest, l.axis, l.temporaryMemoryBytes, l.completeOutput) !=
        std::tie(r.producerRanks, r.consumerRanks, r.tensor, r.operation, r.epoch, r.integrityDigest,
        r.sourceLayoutDigest, r.targetLayoutDigest, r.axis, r.temporaryMemoryBytes, r.completeOutput)) return false;
  }
  return true;
}

bool sameFixedEndpointAtRound(const NativeTensorEndpointV3& left, const NativeTensorEndpointV3& right,
                              std::uint64_t expectedRound)
{
  return right.round == expectedRound &&
    std::tie(left.operation, left.sourceKind, left.producerRole, left.producerRank,
    left.consumerRole, left.consumerRoles, left.tensorId, left.bundleTensorNames, left.securityProfile, left.namingOperationStride) ==
    std::tie(right.operation, right.sourceKind, right.producerRole, right.producerRank,
    right.consumerRole, right.consumerRoles, right.tensorId, right.bundleTensorNames, right.securityProfile, right.namingOperationStride) &&
    (left.sourceKind == "APPLICATION_INPUT" ||
      std::tie(left.tensorDigest, left.layoutDigest, left.targetLayoutDigest) ==
      std::tie(right.tensorDigest, right.layoutDigest, right.targetLayoutDigest));
}

// GroupProjectionBuilder stores consecutive epochs for each base ROLE slot.
// Collapse only that exact pattern; arbitrary valid V3 flows remain supported.
void collapseFixedRoleEpochs(NativeFixedExecutionTemplateV1& fixed)
{
  const auto& generation = fixed.generation;
  if (fixed.dataflow.endpointRange) {
    validateNativeRoleDataflowContractV3(fixed.dataflow);
    validateTensorNamingStrideContract(fixed.dataflow, generation);
    fixed.dataflow.endpointRange.reset();
    fixed.expandRoleEpochs = true;
    return;
  }
  if (!generation.enabled || generation.streamingOperationStride == 0) return;
  const auto epochs = generation.maxGeneratedTokens + 1;
  const auto stride = generation.streamingOperationStride;
  if (epochs < 2 || epochs > 1026 || stride > (1U << 20)) return;
  bool hasRole = false;
  const auto collapse = [&](const auto& expanded, auto& base) {
    for (std::size_t index = 0; index < expanded.size();) {
      const auto& first = expanded[index];
      base.push_back(first);
      if (first.sourceKind != "ROLE") { ++index; continue; }
      hasRole = true;
      if (first.round >= stride || epochs > expanded.size() - index) return false;
      for (std::uint64_t epoch = 0; epoch < epochs; ++epoch)
        if (!sameFixedEndpointAtRound(first, expanded[index + epoch], first.round + epoch * stride)) return false;
      index += epochs;
    }
    return true;
  };
  std::vector<NativeTensorEndpointV3> publish, fetch;
  if (!collapse(fixed.dataflow.mayPublish, publish) ||
      !collapse(fixed.dataflow.mustFetch, fetch) || !hasRole) return;
  // Readiness must be for the retained prefill slots, not a future epoch.
  for (const auto& wait : fixed.dataflow.waitFor)
    for (const auto& digest : wait.endpointDigests)
      if (std::none_of(fetch.begin(), fetch.end(), [&](const auto& endpoint) {
            return endpoint.endpointDigest == digest;
          })) return;
  fixed.dataflow.mayPublish = std::move(publish);
  fixed.dataflow.mustFetch = std::move(fetch);
  fixed.expandRoleEpochs = true;
}

std::size_t expandedEndpointOffset(const std::vector<NativeTensorEndpointV3>& base,
                                   std::size_t slot, std::uint64_t epochs)
{
  std::size_t result = 0;
  for (std::size_t index = 0; index < slot; ++index)
    result += base[index].sourceKind == "ROLE" ? epochs : 1;
  return result;
}

void expandFixedRoleEpochs(NativeRoleDataflowContractV3& flow,
                           const NativeGenerationExecutionContractV1& generation)
{
  if (!generation.enabled || generation.maxGeneratedTokens == 0 || generation.maxGeneratedTokens > 1025 ||
      generation.streamingOperationStride == 0 || generation.streamingOperationStride > (1U << 20))
    throw std::invalid_argument("invalid invocation epoch expansion");
  const auto epochs = generation.maxGeneratedTokens + 1;
  const auto expand = [&](auto& base) {
    const auto count = expandedEndpointOffset(base, base.size(), epochs);
    if (count > (1U << 20) / 128)
      throw std::invalid_argument("generation endpoint expansion exceeds wire bounds");
    std::vector<NativeTensorEndpointV3> expanded;
    expanded.reserve(count);
    for (const auto& endpoint : base) {
      if (endpoint.sourceKind == "ROLE" &&
          (endpoint.namingOperationStride != generation.streamingOperationStride ||
           endpoint.round >= generation.streamingOperationStride ||
           generation.streamingOperationStride >
             (std::numeric_limits<std::uint64_t>::max() - endpoint.round) / (epochs - 1)))
        throw std::invalid_argument("fixed tensor naming stride or epoch expansion is invalid");
      const auto repetitions = endpoint.sourceKind == "ROLE" ? epochs : 1;
      for (std::uint64_t epoch = 0; epoch < repetitions; ++epoch) {
        auto current = endpoint;
        current.round += epoch * generation.streamingOperationStride;
        expanded.push_back(std::move(current));
      }
    }
    base = std::move(expanded);
  };
  expand(flow.mayPublish);
  expand(flow.mustFetch);
}

NativeFixedExecutionTemplateV1 normalizeExecutionTemplate(NativeFixedExecutionTemplateV1 value)
{
  validateTensorNamingStrideContract(value.dataflow, value.generation, false);
  for (auto& dependency : value.dependencies) {
    if (dependency.operationKind == "TOKEN_FEEDBACK") dependency.keyScope = "fixed-token-feedback";
    dependency.expectedSegments = 0;
    dependency.expectedBytes = 0;
  }
  auto& flow = value.dataflow;
  flow.endpointRange.reset();
  flow.requestId = "/fixed-template";
  flow.attempt = 1;
  flow.planDigest = fixedTemplateDigestPlaceholder();
  std::map<std::string, std::string> readinessBindings;
  const auto normalizeEndpoints = [&](auto& endpoints, const char* section) {
    std::size_t slot = 0;
    for (auto& endpoint : endpoints) {
      const auto oldDigest = endpoint.endpointDigest;
      endpoint.producerNamespace = endpoint.requester = endpoint.requestId = "/fixed-template";
      endpoint.attempt = 1;
      endpoint.planDigest = fixedTemplateDigestPlaceholder();
      endpoint.groupId = endpoint.groupEpoch = "fixed-template";
      endpoint.namingCapabilityDigest.clear();
      endpoint.publicRequestId.clear();
      endpoint.microbatch = 0;
      endpoint.segmentCount = 1;
      endpoint.noProgressDeadlineMs = endpoint.hardDeadlineMs = 1;
      endpoint.prefetchBundleBytes = endpoint.prefetchSegmentBytes = 0;
      endpoint.inlineFirstSegment = false;
      endpoint.segmentManifest.reset();
      endpoint.continuationSegmentManifest.reset();
      // The bounded prefill partition and its exact slice geometry are
      // invocation facts carried by the compact binding, not the fixed template.
      endpoint.prefillTokenCount = 0;
      endpoint.prefillTailSegmentManifest.reset();
      if (endpoint.sourceKind == "APPLICATION_INPUT")
        endpoint.tensorDigest = endpoint.layoutDigest = endpoint.targetLayoutDigest = fixedTemplateDigestPlaceholder();
      endpoint.manifestDigest = fixedTemplateDigestPlaceholder();
      endpoint.endpointDigest.clear();
      auto identity = jsonValue(endpoint);
      identity.erase("endpoint_digest");
      identity.erase("consumer_role");
      // Fixed interfaces can repeat across current microbatches. Bind the
      // template slot, not invocation state, to keep their identities unique.
      identity["template_slot"] = NativeJson::array({flow.role, section, slot++});
      endpoint.endpointDigest = nativePlanningDigest(nativeCanonicalJson(identity));
      readinessBindings.emplace(oldDigest, endpoint.endpointDigest);
    }
  };
  normalizeEndpoints(flow.mayPublish, "may_publish");
  normalizeEndpoints(flow.mustFetch, "must_fetch");
  for (auto& readiness : flow.waitFor)
    for (auto& digest : readiness.endpointDigests) digest = readinessBindings.at(digest);
  flow.dataflowDigest.clear();
  auto identity = jsonValue(flow);
  identity.erase("dataflow_digest");
  flow.dataflowDigest = nativePlanningDigest(nativeCanonicalJson(identity));
  if (value.generation.enabled) {
    // Retain only the model interface. Sampling and prefix state belong to
    // the invocation; their defaults never enter the fixed source body.
    const auto& original = value.generation;
    NativeGenerationExecutionContractV1 fixed;
    fixed.enabled = true;
    fixed.mode = original.mode;
    fixed.tokenInputName = original.tokenInputName;
    fixed.stateInputNames = original.stateInputNames;
    fixed.stateOutputNames = original.stateOutputNames;
    fixed.stateSuccessorMap = original.stateSuccessorMap;
    fixed.positionInputPolicy = original.positionInputPolicy;
    fixed.attentionMaskInputName = original.attentionMaskInputName;
    fixed.positionIdsInputName = original.positionIdsInputName;
    fixed.cachePositionInputName = original.cachePositionInputName;
    fixed.eosTokenIds = original.eosTokenIds;
    fixed.tokenizerDigest = original.tokenizerDigest;
    fixed.streamingOperationStride = original.streamingOperationStride;
    value.generation = std::move(fixed);
  }
  return value;
}

NativeFixedExecutionTemplateV1 fixedTemplateFromJson(const NativeJson& value,
                                                    bool trainingTemplate = false)
{
  NativeFixedExecutionTemplateV1 result;
  const bool withSteps = value.is_object() && value.contains("steps");
  const bool withLayout = value.is_object() && value.contains("stage_layout");
  const bool withInitials = value.is_object() && value.contains("state_initial_values");
  if (!value.is_object() ||
      value.size() != (withSteps ? 8U : 5U) + (withLayout ? 1U : 0U) +
                        (withInitials ? 1U : 0U) ||
      (withLayout && !withSteps) || (withInitials && !withSteps) ||
      (withSteps && (!value.at("steps").is_array() || value.at("steps").empty())) ||
      !value.at("dependencies").is_array() ||
      !value.at("expand_role_epochs").is_boolean())
    throw std::invalid_argument("invalid fixed execution template fields");
  if (withSteps) {
    result.steps = nativeStepsFromTypedJson(value.at("steps"));
    result.stepPlanVersion = value.at("step_plan_version").get<std::string>();
    result.tensorDegree = value.at("tensor_degree").get<std::uint64_t>();
  }
  if (withLayout) {
    result.stageLayout = nativeStageLayoutsFromJson(value.at("stage_layout"));
  }
  result.providerByRole = value.at("provider_by_role").get<std::map<std::string, std::string>>();
  result.expandRoleEpochs = value.at("expand_role_epochs").get<bool>();
  if (withInitials) {
    const auto& initials = value.at("state_initial_values");
    if (!initials.is_object() || initials.empty() || initials.size() > 4096)
      throw std::invalid_argument("fixed template state initial values are not bounded");
    for (const auto& item : initials.items()) {
      if (item.key().empty() || item.key().size() > 1024 || !item.value().is_string())
        throw std::invalid_argument(
          "fixed template state initial value has an invalid name or value");
      result.stateInitialValues.emplace(item.key(),
        nativeStateInitialValueFromSpelling(item.value().get<std::string>()));
    }
  }
  for (const auto& item : value.at("dependencies")) {
    auto dependency = dependencyFromV3Json(legacyTreeFromValue(item), trainingTemplate);
    const auto& naming = item.at("segment_naming");
    dependency.segmentNaming.mode = naming.at("mode").get<std::string>();
    dependency.segmentNaming.staticSegmentCount = naming.at("static_segment_count").get<std::size_t>();
    dependency.segmentNaming.dynamicFallback = naming.at("dynamic_fallback").get<bool>();
    result.dependencies.push_back(std::move(dependency));
  }
  for (const auto* endpoints : {"may_publish", "must_fetch"}) {
    for (const auto& endpoint : value.at("dataflow").at(endpoints)) {
      if (!endpoint.contains("naming_operation_stride") ||
          !endpoint.at("naming_operation_stride").is_number_unsigned())
        throw std::invalid_argument("fixed tensor naming stride is not UInt64");
    }
  }
  result.dataflow = dataflowFromV3Json(legacyTreeFromValue(value.at("dataflow")));
  const auto& generation = value.at("generation_interface");
  if (!generation.is_null()) {
    auto& fixed = result.generation;
    fixed.enabled = true;
    fixed.mode = generation.at("mode").get<std::string>();
    fixed.tokenInputName = generation.at("token_input_name").get<std::string>();
    fixed.stateInputNames = generation.at("state_input_names").get<std::vector<std::string>>();
    fixed.stateOutputNames = generation.at("state_output_names").get<std::vector<std::string>>();
    fixed.stateSuccessorMap = generation.at("state_successor_map").get<std::string>();
    fixed.positionInputPolicy = generation.at("position_input_policy").get<std::string>();
    fixed.attentionMaskInputName = generation.at("attention_mask_input_name").get<std::string>();
    fixed.positionIdsInputName = generation.at("position_ids_input_name").get<std::string>();
    fixed.cachePositionInputName = generation.at("cache_position_input_name").get<std::string>();
    fixed.eosTokenIds = generation.at("eos_token_ids").get<std::vector<std::int64_t>>();
    fixed.tokenizerDigest = generation.at("tokenizer_digest").get<std::string>();
    fixed.streamingOperationStride = generation.at("streaming_operation_stride").get<std::uint64_t>();
  }
  if (result.expandRoleEpochs) {
    if (!result.generation.enabled || result.generation.streamingOperationStride == 0 ||
        result.generation.streamingOperationStride > (1U << 20))
      throw std::invalid_argument("fixed epoch template requires a generation stride");
    bool hasRole = false;
    for (const auto* endpoints : {&result.dataflow.mayPublish, &result.dataflow.mustFetch})
      for (const auto& endpoint : *endpoints)
        if (endpoint.sourceKind == "ROLE") {
          hasRole = true;
          if (endpoint.round >= result.generation.streamingOperationStride)
            throw std::invalid_argument("fixed epoch template contains an expanded round");
        }
    if (!hasRole) throw std::invalid_argument("fixed epoch template has no ROLE slots");
  }
  auto normalized = normalizeExecutionTemplate(std::move(result));
  if (nativeCanonicalJson(fixedTemplateJson(normalized)) != nativeCanonicalJson(value))
    throw std::invalid_argument("fixed execution template is not canonical or contains invocation state");
  return normalized;
}

void requireOnlyBindingKeys(const NativeJson& value, std::initializer_list<const char*> keys)
{
  if (!value.is_object()) throw std::invalid_argument("invocation bindings must be an object");
  for (auto it = value.begin(); it != value.end(); ++it)
    if (std::none_of(keys.begin(), keys.end(), [&](const char* key) { return it.key() == key; }))
      throw std::invalid_argument("invocation bindings contain a fixed or unknown field");
}

std::uint64_t unsignedBinding(const NativeJson& value, const char* key)
{
  const auto& number = value.at(key);
  if (!number.is_number_unsigned()) throw std::invalid_argument("invocation binding is not an unsigned integer");
  return number.get<std::uint64_t>();
}

std::optional<TensorSegmentManifestGeometry>
segmentManifestBinding(const NativeJson& binding, const char* key)
{
  const auto shape = binding.find(key);
  if (shape == binding.end()) {
    return std::nullopt;
  }
  requireOnlyBindingKeys(*shape,
    {"source_segments", "max_source_segments", "segment_payload_bytes", "member_bytes"});
  const bool fixed = shape->contains("source_segments");
  const bool bounded = shape->contains("max_source_segments");
  const auto memberBytes = shape->contains("member_bytes")
    ? unsignedBinding(*shape, "member_bytes") : 0;
  if (!shape->is_object() || shape->size() != (memberBytes ? 3U : 2U) || fixed == bounded ||
      !shape->contains("segment_payload_bytes")) {
    throw std::invalid_argument("invalid invocation segment manifest fields");
  }
  const char* countKey = fixed ? "source_segments" : "max_source_segments";
  return makeSegmentManifestGeometry(unsignedBinding(*shape, countKey),
                                     unsignedBinding(*shape, "segment_payload_bytes"),
                                     bounded, memberBytes);
}

NativeJson dependencyBindingsJson(const std::vector<NativeDependencySpec>& dependencies)
{
  auto result = NativeJson::array();
  for (const auto& dependency : dependencies) {
    NativeJson binding{{"expected_segments", dependency.expectedSegments}, {"expected_bytes", dependency.expectedBytes}};
    if (dependency.operationKind == "TOKEN_FEEDBACK") binding["key_scope"] = dependency.keyScope;
    result.push_back(std::move(binding));
  }
  return result;
}

std::vector<NativeDependencySpec> bindFixedTemplateDependencies(
  const NativeJson& bindings, const NativeFixedExecutionTemplateV1& fixed)
{
  if (!bindings.is_array() || bindings.size() != fixed.dependencies.size())
    throw std::invalid_argument("invocation dependency binding count mismatch");
  auto dependencies = fixed.dependencies;
  for (std::size_t index = 0; index < dependencies.size(); ++index) {
    const auto& binding = bindings.at(index);
    auto& dependency = dependencies[index];
    requireOnlyBindingKeys(binding, {"expected_segments", "expected_bytes", "key_scope"});
    const bool feedback = dependency.operationKind == "TOKEN_FEEDBACK";
    if (binding.size() != (feedback ? 3U : 2U) || binding.contains("key_scope") != feedback)
      throw std::invalid_argument("invocation dependency binding fields mismatch");
    dependency.expectedSegments = unsignedBinding(binding, "expected_segments");
    dependency.expectedBytes = unsignedBinding(binding, "expected_bytes");
    if (feedback) {
      dependency.keyScope = binding.at("key_scope").get<std::string>();
      if (dependency.keyScope.empty()) throw std::invalid_argument("invocation feedback scope is empty");
    }
  }
  return dependencies;
}

NativeJson endpointBindingsJson(const std::vector<NativeTensorEndpointV3>& endpoints)
{
  auto result = NativeJson::array();
  for (const auto& endpoint : endpoints) {
    NativeJson binding{{"producer_namespace", endpoint.producerNamespace}, {"requester", endpoint.requester},
      {"group_id", endpoint.groupId}, {"group_epoch", endpoint.groupEpoch}, {"microbatch", endpoint.microbatch},
      {"segment_count", endpoint.segmentCount}, {"manifest_digest", endpoint.manifestDigest},
      {"endpoint_digest", endpoint.endpointDigest}, {"no_progress_deadline_ms", endpoint.noProgressDeadlineMs},
      {"hard_deadline_ms", endpoint.hardDeadlineMs}};
    if (endpoint.sourceKind == "APPLICATION_INPUT") {
      binding["tensor_digest"] = endpoint.tensorDigest;
      binding["layout_digest"] = endpoint.layoutDigest;
      binding["target_layout_digest"] = endpoint.targetLayoutDigest;
    }
    if (endpoint.prefetchBundleBytes != 0 || endpoint.prefetchSegmentBytes != 0) {
      binding["prefetch_bundle_bytes"] = endpoint.prefetchBundleBytes;
      binding["prefetch_segment_bytes"] = endpoint.prefetchSegmentBytes;
    }
    if (endpoint.inlineFirstSegment) binding["inline_first_segment"] = true;
    if (endpoint.segmentManifest) {
      binding["segment_manifest_v1"] = tensorSegmentManifestJson(*endpoint.segmentManifest);
    }
    if (endpoint.continuationSegmentManifest) {
      binding["continuation_segment_manifest_v1"] =
        tensorSegmentManifestJson(*endpoint.continuationSegmentManifest);
    }
    if (endpoint.prefillTokenCount != 0)
      binding["prefill_token_count_v1"] = endpoint.prefillTokenCount;
    if (endpoint.prefillTailSegmentManifest) {
      binding["prefill_tail_segment_manifest_v1"] =
        tensorSegmentManifestJson(*endpoint.prefillTailSegmentManifest);
    }
    result.push_back(std::move(binding));
  }
  return result;
}

NativeJson dataflowBindingsJson(const NativeRoleDataflowContractV3& flow)
{
  auto readiness = NativeJson::array();
  for (const auto& wait : flow.waitFor) readiness.push_back(wait.endpointDigests);
  NativeJson result{{"may_publish", endpointBindingsJson(flow.mayPublish)},
    {"must_fetch", endpointBindingsJson(flow.mustFetch)}, {"wait_for", std::move(readiness)},
    {"dataflow_digest", flow.dataflowDigest}};
  appendDataflowNamingBinding(result, flow);
  if (flow.endpointRange)
    result["endpoint_range"] = {{"epoch_count", flow.endpointRange->epochCount},
                                {"operation_stride", flow.endpointRange->operationStride}};
  return result;
}

NativeRoleDataflowContractV3 bindFixedTemplateDataflow(
  const NativeJson& bindings, const NativeSelectionProjectionV3& context,
  const NativeFixedExecutionTemplateV1& fixed)
{
  const bool compact = bindings.contains("endpoint_range");
  const auto namingCapability = bindings.value("naming_capability_digest", std::string{});
  const auto publicRequestId = bindings.value("public_request_id", std::string{});
  requireOnlyBindingKeys(bindings,
    {"may_publish", "must_fetch", "wait_for", "dataflow_digest", "endpoint_range",
     "naming_capability_digest", "public_request_id"});
  if (bindings.size() != 4U + compact + !namingCapability.empty() + !publicRequestId.empty())
    throw std::invalid_argument("invocation dataflow binding fields mismatch");
  auto flow = fixed.dataflow;
  if (compact) {
    const auto& range = bindings.at("endpoint_range");
    if (!fixed.expandRoleEpochs)
      throw std::invalid_argument("endpoint range has no fixed generation template");
    flow.endpointRange = NativeGenerationEndpointRangeV1{
      unsignedBinding(range, "epoch_count"), unsignedBinding(range, "operation_stride")};
  }
  else if (fixed.expandRoleEpochs) expandFixedRoleEpochs(flow, context.generationContract);
  flow.requestId = context.requestId;
  flow.attempt = context.attempt;
  flow.planDigest = context.planDigest;
  flow.dataflowDigest = bindings.at("dataflow_digest").get<std::string>();
  const auto bind = [&](auto& endpoints, const char* key) {
    const auto& values = bindings.at(key);
    if (!values.is_array() || values.size() != endpoints.size())
      throw std::invalid_argument("invocation endpoint binding count mismatch");
    for (std::size_t index = 0; index < endpoints.size(); ++index) {
      auto& endpoint = endpoints[index];
      const auto& binding = values.at(index);
      requireOnlyBindingKeys(binding, {"producer_namespace", "requester", "group_id", "group_epoch", "microbatch",
        "segment_count", "manifest_digest", "endpoint_digest", "no_progress_deadline_ms", "hard_deadline_ms",
        "tensor_digest", "layout_digest", "target_layout_digest", "prefetch_bundle_bytes", "prefetch_segment_bytes",
        "inline_first_segment", "segment_manifest_v1", "continuation_segment_manifest_v1",
        "prefill_token_count_v1", "prefill_tail_segment_manifest_v1"});
      const bool input = endpoint.sourceKind == "APPLICATION_INPUT";
      for (const auto* field : {"tensor_digest", "layout_digest", "target_layout_digest"})
        if (binding.contains(field) != input) throw std::invalid_argument("invocation input binding fields mismatch");
      endpoint.requestId = context.requestId;
      endpoint.publicRequestId = publicRequestId;
      endpoint.attempt = context.attempt;
      endpoint.planDigest = context.planDigest;
      endpoint.producerNamespace = binding.at("producer_namespace").get<std::string>();
      endpoint.requester = binding.at("requester").get<std::string>();
      endpoint.groupId = binding.at("group_id").get<std::string>();
      endpoint.groupEpoch = binding.at("group_epoch").get<std::string>();
      endpoint.microbatch = unsignedBinding(binding, "microbatch");
      endpoint.segmentCount = unsignedBinding(binding, "segment_count");
      endpoint.manifestDigest = binding.at("manifest_digest").get<std::string>();
      endpoint.endpointDigest = binding.at("endpoint_digest").get<std::string>();
      endpoint.noProgressDeadlineMs = unsignedBinding(binding, "no_progress_deadline_ms");
      endpoint.hardDeadlineMs = unsignedBinding(binding, "hard_deadline_ms");
      endpoint.prefetchBundleBytes = binding.contains("prefetch_bundle_bytes") ? unsignedBinding(binding, "prefetch_bundle_bytes") : 0;
      endpoint.prefetchSegmentBytes = binding.contains("prefetch_segment_bytes") ? unsignedBinding(binding, "prefetch_segment_bytes") : 0;
      if (binding.contains("prefetch_bundle_bytes") != binding.contains("prefetch_segment_bytes"))
        throw std::invalid_argument("invocation prefetch binding is incomplete");
      endpoint.inlineFirstSegment = binding.value("inline_first_segment", false);
      endpoint.segmentManifest = segmentManifestBinding(binding, "segment_manifest_v1");
      endpoint.continuationSegmentManifest = segmentManifestBinding(
        binding, "continuation_segment_manifest_v1");
      if (endpoint.continuationSegmentManifest && !compact)
        throw std::invalid_argument("continuation segment manifest requires a compact generation range");
      if (binding.contains("prefill_token_count_v1")) {
        const auto count = unsignedBinding(binding, "prefill_token_count_v1");
        if (count > std::numeric_limits<std::uint32_t>::max())
          throw std::invalid_argument("invocation prefill token count is out of range");
        endpoint.prefillTokenCount = static_cast<std::uint32_t>(count);
      }
      else {
        endpoint.prefillTokenCount = 0;
      }
      endpoint.prefillTailSegmentManifest = segmentManifestBinding(
        binding, "prefill_tail_segment_manifest_v1");
      if (endpoint.prefillTailSegmentManifest && !compact)
        throw std::invalid_argument("prefill tail manifest requires a compact generation range");
      if (!input) endpoint.namingCapabilityDigest = namingCapability;
      if (input) {
        endpoint.tensorDigest = binding.at("tensor_digest").get<std::string>();
        endpoint.layoutDigest = binding.at("layout_digest").get<std::string>();
        endpoint.targetLayoutDigest = binding.at("target_layout_digest").get<std::string>();
      }
    }
  };
  bind(flow.mayPublish, "may_publish");
  bind(flow.mustFetch, "must_fetch");
  const auto& readiness = bindings.at("wait_for");
  if (!readiness.is_array() || readiness.size() != flow.waitFor.size())
    throw std::invalid_argument("invocation readiness binding count mismatch");
  for (std::size_t index = 0; index < flow.waitFor.size(); ++index) {
    auto& digests = flow.waitFor[index].endpointDigests;
    const auto current = readiness.at(index).get<std::vector<std::string>>();
    if (current.size() != digests.size())
      throw std::invalid_argument("invocation readiness slot count mismatch");
    for (std::size_t slot = 0; slot < digests.size(); ++slot) {
      const auto found = std::find_if(fixed.dataflow.mustFetch.begin(), fixed.dataflow.mustFetch.end(),
        [&](const auto& endpoint) { return endpoint.endpointDigest == digests[slot]; });
      if (found == fixed.dataflow.mustFetch.end())
        throw std::invalid_argument("fixed readiness slot is missing");
      const auto offset = expandedEndpointOffset(fixed.dataflow.mustFetch,
        std::distance(fixed.dataflow.mustFetch.begin(), found),
        fixed.expandRoleEpochs && !compact ? context.generationContract.maxGeneratedTokens + 1 : 1);
      if (current[slot] != flow.mustFetch.at(offset).endpointDigest)
        throw std::invalid_argument("invocation readiness changed its fixed slot");
    }
    digests = current;
  }
  validateNativeRoleDataflowContractV3(flow);
  validateTensorNamingStrideContract(flow, context.generationContract);
  return flow;
}

NativeJson generationBindingsJson(const NativeGenerationExecutionContractV1& generation)
{
  NativeJson result{{"max_generated_tokens", generation.maxGeneratedTokens}, {"sampling_digest", generation.samplingDigest},
    {"sampling_mode", generation.samplingMode}, {"sampling_temperature", generation.samplingTemperature},
    {"sampling_top_k", generation.samplingTopK}, {"sampling_top_p", generation.samplingTopP},
    {"sampling_repetition_penalty", generation.samplingRepetitionPenalty}, {"sampling_seed", generation.samplingSeed},
    {"stop_strings", generation.stopStrings}, {"committed_prefix_token_ids", generation.committedPrefixTokenIds}};
  if (!generation.generationId.empty()) result["generation_id"] = generation.generationId;
  return result;
}

NativeJson selectionInvocationFields(const NativeSelectionProjectionV3& value,
                                    bool referenceExecutionRole = false)
{
  NativeJson root = {
    {"schema", "ndnsf-di-selection-v3"}, {"schema_version", 3},
    {"provider", value.provider}, {"request_id", value.requestId}, {"attempt", value.attempt},
    {"plan_core_digest", value.planCoreDigest}, {"plan_digest", value.planDigest},
    {"ack_closed_digest", value.ackClosedDigest}, {"offer_digest", value.offerDigest},
    {"security_policy_snapshot_digest", value.securityPolicySnapshotDigest},
    {"deadline_ms", value.deadlineMs}, {"group_capability_v1", value.groupCapabilityV1},
    {"execution_role", referenceExecutionRole
      ? NativeJson{{"role_id", value.executionRole.roleId}} : jsonValue(value.executionRole)},
    {"dataflow", referenceExecutionRole ? dataflowBindingsJson(value.dataflow) : jsonValue(value.dataflow)},
    {"device_binding", jsonValue(value.deviceBinding)},
    {"dependencies", referenceExecutionRole ? dependencyBindingsJson(value.plan.dependencies) : jsonArray(value.plan.dependencies)},
  };
  if (!value.requestContractDigest.empty()) root["request_contract_digest"] = value.requestContractDigest;
  if (value.automaticShapeSeed) {
    root["schema"] = "ndnsf-di-selection-v4";
    root["schema_version"] = 4;
    root["automatic_shape_seed"] = nativeAutomaticShapeSeedToJson(*value.automaticShapeSeed);
  }
  if (value.generationContract.enabled) root["generation_contract"] = referenceExecutionRole
    ? generationBindingsJson(value.generationContract) : jsonValue(value.generationContract);
  // Optional sealed training template. Omitted for every inference Selection so
  // legacy bytes and digests stay identical. `canonicalJson()` already returns
  // the typed template object.
  if (value.plan.training)
    root["training_template"] = value.plan.training->canonicalJson();
  if (value.conversationStateReference) root["conversation_state_reference"] = jsonValue(*value.conversationStateReference);
  if (value.conversationTurnBinding) root["conversation_turn_binding"] = jsonValue(*value.conversationTurnBinding);
  if (value.protectedKvRestore) root["protected_kv_restore"] = *value.protectedKvRestore;
  if (value.modelObjectKeys) root["model_object_keys"] = *value.modelObjectKeys;
  if (value.modelKeyPath) {
    const auto& path = *value.modelKeyPath;
    root["model_key_path"] = {path.family, path.size, path.quantization, path.revisionLabel};
  }
  if (value.hasGrantBinding) {
    root["grant_binding"] = {{"provider", value.provider}, {"request_id", value.requestId},
      {"attempt", value.attempt}, {"plan_core_digest", value.planCoreDigest},
      {"security_policy_snapshot_digest", value.securityPolicySnapshotDigest},
      {"protection_epoch", value.selectedRoleContract().protectionEpoch},
      {"grant_name", value.grantName}, {"grant_digest", value.grantDigest}};
    if (value.grantLeaseScope)
      root["grant_binding"]["lease_scope"] = jsonValue(*value.grantLeaseScope);
  }
  return root;
}

NativeJson compactEndpointBindings(const NativeJson& values)
{
  if (values.size() < 2) return values;
  auto common = values.front();
  for (const auto& value : values) {
    for (auto field = common.begin(); field != common.end();) {
      if (!value.contains(field.key()) || value.at(field.key()) != field.value())
        field = common.erase(field);
      else
        ++field;
    }
  }
  if (common.empty()) return values;
  auto entries = values;
  for (auto& entry : entries)
    for (auto field = common.begin(); field != common.end(); ++field) entry.erase(field.key());
  NativeJson compact{{"common", std::move(common)}, {"entries", std::move(entries)}};
  return nativeCanonicalJson(compact).size() < nativeCanonicalJson(values).size()
    ? compact : values;
}

constexpr std::size_t MAX_INVOCATION_WIRE_BYTES = 4U << 20;
constexpr std::size_t MAX_STATIC_ONNX_INVOCATION_BYTES = 8U << 20;

std::size_t
invocationExpansionLimit(const NativeFixedExecutionTemplateV1& execution)
{
  // Static CALL plans already own every endpoint in the verified fixed
  // template. The separate logical limit allows ordinary V2 common fields
  // to be restored without relaxing the protected Selection wire budget.
  if (!execution.generation.enabled && hasCanonicalOnnxEntries(execution))
    return MAX_STATIC_ONNX_INVOCATION_BYTES;
  return MAX_INVOCATION_WIRE_BYTES;
}

NativeJson expandInvocationBindings(const NativeJson& value,
                                    std::size_t maxExpandedBytes)
{
  const auto automaticEncoding = automaticInvocationEncoding(value);
  const bool automatic = !automaticEncoding.empty();
  if (automatic ? automaticEncoding != "compact" :
      (value.value("schema", std::string{}) != "ndnsf-di-selection-invocation-v2" ||
      !value.contains("schema_version") || !value.at("schema_version").is_number_integer() ||
      value.at("schema_version") != NativeJson(2)))
    throw std::invalid_argument("invalid compact invocation transport version");
  const auto encodedBytes = nativeCanonicalJson(value).size();
  if (encodedBytes > MAX_INVOCATION_WIRE_BYTES)
    throw std::invalid_argument("compact invocation exceeds wire bound");
  auto expandedBytes = encodedBytes;
  auto expanded = value;
  for (const auto* key : {"may_publish", "must_fetch"}) {
    auto& bindings = expanded.at("dataflow").at(key);
    if (bindings.is_array()) continue;
    requireOnlyBindingKeys(bindings, {"common", "entries"});
    if (bindings.size() != 2 || !bindings.at("common").is_object() ||
        !bindings.at("entries").is_array() || bindings.at("entries").empty())
      throw std::invalid_argument("invalid compact endpoint bindings");
    const auto& common = bindings.at("common");
    if (common.empty()) throw std::invalid_argument("compact endpoint common fields are empty");
    const auto commonBytes = nativeCanonicalJson(common).size() - 2;
    const auto& originalEntries = bindings.at("entries");
    std::size_t commas = 0;
    for (const auto& entry : originalEntries) {
      if (!entry.is_object()) throw std::invalid_argument("endpoint binding must be an object");
      commas += !entry.empty();
    }
    expandedBytes -= nativeCanonicalJson(bindings).size();
    const auto entriesBytes = nativeCanonicalJson(originalEntries).size();
    if (entriesBytes > maxExpandedBytes - expandedBytes ||
        commas > maxExpandedBytes - expandedBytes - entriesBytes)
      throw std::invalid_argument("expanded endpoint bindings exceed wire bound");
    expandedBytes += entriesBytes + commas;
    if (originalEntries.size() > (maxExpandedBytes - expandedBytes) / commonBytes)
      throw std::invalid_argument("expanded endpoint bindings exceed wire bound");
    expandedBytes += originalEntries.size() * commonBytes;
    auto entries = originalEntries;
    for (auto& entry : entries) {
      if (!entry.is_object()) throw std::invalid_argument("endpoint binding must be an object");
      for (auto field = common.begin(); field != common.end(); ++field) {
        if (entry.contains(field.key()))
          throw std::invalid_argument("compact endpoint binding repeats a common field");
        entry[field.key()] = field.value();
      }
    }
    bindings = std::move(entries);
  }
  if (automatic) expanded["binding_encoding"] = "explicit";
  else {
    expanded["schema"] = "ndnsf-di-selection-invocation-v1";
    expanded["schema_version"] = 1;
  }
  if (nativeCanonicalJson(expanded).size() > maxExpandedBytes)
    throw std::invalid_argument("expanded invocation exceeds wire bound");
  return expanded;
}

// V3/V4 admission charges the hypothetical V1 representation, including
// every repeated binding and comma. The first occurrence is already in legacy.
bool
fitsExpandedRange(const NativeJson& value)
{
  auto legacy = value;
  if (automaticInvocationEncoding(value) == "range")
    legacy["binding_encoding"] = "explicit";
  else {
    legacy["schema"] = "ndnsf-di-selection-invocation-v1";
    legacy["schema_version"] = 1;
  }
  auto& flow = legacy.at("dataflow");
  const auto epochs = unsignedBinding(flow.at("endpoint_range"), "epoch_count");
  flow.erase("endpoint_range");
  auto size = nativeCanonicalJson(legacy).size();
  if (size > MAX_INVOCATION_WIRE_BYTES || epochs < 2) return false;
  for (const auto* key : {"may_publish", "must_fetch"}) {
    std::size_t slots = 0;
    for (auto& binding : flow.at(key)) {
      const auto count = binding.contains("tensor_digest") ? 1 : epochs;
      if (count > (1U << 20) / 128 - slots) return false;
      slots += count;
      if (count == 1) continue;
      binding.erase("prefetch_bundle_bytes");
      binding.erase("prefetch_segment_bytes");
      const auto bytes = nativeCanonicalJson(binding).size() + 1;
      if (bytes > (MAX_INVOCATION_WIRE_BYTES - size) / (count - 1)) return false;
      size += bytes * (count - 1);
    }
  }
  return true;
}
} // namespace

/** Carry the sealed step template into the invocation's execution plan. A
 * template without steps leaves the plan on its legacy whole-role path.
 */
void bindFixedTemplateSteps(NativeExecutionPlan& plan,
                            const NativeFixedExecutionTemplateV1& fixed)
{
  if (fixed.steps.empty()) {
    if (!fixed.stepPlanVersion.empty() || fixed.tensorDegree != 1 || !fixed.stageLayout.empty())
      throw std::invalid_argument("fixed template has step metadata without steps");
    return;
  }
  const bool fixedV2 = fixed.stepPlanVersion == NATIVE_STEP_PLAN_VERSION_V2;
  if (fixed.stepPlanVersion.empty() || (!fixedV2 && fixed.tensorDegree < 2))
    throw std::invalid_argument("fixed template step plan metadata is incomplete");
  if (fixedV2 && fixed.stageLayout.empty())
    throw std::invalid_argument("a v2 fixed template must carry its stage layout");
  plan.steps = fixed.steps;
  plan.stepPlanVersion = fixed.stepPlanVersion;
  plan.tensorDegree = fixed.tensorDegree;
  plan.stateInitialValues = fixed.stateInitialValues;
  // Restore the stages with the steps: a Provider that read only the degree would give every
  // unit the plan-wide geometry again.
  plan.stageLayout = fixed.stageLayout;
  // The units named by a sealed template are the plan's roles, and the validation below
  // checks every step against that list. A template whose edges are all self feedback lists
  // no role through dependencies, so the roles must come from the steps before this check
  // rather than after it.
  for (const auto& step : plan.steps) {
    if (std::find(plan.roles.begin(), plan.roles.end(), step.unitId) == plan.roles.end())
      plan.roles.push_back(step.unitId);
  }
  // Validate the assembled plan, not just the template metadata. The template
  // was normalized when it was sealed, but the invocation's plan binds it to a
  // concrete role and dependency set, and that combination is what the Provider
  // would execute. Without this check a malformed template that somehow reached
  // the cache would be accepted as long as its metadata looked complete.
  plan.validateSteps();
}

void validateNativeSelectionInvocationBindingShapeV1(const NativeJson& value)
{
  const auto automaticEncoding = automaticInvocationEncoding(value);
  if (value.value("schema", std::string{}) == "ndnsf-di-selection-invocation-v2" ||
      automaticEncoding == "compact") {
    // The header can be checked before the Provider retrieves the fixed role.
    // The subsequent binding enforces the limit of that authenticated template.
    const auto limit = automaticEncoding.empty()
      ? MAX_STATIC_ONNX_INVOCATION_BYTES : MAX_INVOCATION_WIRE_BYTES;
    validateNativeSelectionInvocationBindingShapeV1(expandInvocationBindings(value, limit));
    return;
  }
  const auto schema = value.value("schema", std::string{});
  const bool lazyRange = schema == "ndnsf-di-selection-invocation-v5";
  const bool rangeInvocation = lazyRange || schema == "ndnsf-di-selection-invocation-v3" ||
                               automaticEncoding == "range";
  if (rangeInvocation && automaticEncoding.empty() && (!value.contains("schema_version") ||
      !value.at("schema_version").is_number_integer() ||
      value.at("schema_version") != (lazyRange ? 5 : 3)))
    throw std::invalid_argument("invalid range invocation transport version");
  const auto& dependencies = value.at("dependencies");
  if (!dependencies.is_array()) throw std::invalid_argument("invocation dependencies must be an array");
  for (const auto& binding : dependencies) {
    requireOnlyBindingKeys(binding, {"expected_segments", "expected_bytes", "key_scope"});
    unsignedBinding(binding, "expected_segments");
    unsignedBinding(binding, "expected_bytes");
    if (binding.contains("key_scope") && (!binding.at("key_scope").is_string() ||
        binding.at("key_scope").get<std::string>().empty()))
      throw std::invalid_argument("invocation feedback scope is invalid");
  }
  const auto& flow = value.at("dataflow");
  requireOnlyBindingKeys(flow,
    {"may_publish", "must_fetch", "wait_for", "dataflow_digest", "endpoint_range",
     "naming_capability_digest", "public_request_id"});
  const bool hasNamingCapability = flow.contains("naming_capability_digest");
  const bool hasPublicRequestId = flow.contains("public_request_id");
  if (hasPublicRequestId)
    (void)ndn_service_framework::makePublicNamingLabelComponent(
      flow.at("public_request_id").get<std::string>());
  if (hasNamingCapability &&
      (!flow.at("naming_capability_digest").is_string() ||
       !isSha256Digest(flow.at("naming_capability_digest").get<std::string>())))
    throw std::invalid_argument("invalid invocation naming capability digest");
  if (flow.contains("endpoint_range") != rangeInvocation ||
      flow.size() != 4U + rangeInvocation + hasNamingCapability + hasPublicRequestId ||
      !flow.at("dataflow_digest").is_string() ||
      !flow.at("wait_for").is_array())
    throw std::invalid_argument("invocation dataflow binding fields mismatch");
  if (rangeInvocation) {
    const auto& range = flow.at("endpoint_range");
    requireOnlyBindingKeys(range, {"epoch_count", "operation_stride"});
    const auto count = unsignedBinding(range, "epoch_count");
    const auto stride = unsignedBinding(range, "operation_stride");
    if (range.size() != 2 || count < 2 || count > MAX_NATIVE_GENERATED_TOKENS + 1 ||
        stride == 0 || stride > (1U << 20) ||
        !value.contains("generation_contract") ||
        unsignedBinding(value.at("generation_contract"), "max_generated_tokens") != count - 1 ||
        !isSha256Digest(flow.at("dataflow_digest").get<std::string>()))
      throw std::invalid_argument("invalid range invocation generation binding");
  }
  for (const auto& wait : flow.at("wait_for")) {
    if (!wait.is_array()) throw std::invalid_argument("invocation readiness bindings must be arrays");
    for (const auto& digest : wait)
      if (!digest.is_string()) throw std::invalid_argument("invocation readiness digest must be a string");
  }
  for (const auto* key : {"may_publish", "must_fetch"}) {
    if (!flow.at(key).is_array()) throw std::invalid_argument("invocation endpoint bindings must be arrays");
    for (const auto& binding : flow.at(key)) {
      requireOnlyBindingKeys(binding, {"producer_namespace", "requester", "group_id", "group_epoch", "microbatch",
        "segment_count", "manifest_digest", "endpoint_digest", "no_progress_deadline_ms", "hard_deadline_ms",
        "tensor_digest", "layout_digest", "target_layout_digest", "prefetch_bundle_bytes", "prefetch_segment_bytes",
        "inline_first_segment", "segment_manifest_v1", "continuation_segment_manifest_v1",
        "prefill_token_count_v1", "prefill_tail_segment_manifest_v1"});
      for (const auto* field : {"producer_namespace", "requester", "group_id", "group_epoch", "manifest_digest", "endpoint_digest"})
        if (!binding.at(field).is_string()) throw std::invalid_argument("invocation endpoint binding must be a string");
      if (rangeInvocation &&
          (!isSha256Digest(binding.at("manifest_digest").get<std::string>()) ||
           !isSha256Digest(binding.at("endpoint_digest").get<std::string>())))
        throw std::invalid_argument("range invocation endpoint digest is invalid");
      for (const auto* field : {"microbatch", "segment_count", "no_progress_deadline_ms", "hard_deadline_ms"})
        unsignedBinding(binding, field);
      for (const auto* field : {"tensor_digest", "layout_digest", "target_layout_digest"})
        if (binding.contains(field) && !binding.at(field).is_string())
          throw std::invalid_argument("invocation input binding must be a string");
      if (binding.contains("prefetch_bundle_bytes") != binding.contains("prefetch_segment_bytes"))
        throw std::invalid_argument("invocation prefetch binding is incomplete");
      if (binding.contains("prefetch_bundle_bytes")) {
        unsignedBinding(binding, "prefetch_bundle_bytes");
        unsignedBinding(binding, "prefetch_segment_bytes");
      }
      if (binding.contains("inline_first_segment") && !binding.at("inline_first_segment").is_boolean())
        throw std::invalid_argument("invocation inline binding must be boolean");
      (void)segmentManifestBinding(binding, "segment_manifest_v1");
      if (segmentManifestBinding(binding, "continuation_segment_manifest_v1") && !rangeInvocation)
        throw std::invalid_argument("continuation segment manifest requires a compact generation range");
      if (binding.contains("prefill_token_count_v1") &&
          unsignedBinding(binding, "prefill_token_count_v1") >
            std::numeric_limits<std::uint32_t>::max())
        throw std::invalid_argument("invocation prefill token count is out of range");
      if (segmentManifestBinding(binding, "prefill_tail_segment_manifest_v1") &&
          !rangeInvocation)
        throw std::invalid_argument("prefill tail manifest requires a compact generation range");
    }
  }
  if (value.contains("generation_contract"))
    requireOnlyBindingKeys(value.at("generation_contract"), {"max_generated_tokens", "sampling_digest", "sampling_mode",
      "sampling_temperature", "sampling_top_k", "sampling_top_p", "sampling_repetition_penalty", "sampling_seed",
      "stop_strings", "generation_id", "committed_prefix_token_ids"});
  if (rangeInvocation) {
    if (nativeCanonicalJson(value).size() > MAX_INVOCATION_WIRE_BYTES)
      throw std::invalid_argument("range invocation exceeds wire bound");
    if (lazyRange) {
      // V5 requires the fixed template and a group capability. Only the base
      // ports are stored. Bound cumulative work before any fixed-source I/O,
      // using the same operation limit as the signed capability decoder.
      if (!isSha256Digest(value.value("fixed_role_ref", std::string{})) ||
          value.value("group_capability_v1", std::string{}).empty())
        throw std::invalid_argument("lazy range requires fixed group authority");
      const auto epochs = unsignedBinding(flow.at("endpoint_range"), "epoch_count");
      for (const auto* key : {"may_publish", "must_fetch"}) {
        const auto slots = flow.at(key).size();
        if (slots > (1U << 20) / 128 || slots > (1U << 20) / epochs)
          throw std::invalid_argument("lazy range operation count exceeds bound");
      }
    }
    else if (!fitsExpandedRange(value)) {
      throw std::invalid_argument("expanded invocation exceeds wire bound");
    }
  }
}

namespace {
NativeJson
selectionProjectionValue(const NativeSelectionProjectionV3& value)
{
  auto root = selectionInvocationFields(value);
  if (!value.assemblyContract().tensorShardV1.empty()) {
    root["schema"] = NATIVE_TENSOR_SHARD_SELECTION_SCHEMA;
    root["schema_version"] = NATIVE_TENSOR_SHARD_SELECTION_VERSION;
  }
  if (value.plan.stepPlanVersion == NATIVE_STEP_PLAN_VERSION_V2)
    root["step_template_v2"] = nativeV2StepTemplateJson(value.plan);
  root["roles"] = NativeJson::array({jsonValue(value.selectedRoleContract())});
  root["assembly"] = jsonValue(value.assemblyContract());
  if (value.compactAssembly) {
    if (!sameGeneratedJson(root.at("roles").at(0), root.at("assembly")))
      throw std::invalid_argument("compact Selection assembly differs from its role");
    root.erase("assembly");
    root["assembly_same_as_role"] = true;
  }
  return root;
}
} // namespace

std::string nativeSelectionProjectionV3ToJson(const NativeSelectionProjectionV3& value)
{
  if (value.dataflow.endpointRange)
    throw std::invalid_argument("legacy Selection cannot carry compact endpoint ranges");
  const auto root = selectionProjectionValue(value);
  const auto wire = nativeCanonicalJson(root);
  // Keep the production decoder's complete role, grant and endpoint binding
  // checks, reusing the generated value instead of parsing our own wire twice.
  validateGeneratedSelectionValue(root, value, true);
  return wire;
}

NativeFixedRoleAssignmentV1::NativeFixedRoleAssignmentV1(
  std::string provider, std::string digest,
  std::shared_ptr<const NativeSelectionRoleV3> role,
  std::shared_ptr<const NativeFixedExecutionTemplateV1> executionTemplate)
  : m_provider(std::move(provider))
  , m_digest(std::move(digest))
  , m_role(std::move(role))
  , m_template(std::move(executionTemplate))
{
  ++detail::fixedAssignmentWork().roleBuilds;
  // These fields are already bound by the full projection validator and are
  // uniquely determined by the fixed role. Keep one typed cached snapshot.
  m_executionRole = {m_role->selectedRole, m_role->role, m_role->rank,
    m_role->layerBegin, m_role->layerEnd, m_role->backend,
    m_role->adapterId, m_role->adapterVersion};
}

bool NativeFixedRoleAssignmentV1::matchesExecutionTemplate(const NativeSelectionProjectionV3& projection) const
{
  const auto& fixed = *m_template;
  const auto& current = projection.dataflow;
  if (projection.provider != m_provider ||
      !sameAssembly(projection.selectedRoleContract(), *m_role) ||
      !sameAssembly(projection.assemblyContract(), *m_role) ||
      !sameFixedGeneration(projection.generationContract, fixed.generation) ||
      !nativeStepContractsEqualV1(projection.plan, fixed.stepPlanVersion,
                                  fixed.tensorDegree, fixed.steps) ||
      projection.plan.stateInitialValues != fixed.stateInitialValues ||
      projection.plan.stageLayout.size() != fixed.stageLayout.size() ||
      projection.plan.dependencies.size() != fixed.dependencies.size() ||
      current.role != fixed.dataflow.role || current.terminalResponseOwner != fixed.dataflow.terminalResponseOwner ||
      current.waitFor.size() != fixed.dataflow.waitFor.size()) return false;
  if (projection.providerOwnership().empty()) {
    if (fixed.providerByRole.size() != 1 || fixed.providerByRole.begin()->first != m_role->selectedRole ||
        fixed.providerByRole.begin()->second != m_provider) return false;
  }
  else if (projection.providerOwnership() != fixed.providerByRole) return false;
  for (std::size_t index = 0; index < fixed.stageLayout.size(); ++index)
    if (projection.plan.stageLayout[index].canonicalJson() !=
        fixed.stageLayout[index].canonicalJson()) return false;
  for (std::size_t index = 0; index < fixed.dependencies.size(); ++index)
    if (!sameFixedDependency(projection.plan.dependencies[index], fixed.dependencies[index])) return false;
  const auto generationEpochs = fixed.expandRoleEpochs ?
    projection.generationContract.maxGeneratedTokens + 1 : 1;
  if (fixed.expandRoleEpochs && (generationEpochs < 2 || generationEpochs > 1026)) return false;
  if (current.endpointRange && (!fixed.expandRoleEpochs ||
      current.endpointRange->epochCount != generationEpochs ||
      current.endpointRange->operationStride != fixed.generation.streamingOperationStride)) return false;
  const auto epochs = current.endpointRange ? 1 : generationEpochs;
  const auto sameEndpoints = [&](const auto& expanded, const auto& base) {
    if (expanded.size() != expandedEndpointOffset(base, base.size(), epochs)) return false;
    std::size_t index = 0;
    for (const auto& endpoint : base) {
      const auto repetitions = endpoint.sourceKind == "ROLE" ? epochs : 1;
      for (std::uint64_t epoch = 0; epoch < repetitions; ++epoch)
        if (!sameFixedEndpointAtRound(endpoint, expanded[index++],
              endpoint.round + epoch * fixed.generation.streamingOperationStride)) return false;
    }
    return true;
  };
  if (!sameEndpoints(current.mayPublish, fixed.dataflow.mayPublish) ||
      !sameEndpoints(current.mustFetch, fixed.dataflow.mustFetch)) return false;
  for (std::size_t index = 0; index < current.waitFor.size(); ++index) {
    const auto& left = current.waitFor[index];
    const auto& right = fixed.dataflow.waitFor[index];
    if (left.mode != right.mode || left.quorum != right.quorum ||
        left.endpointDigests.size() != right.endpointDigests.size()) return false;
    for (std::size_t endpoint = 0; endpoint < left.endpointDigests.size(); ++endpoint) {
      const auto l = std::find_if(current.mustFetch.begin(), current.mustFetch.end(),
        [&](const auto& value) { return value.endpointDigest == left.endpointDigests[endpoint]; });
      const auto r = std::find_if(fixed.dataflow.mustFetch.begin(), fixed.dataflow.mustFetch.end(),
        [&](const auto& value) { return value.endpointDigest == right.endpointDigests[endpoint]; });
      if (l == current.mustFetch.end() || r == fixed.dataflow.mustFetch.end() ||
          static_cast<std::size_t>(std::distance(current.mustFetch.begin(), l)) !=
            expandedEndpointOffset(fixed.dataflow.mustFetch,
              std::distance(fixed.dataflow.mustFetch.begin(), r), epochs)) return false;
    }
  }
  return true;
}

std::shared_ptr<const NativeFixedRoleAssignmentV1>
nativeFixedRoleAssignmentV1FromProjection(NativeSelectionProjectionV3 projection)
{
  // Cold-only proof of the full wire contract. This token grants no execution
  // authority; the Provider must still verify every current invocation.
  if (projection.dataflow.endpointRange)
    validateGeneratedSelectionValue(selectionProjectionValue(projection), projection, true);
  else
    (void)nativeSelectionProjectionV3ToJson(projection);
  // The projection's public owner can originate from a mutable shared_ptr.
  // Freeze our own cold snapshot so a foreign alias cannot change its digest.
  auto role = std::make_shared<const NativeSelectionRoleV3>(projection.selectedRoleContract());
  auto providerByRole = projection.providerOwnership();
  if (providerByRole.empty()) providerByRole.emplace(role->selectedRole, projection.provider);
  // The stages belong to the template for the same reason the steps do: a Provider that
  // restored only steps and the plan-wide degree would give every unit the wrong geometry.
  NativeFixedExecutionTemplateV1 configuration{std::move(providerByRole), projection.plan.dependencies,
    projection.dataflow, projection.generationContract, false, projection.plan.steps,
    projection.plan.stepPlanVersion, projection.plan.tensorDegree, projection.plan.stageLayout,
    projection.plan.stateInitialValues};
  collapseFixedRoleEpochs(configuration);
  auto executionTemplate = std::make_shared<const NativeFixedExecutionTemplateV1>(
    normalizeExecutionTemplate(std::move(configuration)));
  validateFixedTemplateProviderCover(*executionTemplate, role->selectedRole, projection.provider);
  const auto digest = nativePlanningDigest(nativeCanonicalJson(NativeJson{
    {"schema", role->automaticContractDigest.empty()
      ? "ndnsf-di-fixed-assignment-v1" : "ndnsf-di-fixed-assignment-v2"},
    {"provider", projection.provider},
    {"selected_role", role->selectedRole},
    {"role", jsonValue(*role)}, {"execution_template", fixedTemplateJson(*executionTemplate)}}));
  return std::make_shared<const NativeFixedRoleAssignmentV1>(
    NativeFixedRoleAssignmentV1(std::move(projection.provider), digest, std::move(role), std::move(executionTemplate)));
}

std::string nativeFixedRoleAssignmentV1ToJson(const NativeFixedRoleAssignmentV1& assignment)
{
  ++detail::fixedAssignmentWork().sourceEncodes;
  const bool automatic = !assignment.roleOwner()->automaticContractDigest.empty();
  return nativeCanonicalJson(NativeJson{{"schema", automatic
      ? "ndnsf-di-fixed-assignment-v2" : "ndnsf-di-fixed-assignment-v1"},
    {"schema_version", automatic ? 2 : 1}, {"provider", assignment.provider()},
    {"selected_role", assignment.roleOwner()->selectedRole},
    {"role", jsonValue(*assignment.roleOwner())},
    {"execution_template", fixedTemplateJson(*assignment.executionTemplate())}, {"digest", assignment.digest()}});
}

namespace {

constexpr std::size_t MAX_FIXED_SOURCE_WIRE = 4U << 20;
// The tiled 81-frame Wan VAE role template expands to about 54 MiB.
constexpr std::size_t MAX_FIXED_SOURCE_JSON = 56U << 20;
constexpr std::string_view FIXED_SOURCE_DEFLATE = "NDNSF-DI-FIXED-Z1";
constexpr std::size_t FIXED_SOURCE_HEADER = FIXED_SOURCE_DEFLATE.size() + 4;

bool
hasCanonicalOnnxEntries(const NativeFixedExecutionTemplateV1& execution)
{
  return std::any_of(execution.steps.begin(), execution.steps.end(),
                     [](const auto& step) { return !step.onnxNodeIndices.empty(); });
}

std::string
unpackFixedSource(std::string_view payload)
{
  if (payload.size() <= FIXED_SOURCE_HEADER)
    throw std::invalid_argument("packed fixed role source header is truncated");
  std::uint32_t size = 0;
  for (unsigned byte = 0; byte < 4; ++byte) {
    const auto value = static_cast<unsigned char>(payload[FIXED_SOURCE_DEFLATE.size() + byte]);
    size |= std::uint32_t{value} << (8 * byte);
  }
  if (size <= payload.size() || size > MAX_FIXED_SOURCE_JSON)
    throw std::invalid_argument("packed fixed role source expansion exceeds bounds");
  std::string json(size, '\0');
  uLongf decoded = size;
  uLong encoded = payload.size() - FIXED_SOURCE_HEADER;
  const auto status = uncompress2(reinterpret_cast<Bytef*>(json.data()), &decoded,
    reinterpret_cast<const Bytef*>(payload.data() + FIXED_SOURCE_HEADER), &encoded);
  if (status != Z_OK || decoded != size || encoded != payload.size() - FIXED_SOURCE_HEADER)
    throw std::invalid_argument("packed fixed role source is corrupt or has trailing bytes");
  return json;
}

} // namespace

std::string
nativeFixedRoleAssignmentV1ToWire(const NativeFixedRoleAssignmentV1& assignment)
{
  auto json = nativeFixedRoleAssignmentV1ToJson(assignment);
  if (hasCanonicalOnnxEntries(*assignment.executionTemplate()) &&
      json.size() > FIXED_SOURCE_HEADER && json.size() <= MAX_FIXED_SOURCE_JSON) {
    // Only the authenticated transport representation changes. The fixed
    // assignment digest still commits to the canonical decoded JSON fields.
    std::string packed(FIXED_SOURCE_DEFLATE);
    for (unsigned byte = 0; byte < 4; ++byte)
      packed.push_back(static_cast<char>((json.size() >> (8 * byte)) & 0xff));
    const auto capacity = std::min(MAX_FIXED_SOURCE_WIRE, json.size() - 1);
    packed.resize(capacity);
    uLongf encoded = capacity - FIXED_SOURCE_HEADER;
    const auto status = compress2(reinterpret_cast<Bytef*>(packed.data() + FIXED_SOURCE_HEADER),
      &encoded, reinterpret_cast<const Bytef*>(json.data()), json.size(), Z_DEFAULT_COMPRESSION);
    if (status == Z_OK) {
      packed.resize(FIXED_SOURCE_HEADER + encoded);
      return packed;
    }
  }
  if (json.size() > MAX_FIXED_SOURCE_WIRE)
    throw std::invalid_argument("fixed role recovery source exceeds wire limit");
  return json;
}

std::shared_ptr<const NativeFixedRoleAssignmentV1>
nativeFixedRoleAssignmentV1FromJson(std::istream& input)
{
  std::string wire;
  for (std::istreambuf_iterator<char> it(input), end; it != end; ++it) {
    if (wire.size() == MAX_FIXED_SOURCE_WIRE)
      throw std::invalid_argument("fixed role source exceeds wire limit");
    wire.push_back(*it);
  }
  if (wire.compare(0, FIXED_SOURCE_DEFLATE.size(), FIXED_SOURCE_DEFLATE) == 0)
    throw std::invalid_argument("fixed role JSON input contains a packed source");
  return nativeFixedRoleAssignmentV1FromWire(wire);
}

std::shared_ptr<const NativeFixedRoleAssignmentV1>
nativeFixedRoleAssignmentV1FromWire(std::string_view payload)
{
  ++detail::fixedAssignmentWork().sourceParses;
  if (payload.size() > MAX_FIXED_SOURCE_WIRE)
    throw std::invalid_argument("fixed role source exceeds wire limit");
  const bool packed = payload.substr(0, FIXED_SOURCE_DEFLATE.size()) == FIXED_SOURCE_DEFLATE;
  const auto wire = packed ? unpackFixedSource(payload) : std::string(payload);
  const auto root = nativeParseJson(wire, 64);
  const bool automatic = root.value("schema", std::string{}) == "ndnsf-di-fixed-assignment-v2";
  if (!root.is_object() || root.size() != 7 ||
      root.at("schema").get<std::string>() != (automatic
        ? "ndnsf-di-fixed-assignment-v2" : "ndnsf-di-fixed-assignment-v1") ||
      !root.at("schema_version").is_number_integer() ||
      root.at("schema_version") != NativeJson(automatic ? 2 : 1))
    throw std::invalid_argument("fixed role source schema mismatch");
  const auto provider = root.at("provider").get<std::string>();
  const auto selected = root.at("selected_role").get<std::string>();
  if (provider.empty() || provider.front() != '/' || selected.empty())
    throw std::invalid_argument("fixed role source scope is incomplete");
  const auto& roleJson = root.at("role");
  auto role = selectionRoleFromV3Json(legacyTreeFromValue(roleJson), selected);
  restoreSelectionRoleShapes(role, roleJson);
  if (automatic != !role.automaticContractDigest.empty())
    throw std::invalid_argument("fixed role automatic contract version mismatch");
  if (automatic) validateNativeAssembly(role);
  // Parsed positive integers are unsigned, while tensor dimensions are int64.
  // Compare canonical wire identity, retaining numeric versus symbolic types.
  if (nativeCanonicalJson(jsonValue(role)) != nativeCanonicalJson(roleJson))
    throw std::invalid_argument("fixed role source contains a noncanonical role contract");
  // The training flag is known from the role's sealed binding; the template's
  // dependency decoder needs it so a fan-out training edge needs no
  // redistribution.
  auto executionTemplate = std::make_shared<const NativeFixedExecutionTemplateV1>(
    fixedTemplateFromJson(root.at("execution_template"), role.trainingBinding.has_value()));
  if (packed && !hasCanonicalOnnxEntries(*executionTemplate))
    throw std::invalid_argument("packed fixed role source requires canonical ONNX entries");
  NativeExecutionPlan plan;
  plan.steps = executionTemplate->steps;
  plan.stageLayout = executionTemplate->stageLayout;
  validateNativeOnnxEntrySelection(plan, role);
  validateNativeQwenTensorAssembly(role, executionTemplate->stageLayout);
  validateFixedTemplateProviderCover(*executionTemplate, selected, provider);
  const auto digest = nativePlanningDigest(nativeCanonicalJson(NativeJson{
    {"schema", automatic ? "ndnsf-di-fixed-assignment-v2" : "ndnsf-di-fixed-assignment-v1"},
    {"provider", provider},
    {"selected_role", selected}, {"role", jsonValue(role)},
    {"execution_template", fixedTemplateJson(*executionTemplate)}}));
  if (!root.at("digest").is_string() || root.at("digest").get<std::string>() != digest)
    throw std::invalid_argument("fixed role source digest mismatch");
  return std::make_shared<const NativeFixedRoleAssignmentV1>(
  NativeFixedRoleAssignmentV1(provider, digest, std::make_shared<const NativeSelectionRoleV3>(std::move(role)),
      std::move(executionTemplate)));
}

std::string
detail::nativeRoleStepContractDigest(const NativeExecutionPlan& plan, std::string_view role)
{
  std::vector<NativeExecutionStepSpec> steps;
  for (const auto& step : plan.steps)
    if (step.unitId == role) steps.push_back(step);
  if (steps.empty())
    throw std::invalid_argument("selected role has no sealed execution steps");
  // `artifactEntry` is a plan-owned rebinding target: the cache reuses one
  // immutable artifact while the current plan supplies the entry id. Hashing it
  // here would rebuild the template for every invocation even though the
  // executable graph is identical.
  for (auto& step : steps) step.artifactEntry.clear();
  return nativePlanningDigest(nativeCanonicalJson(NativeJson{
    {"version", plan.stepPlanVersion}, {"tensor_degree", plan.tensorDegree},
    {"steps", nativeStepsJson(steps)}}));
}

bool nativeSelectionRoleContractsEqualV3(
  const NativeSelectionRoleV3& left, const NativeSelectionRoleV3& right)
{
  return sameAssembly(left, right);
}

bool
nativeStepContractsEqualV1(const NativeExecutionPlan& plan, std::string_view version,
                           std::uint64_t degree,
                           const std::vector<NativeExecutionStepSpec>& steps)
{
  return plan.stepPlanVersion == version && plan.tensorDegree == degree &&
    ((plan.steps.empty() && steps.empty()) || nativeStepsJson(plan.steps) == nativeStepsJson(steps));
}

bool nativeFixedDependencyContractsEqualV1(const NativeDependencySpec& left,
                                         const NativeDependencySpec& right)
{
  return sameFixedDependency(left, right);
}

bool nativeSelectionRoleContractsEqualExceptCertificatesV3(const NativeSelectionRoleV3& left,
  const NativeSelectionRoleV3& right, bool ignoreManifest, bool ignoreRecipe)
{
  return sameAssembly(left, right, !ignoreManifest, !ignoreRecipe);
}

bool nativeFixedGenerationInterfacesEqualV1(const NativeGenerationExecutionContractV1& left,
                                          const NativeGenerationExecutionContractV1& right)
{
  return sameFixedGeneration(left, right);
}

namespace {
void validateFixedRoleSource(const NativeFixedRoleSourceV1& source)
{
  if (source.dataName.empty() || source.dataName.front() != '/' || source.dataName.size() > 4096 ||
      !isSha256Digest(source.plaintextDigest) || source.plaintextSize == 0 ||
      source.plaintextSize > (4U << 20))
    throw std::invalid_argument("fixed role source identity or bounds are invalid");
}

bool
matchesLegacyFixedRoleName(const ndn::Name& name, std::size_t offset,
                           const std::string& role, const std::string& digest)
{
  return name.size() == offset + 10 &&
    name[offset] == ndn::name::Component("NDNSF-DI") &&
    name[offset + 1] == ndn::name::Component("assignment") &&
    name[offset + 2] == ndn::name::Component("model") &&
    name[offset + 4] == ndn::name::Component("ROLE") &&
    ndn_service_framework::matchesNamingLabelComponent(name[offset + 5], role) &&
    name[offset + 6] == ndn_service_framework::makeNamingDigestComponent(digest.substr(7)) &&
    name[offset + 7] == ndn::name::Component("PROTECTED");
}
} // namespace

void nativeValidateFixedRoleSourceProducer(const NativeFixedRoleSourceV1& source,
  const std::string& requester, const std::string& role)
{
  validateFixedRoleSource(source);
  const ndn::Name producer(requester);
  const ndn::Name name(source.dataName);
  const auto inferred = ndn_service_framework::ProtectedBlobManifest::inferDataProducer(name);
  const auto offset = producer.size();
  // The protected manifest authenticates the representation tail and model coordinates.
  // The caller separately checks the reference's plaintext commitment before installing the role.
  const bool semantic = name.size() == offset + 12 &&
    name[offset] == ndn::name::Component("NDNSF-DI") &&
    name[offset + 1] == ndn::name::Component("assignment") &&
    name[offset + 5] == ndn::name::Component("revision") &&
    name[offset + 7] == ndn::name::Component("role") &&
    ndn_service_framework::matchesNamingLabelComponent(name[offset + 8], role) &&
    name[offset + 9] == ndn::name::Component("rep");
  if (producer.empty() || !inferred || *inferred != producer ||
      (!semantic && !matchesLegacyFixedRoleName(name, offset, role, source.plaintextDigest)))
    throw std::invalid_argument("fixed source Producer, role or plaintext name commitment mismatch");
}

static std::string
nativeCapsuleUseId(const NativeSelectionProjectionV3& projection, bool stored)
{
  const auto& identity = projection.selectedRoleContract().modelManifestDigest;
  if (identity.size() != 71 || identity.compare(0, 7, "sha256:") != 0)
    throw std::invalid_argument("capsule table lacks verified model identity");
  return nativePlanningDigest(nativeCanonicalJson(NativeJson{
    {"attempt", projection.attempt},
    {"modelIdentity", identity},
    {"provider", projection.provider},
    {"requestId", projection.requestId},
    {"schema", "ndnsf-di-capsule-use-v1"},
    {"source", stored ? "stored" : "canonical"}})).substr(7);
}

void
nativeValidateModelObjectKeyTableName(const NativeFixedRoleSourceV1& source,
  const std::string& requester, bool stored, const NativeSelectionProjectionV3& projection)
{
  validateFixedRoleSource(source);
  const ndn::Name producer(requester);
  const ndn::Name name(source.dataName);
  const auto inferred = ndn_service_framework::ProtectedBlobManifest::inferDataProducer(name);
  if (producer.empty() || !inferred || *inferred != producer)
    throw std::invalid_argument("capsule table Producer mismatch");
  const auto offset = producer.size();
  // <User>/NDNSF-DI/key-capsule/<family>/<size>/<quant>/revision/<label>/source/<canonical|stored>/use/<UseId>
  //   /rep/<RepresentationId>/DATA
  const std::size_t capsuleTail = 14;
  if (name.size() == offset + capsuleTail &&
      name[offset] == ndn::name::Component("NDNSF-DI") &&
      name[offset + 1] == ndn::name::Component("key-capsule") &&
      name[offset + 7] == ndn::name::Component("source") &&
      name[offset + 8] == ndn::name::Component(stored ? "stored" : "canonical") &&
      name[offset + 9] == ndn::name::Component("use") &&
      name[offset + 11] == ndn::name::Component("rep") &&
      name[offset + 12].type() == ndn::tlv::GenericNameComponent &&
      name[offset + 12].value_size() == 32 &&
      name[offset + 13] == ndn::name::Component("DATA")) {
    const auto facts = projection.modelKeyPath.value_or(nativeModelPathFacts(
      projection.plan.modelName, std::string(), projection.plan.modelFamily, std::string()));
    const auto modelPath = ndn::Name().append(facts.family).append(facts.size)
      .append(facts.quantization).append("revision").append(facts.revisionLabel);
    if (name.getSubName(offset + 2, modelPath.size()) != modelPath ||
        !ndn_service_framework::matchesNamingLabelComponent(
          name[offset + 10], nativeCapsuleUseId(projection, stored)))
      throw std::invalid_argument("capsule table name differs from the current model or use");
    return;
  }
  // A capsule published before this shape keeps its assignment name and stays readable.
  if (!matchesLegacyFixedRoleName(name, offset, projection.selectedRoleContract().selectedRole,
                                  source.plaintextDigest))
    throw std::invalid_argument("capsule table name does not match its source kind");
}

ndn_service_framework::PublishedContentName nativeFixedRoleSourceContentName(
  const NativeSelectionProjectionV3& projection, const NativeFixedRoleAssignmentV1& fixed)
{
  if (!fixed.matchesExecutionTemplate(projection))
    throw std::invalid_argument("fixed source metadata differs from its execution owner");
  ndn_service_framework::PublishedContentName content;
  content.kind = ndn_service_framework::ContentDataKind::Assignment;
  content.semanticRole = ndn_service_framework::ContentSemanticRole::FixedAssignment;
  content.label = fixed.roleOwner()->selectedRole;
  content.modelName = projection.plan.modelName;
  const auto& modelIdentity = fixed.roleOwner()->modelManifestDigest;
  if (modelIdentity.size() != 71 || modelIdentity.compare(0, 7, "sha256:") != 0)
    throw std::invalid_argument("fixed role source lacks verified model identity");
  content.modelIdentity = modelIdentity.substr(7);
  const auto facts = projection.modelKeyPath.value_or(nativeModelPathFacts(
    projection.plan.modelName, {}, projection.plan.modelFamily, fixed.roleOwner()->quantization));
  content.modelFamily = facts.family;
  content.modelSize = facts.size;
  content.quantization = facts.quantization;
  content.sourceRevisionLabel = facts.revisionLabel;
  content.encode();
  return content;
}

ndn_service_framework::PublishedContentName
nativeCapsuleContentName(const NativeSelectionProjectionV3& projection,
                         const NativeFixedRoleAssignmentV1& fixed, const bool stored)
{
  if (!fixed.matchesExecutionTemplate(projection))
    throw std::invalid_argument("capsule table metadata differs from its execution owner");
  ndn_service_framework::PublishedContentName content;
  content.kind = ndn_service_framework::ContentDataKind::Assignment;
  content.semanticRole = stored ? ndn_service_framework::ContentSemanticRole::StoredCapsule
                                : ndn_service_framework::ContentSemanticRole::CanonicalCapsule;
  content.modelName = projection.plan.modelName;
  const auto& modelIdentity = fixed.roleOwner()->modelManifestDigest;
  content.modelIdentity = modelIdentity.substr(7);
  const auto facts = projection.modelKeyPath.value_or(nativeModelPathFacts(
    projection.plan.modelName, std::string(), projection.plan.modelFamily, std::string()));
  content.modelFamily = facts.family;
  content.modelSize = facts.size;
  content.quantization = facts.quantization;
  content.sourceRevisionLabel = facts.revisionLabel;
  content.useId = nativeCapsuleUseId(projection, stored);
  content.encode();
  return content;
}

namespace {
NativeJson
makeSelectionInvocationValue(
  const NativeSelectionProjectionV3& projection,
  const NativeFixedRoleAssignmentV1& fixedAssignment,
  const NativeFixedRoleSourceV1* source)
{
  if (!fixedAssignment.matchesExecutionTemplate(projection))
    throw std::invalid_argument("invocation cannot reuse a different fixed execution template");
  validateNativeRoleDataflowContractV3(projection.dataflow);
  validateTensorNamingStrideContract(projection.dataflow, projection.generationContract);
  if (projection.dataflow.requestId != projection.requestId || projection.dataflow.attempt != projection.attempt ||
      projection.dataflow.planDigest != projection.planDigest)
    throw std::invalid_argument("invocation dataflow current identity mismatch");
  if (projection.provider != fixedAssignment.provider() ||
      !sameAssembly(projection.selectedRoleContract(), *fixedAssignment.roleOwner()) ||
      !sameAssembly(projection.assemblyContract(), *fixedAssignment.roleOwner())) {
    throw std::invalid_argument("invocation cannot reuse a different fixed role");
  }
  const auto& currentRole = projection.executionRole;
  const auto& cachedRole = fixedAssignment.executionRole();
  if (std::tie(currentRole.roleId, currentRole.stageId, currentRole.rank,
               currentRole.layerBegin, currentRole.layerEnd, currentRole.backend,
               currentRole.adapterId, currentRole.adapterVersion) !=
      std::tie(cachedRole.roleId, cachedRole.stageId, cachedRole.rank,
               cachedRole.layerBegin, cachedRole.layerEnd, cachedRole.backend,
               cachedRole.adapterId, cachedRole.adapterVersion))
    throw std::invalid_argument("invocation cannot reuse a different execution role");
  auto root = selectionInvocationFields(projection, true);
  if (projection.automaticShapeSeed) {
    root["schema"] = "ndnsf-di-selection-invocation-v4";
    root["schema_version"] = 4;
    root["binding_encoding"] = projection.dataflow.endpointRange ? "range" : "explicit";
  }
  else {
    root["schema"] = projection.dataflow.endpointRange ?
      "ndnsf-di-selection-invocation-v3" : "ndnsf-di-selection-invocation-v1";
    root["schema_version"] = projection.dataflow.endpointRange ? 3 : 1;
  }
  root["fixed_role_ref"] = fixedAssignment.digest();
  if (source) {
    validateFixedRoleSource(*source);
    root["fixed_role_source"] = {{"data_name", source->dataName},
      {"plaintext_digest", source->plaintextDigest}, {"plaintext_size", source->plaintextSize}};
  }
  // Preserve the existing wire version wherever the legacy allocation fits.
  if (projection.dataflow.endpointRange && !projection.automaticShapeSeed &&
      !fitsExpandedRange(root)) {
    root["schema"] = "ndnsf-di-selection-invocation-v5";
    root["schema_version"] = 5;
  }
  // No role expansion or typed role parse on this path.
  decodeSelectionProjectionV3(root, legacySelectionTree(root, true),
    projection.executionRole.roleId, nullptr, false, &fixedAssignment);
  return root;
}
} // namespace

std::string nativeSelectionInvocationV1ToJson(
  const NativeSelectionProjectionV3& projection,
  const NativeFixedRoleAssignmentV1& fixedAssignment,
  const NativeFixedRoleSourceV1* source)
{
  if (projection.dataflow.endpointRange)
    throw std::invalid_argument("legacy invocation cannot carry compact endpoint ranges");
  return nativeCanonicalJson(makeSelectionInvocationValue(projection, fixedAssignment, source));
}

std::string
nativeSelectionInvocationV2ToJson(
  const NativeSelectionProjectionV3& projection,
  const NativeFixedRoleAssignmentV1& fixedAssignment,
  const NativeFixedRoleSourceV1* source)
{
  if (projection.dataflow.endpointRange)
    throw std::invalid_argument("legacy invocation cannot carry compact endpoint ranges");
  auto root = makeSelectionInvocationValue(projection, fixedAssignment, source);
  const bool measure = detail::nativePhaseStarted().enabled;
  // Reject at the producer before publication if the reader's expanded bound
  // would fail, even when the compact transport itself would fit.
  const auto expandedBytes = nativeCanonicalJson(root).size();
  if (expandedBytes > invocationExpansionLimit(*fixedAssignment.executionTemplate()))
    throw std::invalid_argument("expanded invocation exceeds wire bound");
  const auto expandedDataflowBytes = measure ? nativeCanonicalJson(root.at("dataflow")).size() : 0;
  for (const auto* key : {"may_publish", "must_fetch"})
    root["dataflow"][key] = compactEndpointBindings(root.at("dataflow").at(key));
  if (projection.automaticShapeSeed) root["binding_encoding"] = "compact";
  else {
    root["schema"] = "ndnsf-di-selection-invocation-v2";
    root["schema_version"] = 2;
  }
  const auto wire = nativeCanonicalJson(root);
  if (wire.size() > MAX_INVOCATION_WIRE_BYTES)
    throw std::invalid_argument("compact invocation exceeds wire bound");
  if (measure) {
    logRuntimeEvidence("NDNSF_DI_INVOCATION_WIRE requestId=" + projection.requestId +
      " role=" + projection.executionRole.roleId + " version=2 wire_bytes=" +
      std::to_string(wire.size()) + " expanded_endpoint_wire_bytes=" +
      std::to_string(expandedBytes) + " expanded_dataflow_bytes=" +
      std::to_string(expandedDataflowBytes) + " compact_dataflow_bytes=" +
      std::to_string(nativeCanonicalJson(root.at("dataflow")).size()) +
      " group_capability_hex_bytes=" + std::to_string(projection.groupCapabilityV1.size()));
  }
  return wire;
}

std::string
nativeSelectionInvocationV3ToJson(
  const NativeSelectionProjectionV3& projection,
  const NativeFixedRoleAssignmentV1& fixedAssignment,
  const NativeFixedRoleSourceV1* source)
{
  if (!projection.dataflow.endpointRange)
    throw std::invalid_argument("range invocation requires compact endpoint ranges");
  const auto root = makeSelectionInvocationValue(projection, fixedAssignment, source);
  // Both producer and consumer use the same bounded logical allocation guard.
  validateNativeSelectionInvocationBindingShapeV1(root);
  return nativeCanonicalJson(root);
}

NativeSelectionProjectionV3 nativeSelectionInvocationV1FromJson(
  std::istream& input, const std::string& selectedRole,
  const NativeFixedRoleAssignmentV1& fixedAssignment)
{
  const std::string wire{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
  auto root = nativeParseJson(wire, 64);
  if (root.value("schema", std::string{}) == "ndnsf-di-selection-invocation-v2" ||
      automaticInvocationEncoding(root) == "compact")
    root = expandInvocationBindings(root,
      invocationExpansionLimit(*fixedAssignment.executionTemplate()));
  return decodeSelectionProjectionV3(root, legacyTreeFromValue(root), selectedRole,
    nullptr, false, &fixedAssignment);
}

NativeFixedRoleAssignmentCache::NativeFixedRoleAssignmentCache(
  std::size_t capacity, std::chrono::milliseconds retention)
  : m_capacity(capacity), m_retention(retention)
{
  if (capacity == 0 || capacity > 1024 || retention.count() <= 0 ||
      retention > std::chrono::hours(24)) {
    throw std::invalid_argument("fixed role cache capacity or retention is invalid");
  }
}

void NativeFixedRoleAssignmentCache::validateScope(
  const std::string& requester, const std::string& service)
{
  if (requester.empty() || requester.front() != '/' ||
      service.empty() || service.front() != '/') {
    throw std::invalid_argument("fixed role cache requires authenticated requester/service scope");
  }
}

void NativeFixedRoleAssignmentCache::pruneExpired(std::chrono::steady_clock::time_point now,
  const std::shared_ptr<NativeWorkStatistics>& statistics)
{
  // A serving lease may supply a release callback; do not classify it as pure local work.
  NativeWorkScope release(statistics, "fixed-cache-release", NativeWorkKind::UNCLASSIFIED);
  for (auto it = m_entries.begin(); it != m_entries.end();) {
    if (it->second.expires <= now) {
      it = m_entries.erase(it);
      if (statistics) statistics->addCount("fixedRole.cacheEntriesErased", 1);
    }
    else ++it;
  }
}

std::shared_ptr<const NativeFixedRoleAssignmentV1> NativeFixedRoleAssignmentCache::find(
  const std::string& requester, const std::string& service,
  const std::string& provider, const std::string& role, const std::string& digest,
  const std::shared_ptr<NativeWorkStatistics>& statistics)
{
  NativeWorkScope work(statistics, "fixed-cache-lookup", NativeWorkKind::LOCAL);
  validateScope(requester, service);
  NativeWorkScope wait(statistics, "fixed-cache-lock", NativeWorkKind::WAIT);
  std::lock_guard<std::mutex> lock(m_mutex);
  wait.finish();
  pruneExpired(std::chrono::steady_clock::now(), statistics);
  const auto it = m_entries.find(Key{requester, service, provider, role});
  return it != m_entries.end() && it->second.assignment && it->second.assignment->digest() == digest
    ? it->second.assignment : nullptr;
}

std::shared_ptr<const NativeFixedRoleAssignmentV1> NativeFixedRoleAssignmentCache::findMatching(
  const std::string& requester, const std::string& service,
  const std::string& provider, const NativeSelectionRoleV3& role,
  const std::shared_ptr<NativeWorkStatistics>& statistics)
{
  NativeWorkScope work(statistics, "fixed-cache-lookup", NativeWorkKind::LOCAL);
  validateScope(requester, service);
  NativeWorkScope wait(statistics, "fixed-cache-lock", NativeWorkKind::WAIT);
  std::lock_guard<std::mutex> lock(m_mutex);
  wait.finish();
  pruneExpired(std::chrono::steady_clock::now(), statistics);
  const auto it = m_entries.find(Key{requester, service, provider, role.selectedRole});
  return it != m_entries.end() && it->second.assignment && sameAssembly(role, *it->second.assignment->roleOwner())
    ? it->second.assignment : nullptr;
}

std::shared_ptr<const NativeFixedRoleAssignmentV1> NativeFixedRoleAssignmentCache::findMatching(
  const std::string& requester, const std::string& service,
  const NativeSelectionProjectionV3& projection,
  const std::shared_ptr<NativeWorkStatistics>& statistics)
{
  NativeWorkScope work(statistics, "fixed-cache-lookup", NativeWorkKind::LOCAL);
  validateScope(requester, service);
  NativeWorkScope wait(statistics, "fixed-cache-lock", NativeWorkKind::WAIT);
  std::lock_guard<std::mutex> lock(m_mutex);
  wait.finish();
  pruneExpired(std::chrono::steady_clock::now(), statistics);
  const auto it = m_entries.find(Key{requester, service, projection.provider, projection.selectedRoleContract().selectedRole});
  return it != m_entries.end() && it->second.assignment && it->second.assignment->matchesExecutionTemplate(projection)
    ? it->second.assignment : nullptr;
}

std::shared_ptr<const NativeFixedRoleAssignmentV1> NativeFixedRoleAssignmentCache::remember(
  const std::string& requester, const std::string& service,
  std::shared_ptr<const NativeFixedRoleAssignmentV1> assignment,
  const std::shared_ptr<NativeWorkStatistics>& statistics)
{
  NativeWorkScope work(statistics, "fixed-cache-install", NativeWorkKind::UNCLASSIFIED);
  validateScope(requester, service);
  if (!assignment) throw std::invalid_argument("fixed role cache cannot install a null owner");
  NativeWorkScope wait(statistics, "fixed-cache-lock", NativeWorkKind::WAIT);
  std::lock_guard<std::mutex> lock(m_mutex);
  wait.finish();
  const auto now = std::chrono::steady_clock::now();
  pruneExpired(now, statistics);
  const Key key{requester, service, assignment->provider(), assignment->roleOwner()->selectedRole};
  const auto existing = m_entries.find(key);
  if (existing != m_entries.end()) {
    if (existing->second.assignment && existing->second.assignment->digest() == assignment->digest())
      return existing->second.assignment;
    m_entries.erase(existing);
    if (statistics) statistics->addCount("fixedRole.cacheEntriesErased", 1);
  }
  while (m_entries.size() >= m_capacity) {
    const auto oldest = std::min_element(m_entries.begin(), m_entries.end(),
      [](const auto& left, const auto& right) { return left.second.expires < right.second.expires; });
    m_entries.erase(oldest);
    if (statistics) statistics->addCount("fixedRole.cacheEntriesErased", 1);
  }
  m_entries.emplace(key, Entry{assignment, now + m_retention, {}, {}});
  return assignment;
}

std::shared_ptr<const NativeFixedRoleSourceV1> NativeFixedRoleAssignmentCache::source(
  const std::string& requester, const std::string& service,
  const NativeFixedRoleAssignmentV1& assignment,
  const std::shared_ptr<NativeWorkStatistics>& statistics)
{
  NativeWorkScope work(statistics, "fixed-cache-lookup", NativeWorkKind::LOCAL);
  validateScope(requester, service);
  NativeWorkScope wait(statistics, "fixed-cache-lock", NativeWorkKind::WAIT);
  std::lock_guard<std::mutex> lock(m_mutex);
  wait.finish();
  pruneExpired(std::chrono::steady_clock::now(), statistics);
  const auto it = m_entries.find(Key{requester, service, assignment.provider(), assignment.roleOwner()->selectedRole});
  return it != m_entries.end() && it->second.assignment && it->second.assignment->digest() == assignment.digest()
    ? it->second.source : nullptr;
}

std::shared_ptr<const NativeFixedRoleSourceV1> NativeFixedRoleAssignmentCache::rememberSource(
  const std::string& requester, const std::string& service,
  const NativeFixedRoleAssignmentV1& assignment, NativeFixedRoleSourceV1 source,
  const std::shared_ptr<NativeWorkStatistics>& statistics)
{
  NativeWorkScope work(statistics, "fixed-cache-install", NativeWorkKind::UNCLASSIFIED);
  validateScope(requester, service);
  nativeValidateFixedRoleSourceProducer(source, requester, assignment.roleOwner()->selectedRole);
  auto published = std::make_shared<const NativeFixedRoleSourceV1>(std::move(source));
  NativeWorkScope wait(statistics, "fixed-cache-lock", NativeWorkKind::WAIT);
  std::lock_guard<std::mutex> lock(m_mutex);
  wait.finish();
  pruneExpired(std::chrono::steady_clock::now(), statistics);
  const auto it = m_entries.find(Key{requester, service, assignment.provider(), assignment.roleOwner()->selectedRole});
  if (it == m_entries.end() || !it->second.assignment || it->second.assignment->digest() != assignment.digest()) {
    // A concurrent model change may replace the slot while publication runs.
    // The current operation still retains its own valid source serving pin.
    return published;
  }
  if (!it->second.source) it->second.source = published;
  return it->second.source;
}

std::shared_ptr<const NativeFixedPlacementCoreV1> NativeFixedRoleAssignmentCache::placementCore(
  const std::string& requester, const std::string& service,
  const std::shared_ptr<NativeWorkStatistics>& statistics)
{
  NativeWorkScope work(statistics, "fixed-cache-lookup", NativeWorkKind::LOCAL);
  validateScope(requester, service);
  NativeWorkScope wait(statistics, "fixed-cache-lock", NativeWorkKind::WAIT);
  std::lock_guard<std::mutex> lock(m_mutex);
  wait.finish();
  pruneExpired(std::chrono::steady_clock::now(), statistics);
  const auto found = m_entries.find(Key{requester, service, "", ""});
  return found == m_entries.end() ? nullptr : found->second.placementCore;
}

void NativeFixedRoleAssignmentCache::rememberPlacementCore(const std::string& requester,
  const std::string& service, std::shared_ptr<const NativeFixedPlacementCoreV1> owner,
  const std::shared_ptr<NativeWorkStatistics>& statistics)
{
  NativeWorkScope work(statistics, "fixed-cache-install", NativeWorkKind::UNCLASSIFIED);
  validateScope(requester, service);
  if (!owner) throw std::invalid_argument("fixed core cache cannot install a null owner");
  NativeWorkScope wait(statistics, "fixed-cache-lock", NativeWorkKind::WAIT);
  std::lock_guard<std::mutex> lock(m_mutex);
  wait.finish();
  const auto now = std::chrono::steady_clock::now();
  pruneExpired(now, statistics);
  const Key key{requester, service, "", ""};
  const auto found = m_entries.find(key);
  if (found != m_entries.end() && found->second.placementCore == owner) return;
  if (m_entries.erase(key) != 0 && statistics)
    statistics->addCount("fixedRole.cacheEntriesErased", 1);
  while (m_entries.size() >= m_capacity) {
    const auto oldest = std::min_element(m_entries.begin(), m_entries.end(),
      [](const auto& left, const auto& right) { return left.second.expires < right.second.expires; });
    m_entries.erase(oldest);
    if (statistics) statistics->addCount("fixedRole.cacheEntriesErased", 1);
  }
  m_entries.emplace(key, Entry{{}, now + m_retention, {}, std::move(owner)});
}

void NativeFixedRoleAssignmentCache::clear()
{
  std::lock_guard<std::mutex> lock(m_mutex);
  m_entries.clear();
}

namespace {
void validateAssemblyStringEncoding(const std::string& text)
{
  if (std::any_of(text.begin(), text.end(), [](unsigned char c) { return c >= 0x80; }))
    (void)nativeCanonicalJson(NativeJson(text));
}

void validateAssemblyEncoding(const NativeJson& value)
{
  const auto isAscii = [](const std::string& text) {
    return std::all_of(text.begin(), text.end(), [](unsigned char c) { return c < 0x80; });
  };
  if (value.is_object()) {
    for (auto it = value.begin(); it != value.end(); ++it) {
      if (!isAscii(it.key())) (void)nativeCanonicalJson(NativeJson(it.key()));
      validateAssemblyEncoding(it.value());
    }
  }
  else if (value.is_array()) {
    for (const auto& item : value) validateAssemblyEncoding(item);
  }
  else if (value.is_string()) {
    if (!isAscii(value.get_ref<const NativeJson::string_t&>()))
      (void)nativeCanonicalJson(value);
  }
  else if (!value.is_null() && !value.is_boolean() &&
           !value.is_number_unsigned() && !value.is_number_integer()) {
    // Float conversion can fail under a non-default rounding mode; retain
    // the exact renderer rather than checking finiteness alone. Unsupported
    // JSON types likewise keep their original rejection.
    (void)nativeCanonicalJson(value);
  }
}

void validateAssemblyEncoding(const NativeSelectionRoleV3& role)
{
  const auto strings = [](std::initializer_list<const std::string*> fields) {
    for (const auto* field : fields) validateAssemblyStringEncoding(*field);
  };
  const auto tensors = [](const std::vector<NativeAssemblyTensorContractV3>& contracts) {
    for (const auto& tensor : contracts) {
      validateAssemblyStringEncoding(tensor.dtype);
      validateAssemblyStringEncoding(tensor.name);
      for (const auto& dimension : tensor.shape)
        std::visit([](const auto& value) {
          if constexpr (std::is_same_v<std::decay_t<decltype(value)>, std::string>)
            validateAssemblyStringEncoding(value);
        }, dimension);
    }
  };
  // Keep the canonical field order and its UTF-8/float failures, without
  // allocating fixed node/interface arrays merely to validate their values.
  strings({&role.adapterDescriptorDigest, &role.adapterId, &role.adapterVersion,
    &role.artifactDigest, &role.artifactProfileDigest, &role.assemblerDescriptorDigest,
    &role.automaticContractDigest, &role.backend, &role.backendAbi, &role.canonicalInitializerDigest,
    &role.ggufMaterialIndexDigest});
  for (const auto& device : role.deviceSet) validateAssemblyStringEncoding(device);
  tensors(role.expectedInputs);
  tensors(role.expectedOutputs);
  strings({&role.graphDigest, &role.layout, &role.mergeKind, &role.modelManifestDigest, &role.padding});
  (void)nativeCanonicalJson(NativeJson(role.postprocessConfidenceThreshold));
  strings({&role.postprocessIdentity, &role.postprocessOutputName, &role.postprocessSort,
    &role.precision, &role.protectionEpoch, &role.quantization, &role.recipeDigest, &role.role, &role.roleKind});
}
} // namespace

void validateNativeAssembly(const NativeSelectionRoleV3& role)
{
  if (role.ggufMaterialIndexDigest.empty() && role.adapterId == "deepseek-v41" &&
      !role.quantization.empty() &&
      role.quantization != "none") {
    constexpr char marker[] = ":kernel-abi:";
    const auto abi = role.backendAbi.rfind(marker);
    if (role.backend != "onnxruntime-cuda" ||
        role.customOpDomains != std::vector<std::string>{"ndnsf.deepseek"} ||
        abi == 0 || abi == std::string::npos ||
        !isSha256Digest(role.backendAbi.substr(abi + sizeof(marker) - 1)))
      throw std::invalid_argument("DI_DEEPSEEK_QUANTIZED_CUDA_ABI_REQUIRED");
  }

  bool ffnPair = false;
  if (!role.sourceTransformV1.empty()) {
    const auto transform = nativeParseJson(role.sourceTransformV1);
    if (!transform.is_object())
      throw std::invalid_argument("role source transform is invalid");
    const auto schema = transform.value("schema", std::string{});
    const auto kind = transform.value("kind", std::string{});
    const bool entryProgram = schema == NATIVE_SOURCE_ENTRY_PROGRAM_V1;
    if (!entryProgram && (schema != "source_transform_v1" || kind.empty()))
      throw std::invalid_argument("role source transform is invalid");
    ffnPair = kind == "ffn-pair-partial" || entryProgram;
    if (ffnPair) {
      if (role.adapterId == "qwen" || role.tensorParallelDegree != 2 ||
          role.tensorParallelRank >= 2 || role.tensorShardV1.empty())
        throw std::invalid_argument("role paired FFN geometry is incomplete");
      struct SourceAxis
      {
        std::string name;
        std::uint64_t begin;
        std::uint64_t end;
        std::uint64_t extent;
      };
      const auto fromLegacy = [&] (const NativeOnnxSourceTransformV1& recipe) {
        const auto ranges = nativeConvInputChannelRanges(recipe.extent, 2);
        if (ranges[role.tensorParallelRank] != std::make_pair(recipe.begin, recipe.end))
          throw std::invalid_argument("role source axis differs from its rank");
        return SourceAxis{recipe.axis, recipe.begin, recipe.end, recipe.extent};
      };
      const auto sourceAxis = [&] {
        if (!entryProgram)
          return fromLegacy(NativeOnnxSourceTransformV1::parse(role.sourceTransformV1));
        const auto program = NativeOnnxSourceEntryProgramV1::parse(role.sourceTransformV1);
        (void)program.bindSourceOrdinals(role.nodeIndices);
        if (!program.tensorLayouts.empty()) {
          const auto firstConv = std::find_if(program.tensorLayouts.begin(),
            program.tensorLayouts.end(),
            [] (const auto& layout) { return layout.convolution.has_value(); });
          if (firstConv == program.tensorLayouts.end())
            throw std::invalid_argument("source entry program has no sharded Conv geometry");
          const auto& geometry = *firstConv->convolution;
          const auto& local = geometry.at(role.tensorParallelRank);
          if (geometry.front().outputBegin != 0 ||
              geometry.front().outputEnd != geometry.back().outputBegin)
            throw std::invalid_argument("source Conv rank axes do not cover the output");
          return SourceAxis{"conv-output-channel", local.outputBegin, local.outputEnd,
                            geometry.back().outputEnd};
        }
        // Legacy stage axes describe the first sharded entry, after any
        // replicated source components such as a block's input LayerNorm.
        const auto firstShard = std::find_if(program.entries.begin(), program.entries.end(),
          [] (const auto& entry) { return entry.transform.extent != 0; });
        if (firstShard == program.entries.end())
          throw std::invalid_argument("source entry program has no sharded geometry");
        return fromLegacy(firstShard->transform);
      }();
      const auto shard = parseNativeTensorShardV1(role.tensorShardV1);
      const auto& axes = shard.at("axes");
      if (axes.size() != 1 || axes[0].at("axis") != sourceAxis.name ||
          axes[0].at("begin") != sourceAxis.begin || axes[0].at("end") != sourceAxis.end ||
          axes[0].at("extent") != sourceAxis.extent)
        throw std::invalid_argument("role source axis differs from its rank recipe");
    }
  }
  if (!role.tensorShardV1.empty()) {
    // A source-transformed ONNX rank carries its own channel-slice geometry in
    // the same audit field the Qwen shard uses; its authority is the admitted
    // source_transform_v1, not the Qwen adapter contract.
    const bool transformedSourceRank = !role.sourceTransformV1.empty() &&
      role.adapterId != "qwen";
    if (!transformedSourceRank) {
      if (role.adapterId != "qwen" || role.tensorParallelDegree < 2 ||
          role.tensorParallelRank >= role.tensorParallelDegree ||
          !role.automaticContractDigest.empty())
        throw std::invalid_argument("tensor_shard_v1 requires a source-bound Qwen rank");
    }
    else if (role.tensorParallelDegree < 2 ||
             role.tensorParallelRank >= role.tensorParallelDegree) {
      throw std::invalid_argument("transformed source rank geometry is incomplete");
    }
    (void)parseNativeTensorShardV1(role.tensorShardV1);
  }
  // Authenticate the equal-Qwen case too. Otherwise removing both the shard
  // field and its Selection version can retain an explicit recipe's cache key.
  if (ffnPair || !role.automaticContractDigest.empty() ||
      (role.adapterId == "qwen" && role.tensorParallelDegree >= 2)) {
    const auto canonical = canonicalNativeOnnxRecipeJson(role);
    const auto canonicalDigest = nativePlanningDigest(canonical);
    if (canonicalDigest != role.recipeDigest)
      throw std::invalid_argument("role recipe digest differs from its canonical contract: role=" +
        role.role + " recipe=" + role.recipeDigest + " canonical=" + canonicalDigest +
        " canonicalJson=" + canonical.substr(0, 512));
  }
  // Custom numeric locale facets can change the legacy integer conversions.
  // Preserve that path; typed canonical integers round trip in classic locale.
  if (std::locale() != std::locale::classic()) {
    const auto value = nativeAssemblyJson(role);
    validateAssemblyEncoding(value);
    selectionRoleFromV3Json(legacyTreeFromValue(value), role.selectedRole);
    return;
  }
  validateAssemblyEncoding(role);
  for (const auto& tensor : role.expectedInputs) validateAssemblyTensorContract(tensor);
  for (const auto& tensor : role.expectedOutputs) validateAssemblyTensorContract(tensor);
  // Keep Boost's original conversion and default-zero behavior for this float.
  const auto confidence = legacyTreeFromValue(NativeJson(role.postprocessConfidenceThreshold))
    .get_value<double>(0.0);
  validateSelectionRoleFields(role, confidence);
}

void
validateNativePreparedGgufAssembly(const NativeSelectionRoleV3& role)
{
  if (role.ggufMaterialIndexDigest.empty())
    throw std::invalid_argument("DI_GGUF_PIPELINE_SELECTION_CONTRACT");
  validateAssemblyEncoding(role);
  for (const auto& tensor : role.expectedInputs)
    validateAssemblyTensorContract(tensor);
  for (const auto& tensor : role.expectedOutputs)
    validateAssemblyTensorContract(tensor);
  // Physical device assignment is derived from an admitted Provider offer.
  validateSelectionRoleFields(role, role.postprocessConfidenceThreshold, true);
}

void
validateNativeOnnxEntrySelection(const NativeExecutionPlan& plan,
                                 const NativeSelectionRoleV3& role)
{
  if (std::none_of(plan.steps.begin(), plan.steps.end(),
                   [](const auto& step) { return !step.onnxNodeIndices.empty(); }))
    return;
  if (!role.sourceTransformV1.empty() || !role.tensorShardV1.empty() ||
      !role.ggufMaterialIndexDigest.empty() ||
      !role.automaticContractDigest.empty() || !role.mergeKind.empty()) {
    throw std::invalid_argument("canonical ONNX CALL cuts require an ordinary source recipe");
  }
  const auto stage = std::find_if(plan.stageLayout.begin(), plan.stageLayout.end(),
    [&](const auto& value) {
      return std::find(value.unitRoleIds.begin(), value.unitRoleIds.end(), role.selectedRole) !=
             value.unitRoleIds.end();
    });
  if (stage == plan.stageLayout.end())
    throw std::invalid_argument("canonical ONNX step role has no stage");
  const auto member = std::find(stage->unitRoleIds.begin(), stage->unitRoleIds.end(),
                                role.selectedRole);
  const auto rank = static_cast<std::uint64_t>(std::distance(stage->unitRoleIds.begin(), member));
  if (role.tensorParallelDegree != (stage->degree() > 1 ? stage->degree() : 0) ||
      role.tensorParallelRank != rank)
    throw std::invalid_argument("canonical ONNX step role disagrees with stage geometry");
  std::set<std::uint64_t> nodes;
  for (const auto& step : plan.steps) {
    if (step.unitId != role.selectedRole || step.operation != "CALL_SUBGRAPH") continue;
    for (const auto node : step.onnxNodeIndices) {
      if (node >= role.maxNodes || !nodes.insert(node).second)
        throw std::invalid_argument("canonical ONNX step selects unauthorized source nodes");
    }
  }
  if (nodes.empty() ||
      !std::equal(nodes.begin(), nodes.end(), role.nodeIndices.begin(), role.nodeIndices.end())) {
    throw std::invalid_argument("canonical ONNX step nodes differ from the selected role recipe");
  }
}

void
validateNativeQwenTensorAssembly(const NativeSelectionRoleV3& role,
                                 const std::vector<NativeStageLayout>& stages)
{
  if (role.adapterId != "qwen" && role.tensorShardV1.empty()) return;
  bool found = false;
  for (const auto& stage : stages) {
    const auto member = std::find(stage.unitRoleIds.begin(), stage.unitRoleIds.end(),
                                  role.selectedRole);
    if (member == stage.unitRoleIds.end()) continue;
    const auto degree = stage.degree() > 1 ? stage.degree() : 0;
    const auto rank = static_cast<std::uint64_t>(std::distance(stage.unitRoleIds.begin(), member));
    if (found || role.tensorParallelDegree != degree || role.tensorParallelRank != rank)
      throw std::invalid_argument("Qwen tensor recipe disagrees with its stage member");
    found = true;
  }
  if (!found && !role.tensorShardV1.empty())
    throw std::invalid_argument("explicit Qwen tensor recipe has no bound stage");
  if (role.tensorParallelDegree >= 2 || !role.tensorShardV1.empty())
    validateNativeAssembly(role);
}

void
validateNativeAutomaticSelectionBinding(const NativeSelectionProjectionV3& projection)
{
  const auto& selected = projection.selectedRoleContract();
  const auto& assembly = projection.assemblyContract();
  if (!projection.automaticShapeSeed) {
    if (!selected.automaticContractDigest.empty() || !assembly.automaticContractDigest.empty())
      throw std::invalid_argument("automatic Selection has no request shape seed");
    return;
  }
  const auto& seed = *projection.automaticShapeSeed;
  (void)nativeAutomaticShapeSeedToJson(seed);
  if (!isSha256Digest(projection.requestContractDigest) ||
      selected.automaticContractDigest != seed.contractDigest ||
      assembly.automaticContractDigest != seed.contractDigest ||
      !sameAssembly(selected, assembly) || seed.maxNewTokens !=
        (projection.generationContract.enabled ? projection.generationContract.maxGeneratedTokens : 0))
    throw std::invalid_argument("automatic Selection role, request or budget binding mismatch");
  validateNativeAssembly(assembly);
}

void
validateNativeSelectionProjectionSetV3(
  const std::vector<NativeSelectionProjectionV3>& projections)
{
  if (projections.empty()) {
    throw std::invalid_argument("V3 projection set is empty");
  }
  const auto& first = projections.front();
  std::set<std::string> roles;
  struct Publisher
  {
    const NativeTensorEndpointV3* endpoint;
    const NativeGenerationExecutionContractV1* generation;
    const NativeGenerationEndpointRangeV1* range;
  };
  std::map<std::string, std::vector<Publisher>> publishers;
  std::map<std::string, std::set<std::string>> sharedPartialReaders;
  std::map<std::string, std::set<std::string>> edges;
  std::map<std::string, std::size_t> incoming;
  std::size_t terminalOwners = 0;

  for (const auto& projection : projections) {
    validateNativeAutomaticSelectionBinding(projection);
    if (projection.automaticShapeSeed.has_value() != first.automaticShapeSeed.has_value() ||
        (projection.automaticShapeSeed &&
         nativeAutomaticShapeSeedToJson(*projection.automaticShapeSeed) !=
           nativeAutomaticShapeSeedToJson(*first.automaticShapeSeed)))
      throw std::invalid_argument("projection set has inconsistent automatic request shape seeds");
    if (projection.dataflow.endpointRange.has_value() != first.dataflow.endpointRange.has_value())
      throw std::invalid_argument("projection set mixes compact and expanded endpoints");
    if (projection.dataflow.endpointRange) {
      validateNativeRoleDataflowContractV3(projection.dataflow);
      validateTensorNamingStrideContract(projection.dataflow, projection.generationContract);
    }
    const auto& role = projection.executionRole.roleId;
    if (projection.requestId != first.requestId ||
        projection.attempt != first.attempt ||
        projection.planDigest != first.planDigest ||
        !roles.insert(role).second ||
        projection.selectedRoleContract().selectedRole != role ||
        projection.dataflow.role != role) {
      throw std::invalid_argument(
        "V3 projection set violates one-projection-per-role ownership");
    }
    incoming.emplace(role, 0);
    terminalOwners += projection.dataflow.terminalResponseOwner ? 1 : 0;
    for (const auto& endpoint : projection.dataflow.mayPublish) {
      publishers[endpoint.endpointDigest].push_back({&endpoint, &projection.generationContract,
        projection.dataflow.endpointRange ? &*projection.dataflow.endpointRange : nullptr});
    }
  }
  if (terminalOwners != 1) {
    throw std::invalid_argument(
      "V3 projection set must have exactly one terminal Response owner");
  }

  for (const auto& projection : projections) {
    const auto& consumer = projection.executionRole.roleId;
    // A projection owns one immutable generation contract for all of
    // its tensor endpoints. Compare each pair once within this validation.
    std::set<const NativeGenerationExecutionContractV1*> checked;
    const auto sameGeneration = [&](const NativeGenerationExecutionContractV1* producer) {
      return !checked.insert(producer).second ||
             nativeGenerationJson(projection.generationContract) == nativeGenerationJson(*producer);
    };
    for (const auto& endpoint : projection.dataflow.mustFetch) {
      if (endpoint.sourceKind == "APPLICATION_INPUT") {
        continue;
      }
      const auto found = publishers.find(endpoint.endpointDigest);
      if (found == publishers.end() || found->second.size() != 1 ||
          endpoint.producerRole.empty() ||
          roles.count(endpoint.producerRole) == 0 ||
          !sameTensorEndpoint(endpoint, *found->second.front().endpoint)) {
        throw std::invalid_argument(
          "V3 mustFetch has no exact single mayPublish owner");
      }
      const auto& publisher = found->second.front();
      if (endpoint.operation == "TENSOR_PARTIAL" && endpoint.consumerRoles.size() > 1) {
        if (endpoint.consumerRole != consumer || endpoint.dependencyId.empty() ||
            endpoint.dependencyId != publisher.endpoint->dependencyId ||
            std::find(endpoint.consumerRoles.begin(), endpoint.consumerRoles.end(), consumer) ==
              endpoint.consumerRoles.end() ||
            !sharedPartialReaders[endpoint.endpointDigest].insert(consumer).second) {
          throw std::invalid_argument("V3 shared TP partial has an invalid reader projection");
        }
      }
      if (projection.dataflow.endpointRange) {
        const auto& range = *projection.dataflow.endpointRange;
        if (!publisher.range || range.epochCount != publisher.range->epochCount ||
            range.operationStride != publisher.range->operationStride ||
            !sameGeneration(publisher.generation))
          throw std::invalid_argument("paired compact endpoints have unequal generation ranges");
      }
      if (endpoint.operation == "TOKEN_FEEDBACK") {
        // Feedback is still signed and has one exact publisher above. It
        // belongs to the next epoch, not the initial readiness DAG.
        const auto& generation = projection.generationContract;
        if (!sameGeneration(publisher.generation) ||
            !generation.enabled || !generation.streamingOperationStride ||
            generation.streamingOperationStride > (1U << 20) ||
            endpoint.namingOperationStride != generation.streamingOperationStride ||
            endpoint.round / generation.streamingOperationStride > generation.maxGeneratedTokens)
          throw std::invalid_argument("V3 feedback endpoint differs from its signed generation");
        continue;
      }
      if (edges[endpoint.producerRole].insert(consumer).second) {
        ++incoming[consumer];
      }
    }
  }

  for (const auto& item : publishers) {
    for (const auto& owner : item.second) {
      const auto& endpoint = *owner.endpoint;
      if (endpoint.operation != "TENSOR_PARTIAL" || endpoint.consumerRoles.size() <= 1) continue;
      const std::set<std::string> audience(endpoint.consumerRoles.begin(), endpoint.consumerRoles.end());
      if (item.second.size() != 1 || sharedPartialReaders[item.first] != audience) {
        throw std::invalid_argument("V3 shared TP partial audience lacks exact reader cover");
      }
    }
  }

  // A tensor-parallel plan legitimately has a cyclic role graph: two units exchange partials
  // in both directions while the token-local step DAG stays acyclic. The role-level check is
  // still right for a pipeline, so it is applied only when no projection carries a step
  // template -- and when one does, the step DAG is what decides executability, which
  // validateSteps already enforced per projection.
  const bool tensorParallel = std::any_of(
    projections.begin(), projections.end(),
    [] (const auto& projection) { return !projection.plan.steps.empty(); });
  if (tensorParallel) {
    for (const auto& projection : projections) {
      if (projection.plan.steps.empty()) {
        throw std::invalid_argument(
          "V3 projection set mixes a step template with a pipeline plan");
      }
      projection.plan.validateSteps();
    }
    return;
  }

  // Training edge classes are legitimately cyclic -- a replica both writes and
  // reads several classes of the same round -- so a training set never runs the
  // pipeline role-DAG cycle check. It is instead bound end to end to one sealed
  // training template, which is what decides its execution edges.
  const auto training = std::find_if(projections.begin(), projections.end(),
    [] (const auto& projection) { return projection.plan.training.has_value(); });
  if (training != projections.end()) {
    const auto& plan = *training->plan.training;
    for (const auto& projection : projections) {
      if (!projection.plan.training ||
          projection.plan.training->canonicalJson() != plan.canonicalJson()) {
        throw std::invalid_argument("projection set has inconsistent training templates");
      }
      const auto& binding = projection.selectedRoleContract().trainingBinding;
      if (!binding) {
        throw std::invalid_argument("training projection role has no training binding");
      }
      validateNativeTrainingRoleBinding(plan, *binding, projection.executionRole.roleId);
      if (projection.plan.dependencies.size() != plan.edges.size()) {
        throw std::invalid_argument(
          "training projection dependencies differ from its sealed template");
      }
      for (std::size_t index = 0; index < plan.edges.size(); ++index) {
        const auto& edge = plan.edges[index];
        const auto& dependency = projection.plan.dependencies[index];
        if (dependency.operationKind != edge.operationKind ||
            dependency.producers != edge.writers ||
            dependency.consumers != edge.readers) {
          throw std::invalid_argument(
            "training projection dependency differs from its sealed edge class");
        }
      }
      if (projection.dataflow.terminalResponseOwner &&
          projection.executionRole.roleId != plan.coordinatorRole()) {
        throw std::invalid_argument(
          "training terminal Response owner is not the sealed coordinator role");
      }
    }
    return;
  }

  std::vector<std::string> ready;
  for (const auto& item : incoming) {
    if (item.second == 0) {
      ready.push_back(item.first);
    }
  }
  std::sort(ready.begin(), ready.end());
  std::size_t visited = 0;
  while (!ready.empty()) {
    const auto role = ready.front();
    ready.erase(ready.begin());
    ++visited;
    for (const auto& consumer : edges[role]) {
      auto& degree = incoming[consumer];
      if (--degree == 0) {
        ready.push_back(consumer);
        std::sort(ready.begin(), ready.end());
      }
    }
  }
  if (visited != roles.size()) {
    throw std::invalid_argument("V3 role dataflow contains a cycle");
  }
}

namespace {

class SelectionDependencyIndex
{
public:
  explicit SelectionDependencyIndex(const std::vector<NativeDependencySpec>& dependencies)
  {
    m_byId.reserve(dependencies.size());
    m_byScope.reserve(dependencies.size());
    for (const auto& dependency : dependencies) {
      const auto& id = dependency.dependencyId.empty() ? dependency.keyScope
                                                       : dependency.dependencyId;
      m_byId[id].push_back(&dependency);
      m_byScope[dependency.keyScope].push_back(&dependency);
      m_hasRedistribution |= !dependency.redistributions.empty();
    }
  }

  const std::vector<const NativeDependencySpec*>&
  candidates(const NativeTensorEndpointV3& endpoint) const
  {
    static const std::vector<const NativeDependencySpec*> empty;
    const bool explicitId = !endpoint.dependencyId.empty();
    const auto& bindings = explicitId ? m_byId : m_byScope;
    const auto entry = bindings.find(explicitId ? endpoint.dependencyId : endpoint.groupId);
    return entry == bindings.end() ? empty : entry->second;
  }

  bool
  hasRedistribution(const NativeTensorEndpointV3& endpoint) const
  {
    // Legacy projections derive runtime scopes from the plan's redistribution mode.
    if (endpoint.dependencyId.empty()) return m_hasRedistribution;
    const auto& matches = candidates(endpoint);
    return std::any_of(matches.begin(), matches.end(), [](const auto* dependency) {
      return !dependency->redistributions.empty();
    });
  }

private:
  std::unordered_map<std::string_view, std::vector<const NativeDependencySpec*>> m_byId;
  std::unordered_map<std::string_view, std::vector<const NativeDependencySpec*>> m_byScope;
  bool m_hasRedistribution = false;
};

RoleSpec
roleSpecFromSelectionProjectionV3Impl(
  const NativeSelectionProjectionV3& projection,
  const std::string& localProvider,
  std::uint64_t sequence,
  const SelectionDependencyIndex& dependencies,
  bool validateGenerationContract,
  const std::shared_ptr<const std::vector<NativeExecutionStepSpec>>& ownedSteps = {})
{
  const auto& dataflow = projection.dataflow;
  std::vector<NativeTensorEndpointV3> currentPublishes;
  std::vector<NativeTensorEndpointV3> currentFetches;
  std::vector<NativeTensorEndpointV3> prefillPublishes;
  std::vector<NativeTensorEndpointV3> prefillFetches;
  if (dataflow.endpointRange) {
    if (validateGenerationContract) {
      validateNativeRoleDataflowContractV3(dataflow);
      validateTensorNamingStrideContract(dataflow, projection.generationContract);
    }
    const auto derive = [&](const auto& endpoints, auto& slices) {
      std::vector<NativeTensorEndpointV3> current;
      current.reserve(endpoints.size());
      for (const auto& endpoint : endpoints) {
        if (endpoint.sourceKind != "ROLE" && sequence != 0) continue;
        current.push_back(NativePlanProjectionBuilder::deriveGenerationEndpoint(
          endpoint, *dataflow.endpointRange, sequence));
        // Epoch zero keeps the first bounded slice as the ordinary initial
        // edge. Every remaining slice is an ordered prefill-only edge; later
        // epochs must not derive them again.
        if (sequence == 0 && endpoint.sourceKind == "ROLE" &&
            endpoint.prefillTokenCount != 0) {
          if (!slices.empty())
            throw std::invalid_argument(
              "a role direction cannot bind multiple bounded prefill edges");
          const auto chunks = NativePlanProjectionBuilder::prefillChunkCount(
            endpoint.prefillTokenCount);
          if (chunks < 2)
            throw std::invalid_argument("prefill endpoint has no bounded slices");
          for (std::uint32_t ordinal = 1; ordinal < chunks; ++ordinal)
            slices.push_back(NativePlanProjectionBuilder::derivePrefillChunkEndpoint(
              endpoint, ordinal));
        }
      }
      return current;
    };
    currentPublishes = derive(dataflow.mayPublish, prefillPublishes);
    currentFetches = derive(dataflow.mustFetch, prefillFetches);
  }
  const auto& mayPublish = dataflow.endpointRange ? currentPublishes : dataflow.mayPublish;
  const auto& mustFetch = dataflow.endpointRange ? currentFetches : dataflow.mustFetch;
  const auto& generation = projection.generationContract;
  if ((!generation.enabled && sequence != 0) ||
      (generation.enabled && (generation.streamingOperationStride == 0 ||
       generation.maxGeneratedTokens == 0 || generation.maxGeneratedTokens > MAX_NATIVE_GENERATED_TOKENS ||
       sequence > generation.maxGeneratedTokens))) {
    throw std::invalid_argument("V3 generation sequence exceeds sealed bounds");
  }
  if (generation.enabled) {
    const auto verifyEpochs = [&](const std::vector<NativeTensorEndpointV3>& endpoints) {
      std::map<std::string, std::set<std::uint64_t>> epochsByTransfer;
      for (const auto& endpoint : endpoints) {
        if (endpoint.sourceKind != "ROLE") continue;
        const auto epoch = endpoint.round / generation.streamingOperationStride;
        auto base = endpoint;
        base.round %= generation.streamingOperationStride;
        base.endpointDigest.clear();
        base.manifestDigest.clear();
        // Sizing can vary by epoch (prefill versus decode); it is advisory,
        // while the signed transfer identity and complete epoch cover stay fixed.
        base.prefetchBundleBytes = 0;
        base.prefetchSegmentBytes = 0;
        const auto key = nativeCanonicalJson(nativeEndpointJson(base));
        if (epoch > generation.maxGeneratedTokens ||
            !epochsByTransfer[key].insert(epoch).second)
          throw std::invalid_argument("V3 generation endpoint epoch is repeated or outside bounds");
      }
      for (const auto& transfer : epochsByTransfer)
        if (transfer.second.size() != generation.maxGeneratedTokens + 1)
          throw std::invalid_argument("V3 generation endpoint epochs are incomplete");
    };
    if (validateGenerationContract && !projection.dataflow.endpointRange) {
      verifyEpochs(dataflow.mayPublish);
      verifyEpochs(dataflow.mustFetch);
    }
  }
  const auto atSequence = [&](const NativeTensorEndpointV3& endpoint) {
    if (!generation.enabled) return true;
    if (endpoint.sourceKind == "APPLICATION_INPUT") return sequence == 0;
    return endpoint.round / generation.streamingOperationStride == sequence;
  };
  if (dataflow.role.empty() ||
      dataflow.role != projection.executionRole.roleId ||
      dataflow.requestId != projection.requestId ||
      dataflow.attempt != projection.attempt ||
      dataflow.planDigest != projection.planDigest ||
      (!localProvider.empty() && projection.provider != localProvider)) {
    throw std::invalid_argument(
      "V3 Selection dataflow cannot be projected for this Provider");
  }

  // A runtime scope is the key used by AsyncDataflowRuntime to retain one
  // reconstructed TensorBundle.  A normal PIPELINE dependency may carry
  // several named tensors (for example the two YOLO DetectShard1 inputs),
  // while a redistribution deliberately groups producer-rank bundles under
  // one transport scope for the certified GATHER/SCATTER transition.
  // Count both sides of the local projection so producer and consumer derive
  // the same scope; counting mustFetch alone would leave a multi-output
  // producer on the unsuffixed scope.
  std::map<std::string, std::set<std::string>> endpointKeysByGroup;
  for (const auto* endpoints : {&mayPublish, &mustFetch}) {
    for (const auto& endpoint : *endpoints) {
      endpointKeysByGroup[endpoint.groupId].insert(
        endpoint.producerRole + "\x1f" + endpoint.tensorId);
    }
  }
  // Keyed by the sealed dependency, not by the security group: every dependency of one
  // provider pair shares a groupId, and a tensor-parallel plan names all 56 contributions
  // `partial`. The dependency identity is what distinguishes them.
  const auto runtimeScopeFor = [&] (const NativeTensorEndpointV3& endpoint) {
    if (dependencies.hasRedistribution(endpoint)) {
      if (endpointKeysByGroup[endpoint.groupId].size() > 1) {
        auto producerRole = endpoint.producerRole;
        while (!producerRole.empty() && producerRole.front() == '/') {
          producerRole.erase(producerRole.begin());
        }
        return endpoint.groupId + "/from/" + producerRole;
      }
      return endpoint.groupId;
    }
    // One local storage scope per dependency. Two contributions that share a group, a
    // producer and a tensor name -- every layer's partial of one peer -- must not share a
    // scope, or a later layer reads the first layer's value.
    if (!endpoint.dependencyId.empty()) {
      return endpoint.groupId + "/dep/" + endpoint.dependencyId;
    }
    if (endpointKeysByGroup[endpoint.groupId].size() <= 1) {
      return endpoint.groupId;
    }
    auto producerRole = endpoint.producerRole;
    while (!producerRole.empty() && producerRole.front() == '/') {
      producerRole.erase(producerRole.begin());
    }
    return endpoint.groupId + "/from/" + producerRole +
           "/tensor/" + endpoint.tensorId;
  };

  auto makeEdge = [&projection, &dataflow, &localProvider, &runtimeScopeFor, &dependencies](
                    const NativeTensorEndpointV3& endpoint,
                    bool output) {
    if (endpoint.requestId != dataflow.requestId ||
        endpoint.attempt != dataflow.attempt ||
        endpoint.planDigest != dataflow.planDigest ||
        endpoint.securityProfile != "NDNSF_DATA_V1" ||
        (output && endpoint.producerRole != dataflow.role) ||
        (!output && endpoint.consumerRole != dataflow.role)) {
      throw std::invalid_argument(
        "V3 tensor endpoint is outside the local role authority");
    }
    const auto expectedStride = endpoint.sourceKind == "ROLE" && projection.generationContract.enabled
      ? projection.generationContract.streamingOperationStride : 0;
    if (endpoint.namingOperationStride != expectedStride)
      throw std::invalid_argument("runtime tensor naming stride differs from sealed generation");
    auto edge = projectTensorEndpoint(endpoint, runtimeScopeFor(endpoint),
      output ? (localProvider.empty() ? projection.provider : localProvider)
             : endpoint.producerNamespace);
    // The endpoint names the sealed dependency it carries material for. Comparing that
    // identity is the only usable match: `groupId` is the shared transport security group,
    // not the dependency's keyScope, and a tensor-parallel plan names all 56 contributions
    // `partial`. Producers, consumers and the tensor are still checked so a stale identity
    // cannot bind the wrong contract.
    const auto matchesEndpoint = [&endpoint] (const NativeDependencySpec& dependency) {
      return std::find(dependency.producers.begin(), dependency.producers.end(),
                       endpoint.producerRole) != dependency.producers.end() &&
             std::find(dependency.consumers.begin(), dependency.consumers.end(),
                       endpoint.consumerRole) != dependency.consumers.end() &&
             std::find(dependency.tensors.begin(), dependency.tensors.end(),
                       endpoint.tensorId) != dependency.tensors.end();
    };
    const bool sharedEndpoint = endpoint.operation == "TENSOR_PARTIAL" &&
      endpoint.consumerRoles.size() > 1;
    bool sharedBinding = false;
    for (const auto* bound : dependencies.candidates(endpoint)) {
      const auto& dependency = *bound;
      if (!matchesEndpoint(dependency)) {
        continue;
      }
      // The step binding travels with the edge. A tensor-parallel coordinator decides which
      // inputs its worker fetches per step by looking at `consumerStepId`; an edge that lost
      // it is awaited at the head of the epoch instead, which is the mutual wait between two
      // ranks that each produce what the other consumes. The producer and consumer slot ids
      // travel for the same reason: the worker admits the value into that exact slot.
      edge.producerStepId = dependency.producerStepId;
      edge.producerSlotId = dependency.producerSlotId;
      edge.consumerStepId = dependency.consumerStepId;
      edge.consumerSlotId = dependency.consumerSlotId;
      if (isSharedTensorPartial(dependency)) {
        if (!sharedEndpoint || endpoint.dependencyId.empty() ||
            endpoint.dependencyId != dependency.dependencyId ||
            endpoint.consumerRoles != dependency.consumers ||
            projection.providerOwnership().empty()) {
          throw std::invalid_argument("V3 shared TP partial does not match sealed authority");
        }
        sharedBinding = true;
        if (!output) {
          const auto [step, slot] = findSharedPartialInput(projection.plan, dependency, dataflow.role);
          edge.consumerStepId = step;
          edge.consumerSlotId = slot;
        }
      }
      edge.redistributions = dependency.redistributions;
      if (!edge.redistributions.empty()) {
        const auto& redistribution = edge.redistributions.front();
        const auto producerIndex = static_cast<std::size_t>(
          std::distance(dependency.producers.begin(),
                        std::find(dependency.producers.begin(),
                                  dependency.producers.end(),
                                  endpoint.producerRole)));
        const auto consumerIndex = static_cast<std::size_t>(
          std::distance(dependency.consumers.begin(),
                        std::find(dependency.consumers.begin(),
                                  dependency.consumers.end(),
                                  endpoint.consumerRole)));
        if (producerIndex < redistribution.producerRanks.size()) {
          edge.redistributionProducerRank =
            redistribution.producerRanks[producerIndex];
        }
        if (consumerIndex < redistribution.consumerRanks.size()) {
          edge.redistributionConsumerRank =
            redistribution.consumerRanks[consumerIndex];
        }
      }
      break;
    }
    if (sharedEndpoint && !sharedBinding) {
      throw std::invalid_argument("V3 shared TP partial lacks a sealed dependency");
    }
    return edge;
  };

  RoleSpec spec;
  spec.role = dataflow.role;
  spec.requestId = projection.requestId;
  spec.attemptEpoch = projection.attempt;
  spec.outputs.reserve(mayPublish.size());
  for (const auto& endpoint : mayPublish) {
    if (atSequence(endpoint)) spec.outputs.push_back(makeEdge(endpoint, true));
  }
  spec.inputs.reserve(mustFetch.size());
  for (const auto& endpoint : mustFetch) {
    if (atSequence(endpoint)) spec.inputs.push_back(makeEdge(endpoint, false));
  }
  spec.prefillInputs.reserve(prefillFetches.size());
  for (const auto& endpoint : prefillFetches)
    spec.prefillInputs.push_back(makeEdge(endpoint, false));
  spec.prefillOutputs.reserve(prefillPublishes.size());
  for (const auto& endpoint : prefillPublishes)
    spec.prefillOutputs.push_back(makeEdge(endpoint, true));
  for (const auto& dependency : projection.plan.dependencies) {
    if (!isSharedTensorPartial(dependency)) continue;
    const auto checkBinding = [&] (const auto& edges, const auto& roles) {
      if (std::find(roles.begin(), roles.end(), spec.role) == roles.end()) return;
      const auto matches = std::count_if(edges.begin(), edges.end(), [&](const auto& edge) {
        return edge.operationKind == "TENSOR_PARTIAL" &&
               edge.producerStepId == dependency.producerStepId &&
               edge.producerSlotId == dependency.producerSlotId &&
               edge.consumerRoles == dependency.consumers;
      });
      if (matches != 1) {
        throw std::invalid_argument("V3 shared TP partial has no exact local binding");
      }
    };
    checkBinding(spec.outputs, dependency.producers);
    checkBinding(spec.inputs, dependency.consumers);
  }
  // The sealed template has to travel with the role. Without it the Provider receives the
  // dependency edges but not the step DAG those edges bind to, so a tensor-parallel role
  // would arrive at the worker with no steps to run and its inputs naming producer slots the
  // role never declares. Degree and version travel for the same reason.
  if (!projection.plan.steps.empty()) {
    spec.stepPlanVersion = projection.plan.stepPlanVersion;
    spec.tensorDegree = projection.plan.tensorDegree;
    spec.steps = ownedSteps;
    if (!spec.steps) {
      std::vector<NativeExecutionStepSpec> owned;
      for (const auto& step : projection.plan.steps)
        if (step.unitId == spec.role) owned.push_back(step);
      if (owned.empty()) {
        throw std::invalid_argument(
          "V3 projection role owns no step of its sealed template: " + spec.role);
      }
      spec.steps = std::make_shared<const std::vector<NativeExecutionStepSpec>>(
        std::move(owned));
    }
  }
  // The sealed training template travels with the role for the same reason the
  // step template does: the Provider reconstructs the bounded training
  // computation from the admitted role alone. The local role's binding must
  // agree with that template exactly.
  if (projection.plan.training) {
    const auto& plan = *projection.plan.training;
    const auto& binding = projection.selectedRoleContract().trainingBinding;
    if (!binding) {
      throw std::invalid_argument("training role has no training binding: " + spec.role);
    }
    validateNativeTrainingRoleBinding(plan, *binding, spec.role);
    spec.training = std::make_shared<const NativeTrainingPlanV1>(plan);
  }
  return spec;
}

} // namespace

RoleSpec
roleSpecFromSelectionProjectionV3(
  const NativeSelectionProjectionV3& projection,
  const std::string& localProvider)
{
  return roleSpecFromSelectionProjectionV3(projection, localProvider, 0);
}

RoleSpec
roleSpecFromSelectionProjectionV3(
  const NativeSelectionProjectionV3& projection,
  const std::string& localProvider,
  std::uint64_t sequence)
{
  const SelectionDependencyIndex dependencies(projection.plan.dependencies);
  return roleSpecFromSelectionProjectionV3Impl(
    projection, localProvider, sequence, dependencies, true);
}

struct NativeSelectionProjectionRoleFactory::State
{
  State(NativeSelectionProjectionV3 selected, std::string provider,
        std::function<void(const RoleSpec&)> prepare)
    : projection(std::move(selected))
    , localProvider(std::move(provider))
    , dependencies(projection.plan.dependencies)
    , preparePrefetchedRole(std::move(prepare))
  {}

  ~State()
  {
    // The worker borrows this state's immutable inputs. Drain it before member
    // destruction releases those inputs.
    if (pending.valid())
      pending.wait();
  }

  const NativeSelectionProjectionV3 projection;
  const std::string localProvider;
  const SelectionDependencyIndex dependencies;
  const std::function<void(const RoleSpec&)> preparePrefetchedRole;
  mutable std::mutex mutex;
  std::shared_ptr<const std::vector<NativeExecutionStepSpec>> ownedSteps;
  bool validated = false;
  // Generation advances one epoch at a time. Speculating the next epoch hides
  // its endpoint derivation from the current token, but a retained map copied a
  // deep RoleSpec on every epoch hit and grew without bound. Keep exactly one
  // future instead and move its value out on a matching call.
  mutable std::future<RoleSpec> pending;
  mutable std::uint64_t pendingSequence = std::numeric_limits<std::uint64_t>::max();
};

NativeSelectionProjectionRoleFactory::NativeSelectionProjectionRoleFactory(
  NativeSelectionProjectionV3 projection,
  std::string localProvider)
  : NativeSelectionProjectionRoleFactory(std::move(projection), std::move(localProvider), {})
{}

NativeSelectionProjectionRoleFactory::NativeSelectionProjectionRoleFactory(
  NativeSelectionProjectionV3 projection,
  std::string localProvider,
  std::function<void(const RoleSpec&)> preparePrefetchedRole)
  : m_state(std::make_shared<State>(std::move(projection), std::move(localProvider),
                                    std::move(preparePrefetchedRole)))
{}

RoleSpec
NativeSelectionProjectionRoleFactory::operator()(
  std::uint64_t sequence, const std::shared_ptr<NativeWorkStatistics>& statistics) const
{
  // The state mutex serializes API calls. The worker below never takes it and
  // never mutates factory state: it captures immutable inputs, an owned step
  // snapshot and the optional preparation callback, then returns a RoleSpec
  // through the one pending future.
  const auto startPrefetchLocked = [] (State& state, std::uint64_t next) {
    const auto& generation = state.projection.generationContract;
    if (!generation.enabled || next > generation.maxGeneratedTokens)
      return;
    if (state.pending.valid()) {
      // Preserve the epoch the next call will consume. An in-flight unrelated
      // epoch may finish, but the single slot forbids launching a second one.
      if (state.pendingSequence == next)
        return;
      if (state.pending.wait_for(std::chrono::seconds::zero()) !=
          std::future_status::ready)
        return;
      // A completed unrelated future can be discarded to free the slot. It is
      // ready, so releasing it cannot block on the worker.
      state.pending = std::future<RoleSpec>{};
      state.pendingSequence = std::numeric_limits<std::uint64_t>::max();
    }
    const auto* projection = &state.projection;
    const auto* localProvider = &state.localProvider;
    const auto* dependencies = &state.dependencies;
    const auto ownedSteps = state.ownedSteps;
    const auto prepare = state.preparePrefetchedRole;
    auto future = std::async(std::launch::async,
      [projection, localProvider, dependencies, ownedSteps, prepare, next] {
        auto spec = roleSpecFromSelectionProjectionV3Impl(
          *projection, *localProvider, next, *dependencies, false, ownedSteps);
        if (prepare)
          prepare(spec);
        return spec;
      });
    state.pendingSequence = next;
    state.pending = std::move(future);
  };

  NativeWorkScope decodeWork(statistics, "epoch-role-factory-decode", NativeWorkKind::LOCAL);
  NativeWorkScope lockWork(statistics, "epoch-role-factory-lock", NativeWorkKind::WAIT);
  std::lock_guard<std::mutex> lock(m_state->mutex);
  // Only acquisition is lock wait; state inspection and materialization are
  // local decode work. A prefetch wait is a nested WAIT span, so the decode
  // phase's exclusive time excludes it while the phase names stay stable.
  lockWork.finish();

  if (m_state->pending.valid() && m_state->pendingSequence == sequence) {
    auto pending = std::move(m_state->pending);
    m_state->pendingSequence = std::numeric_limits<std::uint64_t>::max();
    std::optional<RoleSpec> prefetched;
    {
      NativeWorkScope waitWork(statistics, "epoch-role-factory-prefetch",
                               NativeWorkKind::WAIT);
      try {
        prefetched.emplace(pending.get());
      }
      catch (...) {
        // A prefetched build or preparation failure is advisory. Fall through
        // to authoritative synchronous materialization; a genuinely invalid
        // role still rejects there.
      }
    }
    if (prefetched) {
      startPrefetchLocked(*m_state, sequence + 1);
      return std::move(*prefetched);
    }
  }

  if (!m_state->validated) {
    // The first call validates the generation contract and owns the step
    // template shared by every later epoch, even when that call is out of
    // order. Epoch zero is not retained; later calls re-materialize on demand.
    auto first = roleSpecFromSelectionProjectionV3Impl(
      m_state->projection, m_state->localProvider, 0, m_state->dependencies, true);
    m_state->ownedSteps = first.steps;
    m_state->validated = true;
    if (sequence == 0) {
      startPrefetchLocked(*m_state, 1);
      return first;
    }
  }

  // A miss, including a repeated or out-of-order epoch, materializes the exact
  // sealed projection directly instead of retaining per-epoch state.
  auto spec = roleSpecFromSelectionProjectionV3Impl(
    m_state->projection, m_state->localProvider, sequence, m_state->dependencies, false,
    m_state->ownedSteps);
  startPrefetchLocked(*m_state, sequence + 1);
  return spec;
}

std::string
nativeSelectionRoleV3ToJson(const NativeSelectionRoleV3& role)
{
  std::set<std::string> domains;
  for (const auto& domain : role.customOpDomains)
    if (domain.empty() || !domains.insert(domain).second)
      throw std::invalid_argument("selection role has an invalid custom op domain");
  return nativeCanonicalJson(jsonValue(role));
}

NativeSelectionRoleV3
nativeSelectionRoleV3FromJson(const std::string& wire, const std::string& selectedRole)
{
  const auto value = nativeParseJson(wire, 64);
  auto role = selectionRoleFromV3Json(legacyTreeFromValue(value), selectedRole);
  restoreSelectionRoleShapes(role, value);
  if (std::set<std::string>(role.customOpDomains.begin(), role.customOpDomains.end())
        .size() != role.customOpDomains.size() ||
      std::any_of(role.customOpDomains.begin(), role.customOpDomains.end(),
                  [] (const auto& domain) { return domain.empty(); }))
    throw std::invalid_argument("selection role has an invalid custom op domain");
  return role;
}

} // namespace ndnsf::di
