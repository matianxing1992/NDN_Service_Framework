#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanProjectionBuilder.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeGenerationLimits.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/generation-step-shape.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/step-cardinality.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeSelectionJsonValues.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativePhaseTiming.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-generation-feedback.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-gguf-folder.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/request-work-statistics.hpp"
#include "ndn-service-framework/segment-manifest.hpp"

#include <ndn-cxx/encoding/tlv.hpp>
#include <algorithm>
#include <cctype>
#include <set>
#include <limits>
#include <tuple>

namespace ndnsf::di {
class NativeStaticProjectionLayout final
{
  friend class NativePlanProjectionBuilder;
  using TensorGeometry = std::tuple<std::string, std::string,
    decltype(NativeAssemblyTensorContractV3{}.shape)>;
  using RoleGeometry = std::tuple<std::string, std::uint64_t,
    std::vector<TensorGeometry>, std::vector<TensorGeometry>, std::uint64_t, std::uint64_t>;
  using TransferGeometry = std::tuple<std::string, std::string,
    std::vector<std::uint64_t>, std::vector<std::uint64_t>,
    std::string, std::string, std::string>;
  using DependencyGeometry = std::tuple<std::vector<std::string>, std::vector<std::string>,
    std::vector<std::string>, std::string, std::string, std::vector<TransferGeometry>,
    std::string, std::string, std::string, std::string>;
  using SlotGeometry = std::tuple<std::string, std::string,
    decltype(NativeStepSlotSpec{}.shape), std::string, std::string, std::string, std::string>;
  using StepGeometry = std::tuple<std::string, std::string,
    std::vector<SlotGeometry>, std::vector<SlotGeometry>,
    decltype(NativeExecutionStepSpec{}.sourceLayers), std::vector<std::uint64_t>>;
  using StepGeometryKey = std::pair<std::string, std::vector<StepGeometry>>;
  using Identity = std::tuple<std::string, std::string, std::string,
    std::map<std::string, std::string>, std::map<std::string, RoleGeometry>,
    std::vector<DependencyGeometry>, std::vector<std::string>, std::vector<std::string>,
    StepGeometryKey>;
  static StepGeometryKey stepGeometry(const NativeExecutionPlan& plan)
  {
    StepGeometryKey result{plan.stepPlanVersion, {}};
    const auto slots = [] (const auto& values) {
      std::vector<SlotGeometry> geometry;
      geometry.reserve(values.size());
      for (const auto& value : values)
        geometry.emplace_back(value.slotId, value.dtype, value.shape, value.layoutDigest,
          value.source, value.producerStepId, value.producerSlotId);
      return geometry;
    };
    for (const auto& step : plan.steps)
      result.second.emplace_back(step.stepId, step.unitId,
        slots(step.inputSlots), slots(step.outputSlots), step.sourceLayers, step.onnxNodeIndices);
    return result;
  }
  bool matches(const NativePlacementPlanCore& core) const
  {
    const auto& geometry = std::get<8>(identity);
    if (geometry.first != core.executionPlan.stepPlanVersion ||
        geometry.second.size() != core.executionPlan.steps.size()) return false;
    const auto sameSlots = [] (const auto& cached, const auto& current) {
      if (cached.size() != current.size()) return false;
      for (std::size_t i = 0; i < current.size(); ++i) {
        const auto& slot = current[i];
        if (cached[i] != std::tie(slot.slotId, slot.dtype, slot.shape, slot.layoutDigest,
                                  slot.source, slot.producerStepId, slot.producerSlotId))
          return false;
      }
      return true;
    };
    for (std::size_t i = 0; i < core.executionPlan.steps.size(); ++i) {
      const auto& cached = geometry.second[i];
      const auto& current = core.executionPlan.steps[i];
      if (std::get<0>(cached) != current.stepId || std::get<1>(cached) != current.unitId ||
          !sameSlots(std::get<2>(cached), current.inputSlots) ||
          !sameSlots(std::get<3>(cached), current.outputSlots) ||
          std::get<4>(cached) != current.sourceLayers ||
          std::get<5>(cached) != current.onnxNodeIndices) return false;
    }
    if (std::get<0>(identity) != core.candidateDigest || std::get<1>(identity) != core.modelDigest ||
        std::get<2>(identity) != core.graphDigest || std::get<3>(identity) != core.assignment.providerByRole ||
        std::get<6>(identity) != core.generationContract.stateInputNames ||
        std::get<7>(identity) != core.generationContract.stateOutputNames)
      return false;
    const auto& roles = std::get<4>(identity);
    if (roles.size() != core.roleContracts().size()) return false;
    const auto sameTensors = [](const auto& cached, const auto& current) {
      if (cached.size() != current.size()) return false;
      for (std::size_t i = 0; i < current.size(); ++i)
        if (cached[i] != std::tie(current[i].name, current[i].dtype, current[i].shape)) return false;
      return true;
    };
    for (const auto& role : core.roleContracts()) {
      const auto found = roles.find(role.first);
      if (found == roles.end()) return false;
      const auto& cached = found->second;
      if (std::get<0>(cached) != role.second.role || std::get<1>(cached) != role.second.rank ||
          !sameTensors(std::get<2>(cached), role.second.expectedInputs) ||
          !sameTensors(std::get<3>(cached), role.second.expectedOutputs) ||
          std::get<4>(cached) != role.second.layerBegin ||
          std::get<5>(cached) != role.second.layerEnd) return false;
    }
    const auto& dependencies = std::get<5>(identity);
    if (dependencies.size() != core.executionPlan.dependencies.size()) return false;
    for (std::size_t i = 0; i < dependencies.size(); ++i) {
      const auto& cached = dependencies[i];
      const auto& current = core.executionPlan.dependencies[i];
      if (std::get<4>(cached) != current.operationKind) return false;
      if (current.operationKind == "TOKEN_FEEDBACK") continue;
      if (std::get<0>(cached) != current.producers || std::get<1>(cached) != current.consumers ||
          std::get<2>(cached) != current.tensors || std::get<3>(cached) != current.keyScope ||
          std::get<6>(cached) != current.producerStepId ||
          std::get<7>(cached) != current.producerSlotId ||
          std::get<8>(cached) != current.consumerStepId ||
          std::get<9>(cached) != current.consumerSlotId) return false;
      const auto& transfers = std::get<5>(cached);
      if (transfers.size() != current.redistributions.size()) return false;
      for (std::size_t j = 0; j < transfers.size(); ++j) {
        const auto& transfer = current.redistributions[j];
        if (transfers[j] != std::tie(transfer.tensor, transfer.operation, transfer.producerRanks,
            transfer.consumerRanks, transfer.integrityDigest, transfer.sourceLayoutDigest,
            transfer.targetLayoutDigest)) return false;
      }
    }
    return true;
  }
  static Identity identityFrom(const NativePlacementPlanCore& core)
  {
    std::map<std::string, RoleGeometry> roles;
    const auto tensors = [](const auto& contracts) {
      std::vector<TensorGeometry> result;
      result.reserve(contracts.size());
      for (const auto& tensor : contracts) result.emplace_back(tensor.name, tensor.dtype, tensor.shape);
      return result;
    };
    for (const auto& role : core.roleContracts())
      roles.emplace(role.first, RoleGeometry{role.second.role, role.second.rank,
        tensors(role.second.expectedInputs), tensors(role.second.expectedOutputs),
        role.second.layerBegin, role.second.layerEnd});
    std::vector<DependencyGeometry> dependencies;
    dependencies.reserve(core.executionPlan.dependencies.size());
    for (const auto& dependency : core.executionPlan.dependencies) {
      if (dependency.operationKind == "TOKEN_FEEDBACK") {
        // Preserve indexes, but feedback is authorized/expanded by the group
        // builder and is never a base readiness endpoint. Its scope is fresh
        // per request and cannot invalidate the reusable activation layout.
        dependencies.emplace_back(std::vector<std::string>{}, std::vector<std::string>{},
          std::vector<std::string>{}, "", "TOKEN_FEEDBACK", std::vector<TransferGeometry>{},
          "", "", "", "");
        continue;
      }
      std::vector<TransferGeometry> transfers;
      for (const auto& transfer : dependency.redistributions)
        transfers.emplace_back(transfer.tensor, transfer.operation, transfer.producerRanks,
          transfer.consumerRanks, transfer.integrityDigest, transfer.sourceLayoutDigest,
          transfer.targetLayoutDigest);
      // Request topic/name and size forecasts are refreshed outside geometry.
      dependencies.emplace_back(dependency.producers, dependency.consumers, dependency.tensors,
        dependency.keyScope, dependency.operationKind, std::move(transfers),
        dependency.producerStepId, dependency.producerSlotId,
        dependency.consumerStepId, dependency.consumerSlotId);
    }
    return {core.candidateDigest, core.modelDigest, core.graphDigest,
      core.assignment.providerByRole, std::move(roles), std::move(dependencies),
      core.generationContract.stateInputNames, core.generationContract.stateOutputNames,
      stepGeometry(core.executionPlan)};
  }
  Identity identity;
  std::map<std::size_t, std::vector<NativeTensorEndpointV3>> endpoints;
};
namespace {
const NativeExecutionStepSpec&
exactStep(const NativeExecutionPlan& plan, std::string_view id, const std::string& unit)
{
  const auto found = std::find_if(plan.steps.begin(), plan.steps.end(),
    [&](const auto& value) { return value.stepId == id && value.unitId == unit; });
  if (found == plan.steps.end())
    throw std::invalid_argument("v2 endpoint has no matching step owner");
  return *found;
}

// Borrowed only while building this projection; the sealed plan owns both ports.
std::pair<const NativeStepSlotSpec*, const NativeStepSlotSpec*>
exactStepPorts(const NativeExecutionPlan& plan, const NativeDependencySpec& dependency)
{
  const bool shared = isSharedTensorPartial(dependency);
  if (dependency.producers.size() != 1 || dependency.consumers.empty() ||
      (!shared && dependency.consumers.size() != 1) ||
      dependency.tensors.size() != 1 || !dependency.redistributions.empty())
    throw std::invalid_argument("v2 endpoint requires one replicated step tensor");
  const auto slot = [] (const auto& values, std::string_view id)
    -> const NativeStepSlotSpec& {
    const auto found = std::find_if(values.begin(), values.end(),
      [&] (const auto& value) { return value.slotId == id; });
    if (found == values.end())
      throw std::invalid_argument("v2 endpoint has no matching step port");
    return *found;
  };
  const auto& output = slot(exactStep(plan, dependency.producerStepId, dependency.producers.front()).outputSlots,
                            dependency.producerSlotId);
  const auto& consumer = dependency.consumers.front();
  const auto binding = shared ? findSharedPartialInput(plan, dependency, consumer) :
    std::pair<std::string_view, std::string_view>{dependency.consumerStepId,
                                                 dependency.consumerSlotId};
  const auto& input = slot(exactStep(plan, binding.first, consumer).inputSlots, binding.second);
  if (output.source != "LOCAL_STEP" || input.source != "REMOTE_STEP" ||
      input.producerStepId != dependency.producerStepId ||
      input.producerSlotId != dependency.producerSlotId || output.dtype != input.dtype ||
      output.shape != input.shape || output.layoutDigest != input.layoutDigest)
    throw std::invalid_argument("v2 endpoint step ports disagree");
  return {&output, &input};
}

NativeTensorEndpointV3 staticEndpoint(const NativeTensorEndpointV3& source)
{
  NativeTensorEndpointV3 e;
  e.operation = source.operation; e.sourceKind = source.sourceKind;
  e.producerRole = source.producerRole; e.producerRank = source.producerRank;
  e.consumerRoles = source.consumerRoles; e.tensorId = source.tensorId;
  e.tensorDigest = source.tensorDigest; e.bundleTensorNames = source.bundleTensorNames;
  e.layoutDigest = source.layoutDigest; e.targetLayoutDigest = source.targetLayoutDigest;
  e.microbatch = source.microbatch;
  // The naming coordinates are part of the endpoint identity, so a cached layout must keep them.
  e.namingStepId = source.namingStepId;
  e.namingLayerBegin = source.namingLayerBegin; e.namingLayerEnd = source.namingLayerEnd;
  e.namingPortId = source.namingPortId;
  return e;
}
std::uint64_t fixedBundleBytes(const NativeSelectionRoleV3& producer,
                              const std::vector<std::string>& names,
                              std::size_t tokenCount = 0,
                              std::optional<TensorBundleEncodingMember> lineage = {},
                              std::uint64_t totalTokens = 0)
{
  try {
    if (names.empty()) return 0;
    std::vector<TensorBundleEncodingMember> members;
    members.reserve(names.size() + (lineage ? 1 : 0));
    for (const auto& name : names) {
      const NativeAssemblyTensorContractV3* found = nullptr;
      const auto match = [&](const auto& contracts) {
        for (const auto& contract : contracts) {
          if (contract.name != name) continue;
          if (found && (found->dtype != contract.dtype || found->shape != contract.shape))
            throw std::invalid_argument("ambiguous tensor prefetch shape");
          found = &contract;
        }
      };
      match(producer.expectedOutputs);
      match(producer.expectedInputs);
      if (!found) return 0;
      std::uint64_t bytes = tensorElementByteSize(tensorElementTypeFromName(found->dtype));
      for (const auto& dimension : found->shape) {
        const auto* fixed = std::get_if<std::int64_t>(&dimension);
        std::uint64_t value = 0;
        if (fixed) {
          if (*fixed < 0) return 0;
          value = static_cast<std::uint64_t>(*fixed);
        }
        else {
          const auto& symbol = std::get<std::string>(dimension);
          if (symbol == "tokens" || symbol == "sequence") value = tokenCount;
          else if (symbol == "total_sequence_length") value = totalTokens;
          if (!value) return 0;
        }
        if (bytes && value > std::numeric_limits<std::uint64_t>::max() / bytes) return 0;
        bytes *= value;
      }
      members.push_back({name.size(), found->shape.size(), bytes});
    }
    if (lineage) members.push_back(*lineage);
    return tensorBundleEncodedSize(members);
  }
  catch (const std::exception&) { return 0; }
}

TensorBundleEncodingMember
generationLineageMember(const NativeTensorEndpointV3& endpoint,
                        const NativeGenerationExecutionContractV1& generation,
                        std::uint32_t newTokens, const char* transition)
{
  // All counters are fixed width and the two runtime digests have the same
  // encoded length as the sealed plan digest. Only field lengths are used here.
  GenerationEpochLineageV1 layout;
  layout.requestId = endpoint.requestId;
  layout.attemptEpoch = endpoint.attempt;
  layout.planDigest = endpoint.planDigest;
  layout.generationId = generation.generationId;
  layout.streamEpoch = 1;
  layout.inferenceEpoch = transition == std::string_view(GenerationEpochLineageV1::PREFILL) ? 0 : 1;
  layout.transitionKind = transition;
  layout.logicalPrefixDigest = endpoint.planDigest;
  layout.logicalPrefixTokenCount = newTokens;
  layout.positionDigest = endpoint.planDigest;
  layout.producerRole = endpoint.producerRole;
  layout.consumerRole = endpoint.consumerRoles.front();
  return {generationEpochLineageTensorName().size(), 1, generationEpochLineageWireSize(layout)};
}

std::uint64_t
stepBundleBytes(const NativeStepSlotSpec& output, const NativeTensorEndpointV3& endpoint,
                const NativeGenerationExecutionContractV1& generation, std::size_t newTokens,
                const char* transition, const std::vector<std::int64_t>& shape)
{
  try {
    const auto bytes = tensorStorageByteSize(tensorElementTypeFromName(output.dtype), shape);
    const auto& name = endpoint.bundleTensorNames.empty()
      ? output.slotId : endpoint.bundleTensorNames.front();
    return tensorBundleEncodedSize({{name.size(), output.shape.size(), bytes},
      generationLineageMember(endpoint, generation, static_cast<std::uint32_t>(newTokens),
                              transition)});
  }
  catch (const std::invalid_argument&) { return 0; }
  catch (const std::length_error&) { return 0; }
}

std::uint64_t
generationStepBytes(const NativeStepSlotSpec& output, const NativeTensorEndpointV3& endpoint,
                    const NativeGenerationExecutionContractV1& generation,
                    std::size_t newTokens, const char* transition, bool singleBatch)
{
  if (newTokens == 0 || newTokens > std::numeric_limits<std::uint32_t>::max() ||
      generation.generationId.empty() || endpoint.bundleTensorNames.size() > 1) return 0;
  std::vector<std::int64_t> shape;
  for (const auto& extent : output.shape) {
    if (const auto* dimension = std::get_if<std::int64_t>(&extent)) {
      if (*dimension <= 0) return 0;
      shape.push_back(*dimension);
    }
    else {
      const auto value = detail::generationStepExtent(std::get<std::string>(extent), newTokens,
                                                       singleBatch);
      if (value == 0) return 0;
      shape.push_back(value);
    }
  }
  return stepBundleBytes(output, endpoint, generation, newTokens, transition, shape);
}

std::optional<TensorSegmentManifestGeometry>
manifestGeometry(std::uint64_t count, std::uint64_t limit, std::uint64_t chunk)
{
  if (count < 2 || count > limit ||
      count > ndn_service_framework::SegmentManifestVerifier::MAX_SOURCE_PACKETS) return std::nullopt;
  return TensorSegmentManifestGeometry{static_cast<std::uint32_t>(count),
                                       static_cast<std::uint32_t>(chunk)};
}

std::string hash(const NativeJson& value) { return nativePlanningDigest(nativeCanonicalJson(value)); }
bool digest(const std::string& value)
{
  return value.size() == 71 && value.compare(0, 7, "sha256:") == 0 &&
    std::all_of(value.begin() + 7, value.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}
bool cpu(std::string value)
{
  const auto first = value.find_first_not_of(" \t\r\n");
  if (first == std::string::npos) return false;
  value = value.substr(first, value.find_last_not_of(" \t\r\n") - first + 1);
  std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) { return std::tolower(c); });
  return value == "cpu" || (value.size() >= 4 && value.substr(value.size() - 4) == "-cpu");
}

NativeJson
manifestIdentity(const NativeTensorEndpointV3& endpoint)
{
  auto result = NativeJson::object();
  result["attempt"] = endpoint.attempt;
  result["bundleTensorNames"] = endpoint.bundleTensorNames;
  result["consumers"] = endpoint.consumerRoles;
  result["epoch"] = endpoint.groupEpoch;
  result["group"] = endpoint.groupId;
  result["operation"] = endpoint.operation;
  result["planDigest"] = endpoint.planDigest;
  result["producer"] = endpoint.producerRole;
  result["requestId"] = endpoint.requestId;
  result["round"] = endpoint.round;
  result["tensor"] = endpoint.tensorId;
  result["tensorDigest"] = endpoint.tensorDigest;
  return result;
}

void
certifyEndpointImpl(NativeTensorEndpointV3& endpoint)
{
  if (endpoint.sourceKind == "ROLE")
    endpoint.manifestDigest = hash(manifestIdentity(endpoint));
  endpoint.endpointDigest = detail::tensorEndpointDigest(endpoint);
}
} // namespace

detail::TensorEndpointSeries::TensorEndpointSeries(NativeTensorEndpointV3 endpoint)
  : m_endpoint(std::move(endpoint))
  , m_manifest(manifestIdentity(m_endpoint))
  , m_identity(tensorEndpointIdentity(m_endpoint))
{
  if (m_endpoint.sourceKind != "ROLE" || m_endpoint.namingOperationStride != 0 ||
      !m_endpoint.manifestDigest.empty() || !m_endpoint.endpointDigest.empty())
    throw std::invalid_argument("endpoint series requires a fresh unstrided role");
}

void
NativePlanProjectionBuilder::certifyEndpoint(NativeTensorEndpointV3& endpoint)
{
  certifyEndpointImpl(endpoint);
}

std::uint32_t
NativePlanProjectionBuilder::prefillChunkCount(std::uint32_t tokenCount)
{
  if (tokenCount <= NATIVE_PREFILL_CHUNK_TOKENS_V1 ||
      tokenCount > NATIVE_MAX_PREFILL_CHUNKS_V1 * NATIVE_PREFILL_CHUNK_TOKENS_V1)
    return 0;
  return static_cast<std::uint32_t>(
    (static_cast<std::uint64_t>(tokenCount) + NATIVE_PREFILL_CHUNK_TOKENS_V1 - 1) /
    NATIVE_PREFILL_CHUNK_TOKENS_V1);
}

std::uint32_t
NativePlanProjectionBuilder::prefillChunkTokenCount(std::uint32_t tokenCount,
                                                    std::uint32_t ordinal)
{
  const auto chunks = prefillChunkCount(tokenCount);
  if (chunks == 0 || ordinal >= chunks) return 0;
  const auto position = static_cast<std::uint64_t>(ordinal) * NATIVE_PREFILL_CHUNK_TOKENS_V1;
  const auto remaining = static_cast<std::uint64_t>(tokenCount) - position;
  return static_cast<std::uint32_t>(
    std::min<std::uint64_t>(remaining, NATIVE_PREFILL_CHUNK_TOKENS_V1));
}

NativeTensorEndpointV3
NativePlanProjectionBuilder::derivePrefillChunkEndpoint(
  const NativeTensorEndpointV3& base, std::uint32_t ordinal)
{
  const auto chunks = prefillChunkCount(base.prefillTokenCount);
  if (chunks == 0 || ordinal >= chunks || base.sourceKind != "ROLE" ||
      base.operation != "PIPELINE" || base.namingOperationStride == 0 ||
      base.round >= base.namingOperationStride || base.consumerRoles.size() != 1 ||
      base.microbatch != 0 || !base.segmentManifest ||
      base.continuationSegmentManifest || base.inlineFirstSegment) {
    throw std::invalid_argument("prefill slice is outside its signed geometry");
  }
  auto endpoint = base;
  if (ordinal == 0) {
    certifyEndpointImpl(endpoint);
    return endpoint;
  }
  endpoint.microbatch = ordinal;
  endpoint.prefetchBundleBytes = 0;
  endpoint.prefetchSegmentBytes = 0;
  endpoint.continuationSegmentManifest.reset();
  const auto count = prefillChunkTokenCount(base.prefillTokenCount, ordinal);
  if (count == 0) throw std::invalid_argument("prefill slice length is invalid");
  if (count < NATIVE_PREFILL_CHUNK_TOKENS_V1) {
    if (!base.prefillTailSegmentManifest)
      throw std::invalid_argument("prefill tail slice lacks signed geometry");
    endpoint.segmentManifest = base.prefillTailSegmentManifest;
  }
  endpoint.inlineFirstSegment = false;
  certifyEndpointImpl(endpoint);
  return endpoint;
}

NativeTensorEndpointV3
NativePlanProjectionBuilder::deriveGenerationEndpoint(
  const NativeTensorEndpointV3& base, const NativeGenerationEndpointRangeV1& range,
  std::uint64_t sequence)
{
  if (range.epochCount < 2 || range.epochCount > MAX_NATIVE_GENERATED_TOKENS + 1 ||
      range.operationStride == 0 || range.operationStride > (1U << 20) ||
      sequence >= range.epochCount ||
      (base.sourceKind != "ROLE" && sequence != 0) ||
      (base.sourceKind == "ROLE" && (base.namingOperationStride != range.operationStride ||
        base.round >= range.operationStride || range.epochCount - 1 >
          (std::numeric_limits<std::uint64_t>::max() - base.round) / range.operationStride)))
    throw std::invalid_argument("generation endpoint range or sequence is invalid");
  if (base.prefillTokenCount != 0) {
    if (base.sourceKind != "ROLE" || base.operation != "PIPELINE" ||
        !base.segmentManifest || base.continuationSegmentManifest ||
        base.inlineFirstSegment || base.microbatch != 0 ||
        prefillChunkCount(base.prefillTokenCount) == 0)
      throw std::invalid_argument("prefill base endpoint has invalid signed geometry");
    if (sequence == 0) return derivePrefillChunkEndpoint(base, 0);
  }
  auto endpoint = base;
  if (endpoint.sourceKind == "ROLE") {
    endpoint.round += sequence * range.operationStride;
    if (sequence != 0) {
      endpoint.prefetchBundleBytes = 0;
      endpoint.prefetchSegmentBytes = 0;
      if (base.segmentManifest || base.continuationSegmentManifest) {
        endpoint.segmentManifest = base.continuationSegmentManifest;
        endpoint.continuationSegmentManifest.reset();
        endpoint.inlineFirstSegment = !endpoint.segmentManifest;
      }
      if (base.prefillTokenCount != 0) {
        // Decode and terminal epochs keep the ordinary dynamically framed
        // object; the bounded prefill partition applies only to epoch zero.
        endpoint.prefillTokenCount = 0;
        endpoint.prefillTailSegmentManifest.reset();
        endpoint.microbatch = 0;
      }
    }
  }
  certifyEndpoint(endpoint);
  return endpoint;
}

std::map<std::string, NativeRoleProjectionInputs> NativePlanProjectionBuilder::build(
  const NativeSealedPlan& sealed, const NativeSplitCandidate& candidate,
  const std::vector<NativeAdmittedOfferV3>& offers, const NativeProjectionContext& context)
{
  sealed.validate();
  return buildFromValidatedSealed(sealed, candidate, offers, context);
}

std::map<std::string, NativeRoleProjectionInputs> NativePlanProjectionBuilder::build(
  const NativeOwnedSealedPlan& sealed, const NativeSplitCandidate& candidate,
  const std::vector<NativeAdmittedOfferV3>& offers, const NativeProjectionContext& context)
{
  return buildFromValidatedSealed(sealed.value(), candidate, offers, context);
}

std::map<std::string, NativeRoleProjectionInputs>
NativePlanProjectionBuilder::buildFromValidatedSealed(
  const NativeSealedPlan& sealed, const NativeSplitCandidate& candidate,
  const std::vector<NativeAdmittedOfferV3>& offers, const NativeProjectionContext& context)
{
  const auto& core = sealed.core;
  if (candidate.computedDigest() != candidate.candidateDigest || candidate.candidateDigest != core.candidateDigest ||
      candidate.model.intentDigest() != core.modelDigest ||
      candidate.model.contentDigest != core.sourceContentDigest || candidate.graphDigest != core.graphDigest ||
      !context.nowMs || context.nowMs >= core.expiresAtMs || !context.noProgressMs || !context.maxSegments)
    throw std::invalid_argument("projection candidate or request bounds differ from sealed plan");
  std::map<std::string, const NativeAdmittedOfferV3*> admitted;
  for (const auto& offer : offers)
    if (!admitted.emplace(offer.observation().provider, &offer).second)
      throw std::invalid_argument("projection contains duplicate admitted providers");
  std::map<std::string, NativeRoleProjectionInputs> result;
  for (const auto& assignment : core.assignment.providerByRole) {
    const auto& role = assignment.first;
    const auto& spec = core.roleContracts().at(role);
    const auto found = admitted.find(assignment.second);
    if (found == admitted.end()) throw std::invalid_argument("projection has no admitted assigned provider");
    // The same Provider may own several roles.  Validate the grant view
    // against this exact role so a valid grant for the first co-located role
    // cannot accidentally stand in for another role's artifact identity.
    NativePlanSealer::grantViewFromValidatedCore(core, *found->second, sealed.security, role);
    const auto& offer = found->second->observation();
    if (offer.capturedAtMs > context.nowMs || offer.expiresAtMs <= context.nowMs)
      throw std::invalid_argument("projection offer is outside the frozen time window");
    auto& value = result[role];
    value.executionRole = {role, spec.role, spec.rank, spec.layerBegin, spec.layerEnd,
      spec.backend, spec.adapterId, spec.adapterVersion};
    value.dataflow.requestId = core.requestId; value.dataflow.attempt = core.attempt;
    value.dataflow.planDigest = sealed.planDigest; value.dataflow.role = role;
    auto resources = NativeJson::array();
    std::uint64_t sequence = 1;
    for (const auto& resource : offer.resources) {
      sequence = std::max(sequence, resource.resourceSequence);
      resources.push_back(NativeJson{{"device", resource.device}, {"total_memory_mb", resource.totalMemoryMb},
        {"free_memory_mb", resource.freeMemoryMb}, {"active_requests", resource.activeRequests},
        {"resource_sequence", resource.resourceSequence}, {"captured_at_ms", resource.capturedAtMs},
        {"topology_digest", resource.topologyDigest}});
    }
    const bool onCpu = cpu(spec.backend);
    if ((onCpu && !spec.deviceSet.empty()) || (!onCpu && (spec.deviceSet.size() != 1 ||
        std::find(offer.devices.begin(), offer.devices.end(), spec.deviceSet.front()) == offer.devices.end())))
      throw std::invalid_argument("projection device differs from admitted topology");
    value.deviceBinding = {onCpu ? "CPU" : "SINGLE_DEVICE", assignment.second, role, offer.offerDigest,
      offer.topologyDigest, hash(resources), sequence, onCpu ? "" : spec.deviceSet.front(), "EXCLUSIVE_ROLE"};
  }
  for (const auto& capability : context.groupCapabilitiesByRole) {
    if (!result.count(capability.first)) throw std::invalid_argument("projection capability has a foreign role");
    result.at(capability.first).groupCapabilityV1 = capability.second;
  }
  std::shared_ptr<const NativeStaticProjectionLayout> cachedLayout;
  std::shared_ptr<NativeStaticProjectionLayout> newLayout;
  const auto identityTiming = detail::nativePhaseStarted();
  if (context.layoutOwner) {
    if (*context.layoutOwner && (*context.layoutOwner)->matches(core))
      cachedLayout = *context.layoutOwner;
    else {
      newLayout = std::make_shared<NativeStaticProjectionLayout>();
      newLayout->identity = NativeStaticProjectionLayout::identityFrom(core);
    }
  }
  detail::logNativeWorkPhase(core.requestId, "projection_layout_identity", identityTiming);
  const auto geometryTiming = detail::nativePhaseStarted();
  const auto selected = [&](const std::string& stage) {
    for (const auto& item : core.roleContracts())
      if (item.second.role == stage && item.second.rank == 0) return item.first;
    throw std::invalid_argument("projection ingress or egress stage has no selected role");
  };
  const auto endpointBase = [&] {
    NativeTensorEndpointV3 e;
    e.requester = core.requesterIdentity;
    e.requestId = core.requestId; e.attempt = core.attempt; e.planDigest = sealed.planDigest;
    e.publicRequestId = context.publicRequestId;
    e.namingOperationStride = core.generationContract.enabled
      ? core.generationContract.streamingOperationStride : 0;
    e.securityProfile = "NDNSF_DATA_V1"; e.noProgressDeadlineMs = context.noProgressMs;
    e.hardDeadlineMs = core.expiresAtMs - context.nowMs;
    return e;
  };
  // N5 naming coordinates: every fact below is read from the verified plan, never from a label or a per-unit
  // degree. The phase is the object's production class, decided before any output exists.
  const auto applyNamingCoordinates = [&](NativeTensorEndpointV3& endpoint,
                                          const NativeDependencySpec& dependency) {
    if (dependency.operationKind == "TOKEN_FEEDBACK") {
      endpoint.namingStepId = "token-feedback";
      endpoint.namingPortId = endpoint.tensorId;
      return;
    }
    endpoint.namingStepId = dependency.producerStepId.empty() ? "role-execution"
      : detail::nativeTensorNamingCoordinate(dependency.producerStepId);
    endpoint.namingPortId = dependency.producerSlotId.empty() ? "role-execution"
      : detail::nativeTensorNamingCoordinate(dependency.producerSlotId);
    const auto role = core.roleContracts().find(endpoint.producerRole);
    if (!dependency.producerStepId.empty()) {
      const auto& step = exactStep(core.executionPlan, dependency.producerStepId,
                                  endpoint.producerRole);
      const auto [begin, end] = step.sourceLayers;
      if (end != 0 && (role == core.roleContracts().end() ||
          begin < role->second.layerBegin || end > role->second.layerEnd))
        throw std::invalid_argument("tensor step layer range is outside its source role");
      endpoint.namingLayerBegin = begin;
      endpoint.namingLayerEnd = end;
    }
    else if (role != core.roleContracts().end() && role->second.layerEnd != 0) {
      endpoint.namingLayerBegin = role->second.layerBegin;
      endpoint.namingLayerEnd = role->second.layerEnd;
    }
  };
  if (!candidate.inputIngressRole.empty()) {
    if (!digest(context.logicalInputDigest) || !digest(context.inputLayoutDigest))
      throw std::invalid_argument("projection application input identity is missing");
    // Every unit whose template reads an epoch input needs the request itself, and a sharded
    // unit embeds its own table shard, so each one reads the tokens rather than receiving a
    // peer's activation. A pipeline unit after the first consumes the previous stage's
    // activations and declares no epoch input, so it is not admitted here and the historical
    // single-ingress topology is preserved for a step-less plan.
    std::vector<std::string> ingressRoles;
    if (core.executionPlan.steps.empty()) {
      ingressRoles.push_back(selected(candidate.inputIngressRole));
    }
    else {
      for (const auto& role : core.executionPlan.roles) {
        const auto readsEpochInput = std::any_of(
          core.executionPlan.steps.begin(), core.executionPlan.steps.end(),
          [&role] (const NativeExecutionStepSpec& step) {
            return step.unitId == role &&
                   std::any_of(step.inputSlots.begin(), step.inputSlots.end(),
                     [] (const NativeStepSlotSpec& slot) {
                       return slot.source == "EPOCH_INPUT";
                     });
          });
        if (readsEpochInput) ingressRoles.push_back(role);
      }
    }
    for (const auto& ingressRole : ingressRoles) {
      auto e = endpointBase(); e.producerNamespace = core.requesterIdentity;
      e.namingOperationStride = 0;
      e.groupId = "application-input"; e.groupEpoch = "attempt-" + std::to_string(core.attempt);
      e.operation = "APPLICATION_INPUT"; e.sourceKind = "APPLICATION_INPUT";
      e.consumerRole = ingressRole; e.consumerRoles = {e.consumerRole};
      e.tensorId = "application-input"; e.tensorDigest = e.manifestDigest = context.logicalInputDigest;
      e.layoutDigest = e.targetLayoutDigest = context.inputLayoutDigest; e.segmentCount = 1;
      certifyEndpoint(e); result.at(e.consumerRole).dataflow.mustFetch.push_back(std::move(e));
    }
  }
  std::set<std::string> outgoing;
  // C6 makes the terminal response owner the only sampler, so it is the only role that may
  // feed itself a next-epoch token. Every other unit receives that same token as a signed
  // cross-role edge, which the loop below binds and publishes like any other endpoint. A
  // self edge on any other role would claim a token that role never sampled, so it is the
  // shape refused here -- not the number of roles. The owner is read from the sealed
  // candidate, which is the same field the terminal owner is recorded from below.
  // C6 makes the terminal response owner the only sampler, so only that role may feed itself
  // the next-epoch token. A self edge on any other role would claim a token its role never
  // sampled. A single-role plan has no other candidate, so its own role is the owner.
  const std::string samplerRole = [&] {
    if (core.executionPlan.roles.size() == 1)
      return core.executionPlan.roles.front();
    if (!candidate.resultEgressRole.empty()) return selected(candidate.resultEgressRole);
    std::set<std::string> consumed;
    for (const auto& dependency : core.executionPlan.dependencies)
      for (const auto& consumer : dependency.consumers) consumed.insert(consumer);
    for (const auto& role : core.executionPlan.roles)
      if (consumed.count(role) == 0) return role;
    return std::string{};
  }();
  // A training plan carries no step template, so its sealed edges bind the single
  // logical training object id instead of role port names.
  const bool training = core.executionPlan.training.has_value();
  std::set<std::size_t> consumedBindings;
  for (std::size_t index = 0; index < core.executionPlan.dependencies.size(); ++index) {
    const auto& dependency = core.executionPlan.dependencies[index];
    const bool feedback = dependency.operationKind == "TOKEN_FEEDBACK";
    // A same-role feedback loop is authenticated local control; it creates
    // no published Data and stays outside the network endpoint lists.
    if (feedback && dependency.producers.size() == 1 &&
        dependency.producers == dependency.consumers) {
      if (!core.generationContract.enabled ||
          dependency.producers.front() != samplerRole)
        throw std::invalid_argument("self feedback requires the authenticated single-role local plan");
      continue;
    }
    const auto bound = context.dependencies.find(index);
    if (bound == context.dependencies.end() || bound->second.groupId.empty() || bound->second.groupEpoch.empty() ||
        dependency.producers.empty() || dependency.consumers.empty() || dependency.tensors.empty())
      throw std::invalid_argument("projection dependency group or tensor identity is missing");
    consumedBindings.insert(index);
    const auto& binding = bound->second;
    std::set<std::string> producerProviders;
    for (const auto& role : dependency.producers) producerProviders.insert(core.assignment.providerByRole.at(role));
    if (producerProviders.size() != binding.producerNamespaces.size())
      throw std::invalid_argument("projection namespace binding has a foreign provider cover");
    if (std::set<std::string>(dependency.producers.begin(), dependency.producers.end()).size() != dependency.producers.size() ||
        std::set<std::string>(dependency.consumers.begin(), dependency.consumers.end()).size() != dependency.consumers.size())
      throw std::invalid_argument("projection dependency repeats an owner");
    // Namespaces are current bindings even when geometry is reused.
    for (const auto& producer : dependency.producers) {
      if (!result.count(producer)) throw std::invalid_argument("projection dependency has a foreign producer");
      if (!feedback) outgoing.insert(producer);
      const auto prefix = binding.producerNamespaces.find(core.assignment.providerByRole.at(producer));
      if (prefix == binding.producerNamespaces.end() || prefix->second.empty() || prefix->second.front() != '/')
        throw std::invalid_argument("projection dependency has no bound producer namespace");
      if (ndn::Name(prefix->second) != ndn::Name(core.assignment.providerByRole.at(producer)))
        throw std::invalid_argument("projection tensor namespace differs from its actual Producer");
    }
    const auto appendEndpoint = [&](NativeTensorEndpointV3 e) {
      const auto& provider = core.assignment.providerByRole.at(e.producerRole);
      e.requester = core.requesterIdentity;
      e.namingOperationStride = core.generationContract.enabled ?
        core.generationContract.streamingOperationStride : 0;
      e.requestId = core.requestId; e.attempt = core.attempt; e.planDigest = sealed.planDigest;
      e.publicRequestId = context.publicRequestId;
      e.securityProfile = "NDNSF_DATA_V1"; e.noProgressDeadlineMs = context.noProgressMs;
      e.hardDeadlineMs = core.expiresAtMs - context.nowMs;
      e.producerNamespace = binding.producerNamespaces.at(provider);
      e.groupId = binding.groupId; e.groupEpoch = binding.groupEpoch; e.round = binding.operationIndex;
      e.dependencyId = dependency.dependencyId.empty()
        ? dependency.keyScope : dependency.dependencyId;
      e.segmentCount = context.maxSegments; e.inlineFirstSegment = context.inlineFirstSegment;
      e.prefetchBundleBytes = e.prefetchSegmentBytes = 0;
      const auto chunk = context.tensorSegmentBytesByProvider.find(provider);
      const auto manifestChunk = context.manifestSegmentBytesByProvider.find(provider);
      const bool knownChunk = chunk != context.tensorSegmentBytesByProvider.end() &&
        chunk->second != 0 && chunk->second <= ndn::MAX_NDN_PACKET_SIZE;
      const bool allowManifest = !feedback && knownChunk &&
        manifestChunk != context.manifestSegmentBytesByProvider.end() &&
        manifestChunk->second == chunk->second &&
        (context.segmentManifestDependencyId.empty() || context.segmentManifestDependencyId == e.dependencyId) &&
        std::all_of(e.consumerRoles.begin(), e.consumerRoles.end(), [&](const auto& role) {
          const auto& owner = core.assignment.providerByRole.at(role);
          return ndn::Name(owner) != ndn::Name(provider) &&
                 context.manifestSegmentBytesByProvider.count(owner) != 0;
        });
      // Only sealed shapes determine packet identity. Placement estimates
      // below remain hints. The compact range has one continuation geometry.
      const auto geometry = [&](std::uint64_t bytes, bool exactLength = true)
        -> std::optional<TensorSegmentManifestGeometry> {
        if (!bytes || !allowManifest) return std::nullopt;
        const auto count = 1 + (bytes - 1) / chunk->second;
        if (count > e.segmentCount ||
            count > ndn_service_framework::SegmentManifestVerifier::MAX_SOURCE_PACKETS)
          return std::nullopt;
        if (binding.directionalMembers && exactLength && !context.requireTensorSegmentManifests)
          return TensorSegmentManifestGeometry{static_cast<std::uint32_t>(count),
            static_cast<std::uint32_t>(chunk->second), false, bytes};
        return manifestGeometry(count, e.segmentCount, chunk->second);
      };
      const auto continuation = [&](std::uint64_t decode, std::uint64_t finalize) {
        if (decode && finalize && (decode - 1) / chunk->second == (finalize - 1) / chunk->second)
          e.continuationSegmentManifest = geometry(decode,
            decode == finalize || core.generationContract.mode == "TOKEN_FINAL");
      };
      std::uint64_t firstBytes = 0;
      std::uint64_t laterBytes = 0;
      bool authenticatedSingleSegment = false;
      // Size retained originals from sealed ports and the authenticated chunk
      // limit even when every packet is certificate-signed without a manifest.
      const bool sizeGeneration = context.compactGenerationEndpoints &&
        core.generationContract.enabled && (allowManifest ||
          (knownChunk && !feedback && core.generationContract.mode == "TOKEN_FINAL"));
      if (feedback && core.generationContract.enabled && knownChunk) {
        // The terminal feedback may omit lineage. Int64 covers Int32 tokens too.
        firstBytes = laterBytes = tensorBundleEncodedSize({
          {e.tensorId.size(), 2, sizeof(std::int64_t)},
          {std::char_traits<char>::length(NATIVE_TOKEN_FEEDBACK_TERMINAL), 1, 1},
          generationLineageMember(e, core.generationContract, 1,
                                  GenerationEpochLineageV1::CHECKPOINT_FINALIZE)});
        authenticatedSingleSegment = firstBytes <= chunk->second;
      }
      bool projectedGeneration = false;
      if (sizeGeneration &&
          (dependency.operationKind == "TENSOR_PARTIAL" ||
           (e.operation == "PIPELINE" &&
            core.executionPlan.stepPlanVersion == NATIVE_STEP_PLAN_VERSION_V2)) &&
          dependency.redistributions.empty() && dependency.producers.size() == 1 &&
          !dependency.producerStepId.empty()) {
        projectedGeneration = allowManifest;
        const auto* output = exactStepPorts(core.executionPlan, dependency).first;
        const auto bytes = [&](std::size_t tokens, const char* kind) {
          // prefillTokenCount is nonzero only for a verified [1, tokens] input.
          return generationStepBytes(*output, e, core.generationContract, tokens, kind,
                                     context.prefillTokenCount > 0);
        };
        const auto prefill = bytes(context.prefillTokenCount, GenerationEpochLineageV1::PREFILL);
        const auto decode = bytes(1, GenerationEpochLineageV1::DECODE);
        const auto finalize = bytes(1, GenerationEpochLineageV1::CHECKPOINT_FINALIZE);
        firstBytes = prefill;
        laterBytes = std::max(decode, finalize);
        e.segmentManifest = geometry(prefill);
        // An internal activation has a sealed step port, but can terminate
        // with a marker just like a whole-role pipeline.
        if (dependency.operationKind == "TENSOR_PARTIAL") continuation(decode, finalize);
        authenticatedSingleSegment = prefill && prefill <= chunk->second;
        if (context.requireTensorSegmentManifests &&
            (!decode || !finalize || (!e.continuationSegmentManifest &&
                                      std::max(decode, finalize) > chunk->second)))
          throw std::invalid_argument("missing required TP continuation proof");
        if (e.segmentManifest) e.inlineFirstSegment = false;
        // A Reshape may lose axis names. Its input cardinality sizes payload storage
        // only. Keep the output rank on wire and leave all packet proofs unchanged.
        if (!firstBytes && !laterBytes && dependency.operationKind == "ACTIVATION" &&
            core.generationContract.mode == "TOKEN_FINAL" && e.bundleTensorNames.size() <= 1 &&
            context.prefillTokenCount && context.prefillTokenCount <= UINT32_MAX) {
          const auto total = detail::stepElements(candidate, e.dependencyId, context.prefillTokenCount);
          if (total) {
            const auto perToken = total / static_cast<std::int64_t>(context.prefillTokenCount);
            firstBytes = stepBundleBytes(*output, e, core.generationContract,
                                         context.prefillTokenCount, GenerationEpochLineageV1::PREFILL,
                                         {total});
            laterBytes = std::max(
              stepBundleBytes(*output, e, core.generationContract, 1,
                              GenerationEpochLineageV1::DECODE, {perToken}),
              stepBundleBytes(*output, e, core.generationContract, 1,
                              GenerationEpochLineageV1::CHECKPOINT_FINALIZE, {perToken}));
          }
        }
      }
      else if (sizeGeneration && e.operation == "PIPELINE" &&
               dependency.redistributions.empty() && dependency.producers.size() == 1 &&
               dependency.consumers.size() == 1 &&
               ((isGgufFolderRangeAbi(core.roleContracts().at(e.producerRole).backendAbi) &&
                 core.roleContracts().at(e.producerRole).backendAbi ==
                   core.roleContracts().at(e.consumerRoles.front()).backendAbi) ||
                core.roleContracts().at(e.producerRole).backend.find("onnxruntime") == 0) &&
               context.prefillTokenCount > 0 &&
               context.prefillTokenCount <= std::numeric_limits<std::uint32_t>::max()) {
        projectedGeneration = allowManifest;
        const auto& producerRole = core.roleContracts().at(e.producerRole);
        const auto total = static_cast<std::uint32_t>(context.prefillTokenCount);
        // ONNX state advances per invocation. Only the GGUF adapter implements
        // incremental state within one epoch, so size ONNX for the whole prompt.
        const bool gguf = isGgufFolderRangeAbi(producerRole.backendAbi);
        const bool chunked = allowManifest && gguf && total > NATIVE_PREFILL_CHUNK_TOKENS_V1;
        if (chunked && NativePlanProjectionBuilder::prefillChunkCount(total) == 0)
          throw std::invalid_argument("admitted prefill exceeds the bounded slice count");
        const auto tokens = chunked ? NATIVE_PREFILL_CHUNK_TOKENS_V1 : total;
        const auto lineage = generationLineageMember(e, core.generationContract, tokens,
                                                     GenerationEpochLineageV1::PREFILL);
        // TOKEN_FINAL starts without a restored prefix. The mask grows during
        // decode, so only prefill has an exact total sequence length.
        const std::uint64_t prompt =
          !gguf && core.generationContract.mode == "TOKEN_FINAL" ? total : 0;
        const auto bytes = fixedBundleBytes(producerRole, e.bundleTensorNames, tokens,
                                            lineage, prompt);
        if (bytes == 0) {
          if (chunked)
            throw std::invalid_argument("chunked prefill lacks exact tensor geometry");
        }
        else {
          firstBytes = bytes;
          e.segmentManifest = geometry(bytes);
          authenticatedSingleSegment = bytes <= chunk->second;
          // A PP continuation can be a terminal marker instead of an
          // activation. Size the reservation from the larger alternative,
          // but do not predeclare the marker as a fixed-size activation.
          laterBytes = fixedBundleBytes(producerRole, e.bundleTensorNames, 1,
            generationLineageMember(e, core.generationContract, 1,
                                    GenerationEpochLineageV1::CHECKPOINT_FINALIZE),
            prompt ? prompt + core.generationContract.maxGeneratedTokens : 0);
          if (context.requireTensorSegmentManifests &&
              (!laterBytes || laterBytes > chunk->second))
            throw std::invalid_argument("PP continuation lacks a single-packet proof");
          if (!e.segmentManifest) {
            if (chunked)
              throw std::invalid_argument(
                "chunked prefill lacks a signed segment manifest");
          }
          else {
            e.inlineFirstSegment = false;
            if (chunked) {
              e.prefillTokenCount = total;
              const auto tail = total % NATIVE_PREFILL_CHUNK_TOKENS_V1;
              if (tail != 0) {
                const auto tailBytes = fixedBundleBytes(
                  core.roleContracts().at(e.producerRole), e.bundleTensorNames, tail, lineage);
                if (tailBytes == 0)
                  throw std::invalid_argument(
                    "prefill tail slice lacks exact tensor geometry");
                e.prefillTailSegmentManifest = geometry(tailBytes);
                if (!e.prefillTailSegmentManifest)
                  throw std::invalid_argument(
                    "prefill tail slice lacks a signed segment manifest");
              }
            }
          }
        }
      }
      if (!projectedGeneration && !e.bundleTensorNames.empty() &&
          dependency.redistributions.empty() && dependency.producers.size() == 1 &&
          dependency.consumers.size() == 1 &&
          (dependency.operationKind == "ACTIVATION" || dependency.operationKind == "PIPELINE" ||
           (dependency.operationKind == "TENSOR_PARTIAL" && !core.generationContract.enabled)) &&
          knownChunk &&
          std::all_of(e.consumerRoles.begin(), e.consumerRoles.end(), [&](const auto& consumer) {
            const auto declared = context.tensorSegmentBytesByProvider.find(core.assignment.providerByRole.at(consumer));
            return declared != context.tensorSegmentBytesByProvider.end() && declared->second != 0 &&
              declared->second <= ndn::MAX_NDN_PACKET_SIZE;
          })) {
        auto bytes = fixedBundleBytes(core.roleContracts().at(e.producerRole), e.bundleTensorNames);
        // Proof geometry is frozen from the source contract and this request's ACKs.
        // Runtime or placement estimates only feed the legacy prefetch hint.
        if (bytes != 0 && allowManifest && e.sourceKind == "ROLE" &&
            !core.generationContract.enabled && e.consumerRoles.size() == 1) {
          const auto count = 1 + (bytes - 1) / chunk->second;
          authenticatedSingleSegment = count == 1;
          if (context.requireTensorSegmentManifests && authenticatedSingleSegment)
            e.segmentCount = 1;
          e.segmentManifest = manifestGeometry(count, e.segmentCount, chunk->second);
          if (e.segmentManifest) e.inlineFirstSegment = false;
        }
        if (bytes == 0) {
          const auto estimate = context.tensorPrefetchByDependency.find(index);
          if (estimate != context.tensorPrefetchByDependency.end() && estimate->second.tensorNames == e.bundleTensorNames)
            bytes = estimate->second.bundleBytes;
        }
        if (!e.segmentManifest && bytes != 0 &&
            1 + (bytes - 1) / chunk->second <= e.segmentCount) {
          e.prefetchBundleBytes = bytes; e.prefetchSegmentBytes = chunk->second;
        }
      }
      if (context.requireTensorSegmentManifests && !e.segmentManifest &&
          !authenticatedSingleSegment &&
          std::any_of(e.consumerRoles.begin(), e.consumerRoles.end(), [&](const auto& consumer) {
            return ndn::Name(core.assignment.providerByRole.at(consumer)) != ndn::Name(provider);
          })) {
        throw std::invalid_argument("signed segment manifest required for remote tensor " +
                                    e.dependencyId);
      }
      if (core.generationContract.mode == "TOKEN_FINAL" &&
          std::any_of(e.consumerRoles.begin(), e.consumerRoles.end(), [&](const auto& role) {
            return core.assignment.providerByRole.at(role) != provider;
          })) {
        auto& reserved = result.at(e.producerRole).retainedPacketBytes;
        const auto priorReservation = reserved;
        const auto charge = [&](const auto& shape, std::uint64_t bytes, std::uint64_t repeats) {
          if (!repeats) return;
          auto& objects = result.at(e.producerRole).retainedObjects;
          if (repeats > NATIVE_EXACT_OBJECTS - objects)
            throw std::invalid_argument("DI_SELECTION_RETENTION_CAPACITY");
          objects += repeats;
          std::uint64_t packets = 0;
          if (shape) {
            packets = shape->sourceSegments;
            if (!shape->memberBytes)
              packets += 1 + ndn_service_framework::SegmentManifestVerifier::pageCountFor(
                shape->sourceSegments);
          }
          else {
            // Dynamic framing may require a separate signed root.
            packets = 1 + (bytes && chunk != context.tensorSegmentBytesByProvider.end() &&
              chunk->second ? 1 + (bytes - 1) / chunk->second : e.segmentCount);
          }
          if (packets > (std::numeric_limits<std::uint64_t>::max() - reserved) /
                          ndn::MAX_NDN_PACKET_SIZE / repeats)
            throw std::invalid_argument("tensor retention estimate overflow");
          reserved += packets * ndn::MAX_NDN_PACKET_SIZE * repeats;
        };
        const auto slices = e.prefillTokenCount ? prefillChunkCount(e.prefillTokenCount) : 1U;
        charge(e.segmentManifest, firstBytes, slices - (e.prefillTailSegmentManifest ? 1 : 0));
        if (e.prefillTailSegmentManifest) charge(e.prefillTailSegmentManifest, 0, 1);
        charge(e.continuationSegmentManifest, laterBytes,
               core.generationContract.maxGeneratedTokens);
        if (geometryTiming.enabled) {
          std::ostringstream trace;
          trace << "NDNSF_DI_RETENTION dependency=" << e.dependencyId
                << " operation=" << dependency.operationKind << " manifest=" << allowManifest
                << " segmentBytes=" << (chunk == context.tensorSegmentBytesByProvider.end()
                                          ? 0 : chunk->second)
                << " prefill=" << firstBytes << " continuation=" << laterBytes
                << " reserved=" << reserved - priorReservation;
          logRuntimeEvidence(trace.str());
        }
      }
      e.consumerRole = e.consumerRoles.front();
      result.at(e.producerRole).dataflow.mayPublish.push_back(e);
      for (const auto& consumer : e.consumerRoles) {
        if (!result.count(consumer)) throw std::invalid_argument("projection dependency has a foreign consumer");
        e.consumerRole = consumer; result.at(consumer).dataflow.mustFetch.push_back(e);
      }
    };
    if (feedback) {
      if (!core.generationContract.enabled || core.generationContract.tokenInputName.empty() ||
          !dependency.useNdnsfDataV1 ||
          dependency.producers.size() != 1 || dependency.consumers.size() != 1 ||
          dependency.tensors != std::vector<std::string>{core.generationContract.tokenInputName} ||
          dependency.collectiveOperationIndex >= core.generationContract.streamingOperationStride ||
          binding.operationIndex != dependency.collectiveOperationIndex ||
          !digest(dependency.collectiveTensorDigest) ||
          !digest(dependency.collectiveSourceLayoutDigest) ||
          !digest(dependency.collectiveTargetLayoutDigest))
        throw std::invalid_argument("projection feedback naming contract is incomplete");
      // Bind every request from its sealed control dependency; activation
      // geometry reuse must not retain another invocation's feedback scope.
      auto e = endpointBase();
      e.operation = dependency.operationKind;
      e.sourceKind = "ROLE";
      e.producerRole = dependency.producers.front();
      e.producerRank = core.roleContracts().at(e.producerRole).rank;
      e.consumerRoles = dependency.consumers;
      e.tensorId = dependency.tensors.front();
      e.bundleTensorNames = dependency.tensors;
      e.tensorDigest = dependency.collectiveTensorDigest;
      e.layoutDigest = dependency.collectiveSourceLayoutDigest;
      e.targetLayoutDigest = dependency.collectiveTargetLayoutDigest;
      applyNamingCoordinates(e, dependency);
      appendEndpoint(std::move(e));
      continue;
    }
    if (cachedLayout) {
      for (const auto& endpoint : cachedLayout->endpoints.at(index)) appendEndpoint(endpoint);
      continue;
    }
    if (newLayout) newLayout->endpoints[index];
    const bool ggufStageBundle = dependency.operationKind == "PIPELINE" &&
      dependency.producers.size() == 1 &&
      !core.roleContracts().at(dependency.producers.front()).ggufMaterialIndexDigest.empty();
    if (ggufStageBundle &&
        (!dependency.redistributions.empty() || dependency.consumers.size() != 1)) {
      throw std::invalid_argument("GGUF pipeline dependency must connect two whole stages");
    }
    std::vector<RedistributionSpec> transfers = dependency.redistributions;
    if (transfers.empty()) {
      // A closed GGUF boundary is one object. Its four typed members share
      // a lineage and are admitted together at the receiving stage.
      const auto tensorIds = ggufStageBundle ?
        std::vector<std::string>{dependency.keyScope} : dependency.tensors;
      for (const auto& tensor : tensorIds) {
        RedistributionSpec transfer;
        // The declared kind decides the endpoint. A tensor-parallel partial is not a
        // pipeline activation: naming it PIPELINE makes the peer fetch a name the producer
        // never publishes, which is exactly the missing-object failure at ROUND/0. The two
        // activation kinds keep their historical name so a pipeline topology is unchanged.
        transfer.tensor = tensor;
        transfer.operation =
          (dependency.operationKind == "ACTIVATION" || dependency.operationKind == "PIPELINE" ||
           dependency.operationKind.empty()) ? "PIPELINE" : dependency.operationKind;
        transfer.integrityDigest = hash(dependency.tensors);
        transfer.sourceLayoutDigest = hash(NativeJson{{"scope", dependency.keyScope}, {"layout", "adapter-certified-opaque"}});
        transfer.targetLayoutDigest = transfer.sourceLayoutDigest;
        transfers.push_back(std::move(transfer));
      }
    }
    for (const auto& producer : dependency.producers) {
      if (!result.count(producer)) throw std::invalid_argument("projection dependency has a foreign producer");
      if (!feedback) outgoing.insert(producer);
      const auto& provider = core.assignment.providerByRole.at(producer);
      const auto prefix = binding.producerNamespaces.find(provider);
      if (prefix == binding.producerNamespaces.end() || prefix->second.empty() || prefix->second.front() != '/')
        throw std::invalid_argument("projection dependency has no bound producer namespace");
      for (const auto& transfer : transfers) {
        if (transfer.tensor.empty() || transfer.operation.empty() || !digest(transfer.integrityDigest) ||
            !digest(transfer.sourceLayoutDigest) || !digest(transfer.targetLayoutDigest))
          throw std::invalid_argument("projection transfer identity is incomplete");
        std::vector<std::string> consumers = dependency.consumers;
        if (!dependency.redistributions.empty()) {
          const auto checkRanks = [&](const auto& owners, const auto& requested) {
            const std::set<std::uint64_t> wanted(requested.begin(), requested.end());
            std::set<std::uint64_t> matched;
            if (wanted.empty() || wanted.size() != requested.size())
              throw std::invalid_argument("projection redistribution rank cover is invalid");
            for (const auto& owner : owners) {
              const auto rank = core.roleContracts().at(owner).rank;
              if (wanted.count(rank) && !matched.insert(rank).second)
                throw std::invalid_argument("projection redistribution rank has multiple owners");
            }
            if (matched != wanted) throw std::invalid_argument("projection redistribution has a foreign rank");
          };
          checkRanks(dependency.producers, transfer.producerRanks);
          checkRanks(dependency.consumers, transfer.consumerRanks);
          const auto rank = core.roleContracts().at(producer).rank;
          if (std::find(transfer.producerRanks.begin(), transfer.producerRanks.end(), rank) == transfer.producerRanks.end()) continue;
          consumers.erase(std::remove_if(consumers.begin(), consumers.end(), [&](const auto& role) {
            const auto target = core.roleContracts().at(role).rank;
            return std::find(transfer.consumerRanks.begin(), transfer.consumerRanks.end(), target) == transfer.consumerRanks.end();
          }), consumers.end());
          if (consumers.empty()) throw std::invalid_argument("projection redistribution has no selected consumer rank");
        }
        auto e = endpointBase(); e.producerNamespace = prefix->second;
        e.groupId = binding.groupId; e.groupEpoch = binding.groupEpoch; e.round = binding.operationIndex;
        e.dependencyId = dependency.dependencyId.empty()
          ? dependency.keyScope : dependency.dependencyId;
        e.operation = transfer.operation; e.sourceKind = "ROLE"; e.producerRole = producer;
        e.producerRank = core.roleContracts().at(producer).rank; e.consumerRoles = std::move(consumers);
        e.tensorId = transfer.tensor; e.tensorDigest = transfer.integrityDigest;
        // The planner's tensor ID is a logical/authenticated transport
        // identity.  A real sliced ONNX role can expose several concrete
        // values at one cut (Qwen's residual/attention boundary is four).
        // Bind those members from the prepared producer/consumer contracts;
        // never rename them to the logical ID.
        const auto& producerAssembly = core.roleContracts().at(producer);
        const auto isGenerationState = [&core] (const std::string& name) {
          return std::find(core.generationContract.stateInputNames.begin(),
                           core.generationContract.stateInputNames.end(), name) !=
                   core.generationContract.stateInputNames.end() ||
            std::find(core.generationContract.stateOutputNames.begin(),
                      core.generationContract.stateOutputNames.end(), name) !=
                   core.generationContract.stateOutputNames.end();
        };
        const auto appendIfShared = [&] (const auto& candidate) {
          if (isGenerationState(candidate.name))
            return;
          const bool sharedByEveryConsumer = std::all_of(
            e.consumerRoles.begin(), e.consumerRoles.end(),
            [&core, &candidate] (const auto& consumer) {
              const auto& consumerAssembly = core.roleContracts().at(consumer);
              return std::any_of(
                consumerAssembly.expectedInputs.begin(),
                consumerAssembly.expectedInputs.end(),
                [&candidate] (const auto& input) {
                  return candidate.name == input.name &&
                    candidate.dtype == input.dtype && candidate.shape == input.shape;
                });
            });
          if (sharedByEveryConsumer)
            e.bundleTensorNames.push_back(candidate.name);
        };
        if (core.executionPlan.stepPlanVersion == NATIVE_STEP_PLAN_VERSION_V2) {
          const auto ports = exactStepPorts(core.executionPlan, dependency);
          if (isGenerationState(transfer.tensor))
            throw std::invalid_argument("v2 endpoint cannot expose private generation state");
          // Source preparation certified this actual graph name for the exact step edge.
          // Internal partials/controls need not be whole-role boundary outputs.
          e.bundleTensorNames = {transfer.tensor};
          e.layoutDigest = ports.first->layoutDigest;
          e.targetLayoutDigest = ports.second->layoutDigest;
        }
        else {
          if (training) {
            // The sealed training edge names its own logical object; a replica role
            // exposes no boundary ports this edge could be derived from.
            e.bundleTensorNames = dependency.tensors;
          }
          else if (dependency.operationKind == "TENSOR_PARTIAL" &&
                   !dependency.producerStepId.empty() && dependency.redistributions.empty()) {
            // A v1 rank publishes one step output, even when the two whole
            // roles share several graph inputs. Keep the v1 layout digests.
            e.bundleTensorNames = {transfer.tensor};
          }
          else {
            for (const auto& output : producerAssembly.expectedOutputs)
              appendIfShared(output);
            for (const auto& input : producerAssembly.expectedInputs)
              appendIfShared(input);
          }
          e.layoutDigest = transfer.sourceLayoutDigest;
          e.targetLayoutDigest = transfer.targetLayoutDigest;
        }
        std::sort(e.bundleTensorNames.begin(), e.bundleTensorNames.end());
        e.bundleTensorNames.erase(std::unique(e.bundleTensorNames.begin(),
                                              e.bundleTensorNames.end()),
                                  e.bundleTensorNames.end());
        if (ggufStageBundle &&
            (e.bundleTensorNames.size() != dependency.tensors.size() ||
             !std::is_permutation(e.bundleTensorNames.begin(), e.bundleTensorNames.end(),
                                  dependency.tensors.begin(), dependency.tensors.end()))) {
          throw std::invalid_argument("GGUF pipeline dependency differs from the stage ports");
        }
        e.segmentCount = context.maxSegments;
        applyNamingCoordinates(e, dependency);
        if (newLayout) newLayout->endpoints[index].push_back(staticEndpoint(e));
        appendEndpoint(std::move(e));
      }
    }
  }
  if (consumedBindings.size() != context.dependencies.size())
    throw std::invalid_argument("projection contains an unused dependency binding");
  std::vector<std::string> terminals;
  if (!candidate.resultEgressRole.empty()) terminals.push_back(selected(candidate.resultEgressRole));
  else for (const auto& item : result) if (!outgoing.count(item.first)) terminals.push_back(item.first);
  if (terminals.size() != 1) throw std::invalid_argument("projection has no unique terminal response owner");
  for (auto& item : result) item.second.dataflow.terminalResponseOwner = item.first == terminals.front();
  detail::logNativeWorkPhase(core.requestId, cachedLayout ? "projection_layout_rebind" : "projection_layout_build", geometryTiming);
  const auto certifyTiming = detail::nativePhaseStarted();
  certify(result, sealed, context.workStatistics);
  detail::logNativeWorkPhase(core.requestId, "projection_layout_certify", certifyTiming);
  if (context.layoutOwner) {
    if (newLayout) *context.layoutOwner = std::move(newLayout);
    try {
      logRuntimeEvidence("NDNSF_DI_NATIVE_PROJECTION_LAYOUT request=" + core.requestId +
        " reused=" + (cachedLayout ? "1" : "0"));
    }
    catch (...) { }
  }
  return result;
}

void NativePlanProjectionBuilder::certify(std::map<std::string, NativeRoleProjectionInputs>& result,
                                         const NativeSealedPlan& sealed,
                                         const std::shared_ptr<NativeWorkStatistics>& statistics)
{
  NativeWorkScope certifyWork(statistics, "projection-certify", NativeWorkKind::LOCAL);
  const auto& core = sealed.core;
  const bool training = core.executionPlan.training.has_value();
  std::vector<NativeSelectionProjectionV3> validation;
  for (auto& item : result) {
    auto& dataflow = item.second.dataflow;
    const auto certify = [&](NativeTensorEndpointV3& e) {
      const auto expectedStride = e.sourceKind == "ROLE" && core.generationContract.enabled
        ? core.generationContract.streamingOperationStride : 0;
      if (e.namingOperationStride != expectedStride ||
          ndn::Name(e.requester) != ndn::Name(core.requesterIdentity) ||
          (e.sourceKind == "APPLICATION_INPUT" &&
           ndn::Name(e.producerNamespace) != ndn::Name(core.requesterIdentity)))
        throw std::invalid_argument("projection tensor naming contract differs from its authenticated owner");
      certifyEndpoint(e);
    };
    for (auto& e : dataflow.mayPublish) certify(e);
    for (auto& e : dataflow.mustFetch) certify(e);
    dataflow.waitFor.clear();
    // A training role must not block at startup on this round's Decision/Advance
    // objects; the sealed training template owns readiness instead.
    if (!training && !dataflow.mustFetch.empty()) {
      NativeReadinessPredicateV3 wait; wait.mode = "ALL";
      for (const auto& e : dataflow.mustFetch) {
        // Readiness is for prefill, not future decode/finalization objects.
        if (e.operation == "TOKEN_FEEDBACK") continue;
        if (!core.generationContract.enabled || e.sourceKind != "ROLE" ||
            e.round < core.generationContract.streamingOperationStride)
          wait.endpointDigests.push_back(e.endpointDigest);
      }
      if (!wait.endpointDigests.empty()) dataflow.waitFor.push_back(std::move(wait));
    }
    auto json = nativeDataflowJson(dataflow);
    json.erase("dataflow_digest");
    // `dependency_id` is a local binding key, not part of the contract the digest certifies;
    // the compact transport does not carry it and the reader strips it too.
    for (const auto* list : {"may_publish", "must_fetch"}) {
      for (auto& endpoint : json.at(list)) endpoint.erase("dependency_id");
    }
    dataflow.dataflowDigest = hash(json);
    NativeSelectionProjectionV3 value;
    value.provider = core.assignment.providerByRole.at(item.first); value.requestId = core.requestId;
    value.attempt = core.attempt; value.planDigest = sealed.planDigest;
    if (core.fixedCoreOwner)
      value.fixedRoleOwner = std::shared_ptr<const NativeSelectionRoleV3>(core.fixedCoreOwner, &core.roleContracts().at(item.first));
    else value.selectedRole = core.roleContracts().at(item.first);
    value.executionRole = item.second.executionRole;
    value.generationContract = core.generationContract;
    value.automaticShapeSeed = core.automaticShapeSeed;
    if (core.automaticShapeSeed) {
      value.requestContractDigest = core.requestContractDigest;
      if (!value.fixedRoleOwner) value.assembly = value.selectedRole;
    }
    value.dataflow = dataflow;
    // The sealed template travels with the projection this builder submits for certification.
    // Without it the validator sees a degree-two plan with no steps, applies the role-level
    // acyclicity check, and refuses the bidirectional partial exchange that is legitimate --
    // so the certified contract would describe a topology the plan can never be.
    // Only a step template needs to travel. A pipeline projection keeps the plan empty, which
    // is the contract the rest of this path already relies on; attaching a plan to it changed
    // what downstream role derivation saw and stopped the second pipeline role from starting.
    // A training projection has no step template, so the sealed training template is what
    // the validator must see; it travels with the projection like a step template does.
    if (!sealed.core.executionPlan.steps.empty() || training)
      value.plan = sealed.core.executionPlan;
    validation.push_back(std::move(value));
  }
  if (statistics) {
    std::uint64_t records = 0, slots = 0, future = 0;
    const auto count = [&] (const NativeRoleDataflowContractV3& flow) {
      for (const auto* endpoints : {&flow.mayPublish, &flow.mustFetch}) {
        records += endpoints->size();
        slots += endpoints->capacity();
        for (const auto& endpoint : *endpoints) {
          if (core.generationContract.enabled && endpoint.sourceKind == "ROLE" &&
              endpoint.round >= core.generationContract.streamingOperationStride)
            ++future;
        }
      }
    };
    for (const auto& item : result) count(item.second.dataflow);
    for (const auto& item : validation) count(item.dataflow);
    statistics->observeMaximum("peak.projection.liveEndpointRecords", records);
    statistics->observeMaximum("peak.projection.liveEndpointSlots", slots);
    statistics->observeMaximum("peak.projection.liveFutureEndpointRecords", future);
  }
  validateNativeSelectionProjectionSetV3(validation);
}
} // namespace ndnsf::di
