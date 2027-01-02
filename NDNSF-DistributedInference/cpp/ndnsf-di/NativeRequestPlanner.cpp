#include "detail/placement-host-memory.hpp"
#include <iostream>
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestPlanner.hpp"
#include "random-feasible.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/step-cardinality.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/placement-probe-budget.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/conflict-permit.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ExecutionLeaseService.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-gguf-folder.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-catalog.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/automatic-onnx-model.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-cancellation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-generation-feedback.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/model-object-keys.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-entry-runner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-kv-owner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-kv-restore.hpp"
#include "request-work-statistics.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/FixedAssignmentWork.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeV3Placement.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeGroupProjectionBuilder.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeConversationCoordinator.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderOfferV4.hpp"
#include "ndn-service-framework/NetworkProbeRate.hpp"
#include "ndn-service-framework/NetworkProbeCachePolicy.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeSelectionJsonValues.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativePlacementObservationExpired.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeTensorTransportDeclaration.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/RuntimeTiming.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <future>
#include <initializer_list>
#include <limits>
#include <set>
#include <sstream>
#include <openssl/evp.h>

namespace ndnsf::di {

NativeGenerationFeedbackTopology
nativeGenerationFeedbackTopology(const NativeExecutionPlan& plan,
                                  const std::string& selectedEgressRole,
                                  const std::string& tokenInputName)
{
  if (plan.stepPlanVersion != NATIVE_STEP_PLAN_VERSION_V2 || tokenInputName.empty())
    throw std::invalid_argument("generation feedback requires a v2 plan and token input");
  plan.validateSteps();
  const std::set<std::string> roles(plan.roles.begin(), plan.roles.end());
  if (roles.count(selectedEgressRole) == 0)
    throw std::invalid_argument("generation feedback has no declared result owner");
  std::set<std::string> units;
  for (const auto& step : plan.steps) units.insert(step.unitId);
  if (units != roles)
    throw std::invalid_argument("generation feedback plan omits a unit's execution steps");
  NativeGenerationFeedbackTopology result;
  result.producerRole = selectedEgressRole;
  for (const auto& role : plan.roles) {
    const bool consumesToken = std::any_of(plan.steps.begin(), plan.steps.end(),
      [&] (const auto& step) {
        return step.unitId == role &&
          std::any_of(step.inputSlots.begin(), step.inputSlots.end(), [&] (const auto& slot) {
            return slot.source == "EPOCH_INPUT" && slot.slotId == tokenInputName;
          });
      });
    if (consumesToken) result.consumerRoles.push_back(role);
  }
  if (result.consumerRoles.empty())
    throw std::invalid_argument("generation feedback has no token input consumers");
  return result;
}

void
bindNativeGenerationFeedback(NativeExecutionPlan& plan,
                              const NativeGenerationFeedbackTopology& topology,
                              const std::string& tokenInputName, const std::string& requestId,
                              std::uint64_t attempt,
                              const std::map<std::string, std::string>& providerByRole)
{
  const std::set<std::string> roles(plan.roles.begin(), plan.roles.end());
  std::set<std::string> consumers(topology.consumerRoles.begin(), topology.consumerRoles.end());
  if (requestId.empty() || !attempt || tokenInputName.empty() ||
      !roles.count(topology.producerRole) || consumers.empty() ||
      consumers.size() != topology.consumerRoles.size() ||
      !std::includes(roles.begin(), roles.end(), consumers.begin(), consumers.end()))
    throw std::invalid_argument("generation feedback request or owner cover is invalid");
  std::set<std::string> providers;
  for (const auto& role : roles) {
    const auto found = providerByRole.find(role);
    if (found == providerByRole.end() || found->second.empty())
      throw std::invalid_argument("generation feedback has no assigned Provider");
    providers.insert(found->second);
  }
  std::uint64_t transferCount = 0;
  for (const auto& edge : plan.dependencies) {
    if (edge.operationKind == "TOKEN_FEEDBACK")
      throw std::invalid_argument("generation feedback is already bound");
    transferCount += edge.redistributions.empty() ? edge.tensors.size() : edge.redistributions.size();
    if (transferCount >= (1U << 20))
      throw std::invalid_argument("generation operation bound exceeded");
  }
  if (consumers.size() > (1U << 20) - transferCount)
    throw std::invalid_argument("generation feedback operation bound exceeded");
  const auto hash = [] (const NativeJson& value) {
    return nativePlanningDigest(nativeCanonicalJson(value));
  };
  const auto layout = hash({{"tensor", tokenInputName}, {"layout", "int64[1,1]"},
                            {"operation", "TOKEN_FEEDBACK"}});
  const auto tensor = hash(NativeJson::array({tokenInputName}));
  const auto producerRank = std::to_string(std::distance(providers.begin(),
    providers.find(providerByRole.at(topology.producerRole))));
  for (const auto& consumer : topology.consumerRoles) {
    NativeDependencySpec feedback;
    feedback.producers = {topology.producerRole};
    feedback.consumers = {consumer};
    feedback.keyScope = "token-feedback-" + hash({{"request", requestId}, {"attempt", attempt},
      {"producer", topology.producerRole}, {"consumer", consumer}}).substr(7, 16);
    feedback.topicPrefix = "/token-feedback";
    feedback.objectNameTemplate =
      "{producerProvider}/NDNSF/DI/DATA/{sessionId}/{keyScope}/{producerRole}/{sequence}";
    feedback.tensors = {tokenInputName};
    feedback.operationKind = "TOKEN_FEEDBACK";
    feedback.useNdnsfDataV1 = true;
    feedback.collectiveOperationIndex = transferCount++;
    feedback.collectiveProducerRank = producerRank;
    feedback.collectiveSourceLayoutDigest = feedback.collectiveTargetLayoutDigest = layout;
    feedback.collectiveTensorDigest = tensor;
    plan.dependencies.push_back(std::move(feedback));
  }
  plan.streamingOperationStride = transferCount;
}
namespace detail {

void
coalesceSharedTensorPartials(NativeExecutionPlan& plan)
{
  if (plan.steps.empty() || plan.tensorDegree < 3 || plan.stageLayout.size() > 1) return;
  plan.validateSteps();
  using Output = std::pair<std::string, std::string>;
  std::map<Output, std::vector<std::size_t>> groups;
  for (std::size_t index = 0; index < plan.dependencies.size(); ++index) {
    const auto& dependency = plan.dependencies[index];
    if (dependency.operationKind == "TENSOR_PARTIAL") {
      groups[{dependency.producerStepId, dependency.producerSlotId}].push_back(index);
    }
  }
  const auto sameContract = [] (const auto& left, const auto& right) {
    auto normalized = right;
    normalized.keyScope = left.keyScope;
    normalized.dependencyId = left.dependencyId;
    normalized.consumers = left.consumers;
    normalized.consumerStepId = left.consumerStepId;
    normalized.consumerSlotId = left.consumerSlotId;
    return left.expectedSegments == right.expectedSegments &&
      left.expectedBytes == right.expectedBytes &&
      nativeFixedDependencyContractsEqualV1(left, normalized);
  };
  std::vector<bool> redundant(plan.dependencies.size());
  for (const auto& [output, indexes] : groups) {
    if (indexes.size() < 2) continue;
    const auto& first = plan.dependencies[indexes.front()];
    if (first.producers.size() != 1 || !first.useNdnsfDataV1 ||
        !first.redistributions.empty() || output.first.empty() || output.second != "partial" ||
        first.tensors.size() != 1 || first.tensors.front().empty()) continue;
    auto shared = first;
    shared.consumers.clear();
    const auto canShare = std::all_of(indexes.begin(), indexes.end(), [&](auto index) {
      const auto& edge = plan.dependencies[index];
      if (edge.consumers.size() != 1 || edge.consumers.front() == first.producers.front() ||
          edge.consumerStepId.empty() || edge.consumerSlotId.empty() ||
          !sameContract(first, edge)) return false;
      shared.consumers.push_back(edge.consumers.front());
      return true;
    });
    if (!canShare) continue;
    std::sort(shared.consumers.begin(), shared.consumers.end());
    if (std::adjacent_find(shared.consumers.begin(), shared.consumers.end()) !=
        shared.consumers.end()) continue;
    for (const auto index : indexes) {
      const auto& original = plan.dependencies[index];
      const auto slot = findSharedPartialInput(plan, shared, original.consumers.front());
      if (slot.first != original.consumerStepId || slot.second != original.consumerSlotId) {
        throw std::invalid_argument("shared TP partial changed the declared SUM binding");
      }
    }
    shared.consumerStepId.clear();
    shared.consumerSlotId.clear();
    shared.keyScope = "tp-shared-" + nativePlanningDigest(nativeCanonicalJson(
      NativeJson::array({shared.producers.front(), output.first, output.second,
                         shared.tensors.front()}))).substr(7);
    shared.dependencyId = shared.keyScope;
    plan.dependencies[indexes.front()] = std::move(shared);
    for (auto index = std::next(indexes.begin()); index != indexes.end(); ++index)
      redundant[*index] = true;
  }
  std::size_t index = 0;
  plan.dependencies.erase(std::remove_if(plan.dependencies.begin(), plan.dependencies.end(),
    [&] (const auto&) { return redundant[index++]; }), plan.dependencies.end());
  plan.validateSteps();
}

bool
bindJointCudaDevice(NativeJointProviderProfile& profile, const NativeObservedProviderOfferV3& offer,
                    const std::string& backend)
{
  if (!isCudaBackend(backend) ||
      std::find(offer.backends.begin(), offer.backends.end(), backend) == offer.backends.end())
    return false;
  constexpr std::uint64_t MIB = 1ULL << 20;
  const NativeDeviceResourceObservationV3* best = nullptr;
  for (const auto& res : offer.resources) {
    if (res.device.rfind("cuda:", 0) != 0 || !res.freeMemoryMb ||
        res.freeMemoryMb > res.totalMemoryMb || res.totalMemoryMb > UINT64_MAX / MIB ||
        std::find(offer.devices.begin(), offer.devices.end(), res.device) == offer.devices.end())
      continue;
    if (!best || res.freeMemoryMb > best->freeMemoryMb)
      best = &res;
  }
  if (!best)
    return false;
  profile.backend = backend;
  profile.deviceId = best->device;
  profile.deviceMemoryBytes = best->freeMemoryMb * MIB;
  profile.totalDeviceMemoryBytes = best->totalMemoryMb * MIB;
  profile.roleCpuMillicores = roleCpuMillicores(backend, 1);
  return true;
}

} // namespace detail

// Only this translation unit can construct the process-local scope snapshot.
// The public lease remains a value, so also compare it with the original scope.
class NativeGrantLeaseFixedContext final
{
public:
  NativeGrantLeaseFixedContext(const NativePlacementPlanCore& core, NativeGrantLeaseScope scope)
    : m_scope(std::move(scope)), m_model(core.modelDigest), m_graph(core.graphDigest),
      m_manifest(core.artifacts.manifestDigest), m_artifacts(core.artifactDigestByRole),
      m_fixedCore(core.fixedCoreOwner),
      m_roles(core.fixedCoreOwner ? std::map<std::string, NativeSelectionRoleV3>{} : core.roleContracts()) {}

  bool matches(const NativePlacementPlanCore& core, const NativeConversationTurn& turn,
               const NativeSecurityPolicySnapshot& security, const NativeGrantLeaseScope& scope) const
  {
    const auto& roles = m_fixedCore ? m_fixedCore->roles() : m_roles;
    if (m_scope.conversationId != turn.parent.conversationId ||
        m_scope.expiresAtMs != turn.parent.retentionDeadlineMs ||
        m_scope.requesterIdentity != core.requesterIdentity ||
        m_scope.serviceName != core.executionPlan.serviceName ||
        m_scope.securityPolicySnapshotDigest != security.policyDigest ||
        m_scope.protectionEpoch != core.protectionEpoch ||
        m_scope.providerByRole != core.assignment.providerByRole ||
        m_model != core.modelDigest || m_graph != core.graphDigest ||
        m_manifest != core.artifacts.manifestDigest || m_artifacts != core.artifactDigestByRole ||
        roles.size() != core.roleContracts().size() ||
        scope.conversationId != m_scope.conversationId || scope.requesterIdentity != m_scope.requesterIdentity ||
        scope.serviceName != m_scope.serviceName || scope.requestId != m_scope.requestId ||
        scope.attempt != m_scope.attempt || scope.planCoreDigest != m_scope.planCoreDigest ||
        scope.scopeDigest != m_scope.scopeDigest || scope.expiresAtMs != m_scope.expiresAtMs ||
        scope.securityPolicySnapshotDigest != m_scope.securityPolicySnapshotDigest ||
        scope.protectionEpoch != m_scope.protectionEpoch || scope.providerByRole != m_scope.providerByRole)
      return false;
    for (const auto& [name, role] : roles) {
      const auto current = core.roleContracts().find(name);
      if (current == core.roleContracts().end() || !nativeSelectionRoleContractsEqualV3(role, current->second))
        return false;
    }
    return true;
  }

  const NativeGrantLeaseScope& scope() const { return m_scope; }

  const std::shared_ptr<const NativeFixedPlacementCoreV1>& fixedCore() const { return m_fixedCore; }

private:
  NativeGrantLeaseScope m_scope;
  std::string m_model, m_graph, m_manifest;
  std::map<std::string, std::string> m_artifacts;
  std::shared_ptr<const NativeFixedPlacementCoreV1> m_fixedCore;
  std::map<std::string, NativeSelectionRoleV3> m_roles;
};

namespace {
bool isDigestValue(const std::string& value)
{
  return value.size() == 71 && value.compare(0, 7, "sha256:") == 0 &&
    std::all_of(value.begin() + 7, value.end(), [] (char c) {
      return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

std::optional<std::vector<std::uint8_t>>
inlineRequestPayload(const NativeJson& envelope, const std::string& digest)
{
  if (envelope.value("input_transport", std::string{}) != "INLINE") return std::nullopt;
  const auto& base64 = envelope.at("input_payload_b64").get_ref<const std::string&>();
  if (base64.empty() || base64.size() % 4 || base64.size() > 4 * (((16ULL << 20) + 2) / 3))
    return std::nullopt;
  std::vector<std::uint8_t> payload(3 * (base64.size() / 4));
  const auto decoded = EVP_DecodeBlock(payload.data(),
    reinterpret_cast<const unsigned char*>(base64.data()), static_cast<int>(base64.size()));
  const auto padding = (base64.back() == '=') + (base64[base64.size() - 2] == '=');
  if (decoded < padding) return std::nullopt;
  payload.resize(static_cast<std::size_t>(decoded - padding));
  if (payload.size() > (16ULL << 20) ||
      nativePlanningDigest(payload.data(), payload.size()) != digest)
    return std::nullopt;
  return payload;
}

std::size_t
prefillTokenCount(const NativeEncodedRequest& request, const std::string& tokenInputName)
{
  if (request.recovery || tokenInputName.empty() || request.wire.size() > (32ULL << 20)) return 0;
  const auto envelope = parseNativeRequestEnvelope(
    std::string(request.wire.begin(), request.wire.end()));
  if (!envelope) return 0;
  const auto payload = inlineRequestPayload(*envelope, request.logicalInputDigest);
  if (!payload || !isEncodedTensorBundle(*payload)) return 0;
  const auto tensors = decodeTensorBundleViews(*payload);
  const auto token = std::find_if(tensors.begin(), tensors.end(), [&](const auto& tensor) {
    return tensor.name == tokenInputName;
  });
  if (token == tensors.end() || token->elementType != TensorElementType::Int64 ||
      token->shape.size() != 2 || token->shape.front() != 1 || token->shape.back() <= 0)
    return 0;
  return static_cast<std::size_t>(token->shape.back());
}

using GraphInputDimensions = std::map<std::string, std::int64_t>;

struct BoundInputShapes
{
  GraphInputDimensions prefill;
  GraphInputDimensions decode;
};

BoundInputShapes
bindGraphInputDimensions(const NativeGraphSnapshot& graph, const NativeEncodedRequest& request,
                         const std::string& tokenInputName)
{
  try {
    if (request.recovery || request.wire.size() > (32ULL << 20))
      return {};
    const auto envelope = parseNativeRequestEnvelope(
      std::string(request.wire.begin(), request.wire.end()));
    if (!envelope) return {};
    const auto payload = inlineRequestPayload(*envelope, request.logicalInputDigest);
    if (!payload || !isEncodedTensorBundle(*payload)) return {};
    const auto tensors = decodeTensorBundleViews(*payload);
    BoundInputShapes dimensions;
    for (const auto& input : graph.modelInputs) {
      const auto found = std::find_if(tensors.begin(), tensors.end(),
        [&](const auto& tensor) { return tensor.name == input.name; });
      if (found == tensors.end()) continue;
      if (found->shape.size() != input.shape.size() ||
          found->elementType != tensorElementTypeFromName(input.dtype))
        return {};
      for (std::size_t axis = 0; axis < input.shape.size(); ++axis) {
        const auto size = found->shape[axis];
        if (size <= 0) return {};
        if (const auto* constant = std::get_if<std::int64_t>(&input.shape[axis])) {
          if (*constant != size) return {};
        }
        else {
          const auto& symbol = std::get<std::string>(input.shape[axis]);
          if (symbol.empty()) continue;
          const auto [value, inserted] = dimensions.prefill.emplace(symbol, size);
          if (!inserted && value->second != size) return {};
          // Feedback is one int64 token. Bind only the batch and sequence
          // symbols proven by the named token input. Masks and KV lengths
          // may grow and cannot be copied from the initial input.
          if (!tokenInputName.empty() && input.name == tokenInputName &&
              found->elementType == TensorElementType::Int64 &&
              input.shape.size() == 2 && found->shape.front() == 1)
            dimensions.decode.emplace(symbol, 1);
        }
      }
    }
    return dimensions;
  }
  catch (const std::exception&) {
    return {};
  }
}

std::pair<NativeJson, std::string>
dependencyByteEstimate(const NativeDependencySpec& dependency,
                       const NativeGraphSnapshot* modelGraph,
                       const GraphInputDimensions* dimensions = nullptr)
{
  if (dependency.expectedBytes != 0)
    return {NativeJson(dependency.expectedBytes), "execution-plan"};
  if (!modelGraph || dependency.tensors.empty())
    return {NativeJson(nullptr), {}};

  // Graph dimensions describe the native source tensors before any
  // redistribution. They cannot predict a collective or redistribution payload.
  const auto& operation = dependency.operationKind;
  if (dimensions && (dimensions->empty() || dependency.producers.size() != 1 ||
                     dependency.consumers.size() != 1 || !dependency.redistributions.empty() ||
                     (!operation.empty() && operation != "ACTIVATION" && operation != "PIPELINE")))
    return {NativeJson(nullptr), {}};

  std::uint64_t total = 0;
  for (const auto& tensorName : dependency.tensors) {
    const NativeGraphEdge* match = nullptr;
    for (const auto& edge : modelGraph->edges) {
      if (edge.tensor.name != tensorName)
        continue;
      if (match)
        return {NativeJson(nullptr), {}};
      match = &edge;
    }
    if (!match)
      return {NativeJson(nullptr), {}};
    match->tensor.validate();
    auto bytes = match->tensor.estimatedBytes;
    if (!bytes && dimensions && !match->tensor.shape.empty()) {
      try {
        bytes = tensorElementByteSize(tensorElementTypeFromName(match->tensor.dtype));
      }
      catch (const std::invalid_argument&) {
        return {NativeJson(nullptr), {}};
      }
      for (const auto& dim : match->tensor.shape) {
        std::int64_t size;
        if (const auto* constant = std::get_if<std::int64_t>(&dim)) {
          size = *constant;
        }
        else {
          const auto pos = dimensions->find(std::get<std::string>(dim));
          if (pos == dimensions->end()) return {NativeJson(nullptr), {}};
          size = pos->second;
        }
        if (size <= 0 || static_cast<std::uint64_t>(size) >
                           std::numeric_limits<std::uint64_t>::max() / *bytes)
          return {NativeJson(nullptr), {}};
        *bytes *= static_cast<std::uint64_t>(size);
      }
    }
    if (!bytes || *bytes > std::numeric_limits<std::uint64_t>::max() - total)
      return {NativeJson(nullptr), {}};
    total += *bytes;
  }
  return {NativeJson(total), dimensions ? "request-bound-graph-tensor-contract"
                                       : "graph-tensor-contract"};
}

const NativeJson*
requestTransferRow(const NativeJson& profile, const NativeDependencySpec& dependency,
                   const std::string& candidateDigest)
{
  const NativeJson* scoped = nullptr;
  const NativeJson* common = nullptr;
  bool ambiguousCommon = false;
  for (const auto& row : profile.at("dependencies")) {
    if (row.at("producer_role") != dependency.producers.front() ||
        row.at("consumer_role") != dependency.consumers.front())
      continue;
    const auto scope = row.find("candidate_digest");
    if (scope != row.end()) {
      if (candidateDigest.empty() || *scope != candidateDigest)
        continue;
      if (scoped)
        return nullptr;
      scoped = &row;
    }
    else {
      ambiguousCommon = ambiguousCommon || common != nullptr;
      common = &row;
    }
  }
  return scoped ? scoped : ambiguousCommon ? nullptr : common;
}

std::optional<std::uint64_t>
estimateRequestTransferBytes(const NativeJson& profile, const std::string& sourceDigest,
  const std::string& inputDigest, const NativeDependencySpec& dependency,
  const std::vector<NativeSelectionRoleV3>& roles, bool includeFraming,
  const std::string& candidateDigest = {}, bool decode = false);

std::string placementProbeScopeDigest(const NativeOfferBindingContext& context)
{
  return nativePlanningDigest(nativeCanonicalJson(NativeJson{
    {"schema", "ndnsf-di-placement-probe-scope-v1"},
    {"request_id", context.requestId}, {"attempt", context.attempt},
    {"requester_identity", context.requesterIdentity},
    {"deadline_ms", context.deadlineMs},
    {"service", context.serviceName}, {"model_identity_hash", context.modelDigest},
    {"graph_digest", context.graphDigest},
    {"candidate_set_digest", context.candidateSetDigest},
    {"candidate_artifact_set_digest", context.candidateArtifactSetDigest},
    {"rtt_pairs", context.allowedRttPairs},
    {"goodput_edges", context.allowedGoodputEdges}}));
}

bool sameStrategyIdentity(const NativeStrategyIdentity& left,
                          const NativeStrategyIdentity& right)
{
  return left.name == right.name && left.version == right.version &&
    left.configurationDigest == right.configurationDigest &&
    left.deterministic == right.deterministic;
}

bool sameTrainingDiscovery(const std::optional<NativeTrainingDiscoveryV1>& left,
                           const std::optional<NativeTrainingDiscoveryV1>& right)
{
  if (left.has_value() != right.has_value())
    return false;
  return !left.has_value() || left->canonicalJson() == right->canonicalJson();
}

bool sameTrainingPlan(const std::optional<NativeTrainingPlanV1>& left,
                      const std::optional<NativeTrainingPlanV1>& right)
{
  if (left.has_value() != right.has_value())
    return false;
  return !left.has_value() ||
    nativeCanonicalJson(left->canonicalJson()) == nativeCanonicalJson(right->canonicalJson());
}

bool sameOfferBindingContext(const NativeOfferBindingContext& left,
                             const NativeOfferBindingContext& right)
{
  return left.requestId == right.requestId && left.attempt == right.attempt &&
    left.serviceName == right.serviceName && left.modelDigest == right.modelDigest &&
    left.graphDigest == right.graphDigest && left.deadlineMs == right.deadlineMs &&
    left.preferredProvidersByRole == right.preferredProvidersByRole &&
    left.pinnedConversationDeviceBudget == right.pinnedConversationDeviceBudget &&
    left.candidateSetDigest == right.candidateSetDigest &&
    left.candidateArtifactSetDigest == right.candidateArtifactSetDigest &&
    left.requesterIdentity == right.requesterIdentity &&
    left.residencyManifestDigest == right.residencyManifestDigest &&
    left.storedAcquisition == right.storedAcquisition &&
    left.candidateArtifacts == right.candidateArtifacts &&
    left.candidateProviders == right.candidateProviders &&
    left.computeBenchmarkRequested == right.computeBenchmarkRequested &&
    left.probeScopeDigest == right.probeScopeDigest &&
    left.allowedRttPairs == right.allowedRttPairs &&
    left.allowedGoodputEdges == right.allowedGoodputEdges &&
    left.placementObservationSnapshot == right.placementObservationSnapshot &&
    left.placementObservationSnapshotDigest == right.placementObservationSnapshotDigest &&
    left.placementObservationFallbackReason == right.placementObservationFallbackReason &&
    left.placementOfferObjects == right.placementOfferObjects &&
    left.placementProbeRoundCompleted == right.placementProbeRoundCompleted &&
    left.requiredExecutionCapabilities == right.requiredExecutionCapabilities &&
    left.distinctProviderPairs == right.distinctProviderPairs &&
    left.requireResourceEvidence == right.requireResourceEvidence &&
    left.requireTensorRecipient == right.requireTensorRecipient &&
    left.placementCandidateDigest == right.placementCandidateDigest &&
    sameTrainingDiscovery(left.trainingDiscovery, right.trainingDiscovery) &&
    sameTrainingPlan(left.trainingPlan, right.trainingPlan);
}

NativeJson placementProbePairsJson(
  const std::vector<NativePlacementProbeEdgeV1>& edges)
{
  NativeJson result = NativeJson::array();
  for (const auto& edge : edges)
    result.push_back({{"src_provider", edge.sourceProvider},
                      {"dst_provider", edge.destinationProvider}});
  return result;
}

constexpr std::size_t MAX_PLACEMENT_PROBE_EDGES = detail::PlacementProbeBundle::LIMIT;

void validatePlacementProbeIntent(const NativePlacementProbeIntentV1& intent,
                                  const NativeOfferBindingContext& context)
{
  if (intent.observers.empty() || intent.observers.size() > 16 ||
      context.candidateProviders.empty() || context.candidateProviders.size() > 16 ||
      !std::is_sorted(context.candidateProviders.begin(), context.candidateProviders.end()) ||
      std::adjacent_find(context.candidateProviders.begin(), context.candidateProviders.end()) !=
        context.candidateProviders.end())
    throw std::invalid_argument("placement probe intent has an empty/oversized observer set or invalid roster (providers=" +
      std::to_string(context.candidateProviders.size()) + ", observers=" +
      std::to_string(intent.observers.size()) + ")");

  std::set<std::string> providers(context.candidateProviders.begin(),
                                  context.candidateProviders.end());
  std::set<std::pair<std::string, std::string>> allowedGoodputEdges;
  std::set<std::pair<std::string, std::string>> allowedRttPairs;
  for (const auto& pair : context.allowedRttPairs) {
    if (pair.is_object() && pair.contains("src_provider") &&
        pair.at("src_provider").is_string() && pair.contains("dst_provider") &&
        pair.at("dst_provider").is_string()) {
      allowedRttPairs.emplace(pair.at("src_provider").get<std::string>(),
                              pair.at("dst_provider").get<std::string>());
    }
  }
  for (const auto& edge : context.allowedGoodputEdges) {
    if (edge.is_object() && edge.contains("src_provider") &&
        edge.at("src_provider").is_string() && edge.contains("dst_provider") &&
        edge.at("dst_provider").is_string()) {
      allowedGoodputEdges.emplace(edge.at("src_provider").get<std::string>(),
                                  edge.at("dst_provider").get<std::string>());
    }
  }
  const auto& source = intent.repoSource;
  if (!source.empty()) {
    if (!context.storedAcquisition ||
        ndn::Name(context.storedAcquisition->repoProvider).toUri() != source ||
        providers.count(source))
      throw std::invalid_argument("placement probe source differs from stored model");
    allowedGoodputEdges.clear();
    allowedRttPairs.clear();
    for (const auto& peer : providers) {
      allowedGoodputEdges.emplace(source, peer);
      allowedRttPairs.emplace(peer, source);
    }
    providers.insert(source);
  }
  std::set<std::string> observers;
  std::size_t totalEdges = 0;
  std::string previousObserver;
  for (const auto& observer : intent.observers) {
    if (observer.observerProvider.empty() ||
        (!previousObserver.empty() && previousObserver >= observer.observerProvider) ||
        !providers.count(observer.observerProvider) ||
        (!source.empty() && (observer.rttPairs.size() != 1 ||
                             observer.goodputEdges.size() != 1)) ||
        !observers.insert(observer.observerProvider).second ||
        observer.rttPairs.size() > MAX_PLACEMENT_PROBE_EDGES ||
        observer.goodputEdges.size() > MAX_PLACEMENT_PROBE_EDGES ||
        (observer.rttPairs.empty() && observer.goodputEdges.empty()))
      throw std::invalid_argument("placement probe intent has an invalid observer");
    previousObserver = observer.observerProvider;
    const auto validateEdges = [&](const auto& edges, bool rtt) {
      std::pair<std::string, std::string> previous;
      bool first = true;
      for (const auto& edge : edges) {
        const auto current = std::make_pair(edge.sourceProvider, edge.destinationProvider);
        if (edge.sourceProvider.empty() || edge.destinationProvider.empty() ||
            edge.sourceProvider == edge.destinationProvider ||
            !providers.count(edge.sourceProvider) ||
            !providers.count(edge.destinationProvider) ||
            (rtt ? edge.sourceProvider != observer.observerProvider :
                   edge.destinationProvider != observer.observerProvider) ||
            (rtt && allowedRttPairs.count(current) == 0) ||
            (!rtt && allowedGoodputEdges.count(current) == 0) ||
            (!first && previous >= current) || ++totalEdges > MAX_PLACEMENT_PROBE_EDGES)
          throw std::invalid_argument("placement probe intent has an invalid directed edge");
        previous = current;
        first = false;
      }
    };
    validateEdges(observer.rttPairs, true);
    validateEdges(observer.goodputEdges, false);
  }
}

NativePlacementProbeIntentV1
combinePlacementProbeIntents(std::vector<NativePlacementProbeIntentV1> intents,
                             bool requireCompleteCost)
{
  if (intents.size() == 1)
    return std::move(intents.front());

  if (requireCompleteCost) {
    detail::PlacementProbeBundle selected;
    for (const auto& intent : intents) {
      detail::PlacementProbeBundle candidate;
      for (const auto& observer : intent.observers) {
        for (const auto& edge : observer.goodputEdges)
          candidate.rates.emplace(edge.sourceProvider, edge.destinationProvider);
        for (const auto& edge : observer.rttPairs)
          candidate.rtts.emplace(edge.destinationProvider, edge.sourceProvider);
      }
      selected.include(candidate);
    }
    return selected.intent();
  }

  using Edges = std::vector<NativePlacementProbeEdgeV1>;
  std::map<std::string, NativePlacementProbeObserverV1> observers;
  std::size_t totalEdges = 0;
  const auto byDirection = [] (const auto& left, const auto& right) {
    return std::tie(left.sourceProvider, left.destinationProvider) <
           std::tie(right.sourceProvider, right.destinationProvider);
  };
  // Give each candidate an opportunity to contribute a distinct edge before
  // considering its next edge. Goodput can complete a transfer score; RTT
  // refines it and uses the remaining capacity.
  for (auto kind : {&NativePlacementProbeObserverV1::goodputEdges,
                    &NativePlacementProbeObserverV1::rttPairs}) {
    std::vector<Edges> candidateEdges;
    for (const auto& intent : intents) {
      auto& edges = candidateEdges.emplace_back();
      for (const auto& observer : intent.observers) {
        const auto& part = observer.*kind;
        edges.insert(edges.end(), part.begin(), part.end());
      }
    }
    for (std::size_t index = 0; index < MAX_PLACEMENT_PROBE_EDGES &&
         totalEdges < MAX_PLACEMENT_PROBE_EDGES; ++index) {
      for (const auto& edges : candidateEdges) {
        if (index >= edges.size())
          continue;
        const auto& edge = edges[index];
        const auto& name = kind == &NativePlacementProbeObserverV1::rttPairs
          ? edge.sourceProvider : edge.destinationProvider;
        auto& observer = observers[name];
        auto& selected = observer.*kind;
        const auto position = std::lower_bound(selected.begin(), selected.end(), edge, byDirection);
        if (position != selected.end() && !byDirection(edge, *position))
          continue;
        observer.observerProvider = name;
        selected.insert(position, edge);
        if (++totalEdges == MAX_PLACEMENT_PROBE_EDGES)
          break;
      }
    }
  }
  NativePlacementProbeIntentV1 combined;
  for (auto& [_, observer] : observers)
    combined.observers.push_back(std::move(observer));
  return combined;
}

NativeJson targetedProbeScopeJson(
  const NativeOfferBindingContext& context,
  const NativePlacementProbeObserverV1& observer,
  const std::string& rosterDigest, const std::string& nonce)
{
  return NativeJson{
    {"schema", "ndnsf-di-placement-probe-scope-v1"},
    {"request_id", context.requestId}, {"attempt", context.attempt},
    {"requester_identity", context.requesterIdentity},
    {"observer_provider", observer.observerProvider},
    {"service", context.serviceName},
    {"provider_roster", context.candidateProviders},
    {"roster_digest", rosterDigest},
    {"rtt_pairs", placementProbePairsJson(observer.rttPairs)},
    {"goodput_edges", placementProbePairsJson(observer.goodputEdges)},
    {"deadline_ms", context.deadlineMs}, {"intent_nonce", nonce}};
}

// A short train confirms the current peer. Its dispersion estimate is never
// substituted for a verified object rate, even when the estimate looks stable.
std::optional<NativeJson>
verifiedRepoRead(const NativeJson& response, const std::string& source,
                 const std::string& sourceBoot, std::uint64_t nowMs)
{
  if (!response.contains("verified_fetch"))
    return std::nullopt;
  const auto& fetch = response.at("verified_fetch");
  if (!fetch.is_object() || fetch.size() != 8 ||
      !fetch.contains("source") || fetch.at("source") != source ||
      !fetch.contains("source_boot") || fetch.at("source_boot") != sourceBoot)
    return std::nullopt;
  for (const auto* key : {"encoded_bytes", "tail_bytes", "captured_at_ms", "object_count"}) {
    if (!fetch.contains(key) || !fetch.at(key).is_number_unsigned())
      return std::nullopt;
  }
  for (const auto* key : {"first_byte_ms", "tail_ms"}) {
    if (!fetch.contains(key) || !fetch.at(key).is_number() ||
        !std::isfinite(fetch.at(key).get<double>()) || fetch.at(key).get<double>() <= 0)
      return std::nullopt;
  }
  const auto captured = fetch.at("captured_at_ms").get<std::uint64_t>();
  const auto bytes = fetch.at("encoded_bytes").get<std::uint64_t>();
  const auto tail = fetch.at("tail_bytes").get<std::uint64_t>();
  const auto elapsed = fetch.at("tail_ms").get<double>();
  const auto count = fetch.at("object_count").get<std::uint64_t>();
  constexpr std::uint64_t TTL_MS = 30000;
  if (captured == 0 || captured > nowMs || nowMs - captured >= TTL_MS ||
      captured >= response.at("completed_at_ms").get<std::uint64_t>() ||
      count == 0 || count > 4096 || bytes > count * ((1ULL << 30) + 28) ||
      tail == 0 || bytes <= tail ||
      bytes - tail > ndn::MAX_NDN_PACKET_SIZE || bytes <= 16 * (bytes - tail))
    return std::nullopt;
  const double rate = ndn_service_framework::networkTelemetryGoodputMbps(tail, elapsed);
  if (!std::isfinite(rate) || rate <= 0)
    return std::nullopt;
  NativeJson row{
    {"kind", "DATA_FETCH"}, {"direction_semantics", "PAYLOAD_SOURCE_TO_RECEIVER"},
    {"src_peer", source}, {"src_boot_epoch", sourceBoot},
    {"dst_peer", response.at("observer_provider")},
    {"dst_boot_epoch", response.at("observer_boot_epoch")},
    {"captured_at_ms", captured}, {"expires_at_ms", captured + TTL_MS},
    {"first_byte_ms", fetch.at("first_byte_ms")}, {"encoded_bytes", bytes},
    {"object_count", count}, {"tail_bytes", tail}, {"tail_ms", elapsed}, {"goodput_mbps", rate}};
  row["source_digest"] = nativePlanningDigest(nativeCanonicalJson(row));
  return row;
}

void mergeTargetedPlacementProbeRound(
  NativePlacementObservationSnapshotV4& snapshot,
  const NativePlacementProbeRoundV1& round,
  const NativeOfferBindingContext& context,
  const std::uint64_t nowMs)
{
  validatePlacementProbeIntent(round.intent, context);
  if (round.intentNonceByObserver.size() != round.intent.observers.size())
    throw std::invalid_argument("placement probe nonce set does not match its intent");
  for (const auto& response : round.responseByObserver) {
    if (round.intentNonceByObserver.count(response.first) == 0)
      throw std::invalid_argument("placement probe response observer was not requested");
  }
  if (!snapshot.value.is_object() ||
      !snapshot.value.contains("eligible_link_observations") ||
      !snapshot.value.at("eligible_link_observations").is_array() ||
      !snapshot.value.contains("provider_offers") ||
      !snapshot.value.at("provider_offers").is_array())
    throw std::invalid_argument("placement probe snapshot is incomplete");

  const bool acquisition = !round.intent.repoSource.empty();
  auto roster = context.candidateProviders;
  if (acquisition) {
    roster.push_back(round.intent.repoSource);
    std::sort(roster.begin(), roster.end());
  }
  const auto rosterDigest = nativePlanningDigest(nativeCanonicalJson(NativeJson(roster)));
  const auto hasPositiveNumberArray = [] (const NativeJson& object,
                                          const char* field,
                                          const std::size_t size) {
    if (!object.contains(field) || !object.at(field).is_array() ||
        object.at(field).size() != size)
      return false;
    return std::all_of(object.at(field).begin(), object.at(field).end(),
      [] (const NativeJson& value) {
        return value.is_number() && std::isfinite(value.get<double>()) &&
               value.get<double>() > 0.0;
      });
  };
  const auto hasPositiveUnsignedArray = [] (const NativeJson& object,
                                            const char* field,
                                            const std::size_t size) {
    if (!object.contains(field) || !object.at(field).is_array() ||
        object.at(field).size() != size)
      return false;
    return std::all_of(object.at(field).begin(), object.at(field).end(),
      [] (const NativeJson& value) {
        return value.is_number_unsigned() &&
               value.get<std::uint64_t>() > 0;
      });
  };
  std::map<std::string, const NativeJson*> offerByProvider;
  for (const auto& offer : snapshot.value.at("provider_offers")) {
    if (offer.is_object() && offer.contains("provider") &&
        offer.at("provider").is_string())
      offerByProvider.emplace(offer.at("provider").get<std::string>(), &offer);
  }
  if (offerByProvider.size() != context.candidateProviders.size())
    throw std::invalid_argument("placement probe snapshot provider roster mismatch");

  std::set<std::string> dataNames;
  auto& eligible = snapshot.value[acquisition ? "repo_path_observations" :
                                               "eligible_link_observations"];
  if (acquisition) eligible = NativeJson::array();
  for (const auto& requested : round.intent.observers) {
    const auto nonce = round.intentNonceByObserver.find(requested.observerProvider);
    if (nonce == round.intentNonceByObserver.end() || nonce->second.size() < 16 ||
        nonce->second.size() > 128)
      throw std::invalid_argument("placement probe intent nonce is invalid");
    const auto logRejectedResponse = [&] (std::string reason) noexcept {
      try {
        std::replace(reason.begin(), reason.end(), ' ', '_');
        logRuntimeEvidence("NDNSF_DI_NATIVE_PLACEMENT_PROBE_MERGE_UNAVAILABLE requestId=" +
          context.requestId + " observer=" + requested.observerProvider +
          " reason=" + reason);
      }
      catch (...) {
        // Merge diagnostics must never alter the safe fallback behavior.
      }
    };
    const auto responseIt = round.responseByObserver.find(requested.observerProvider);
    if (responseIt == round.responseByObserver.end()) {
      logRejectedResponse("response_missing");
      continue; // Timeout, rejection, or malformed wire: retain unknown link data.
    }

    try {
      const auto& response = responseIt->second;
      const auto encoded = nativeCanonicalJson(response);
      auto scope = targetedProbeScopeJson(context, requested, rosterDigest, nonce->second);
      if (acquisition) {
        scope["provider_roster"] = roster;
        scope["train_profile_digest"] = ndn_service_framework::NETWORK_PROBE_SHORT_PROFILE_DIGEST;
      }
      const auto scopeDigest = nativePlanningDigest(nativeCanonicalJson(scope));
      const auto& observerOffer = *offerByProvider.at(requested.observerProvider);
      const auto observerBoot = observerOffer.at("boot_epoch").get<std::string>();
      if (encoded.size() > NATIVE_PLACEMENT_PROBE_RESPONSE_MAX_BYTES || !response.is_object() ||
          response.value("schema", std::string{}) != "ndnsf-di-placement-probe-response-v1" ||
          response.value("request_id", std::string{}) != context.requestId ||
          response.value("attempt", std::uint64_t{0}) != context.attempt ||
          response.value("requester_identity", std::string{}) != context.requesterIdentity ||
          response.value("observer_provider", std::string{}) != requested.observerProvider ||
          response.value("service", std::string{}) != context.serviceName ||
          response.value("observer_boot_epoch", std::string{}) != observerBoot ||
          response.value("scope_digest", std::string{}) != scopeDigest ||
          response.value("intent_nonce", std::string{}) != nonce->second ||
          response.value("deadline_ms", std::uint64_t{0}) != context.deadlineMs ||
          !response.contains("completed_at_ms") ||
          !response.at("completed_at_ms").is_number_unsigned() ||
          response.at("completed_at_ms").get<std::uint64_t>() > nowMs ||
          response.at("completed_at_ms").get<std::uint64_t>() >= context.deadlineMs ||
          !response.contains("observations") || !response.at("observations").is_array() ||
          response.at("observations").size() > 16 ||
          response.value("requested_rtt_count", std::uint64_t{0}) != requested.rttPairs.size() ||
          response.value("requested_goodput_count", std::uint64_t{0}) != requested.goodputEdges.size() ||
          response.value("omitted_rtt_count", std::uint64_t{0}) > requested.rttPairs.size() ||
          response.value("omitted_goodput_count", std::uint64_t{0}) > requested.goodputEdges.size() ||
          response.at("observations").size() >
            requested.rttPairs.size() + requested.goodputEdges.size())
      {
        logRejectedResponse("response_envelope_scope_or_freshness_rejected");
        continue;
      }

      std::set<std::pair<std::string, std::string>> requestedGoodput;
      for (const auto& edge : requested.goodputEdges)
        requestedGoodput.emplace(edge.sourceProvider, edge.destinationProvider);
      std::set<std::pair<std::string, std::string>> seenGoodput;
      std::set<std::pair<std::string, std::string>> requestedRtt;
      for (const auto& edge : requested.rttPairs)
        requestedRtt.emplace(edge.sourceProvider, edge.destinationProvider);
      std::set<std::pair<std::string, std::string>> seenRtt;
      std::vector<NativeJson> acceptedRows;
      std::uint64_t rowExpiry = snapshot.expiresAtMs;
      for (const auto& observation : response.at("observations")) {
        if (!observation.is_object() ||
            observation.value("observer", std::string{}) != requested.observerProvider ||
            !observation.contains("target") || !observation.at("target").is_string() ||
            !observation.contains("kind") || !observation.at("kind").is_string() ||
            !observation.contains("observed_at_ms") ||
            !observation.at("observed_at_ms").is_number_unsigned() ||
            !observation.contains("expires_at_ms") ||
            !observation.at("expires_at_ms").is_number_unsigned())
          throw std::invalid_argument("targeted placement observation identity is malformed");
        const auto target = observation.at("target").get<std::string>();
        const auto captured = observation.at("observed_at_ms").get<std::uint64_t>();
        const auto expires = observation.at("expires_at_ms").get<std::uint64_t>();
        if (captured == 0 || captured > nowMs || nowMs - captured > 5000 ||
            expires <= nowMs || expires <= captured || expires > context.deadlineMs)
          throw std::invalid_argument("targeted placement observation is stale");
        const auto targetBoot = acquisition ?
          round.repoBootByObserver.at(requested.observerProvider) :
          offerByProvider.at(target)->at("boot_epoch").get<std::string>();
        if (targetBoot.empty() || !observation.contains("peer_boot_epoch") ||
            observation.at("peer_boot_epoch") != targetBoot)
          throw std::invalid_argument("targeted placement peer boot does not match its offer");
        const auto dataName = observation.value("data_name", std::string{});
        if (dataName.empty() || dataName.size() > 512 || !dataNames.insert(dataName).second)
          throw std::invalid_argument("targeted placement Data name is missing or reused");

        const auto kind = observation.at("kind").get<std::string>();
        if (kind == "active_probe_goodput") {
          // V2 can price a verified payload span if the dedicated train
          // estimate is unstable. Preserve the measured Data direction.
          const bool profileValidated = observation.value("probe_profile_validated", false);
          const auto edge = std::make_pair(target, requested.observerProvider);
          if (!requestedGoodput.count(edge) || !seenGoodput.insert(edge).second)
            throw std::invalid_argument("targeted_goodput_edge_does_not_match_intent");
          const auto shape = ndn_service_framework::networkProbeShape(acquisition ?
            ndn_service_framework::NetworkProbeTrain::SHORT :
            ndn_service_framework::NetworkProbeTrain::WARMED);
          const auto segments = shape.segments;
          if (!observation.value("train_complete", false) ||
              (acquisition && (!profileValidated ||
                observation.value("profile_digest", std::string{}) != shape.digest)) ||
              !observation.value("target_signature_validated", false) ||
              observation.value("sent_segments", std::uint64_t{0}) != segments ||
              observation.value("received_segments", std::uint64_t{0}) != segments)
            throw std::invalid_argument("targeted_goodput_train_or_signature_invalid");
          if (!observation.contains("value") || !observation.at("value").is_number() ||
              !std::isfinite(observation.at("value").get<double>()) ||
              observation.at("value").get<double>() <= 0 ||
              !observation.contains("payload_bytes") ||
              !observation.at("payload_bytes").is_number_unsigned() ||
              observation.at("payload_bytes").get<std::uint64_t>() == 0 ||
              !observation.contains("elapsed_ms") ||
              !observation.at("elapsed_ms").is_number() ||
              !std::isfinite(observation.at("elapsed_ms").get<double>()) ||
              observation.at("elapsed_ms").get<double>() <= 0)
            throw std::invalid_argument("targeted_goodput_rate_or_payload_invalid");
          if (!observation.contains("profile_digest") ||
              !observation.at("profile_digest").is_string())
            throw std::invalid_argument("targeted_goodput_profile_digest_invalid");
          if (!hasPositiveNumberArray(observation, "probe_rtt_ms", segments) ||
              !hasPositiveNumberArray(observation, "probe_interest_gaps_ms", segments - 1) ||
              !hasPositiveNumberArray(observation, "probe_data_arrival_gaps_ms", segments - 1) ||
              !hasPositiveUnsignedArray(observation, "probe_data_wire_bytes", segments)) {
            const auto describeArray = [&] (const char* field, std::size_t expected,
                                            bool unsignedValues) {
              if (!observation.contains(field))
                return std::string("missing");
              if (!observation.at(field).is_array())
                return std::string("not_array");
              const auto size = observation.at(field).size();
              const auto valid = unsignedValues
                ? hasPositiveUnsignedArray(observation, field, expected)
                : hasPositiveNumberArray(observation, field, expected);
              return std::to_string(size) + (valid ? "_valid" : "_invalid");
            };
            throw std::invalid_argument(
              "targeted_goodput_chirp_samples_invalid_rtt=" +
              describeArray("probe_rtt_ms", segments, false) + "_interest=" +
              describeArray("probe_interest_gaps_ms", segments - 1, false) + "_arrival=" +
              describeArray("probe_data_arrival_gaps_ms", segments - 1, false) + "_wire=" +
              describeArray("probe_data_wire_bytes", segments, true));
          }

          NativeJson row{
            {"kind", "ACTIVE_PROBE_GOODPUT"},
            {"direction_semantics", "PAYLOAD_SOURCE_TO_RECEIVER"},
            {"src_peer", target}, {"dst_peer", requested.observerProvider},
            {"src_boot_epoch", targetBoot},
            {"dst_boot_epoch", observerBoot},
            {"captured_at_ms", captured}, {"expires_at_ms", expires},
            {"goodput_mbps", observation.at("value")},
            {"payload_bytes", observation.at("payload_bytes")},
            {"elapsed_ms", observation.at("elapsed_ms")},
            {"probe_complete", true}, {"probe_segments_sent", segments},
            {"probe_signature_valid", true},
            {"probe_profile_validated", profileValidated},
            {"probe_rtt_ms", observation.at("probe_rtt_ms")},
            {"probe_interest_gaps_ms", observation.at("probe_interest_gaps_ms")},
            {"probe_data_arrival_gaps_ms",
             observation.at("probe_data_arrival_gaps_ms")},
            {"probe_data_wire_bytes", observation.at("probe_data_wire_bytes")},
            {"probe_profile_digest", observation.at("profile_digest")}};
          // C13: pass through optional loss and wire counters. A targeted probe
          // response may already carry timeout/nack counts; when it does not,
          // the counters stay absent and a missing wire total is reconstructed
          // from the signed per-segment wire bytes.
          for (const auto* field : {"timeout_count", "nack_count"}) {
            if (!observation.contains(field)) continue;
            const auto& value = observation.at(field);
            if (!value.is_number_unsigned() || value.get<std::uint64_t>() > 4096)
              throw std::invalid_argument("targeted_goodput_loss_counter_invalid");
            row[field] = value;
          }
          if (observation.contains("wire_bytes")) {
            const auto& value = observation.at("wire_bytes");
            if (!value.is_number_unsigned() || value.get<std::uint64_t>() == 0)
              throw std::invalid_argument("targeted_goodput_wire_bytes_invalid");
            row["wire_bytes"] = value;
          }
          else {
            std::uint64_t totalWire = 0;
            for (const auto& segment : observation.at("probe_data_wire_bytes")) {
              const auto bytes = segment.get<std::uint64_t>();
              if (bytes > std::numeric_limits<std::uint64_t>::max() - totalWire)
                throw std::invalid_argument("targeted_goodput_wire_bytes_overflow");
              totalWire += bytes;
            }
            if (totalWire > 0)
              row["wire_bytes"] = totalWire;
          }
          if (observation.at("profile_digest") == shape.digest) {
            const auto& source = observation.at("probe_source_send_gaps_ms");
            if (!source.is_array() || source.size() != segments - 2 ||
                !observation.at("probe_source_timing_validated").is_boolean())
              throw std::invalid_argument("targeted_goodput_source_timing_shape_invalid");
            ndn_service_framework::NetworkTelemetrySnapshot timing;
            timing.kind = ndn_service_framework::NetworkTelemetrySampleKind::ActiveProbeGoodput;
            timing.probeComplete = true;
            timing.probeSegmentsSent = timing.receivedSegments = segments;
            timing.targetSignatureValidated = true;
            timing.probeSignatureValid = profileValidated;
            timing.probeProfileDigest = observation.at("profile_digest").get<std::string>();
            timing.probeSourceTimingValidated =
              observation.at("probe_source_timing_validated").get<bool>();
            for (std::size_t i = 0; i < segments - 2; ++i) {
              if (!source[i].is_number() || !std::isfinite(source[i].get<double>()) ||
                  source[i].get<double>() < 0 || source[i].get<double>() > 500)
                throw std::invalid_argument("targeted_goodput_source_timing_invalid");
              timing.probeSourceSendGapsMs[i] = source[i].get<double>();
            }
            for (std::size_t i = 0; i < segments - 1; ++i)
              timing.probeDataArrivalGapsMs[i] =
                observation.at("probe_data_arrival_gaps_ms")[i].get<double>();
            auto metadata = nativeProbeTrainRateMetadataV4(timing);
            if (!acquisition && metadata.value("probe_rate_status", std::string{}) == "UNKNOWN") {
              const auto reason = metadata.value("probe_rate_reason", std::string{});
              if (reason == "CLOCK_RESOLUTION" || reason == "ARRIVAL_GAP_DOMINATED") {
                const auto bound =
                  ndn_service_framework::conservativeWarmedNetworkProbeTrainRateBound(
                    timing.probeDataArrivalGapsMs, timing.probeSourceSendGapsMs,
                    ndn_service_framework::NETWORK_PROBE_WARMED_PAYLOAD_BYTES,
                    timing.probeSourceTimingValidated);
                if (bound > 0.0) {
                  metadata["probe_rate_status"] = "CONSERVATIVE_BOUND";
                  metadata["probe_train_goodput_mbps"] = bound;
                }
              }
            }
            const bool rebuiltBound =
              metadata.value("probe_rate_status", std::string{}) == "CONSERVATIVE_BOUND";
            const auto rowStatus = observation.value("probe_rate_status", std::string{});
            for (auto field = metadata.begin(); field != metadata.end(); ++field) {
              const auto key = field.key();
              // A producer may keep the legacy UNKNOWN declaration for a train
              // the profile rejects as a measurement; either declaration adopts
              // the rebuilt bound, which still never claims a measurement.
              if (rebuiltBound && key == "probe_rate_status") {
                if (rowStatus != "UNKNOWN" && rowStatus != "CONSERVATIVE_BOUND")
                  throw std::invalid_argument("targeted_goodput_train_metadata_inconsistent");
                row[key] = field.value();
                continue;
              }
              if (rebuiltBound && key == "probe_train_goodput_mbps") {
                const bool present = observation.contains(key);
                if (rowStatus == "UNKNOWN") {
                  if (present && !observation.at(key).is_null())
                    throw std::invalid_argument("targeted_goodput_train_metadata_inconsistent");
                }
                else if (!present || observation.at(key) != field.value())
                  throw std::invalid_argument("targeted_goodput_train_metadata_inconsistent");
                row[key] = field.value();
                continue;
              }
              if (!observation.contains(key) || observation.at(key) != field.value())
                throw std::invalid_argument("targeted_goodput_train_metadata_inconsistent");
              row[key] = field.value();
            }
          }
          row["source_digest"] = nativePlanningDigest(nativeCanonicalJson(observation));
          acceptedRows.push_back({{"reported_by", requested.observerProvider},
                                  {"source_kind", "TARGETED_RESPONSE"},
                                  {"row", std::move(row)}});
        }
        else if (kind == "active_probe_rtt") {
          const auto edge = std::make_pair(requested.observerProvider, target);
          if (!requestedRtt.count(edge) || !seenRtt.insert(edge).second ||
              !observation.value("target_signature_validated", false) ||
              !observation.contains("value") || !observation.at("value").is_number() ||
              !std::isfinite(observation.at("value").get<double>()) ||
              observation.at("value").get<double>() <= 0)
            throw std::invalid_argument("targeted RTT observation does not match its intent");

          NativeJson row{
            {"src_peer", requested.observerProvider}, {"dst_peer", target},
            {"direction_semantics", "REQUESTER_RESPONDER_ROUND_TRIP"},
            {"kind", "ACTIVE_PROBE_RTT"},
            {"observer_peer", requested.observerProvider},
            {"observer_boot_epoch", observerBoot},
            {"src_boot_epoch", observerBoot},
            {"dst_boot_epoch", targetBoot},
            {"topology_digest", nullptr},
            {"captured_at_ms", captured}, {"expires_at_ms", expires},
            {"sample_count", std::uint64_t{1}},
            {"rtt_ms", observation.at("value")},
            {"first_byte_ms", nullptr}, {"elapsed_ms", nullptr},
            {"payload_bytes", nullptr}, {"wire_bytes", nullptr},
            {"encoded_bytes", nullptr}, {"received_segments", nullptr},
            {"probe_profile_digest", nullptr}, {"probe_segments_sent", nullptr},
            {"probe_complete", nullptr}, {"probe_signature_valid", nullptr},
            {"probe_rtt_ms", nullptr}, {"probe_interest_gaps_ms", nullptr},
            {"probe_data_arrival_gaps_ms", nullptr},
            {"probe_data_wire_bytes", nullptr},
            {"timeout_count", std::uint64_t{0}}, {"nack_count", std::uint64_t{0}},
            {"goodput_mbps", nullptr}};
          row["source_digest"] = nativePlanningDigest(
            nativeCanonicalJson(row));
          acceptedRows.push_back({{"reported_by", requested.observerProvider},
                                  {"source_kind", "TARGETED_RESPONSE"},
                                  {"row", std::move(row)}});
        }
        else {
          throw std::invalid_argument("targeted placement observation kind is unsupported");
        }
        rowExpiry = std::min(rowExpiry, expires);
      }
      const auto omittedRtt = response.value("omitted_rtt_count", std::uint64_t{0});
      const auto omittedGoodput =
        response.value("omitted_goodput_count", std::uint64_t{0});
      // Missing rows are unavailable for their own kind. Keep independently
      // validated rows from the other kind; missing values never create cost.
      if (seenRtt.size() + omittedRtt > requested.rttPairs.size() ||
          seenGoodput.size() + omittedGoodput > requested.goodputEdges.size())
        continue;
      if (acquisition && !seenRtt.empty()) {
        const auto read = verifiedRepoRead(response, round.intent.repoSource,
          round.repoBootByObserver.at(requested.observerProvider), nowMs);
        if (read) {
          rowExpiry = std::min(rowExpiry, read->at("expires_at_ms").get<std::uint64_t>());
          acceptedRows.push_back({{"reported_by", requested.observerProvider},
                                  {"source_kind", "TARGETED_RESPONSE"}, {"row", *read}});
        }
      }
      for (const auto& row : acceptedRows)
        eligible.push_back(row);
      snapshot.expiresAtMs = rowExpiry;
    }
    catch (const std::exception& error) {
      logRejectedResponse(error.what());
      // Optional measurement failures do not prevent the safe existing placement fallback.
      continue;
    }
  }
  const std::string prefix = acquisition ? "repo_probe_" : "targeted_probe_";
  snapshot.value[prefix + "round_completed_at_ms"] = nowMs;
  auto rows = NativeJson::array();
  for (const auto& observer : round.intent.observers) {
    rows.push_back({{"observer", observer.observerProvider},
      {"rtt_pairs", placementProbePairsJson(observer.rttPairs)},
      {"goodput_edges", placementProbePairsJson(observer.goodputEdges)}});
  }
  snapshot.value[prefix + "intent_digest"] =
    nativePlanningDigest(nativeCanonicalJson(NativeJson{{"observers", std::move(rows)}}));
  snapshot.value["expires_at_ms"] = snapshot.expiresAtMs;
  snapshot.digest = nativePlanningDigest(nativePlacementObservationCanonicalJson(
    snapshot.value, context.preparedPlanningTemplate.get()));
}

NativeJson snapshotAckTelemetry(
  const ndn_service_framework::AckSelectionCandidate& ack, std::uint64_t nowMs,
  const std::string& providerBootEpoch)
{
  NativeJson result{{"provider", ack.providerName.toUri()}, {"sample", nullptr}};
  if (ack.ackRttMs) {
    if (!std::isfinite(*ack.ackRttMs) || *ack.ackRttMs <= 0.0 ||
        ack.ackObservedAtMs == 0 || ack.ackObservedAtMs > nowMs ||
        nowMs - ack.ackObservedAtMs > MAX_REQUESTER_SAMPLE_AGE_MS ||
        providerBootEpoch.empty())
      return result;
    result["sample"] = NativeJson{
      {"provider", ack.providerName.toUri()},
      {"service", ack.serviceName.toUri()},
      {"kind", "ACK_RTT"},
      {"rtt_ms", *ack.ackRttMs},
      {"elapsed_ms", *ack.ackRttMs},
      {"observed_at_ms", ack.ackObservedAtMs},
      {"peer_boot_epoch", providerBootEpoch},
      {"sample_count", std::uint64_t{1}},
      {"confidence", 1.0}};
    return result;
  }
  if (!ack.telemetry)
    return result;
  const auto& sample = *ack.telemetry;
  if (sample.providerName != ack.providerName || sample.serviceName != ack.serviceName ||
      sample.stale || sample.lastUpdatedMs == 0 || sample.lastUpdatedMs > nowMs ||
      nowMs - sample.lastUpdatedMs > MAX_REQUESTER_SAMPLE_AGE_MS)
    return result;

  NativeJson probeRtt = NativeJson::array();
  for (const auto value : sample.probeRttMs) {
    if (!std::isfinite(value) || value < 0) return result;
    probeRtt.push_back(value);
  }
  NativeJson interestGaps = NativeJson::array();
  for (const auto value : sample.probeInterestGapsMs) {
    if (!std::isfinite(value) || value < 0) return result;
    interestGaps.push_back(value);
  }
  NativeJson dataGaps = NativeJson::array();
  for (const auto value : sample.probeDataArrivalGapsMs) {
    if (!std::isfinite(value) || value < 0) return result;
    dataGaps.push_back(value);
  }
  NativeJson probeWireBytes = NativeJson::array();
  for (const auto value : sample.probeDataWireBytes)
    probeWireBytes.push_back(value);
  if (!std::isfinite(sample.rttMs) || sample.rttMs < 0 ||
      !std::isfinite(sample.firstByteMs) || sample.firstByteMs < 0 ||
      !std::isfinite(sample.elapsedMs) || sample.elapsedMs < 0 ||
      !std::isfinite(sample.goodputMbps) || sample.goodputMbps < 0 ||
      !std::isfinite(sample.confidence) || sample.confidence < 0 ||
      sample.confidence > 1)
    return result;
  result["sample"] = NativeJson{
    {"provider", sample.providerName.toUri()},
    {"service", sample.serviceName.toUri()},
    {"peer", sample.peerName.toUri()},
    {"edge", sample.edgeName},
    {"kind", sample.kind ==
        ndn_service_framework::NetworkTelemetrySampleKind::AckRtt ?
          "ACK_RTT" : ndn_service_framework::toString(sample.kind)},
    {"rtt_ms", sample.rttMs},
    {"first_byte_ms", sample.firstByteMs},
    {"elapsed_ms", sample.elapsedMs},
    {"encoded_bytes", sample.encodedBytes},
    {"payload_bytes", sample.payloadBytes},
    {"wire_bytes", sample.wireBytes},
    {"goodput_mbps", sample.goodputMbps},
    {"received_segments", sample.receivedSegments},
    {"probe_segments_sent", sample.probeSegmentsSent},
    {"probe_rtt_ms", std::move(probeRtt)},
    {"probe_interest_gaps_ms", std::move(interestGaps)},
    {"probe_data_arrival_gaps_ms", std::move(dataGaps)},
    {"probe_data_wire_bytes", std::move(probeWireBytes)},
    {"probe_profile_digest", sample.probeProfileDigest},
    {"probe_complete", sample.probeComplete},
    {"probe_signature_valid", sample.probeSignatureValid},
    {"timeout_count", sample.timeoutCount},
    {"nack_count", sample.nackCount},
    {"sample_count", sample.sampleCount},
    {"observed_at_ms", sample.lastUpdatedMs},
    {"confidence", sample.confidence},
    {"peer_boot_epoch", sample.peerBootEpoch},
    {"data_name", sample.dataName.toUri()}};
  result["sample"].update(nativeProbeTrainRateMetadataV4(sample));
  return result;
}

void requireObject(const NativeJson& value, const char* field)
{
  if (!value.is_object())
    throw std::invalid_argument(std::string(field) + " must be an object");
}

void requireExactKeys(const NativeJson& value,
                      std::initializer_list<const char*> required,
                      const char* field,
                      std::initializer_list<const char*> optional = {})
{
  requireObject(value, field);
  std::set<std::string> expected;
  for (const auto* key : required) expected.emplace(key);
  for (const auto* key : optional) expected.emplace(key);
  for (const auto& item : value.items()) {
    if (!expected.count(item.key()))
      throw std::invalid_argument(std::string(field) + " contains an unknown field");
  }
  for (const auto* key : required) {
    if (!value.contains(key))
      throw std::invalid_argument(std::string(field) + " is missing a required field");
  }
}

void requireDigestValue(const NativeJson& value, const char* field)
{
  if (!value.is_string() || !isDigestValue(value.get<std::string>()))
    throw std::invalid_argument(std::string(field) + " must be a lowercase sha256 digest");
}

std::string readString(const NativeJson& value, const char* field)
{
  if (!value.is_string())
    throw std::invalid_argument(std::string(field) + " must be a string");
  return value.get<std::string>();
}

bool readBoolean(const NativeJson& value, const char* field)
{
  if (!value.is_boolean())
    throw std::invalid_argument(std::string(field) + " must be a boolean");
  return value.get<bool>();
}

std::uint64_t epochMs()
{
  const auto value = std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::system_clock::now().time_since_epoch()).count();
  if (value <= 0) throw std::runtime_error("invalid request wall clock");
  return static_cast<std::uint64_t>(value);
}

// This measures only the current planning thread. In particular, grant worker
// CPU is excluded; wall minus CPU must not be labelled as network duration.
std::int64_t threadCpuTimeNs() noexcept
{
#ifdef CLOCK_THREAD_CPUTIME_ID
  const auto* enabled = std::getenv("NDNSF_DI_RUNTIME_TIMING");
  if (enabled == nullptr || *enabled == '\0' || *enabled == '0')
    return -1;
  timespec value{};
  if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &value) != 0 ||
      value.tv_sec < 0 || value.tv_nsec < 0 || value.tv_nsec >= 1000000000L ||
      value.tv_sec > (std::numeric_limits<std::int64_t>::max() - value.tv_nsec) / 1000000000LL)
    return -1;
  return static_cast<std::int64_t>(value.tv_sec) * 1000000000LL + value.tv_nsec;
#else
  return -1;
#endif
}

struct PlanPhaseTiming {
  std::chrono::steady_clock::time_point wall;
  std::int64_t threadCpuNs;
};

PlanPhaseTiming planPhaseStarted() noexcept
{
  return {std::chrono::steady_clock::now(), threadCpuTimeNs()};
}

void
logPlanPhase(const std::string& requestId, const char* phase,
             PlanPhaseTiming started) noexcept
{
  const auto* enabled = std::getenv("NDNSF_DI_RUNTIME_TIMING");
  if (enabled == nullptr || *enabled == '\0' || *enabled == '0')
    return;
  try {
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now() - started.wall).count();
    const auto cpuEnded = threadCpuTimeNs();
    std::ostringstream record;
    record << "NDNSF_DI_NATIVE_PLAN_PHASE requestId=" << requestId
           << " phase=" << phase << " duration_us=" << elapsed;
    if (started.threadCpuNs >= 0 && cpuEnded >= started.threadCpuNs)
      record << " thread_cpu_us=" << (cpuEnded - started.threadCpuNs) / 1000;
    logRuntimeEvidence(record.str());
  }
  catch (...) {
    // Timing is diagnostic only and must never change planning behavior.
  }
}

void
logPlacementObservationSnapshot(const std::string& requestId,
                                const NativeJson& snapshot,
                                const std::string& digest,
                                std::uint64_t checkedAtMs,
                                const std::string& unavailableReason) noexcept
{
  const auto* enabled = std::getenv("NDNSF_DI_RUNTIME_TIMING");
  if (enabled == nullptr || *enabled == '\0' || *enabled == '0')
    return;
  try {
    std::ostringstream record;
    record << "NDNSF_DI_NATIVE_PLACEMENT_OBSERVATION_SNAPSHOT requestId=" << requestId
           << " status=" << (digest.empty() ? "unavailable" : "accepted")
           << " snapshotDigest=" << (digest.empty() ? "none" : digest);
    if (digest.empty() && !unavailableReason.empty())
      record << " fallbackReason=" << unavailableReason;
    if (!digest.empty() && snapshot.is_object()) {
      const auto capturedAtMs = snapshot.value("captured_at_ms", std::uint64_t{0});
      const auto expiresAtMs = snapshot.value("expires_at_ms", std::uint64_t{0});
      std::size_t offerCount = 0;
      auto providerOfferProviders = NativeJson::array();
      auto providerOfferBindings = NativeJson::array();
      if (snapshot.contains("provider_offers") && snapshot["provider_offers"].is_array()) {
        offerCount = snapshot["provider_offers"].size();
        for (const auto& offer : snapshot["provider_offers"]) {
          if (offer.is_object() && offer.contains("provider") &&
              offer["provider"].is_string()) {
            providerOfferProviders.push_back(offer["provider"]);
            const auto& values = offer.at("values");
            const auto& resources = values.at("resources");
            providerOfferBindings.push_back(NativeJson{
              {"provider", offer.at("provider")},
              {"boot_epoch", offer.at("boot_epoch")},
              {"captured_at_ms", offer.at("captured_at_ms")},
              {"expires_at_ms", offer.at("expires_at_ms")},
              {"offer_digest", offer.at("offer_digest")},
              {"ack_wire_digest", offer.at("ack_wire_digest")},
              {"signer_identity", offer.at("signer_identity")},
              {"topology_digest", resources.is_object()
                ? resources.value("topology_digest", NativeJson(nullptr)) : NativeJson(nullptr)}});
          }
        }
      }
      auto activeProbeRttRows = NativeJson::array();
      auto activeProbeGoodputRows = NativeJson::array();
      std::size_t rttCount = 0;
      std::size_t goodputCount = 0;
      if (snapshot.contains("eligible_link_observations") &&
          snapshot["eligible_link_observations"].is_array()) {
        for (const auto& observation : snapshot["eligible_link_observations"]) {
          if (!observation.is_object() || !observation.contains("row") ||
              !observation["row"].is_object())
            continue;
          const auto kind = observation["row"].value("kind", std::string{});
          const auto& row = observation["row"];
          const auto provenance = [&] (NativeJson summary) {
            summary["source_kind"] = observation.value("source_kind", std::string{});
            for (const auto* key : {"captured_at_ms", "expires_at_ms", "observer_peer",
                 "observer_boot_epoch", "src_boot_epoch", "dst_boot_epoch", "topology_digest"})
              // Targeted rows have authenticated response bindings rather
              // than all ACK resource fields. Preserve missing facts as null.
              summary[key] = row.value(key, NativeJson(nullptr));
            return summary;
          };
          if (kind == "ACTIVE_PROBE_RTT") {
            ++rttCount;
            activeProbeRttRows.push_back(provenance(NativeJson{
              {"reported_by", observation.value("reported_by", std::string{})},
              {"src_provider", observation["row"].value("src_peer", std::string{})},
              {"dst_provider", row.value("dst_peer", std::string{})},
              {"rtt_ms", row.value("rtt_ms", NativeJson(nullptr))},
              {"sample_digest", row.value("source_digest", std::string{})}}));
          }
          else if (kind == "ACTIVE_PROBE_GOODPUT") {
            ++goodputCount;
            activeProbeGoodputRows.push_back(provenance(NativeJson{
              {"reported_by", observation.value("reported_by", std::string{})},
              {"src_provider", row.value("src_peer", std::string{})},
              {"dst_provider", row.value("dst_peer", std::string{})},
              {"sample_digest", row.value("source_digest", std::string{})},
              {"probe_complete", row.value("probe_complete", false)},
              {"probe_segments_sent", row.value("probe_segments_sent",
                                                  std::uint64_t{0})},
              {"probe_signature_valid", row.value("probe_signature_valid", false)},
              {"probe_source_send_gaps_ms", row.value(
                "probe_source_send_gaps_ms", NativeJson::array())},
              {"probe_source_timing_validated", row.value("probe_source_timing_validated", false)},
              {"probe_train_goodput_mbps", row.value("probe_train_goodput_mbps", NativeJson(nullptr))},
              {"probe_rate_status", row.value("probe_rate_status", NativeJson("UNKNOWN"))},
              {"probe_rate_reason", row.value("probe_rate_reason", NativeJson("SOURCE_TIMING_UNVERIFIED"))},
              {"probe_interest_gaps_ms", row.value(
                "probe_interest_gaps_ms", NativeJson::array())},
              {"probe_data_arrival_gaps_ms", row.value(
                "probe_data_arrival_gaps_ms", NativeJson::array())},
              {"probe_data_wire_bytes", row.value(
                "probe_data_wire_bytes", NativeJson::array())}}));
          }
        }
      }
      const auto ineligibleCount = snapshot.value(
        "ineligible_link_observation_count", std::uint64_t{0});
      const auto boundedJsonSummary = [](const NativeJson& value,
                                         const std::size_t maxItems) {
        return value.is_array() && value.size() <= maxItems
          ? value.dump() : std::string("truncated");
      };
      record << " capturedAtMs=" << capturedAtMs
             << " checkedAtMs=" << checkedAtMs
             << " ageMs=" << (capturedAtMs <= checkedAtMs ? checkedAtMs - capturedAtMs : 0)
             << " expiresAtMs=" << expiresAtMs
             << " expiresInMs=" << (expiresAtMs > checkedAtMs ? expiresAtMs - checkedAtMs : 0)
             << " providerOffers=" << offerCount
             << " providerRoster="
             << boundedJsonSummary(snapshot.value("provider_roster", NativeJson::array()), 32)
             << " providerOfferProviders="
             << boundedJsonSummary(providerOfferProviders, 32)
             << " providerOfferBindings=" << boundedJsonSummary(providerOfferBindings, 32)
             << " rttPairs="
             << boundedJsonSummary(snapshot.value("rtt_pairs", NativeJson::array()), 16)
             << " goodputEdges="
             << boundedJsonSummary(snapshot.value("goodput_edges", NativeJson::array()), 16)
             << " activeProbeRtt=" << rttCount
             << " activeProbeRttRows=" << boundedJsonSummary(activeProbeRttRows, 16)
             << " activeProbeGoodput=" << goodputCount
             << " activeProbeGoodputRows=" << boundedJsonSummary(activeProbeGoodputRows, 16)
             << " ineligibleLinkObservations=" << ineligibleCount;
      if (snapshot.contains("repo_path_observations"))
        record << " repoPathRows=" << boundedJsonSummary(
          snapshot.at("repo_path_observations"), 3 * MAX_PLACEMENT_PROBE_EDGES / 2);
      if (snapshot.contains("request_transfer_profile")) {
        const auto profile = nativeCanonicalJson(snapshot.at("request_transfer_profile"));
        record << " requestTransferProfileDigest=" << nativePlanningDigest(profile)
               << " requestTransferProfileJson=" << profile;
      }
    }
    logRuntimeEvidence(record.str());
  }
  catch (...) {
    // Snapshot diagnostics must never change placement behavior.
  }
}

class FrozenSelection final : public ndn_service_framework::ParticipantSelectionPolicy
{
public:
  explicit FrozenSelection(std::vector<ndn_service_framework::SelectedParticipant> selected)
    : m_selected(std::move(selected)) {}
  std::vector<ndn_service_framework::SelectedParticipant> select(
    const std::vector<ndn_service_framework::AckCandidate>&,
    const std::vector<ndn_service_framework::CollaborationRoleSpec>&) const override
  {
    // Core independently compares every returned ACK with its immutable closure.
    return m_selected;
  }
private:
  const std::vector<ndn_service_framework::SelectedParticipant> m_selected;
};

std::string conversationRoleMapDigest(
  const std::map<std::string, std::string>& providersByRole)
{
  NativeJson roleMap = NativeJson::array();
  for (const auto& [role, provider] : providersByRole)
    roleMap.push_back(NativeJson::array({role, provider}));
  return nativePlanningDigest(nativeCanonicalJson(roleMap));
}

NativeGrantLeaseScope makeGrantLeaseScope(
  const NativePlacementPlanCore& core, const NativeConversationTurn& turn,
  const NativeSecurityPolicySnapshot& security)
{
  NativeGrantLeaseScope scope;
  scope.conversationId = turn.parent.conversationId;
  scope.requesterIdentity = core.requesterIdentity;
  scope.serviceName = core.executionPlan.serviceName;
  scope.requestId = "/NDNSF-DI/CONVERSATION/" + scope.conversationId + "/GRANT-LEASE";
  scope.attempt = 1;
  scope.securityPolicySnapshotDigest = security.policyDigest;
  scope.protectionEpoch = core.protectionEpoch;
  scope.expiresAtMs = turn.parent.retentionDeadlineMs;
  scope.providerByRole = core.assignment.providerByRole;
  NativeJson roles = NativeJson::array();
  for (const auto& [role, provider] : core.assignment.providerByRole) {
    const auto& assembly = core.roleContracts().at(role);
    roles.push_back(NativeJson{{"role", role}, {"provider", provider},
      {"assembly", nativeAssemblyJson(assembly)},
      {"artifact_digest", core.artifactDigestByRole.at(role)}});
  }
  scope.scopeDigest = nativePlanningDigest(nativeCanonicalJson(NativeJson{
    {"conversation_id", scope.conversationId}, {"requester_identity", scope.requesterIdentity},
    {"service_name", scope.serviceName}, {"model_digest", core.modelDigest},
    {"graph_digest", core.graphDigest}, {"manifest_digest", core.artifacts.manifestDigest},
    {"policy_digest", scope.securityPolicySnapshotDigest},
    {"protection_epoch", scope.protectionEpoch}, {"provider_by_role", scope.providerByRole},
    {"roles", std::move(roles)}}));
  // The lease request itself is a stable cryptographic context, independent
  // of the current turn's ACK closure, input digest, attempt or plan digest.
  scope.planCoreDigest = nativePlanningDigest(nativeCanonicalJson(NativeJson{
    {"scope", scope.scopeDigest}, {"request_id", scope.requestId},
    {"attempt", scope.attempt}}));
  return scope;
}

bool grantLeaseCovers(const NativeGrantLease& lease,
                      const NativeGrantLeaseScope& wanted,
                      std::uint64_t currentDeadlineMs,
                      const NativePlacementPlanCore& core)
{
  if (lease.scope.scopeDigest != wanted.scopeDigest ||
      lease.scope.providerByRole != wanted.providerByRole ||
      lease.scope.requestId != wanted.requestId || lease.scope.attempt != wanted.attempt ||
      lease.scope.planCoreDigest != wanted.planCoreDigest ||
      lease.scope.requesterIdentity != wanted.requesterIdentity ||
      lease.scope.serviceName != wanted.serviceName ||
      lease.scope.securityPolicySnapshotDigest != wanted.securityPolicySnapshotDigest ||
      lease.scope.protectionEpoch != wanted.protectionEpoch ||
      lease.scope.expiresAtMs <= currentDeadlineMs ||
      lease.scope.expiresAtMs < core.expiresAtMs)
    return false;
  std::set<std::string> seen;
  for (const auto& grant : lease.grants) {
    const auto assigned = core.assignment.providerByRole.find(grant.role);
    if (assigned == core.assignment.providerByRole.end() || assigned->second != grant.provider ||
        grant.grantName.empty() || !isDigestValue(grant.grantDigest) ||
        grant.expiresAtMs < currentDeadlineMs || !seen.insert(grant.role).second)
      return false;
  }
  return seen.size() == core.executionPlan.roles.size();
}

void bindConversationProjections(
  std::map<std::string, NativeRoleProjectionInputs>& projections,
  const NativeSealedPlan& sealed,
  const NativeConversationTurn& turn,
  const std::string& requestContractDigest,
  const std::string& serviceName,
  const std::map<std::string, std::string>& providersByRole)
{
  if (turn.requestId.empty() || turn.executionRequestId.empty() ||
      turn.executionRequestId != sealed.core.requestId ||
      turn.attempt != sealed.core.attempt || turn.parent.serviceName != serviceName ||
      turn.parent.requestContractDigest != requestContractDigest)
    throw std::invalid_argument("conversation turn/request binding mismatch");
  const bool unboundInitialPlan = turn.attempt == 1 && turn.parent.parentContextEpoch == 0 &&
    turn.parent.planRoleMapDigest.empty() && turn.parent.expectedRoles.empty();
  if (!unboundInitialPlan && turn.parent.expectedRoles.size() != providersByRole.size())
    throw std::invalid_argument("conversation turn role map is incomplete");
  std::set<std::string> expected(turn.parent.expectedRoles.begin(), turn.parent.expectedRoles.end());
  std::set<std::string> actual;
  for (const auto& [role, provider] : providersByRole) {
    (void)provider;
    actual.insert(role);
  }
  if (!unboundInitialPlan && expected != actual)
    throw std::invalid_argument("conversation turn role set does not match placement");
  const auto roleMapDigest = conversationRoleMapDigest(providersByRole);
  const bool recovery = turn.protectedKvReferences.has_value();
  NativeJson parentCheckpoint;
  if (recovery) {
    parentCheckpoint = nativeParseJson(turn.parent.parentCheckpointWire);
    nativeValidateProtectedKvReferences(*turn.protectedKvReferences, parentCheckpoint,
      turn.sourceProvidersByRole);
    if (parentCheckpoint.at("checkpointDigest") != turn.parent.parentCheckpointDigest)
      throw std::invalid_argument("conversation recovery parent differs from owned turn");
  }
  // Attempt 1 must use the parent's immutable placement. A replacement may
  // switch to an alternate Provider; the coordinator binds that new map after
  // planning while retaining the old map for the parent CAS.
  if (turn.attempt == 1 && !unboundInitialPlan && !recovery &&
      roleMapDigest != turn.parent.planRoleMapDigest) {
    try {
      std::ostringstream diagnostic;
      diagnostic << "DEBUG-SPEC194-R16 CONVERSATION_ROLE_MAP_MISMATCH requestId="
                 << turn.requestId
                 << " parentDigest=" << turn.parent.planRoleMapDigest
                 << " actualDigest=" << roleMapDigest << " roleMap=";
      bool first = true;
      for (const auto& [role, provider] : providersByRole) {
        diagnostic << (first ? "" : ",") << role << "=" << provider;
        first = false;
      }
      logRuntimeEvidence(diagnostic.str());
    }
    catch (...) {
      // The diagnostic must never change conversation binding behavior.
    }
    throw std::invalid_argument("conversation turn plan-role map mismatch");
  }

  ConversationTurnBindingV1 binding;
  binding.conversationId = turn.parent.conversationId;
  binding.parentContextEpoch = turn.parent.parentContextEpoch;
  binding.successorContextEpoch = turn.successorContextEpoch;
  binding.serviceName = serviceName;
  binding.planRoleMapDigest = roleMapDigest;
  binding.requestContractDigest = requestContractDigest;
  binding.retentionDeadlineMs = turn.parent.retentionDeadlineMs;
  binding.parentCheckpointDigest = turn.parent.parentCheckpointDigest;
  binding.validate();

  std::map<std::string, std::string> parentReceipts;
  if (binding.parentContextEpoch > 0) {
    if (turn.parent.parentCheckpointWire.empty())
      throw std::invalid_argument("conversation append parent checkpoint is missing");
    const auto checkpoint = NativeJson::parse(turn.parent.parentCheckpointWire);
    if (!checkpoint.is_object() || !checkpoint.contains("roleReceiptDigests") ||
        !checkpoint.at("roleReceiptDigests").is_object())
      throw std::invalid_argument("conversation append parent receipt map is missing");
    for (const auto& item : checkpoint.at("roleReceiptDigests").items()) {
      if (!item.value().is_string())
        throw std::invalid_argument("conversation append parent receipt is malformed");
      parentReceipts.emplace(item.key(), item.value().get<std::string>());
    }
    if (parentReceipts.size() != providersByRole.size())
      throw std::invalid_argument("conversation append parent receipt set is incomplete");
  }

  for (const auto& [role, provider] : providersByRole) {
    (void)provider;
    auto projection = projections.find(role);
    if (projection == projections.end())
      throw std::invalid_argument("conversation projection role is missing");
    projection->second.conversationTurnBinding = binding;
    if (binding.parentContextEpoch > 0) {
      ConversationStateReferenceV1 reference;
      reference.conversationId = binding.conversationId;
      reference.contextEpoch = binding.parentContextEpoch;
      reference.serviceName = binding.serviceName;
      reference.planRoleMapDigest = recovery
        ? parentCheckpoint.at("planRoleMapDigest").get<std::string>() : binding.planRoleMapDigest;
      reference.checkpointDigest = binding.parentCheckpointDigest;
      reference.roleName = role;
      const auto receipt = parentReceipts.find(role);
      if (receipt == parentReceipts.end())
        throw std::invalid_argument("conversation append role receipt is missing");
      reference.roleReceiptDigest = receipt->second;
      reference.expiresAtMs = turn.parent.retentionDeadlineMs;
      reference.validate();
      projection->second.conversationStateReference = std::move(reference);
    }
  }
}
}

std::shared_ptr<const ndn_service_framework::ParticipantSelectionPolicy>
nativeFrozenParticipantSelection(std::vector<ndn_service_framework::SelectedParticipant> selected)
{
  return std::make_shared<const FrozenSelection>(std::move(selected));
}

void
NativeRequestRuntime::includePreviousLayout(const NativePreparedPlanningCandidate& previous)
{
  auto inventory = std::make_shared<NativePreparedPlanningCache>(*planningCache);
  inventory->candidates.push_back(previous);
  previousLayoutInventory = std::move(inventory);
}

NativeRequestRuntime nativeRequestRuntimeFromJson(
  const std::string& configurationJson,
  const NativeRequestCatalog& catalog,
  std::shared_ptr<const NativeAuthenticatedGrantClient> grants)
{
  if (configurationJson.size() > 64 * 1024)
    throw std::invalid_argument("native request runtime configuration exceeds limit");
  if (!catalog.preparation || !catalog.cooperativeSplitter)
    throw std::invalid_argument("native request runtime requires a complete catalog");
  if (!grants)
    throw std::invalid_argument("native request runtime requires a native grant client");
  catalog.model.validate();

  const auto root = nativeParseJson(configurationJson);
  requireExactKeys(root,
    {"schema", "contract", "requester_identity", "protection_epoch", "input_layout_digest",
     "security", "budget", "state_mapping", "no_progress_ms", "max_segments"}, "runtime",
    {"options_transport", "segment_manifest_dependency_id", "require_resource_evidence",
     "probe_refresh", "placement_calibration", "placement_advisor", "expected_turns"});
  if (!root.at("schema").is_string() ||
      root.at("schema").get<std::string>() != "ndnsf-di-native-request-runtime-v1")
    throw std::invalid_argument("unsupported native request runtime schema");

  const auto& contract = root.at("contract");
  requireExactKeys(contract,
    {"service_name", "task_name", "adapter_name", "adapter_descriptor_digest",
     "adapter_composition_digest", "task_descriptor_digest", "generation_mode",
     "tokenizer_digest"}, "runtime.contract");
  NativeRequestRuntime runtime;
  runtime.requireResourceEvidence = root.value("require_resource_evidence", false);
  runtime.advisor = parsePlacementAdvisor(root.value("placement_advisor", "off"));
  if (root.contains("placement_calibration"))
    runtime.placementCalibration = std::make_shared<const NativePlacementCalibration>(
      NativePlacementCalibration::parse(root.at("placement_calibration")));
  const auto refresh = root.value("probe_refresh", std::string("off"));
  if (refresh == "periodic")
    runtime.probeRefresh = NativeRequestRuntime::ProbeRefresh::Periodic;
  else if (refresh == "short-period")
    runtime.probeRefresh = NativeRequestRuntime::ProbeRefresh::ShortPeriod;
  else if (refresh == "paired-short")
    runtime.probeRefresh = NativeRequestRuntime::ProbeRefresh::PairedShort;
  else if (refresh != "off")
    throw std::invalid_argument("unsupported placement probe refresh policy");
  runtime.contract.serviceName = readString(contract.at("service_name"), "runtime.contract.service_name");
  runtime.contract.taskName = readString(contract.at("task_name"), "runtime.contract.task_name");
  runtime.contract.adapterName = readString(contract.at("adapter_name"), "runtime.contract.adapter_name");
  runtime.contract.adapterDescriptorDigest = readString(contract.at("adapter_descriptor_digest"), "runtime.contract.adapter_descriptor_digest");
  runtime.contract.adapterCompositionDigest = readString(contract.at("adapter_composition_digest"), "runtime.contract.adapter_composition_digest");
  runtime.contract.taskDescriptorDigest = readString(contract.at("task_descriptor_digest"), "runtime.contract.task_descriptor_digest");
  runtime.contract.generationMode = readString(contract.at("generation_mode"), "runtime.contract.generation_mode");
  runtime.contract.tokenizerDigest = readString(contract.at("tokenizer_digest"), "runtime.contract.tokenizer_digest");
  if (root.contains("options_transport"))
    runtime.optionsTransport = readString(root.at("options_transport"), "runtime.options_transport");
  if ((runtime.optionsTransport != "INLINE" &&
       runtime.optionsTransport != "SELECTION_GENERATION_V1") ||
      (runtime.optionsTransport != "INLINE" && runtime.contract.generationMode != "TOKEN_STREAMING"))
    throw std::invalid_argument("unsupported native runtime options transport");
  if (runtime.contract.serviceName.empty() || runtime.contract.serviceName.front() != '/' ||
      runtime.contract.taskName.empty() || runtime.contract.adapterName.empty() ||
      runtime.contract.generationMode.empty())
    throw std::invalid_argument("native request runtime contract identity is incomplete");
  if (!isSupportedNativeGenerationMode(runtime.contract.generationMode))
    throw std::invalid_argument(
      "unsupported native generation mode");
  if (!runtime.contract.tokenizerDigest.empty())
    requireDigestValue(contract.at("tokenizer_digest"), "runtime.contract.tokenizer_digest");
  if (runtime.contract.generationMode != "TOKEN_DIAGNOSTIC" &&
      runtime.contract.tokenizerDigest.empty())
    throw std::invalid_argument(
      "native token generation requires tokenizer digest");
  requireDigestValue(contract.at("adapter_descriptor_digest"), "runtime.contract.adapter_descriptor_digest");
  requireDigestValue(contract.at("adapter_composition_digest"), "runtime.contract.adapter_composition_digest");
  requireDigestValue(contract.at("task_descriptor_digest"), "runtime.contract.task_descriptor_digest");
  if (runtime.contract.adapterName != catalog.model.descriptor.adapterId ||
      runtime.contract.adapterDescriptorDigest != catalog.model.descriptor.adapter.descriptorDigest())
    throw std::invalid_argument("native request runtime adapter identity does not match catalog");
  if (std::find(catalog.model.descriptor.adapter.tasks.begin(),
                catalog.model.descriptor.adapter.tasks.end(), runtime.contract.taskName) ==
      catalog.model.descriptor.adapter.tasks.end())
    throw std::invalid_argument("native request runtime task is not supported by catalog adapter");

  runtime.requesterIdentity = readString(root.at("requester_identity"), "runtime.requester_identity");
  runtime.protectionEpoch = readString(root.at("protection_epoch"), "runtime.protection_epoch");
  runtime.inputLayoutDigest = readString(root.at("input_layout_digest"), "runtime.input_layout_digest");
  if (runtime.requesterIdentity.empty() || runtime.requesterIdentity.front() != '/' ||
      runtime.protectionEpoch.empty() || runtime.protectionEpoch == "plaintext-v1")
    throw std::invalid_argument("native request runtime requester or protection identity is invalid");
  requireDigestValue(root.at("input_layout_digest"), "runtime.input_layout_digest");
  if (runtime.requesterIdentity != grants->requesterIdentity() ||
      runtime.protectionEpoch != grants->protectionEpoch())
    throw std::invalid_argument("native request runtime identity does not match grant client");

  const auto& security = root.at("security");
  requireExactKeys(security, {"policy_digest", "require_protected_artifacts"}, "runtime.security");
  runtime.security.policyDigest = readString(security.at("policy_digest"), "runtime.security.policy_digest");
  runtime.security.requireProtectedArtifacts = readBoolean(
    security.at("require_protected_artifacts"), "runtime.security.require_protected_artifacts");
  requireDigestValue(security.at("policy_digest"), "runtime.security.policy_digest");
  if (!runtime.security.requireProtectedArtifacts)
    throw std::invalid_argument("native request runtime cannot disable protected artifacts");

  const auto& budget = root.at("budget");
  requireExactKeys(budget, {"max_candidates", "max_policy_ms", "max_reentries"}, "runtime.budget");
  const auto readUnsigned = [] (const NativeJson& value, const char* field) -> std::uint64_t {
    if (value.is_number_unsigned()) return value.get<std::uint64_t>();
    if (value.is_number_integer() && value.get<std::int64_t>() >= 0)
      return static_cast<std::uint64_t>(value.get<std::int64_t>());
    throw std::invalid_argument(std::string(field) + " must be a nonnegative integer");
  };
  const auto maxCandidates = readUnsigned(budget.at("max_candidates"), "runtime.budget.max_candidates");
  const auto maxPolicyMs = readUnsigned(budget.at("max_policy_ms"), "runtime.budget.max_policy_ms");
  const auto maxReentries = readUnsigned(budget.at("max_reentries"), "runtime.budget.max_reentries");
  if (maxCandidates > std::numeric_limits<std::size_t>::max() ||
      maxReentries > std::numeric_limits<std::size_t>::max())
    throw std::invalid_argument("native request runtime budget exceeds host size limit");
  runtime.budget = {static_cast<std::size_t>(maxCandidates), maxPolicyMs,
                    static_cast<std::size_t>(maxReentries)};
  runtime.budget.validate();

  const auto& state = root.at("state_mapping");
  requireExactKeys(state, {"inputs", "outputs"}, "runtime.state_mapping");
  try {
    runtime.stateMapping.inputs = state.at("inputs").get<NativeStateTensorMapping::Roles>();
    runtime.stateMapping.outputs = state.at("outputs").get<NativeStateTensorMapping::Roles>();
  }
  catch (const std::exception& error) {
    throw std::invalid_argument(std::string("runtime.state_mapping is malformed: ") + error.what());
  }
  if (runtime.stateMapping.inputs != catalog.stateMapping.inputs ||
      runtime.stateMapping.outputs != catalog.stateMapping.outputs)
    throw std::invalid_argument("native request runtime state mapping does not match catalog");

  const auto noProgressMs = readUnsigned(root.at("no_progress_ms"), "runtime.no_progress_ms");
  const auto maxSegments = readUnsigned(root.at("max_segments"), "runtime.max_segments");
  if (noProgressMs == 0 || noProgressMs > 24ULL * 60ULL * 60ULL * 1000ULL ||
      maxSegments == 0 || maxSegments > (1ULL << 20))
    throw std::invalid_argument("native request runtime progress or segment limit is out of range");
  runtime.noProgressMs = noProgressMs;
  runtime.maxSegments = static_cast<std::size_t>(maxSegments);
  if (root.contains("segment_manifest_dependency_id")) {
    runtime.segmentManifestDependencyId = readString(root.at("segment_manifest_dependency_id"),
      "runtime.segment_manifest_dependency_id");
    if (runtime.segmentManifestDependencyId.size() > 256 ||
        runtime.segmentManifestDependencyId.find('\0') != std::string::npos) {
      throw std::invalid_argument("invalid runtime.segment_manifest_dependency_id");
    }
  }
  if (root.contains("expected_turns")) {
    const auto turns = readUnsigned(root.at("expected_turns"), "runtime.expected_turns");
    if (turns == 0 || turns > 1024)
      throw std::invalid_argument("native request runtime expected_turns is out of range");
    runtime.expectedTurns = turns;
  }
  // Catalog-owned adaptive splitter state: only an adaptive catalog injects a
  // dynamic layout materializer and the model-agnostic layer resource profile.
  runtime.adaptiveSplitter = catalog.adaptiveSplitter;
  runtime.dynamicLayoutMaterializer = catalog.dynamicLayoutMaterializer;
  runtime.jointLayerProfile = catalog.jointLayerProfile;
  runtime.grants = std::move(grants);
  runtime.catalog = catalog.preparation;
  runtime.planningCache = catalog.planningCache;
  // The automatic request path binds its input shapes to the authenticated
  // automatic contract. The contract lives with the catalog entry, so the
  // factory is created here rather than by an operator setting.
  if (const auto automatic = catalog.preparation->automaticContractFor(catalog.model.descriptor)) {
    runtime.automaticShapeSeedFactory = [automatic](
        const NativePreparedInput& prepared,
        const std::optional<NativeGenerationExecutionContractV1>& generation,
        const NativeRequestControl& control) {
      if (prepared.payload.empty())
        throw std::invalid_argument("automatic request input payload is missing");
      const auto inputs = decodeTensorBundle(prepared.payload, control.workStatistics);
      const auto maxNewTokens = generation ? generation->maxGeneratedTokens : 0;
      const auto maxContext = automatic->generation ? automatic->generation->contextLimit : 0;
      if (maxContext == 0)
        throw std::runtime_error("automatic generation contract has no context limit");
      // Byte bounds, not generation counts: the contract metadata charge is
      // measured in bytes and must stay below the assembly limit.
      NativeAssemblyControl assembly{control.deadline, [control] {
        if (control.cancelled && control.cancelled())
          throw std::runtime_error("automatic request was cancelled");
      }, 1ULL << 30, 1ULL << 30};
      const auto envelope = bindAutomaticOnnxShapes(*automatic, inputs, maxNewTokens,
                                                   maxContext, assembly);
      return automaticOnnxShapeSeed(envelope);
    };
  }
  return runtime;
}

namespace {

// Placement and generation must agree on which projected units receive
// tokens. Tensor plans have no unique graph sink, so use the actual head.
NativeGenerationFeedbackTopology
projectedGenerationFeedback(const NativeExecutionPlan& plan, std::string owner,
                            const std::vector<NativeSelectionRoleV3>& roles,
                            const std::string& token)
{
  if (plan.stepPlanVersion == NATIVE_STEP_PLAN_VERSION_V2) {
    if (std::find(plan.roles.begin(), plan.roles.end(), owner) == plan.roles.end()) {
      std::set<std::string> selected;
      for (const auto& role : roles) {
        if (role.role == owner) selected.insert(role.selectedRole);
      }
      if (selected.size() != 1)
        throw std::invalid_argument("generation v2 result owner is missing or ambiguous");
      owner = *selected.begin();
    }
    return nativeGenerationFeedbackTopology(plan, owner, token);
  }
  std::set<std::string> units, heads;
  for (const auto& step : plan.steps) {
    if (step.unitId.empty()) continue;
    units.insert(step.unitId);
    if (step.operation == "CALL_SUBGRAPH" && step.artifactEntry.find("/HEAD/") != std::string::npos)
      heads.insert(step.unitId);
  }
  if (units != std::set<std::string>(plan.roles.begin(), plan.roles.end()))
    throw std::invalid_argument("generation tensor-parallel plan has steps for only some units");
  if (heads.size() != 1)
    throw std::invalid_argument("generation tensor-parallel plan must have exactly one head-owning unit");
  return {*heads.begin(), std::vector<std::string>(units.begin(), units.end())};
}

bool
preferCandidateCost(const NativeCandidateCostObservation& candidate,
                    const NativeCandidateCostObservation& incumbent)
{
  const auto comparable = [] (const auto& cost) {
    return cost.complete && cost.scoreMs && std::isfinite(*cost.scoreMs) && *cost.scoreMs >= 0;
  };
  // Keep the first feasible split for ties or when every score is unknown.
  return comparable(candidate) &&
         (!comparable(incumbent) ||
          (*candidate.scoreMs < *incumbent.scoreMs &&
           !detail::equivalentPlacementCost(*candidate.scoreMs, *incumbent.scoreMs)));
}

struct NativeStrategyPorts
{
  const CooperativeModelSplitStrategy& splitter;
  const CooperativePlacementStrategy& placement;
  NativeStrategyIdentity splitterIdentity;
  NativeStrategyIdentity placementIdentity;
};

namespace {

std::optional<std::uint64_t>
jointUnsigned(const NativeJson& value)
{
  if (value.is_number_unsigned()) return value.get<std::uint64_t>();
  if (value.is_number_integer() && value.get<std::int64_t>() >= 0)
    return static_cast<std::uint64_t>(value.get<std::int64_t>());
  return std::nullopt;
}

std::optional<double>
jointNumber(const NativeJson& value)
{
  if (!value.is_number()) return std::nullopt;
  const auto number = value.get<double>();
  return std::isfinite(number) && number >= 0.0 ? std::optional<double>(number) : std::nullopt;
}

/** Build the coordinator's model-agnostic request from admitted V4 offers and
 * the frozen observation snapshot. Missing observations fail closed by leaving
 * the corresponding capacity or edge unmeasured. */
NativeJointSplitPlacementRequest
buildJointSplitPlacementRequest(const NativeRequestRuntime& runtime,
                                const NativeModelDescriptor& model,
                                const NativeOfferBindingContext& context,
                                const NativeEncodedRequest& encoded,
                                const NativeRequestOptions& options,
                                const std::vector<NativeAdmittedOfferV3>& offers,
                                double remainingPolicyMs)
{
  NativeJointSplitPlacementRequest request;
  request.layerProfile = runtime.jointLayerProfile;
  request.expectedTurns = runtime.expectedTurns;
  request.maxCandidates = runtime.budget.maxCandidates;
  request.maxPolicyMs = std::max<double>(1.0,
    std::min(static_cast<double>(runtime.budget.maxPolicyMs), remainingPolicyMs));
  if (options.generation && options.generation->enabled) {
    request.generatedTokens = options.generation->maxGeneratedTokens;
    const auto tokens = prefillTokenCount(encoded, options.generation->tokenInputName);
    request.inputTokens = tokens == 0 ? 1 : tokens;
  }
  else {
    request.generatedTokens = 1;
    request.inputTokens = 1;
  }
  const bool isGgufFolder = model.modelFormat == "gguf" &&
    model.adapterId == GGUF_FOLDER_ADAPTER;
  const std::string preferredBackend = isGgufFolder && !model.adapter.backends.empty()
    ? model.adapter.backends.front()
    : std::string("onnxruntime-cpu");
  const std::string cudaBackend = isGgufFolder ? preferredBackend : "onnxruntime-cuda";
  const bool catalogAllowsCuda = isGgufFolder ? detail::isCudaBackend(preferredBackend) :
    std::any_of(model.adapter.backends.begin(), model.adapter.backends.end(),
      [](const std::string& b) { return b == "onnxruntime" || b == "onnxruntime-cuda"; });
  std::map<std::string, const NativeObservedProviderOfferV3*> offerByProvider;
  for (const auto& offer : offers)
    offerByProvider.emplace(offer.observation().provider, &offer.observation());
  const auto& snapshot = context.placementObservationSnapshot;
  if (!snapshot.is_object() || !snapshot.contains("provider_offers") ||
      !snapshot.at("provider_offers").is_array())
    return request;
  const auto repoRates = nativeRepoReadRates(context, epochMs());
  std::map<std::uint64_t, std::size_t> cpuPeersByDegree;
  std::map<std::uint64_t, std::size_t> cudaPeersByDegree;
  for (const auto& row : snapshot.at("provider_offers")) {
    if (!row.is_object() || !row.contains("provider") || !row.at("provider").is_string() ||
        !row.contains("values") || !row.at("values").is_object())
      continue;
    NativeJointProviderProfile profile;
    profile.provider = row.at("provider").get<std::string>();
    const auto& values = row.at("values");
    const auto admitted = offerByProvider.find(profile.provider);
    if (admitted == offerByProvider.end())
      continue;
    const auto& obs = *admitted->second;
    profile.cpuMillicores = detail::advertisedCpuMillicores(row).value_or(0);
    const auto* calibration = runtime.placementCalibration.get();
    const bool useCuda = catalogAllowsCuda &&
      (runtime.sampling || (calibration && calibration->supportsBackend(cudaBackend))) &&
      detail::bindJointCudaDevice(profile, obs, cudaBackend);
    if (isGgufFolder && catalogAllowsCuda && !useCuda)
      continue;
    std::uint32_t threads = obs.onnxCpuThreads;
    if (useCuda) {
      threads = 1;
    }
    else {
      if (!threads) {
        if (!isGgufFolder || !profile.cpuMillicores)
          continue;
        threads = std::max<std::uint32_t>(
          1, static_cast<std::uint32_t>(profile.cpuMillicores / 1000));
      }
      profile.backend = preferredBackend;
      profile.deviceId = "cpu";
      profile.roleCpuMillicores = isGgufFolder
        ? 1000ULL * threads
        : detail::roleCpuMillicores(preferredBackend, threads);
    }
    profile.hostMemoryBytes = detail::advertisedHostMemoryBytes(row).value_or(0);
    profile.stagingBytes = detail::advertisedDiskBytes(row).value_or(0);
    if (values.contains("resources") && values.at("resources").is_object()) {
      const auto& resources = values.at("resources");
      profile.cpuThrottledRatio = resources.value("cpu_throttled_ratio", 0.0);
      if (resources.contains("limits") && resources.at("limits").is_object()) {
        const auto& limits = resources.at("limits");
        profile.bandwidthMbps = limits.value("nic_bytes_per_second", 0.0) * 8.0 / 1.0e6;
      }
    }
    if (values.contains("capacity") && values.at("capacity").is_object() &&
        values.at("capacity").contains("worker_count")) {
      const auto workers = jointUnsigned(values.at("capacity").at("worker_count")).value_or(1);
      profile.workerCount = std::max<std::uint64_t>(1, workers);
    }
    const auto depth = values.contains("queue_depth") ?
      jointUnsigned(values.at("queue_depth")) : std::nullopt;
    profile.queueDepth = depth.value_or(0);
    if (values.contains("estimated_wait_ms"))
      profile.estimatedWaitMs = jointNumber(values.at("estimated_wait_ms"));
    if (!profile.estimatedWaitMs && values.contains("estimated_wait_bound_ms"))
      profile.estimatedWaitMs = jointNumber(values.at("estimated_wait_bound_ms"));
    if (!runtime.sampling && !depth && !profile.estimatedWaitMs)
      continue;
    if (runtime.sampling) {
      // The v7 text design assigns one execution device per Provider. Do
      // not silently pick one by free memory or by its calibration score.
      if (obs.devices.size() > 1)
        throw std::invalid_argument("DI_SAMPLING_MULTIPLE_DEVICES_PER_PROVIDER");
      if (std::find(obs.backends.begin(), obs.backends.end(), profile.backend) ==
          obs.backends.end() || (!obs.devices.empty() && obs.devices.front() != profile.deviceId))
        continue;
      request.providers.push_back(std::move(profile));
      continue;
    }
    // Calibration v2 / hetero-v1 supplies three-state preparation and per-layer compute.
    if (calibration) {
      const auto* timing = calibration->timingFor(profile.backend, 1, threads);
      if (timing) {
        if (!profile.cpuMillicores) continue;
        const double scale = useCuda ? 1.0 : detail::effectiveCpuQuotaScale(
          threads, profile.cpuMillicores, profile.cpuThrottledRatio);
        const double multiplier = useCuda ? 1.0 :
          static_cast<double>(timing->threads) / scale;
        const bool matched = calibration->sourceDigest == model.contentDigest &&
          calibration->precision == model.precision &&
          calibration->quantization == model.quantizationSubtype;
        const auto computeAt = [&] (const auto& bucket) {
          const auto cost = bucket.computeFor(
            profile.provider, useCuda ? 1 : threads, request.inputTokens, request.generatedTokens,
            matched ? snapshot.value("captured_at_ms", 0ULL) : 0, &row, profile.deviceId);
          if (cost.fromBenchmark && isRuntimeEvidenceEnabled()) {
            logRuntimeEvidence("NDNSF_DI_COMPUTE_SCALE provider=" + profile.provider +
              " device=" + profile.deviceId + " prefill=" + std::to_string(cost.prefillMultiplier) +
              " decode=" + std::to_string(cost.decodeMultiplier) +
              " base_prefill=" + std::to_string(bucket.prefillMsPerLayer) +
              " base_decode=" + std::to_string(bucket.decodeMsPerLayer));
          }
          return cost;
        };
        const auto compute = computeAt(*timing);
        profile.prefillMsPerLayer = compute.prefillMsPerLayer * multiplier;
        profile.decodeMsPerLayer = compute.decodeMsPerLayer * multiplier;
        if (compute.observedAtMs && isRuntimeEvidenceEnabled()) {
          logRuntimeEvidence("NDNSF_DI_PROVIDER_COMPUTE provider=" + profile.provider +
            " backend=" + profile.backend +
            " measured_at_ms=" + std::to_string(compute.observedAtMs) +
            " prefill_ms_per_layer=" + std::to_string(profile.prefillMsPerLayer) +
            " decode_ms_per_layer=" + std::to_string(profile.decodeMsPerLayer));
        }
        for (std::uint64_t d = 2; d <= 4; ++d) {
          const auto* degTiming = calibration->timingFor(profile.backend, d, threads);
          if (degTiming) {
            if (useCuda) ++cudaPeersByDegree[d];
            else ++cpuPeersByDegree[d];
            const double degMult = useCuda ? 1.0 :
              static_cast<double>(degTiming->threads) / scale;
            NativeJointDegreeTiming dt;
            const auto perRank = computeAt(*degTiming);
            dt.prefillMsPerLayer = perRank.prefillMsPerLayer * degMult;
            dt.decodeMsPerLayer = perRank.decodeMsPerLayer * degMult;
            dt.coldMs = degTiming->coldMs;
            dt.assembledMs = degTiming->assembledMs;
            dt.warmMs = degTiming->warmMs;
            dt.tpSyncMs = degTiming->tpSyncMs;
            profile.timingByDegree.emplace(d, dt);
          }
        }
        profile.coldMs = timing->coldMs;
        if (useCuda || threads == timing->threads)
          profile.pipelineColdMs = timing->pipelineColdMs;
        profile.assembledMs = timing->assembledMs;
        profile.warmMs = timing->warmMs;
      }
    }
    if (values.contains("residency") && values.at("residency").is_array() &&
        runtime.planningCache) {
      const auto manifest = context.residencyManifestDigest;
      for (const auto& entry : values.at("residency")) {
        if (!entry.is_object()) continue;
        const auto state = entry.value("state", std::string{});
        detail::RoleResidencyTier tier;
        double acquisitionMs = 0;
        if (state == "EXACT_LOADED")
          tier = detail::RoleResidencyTier::EXACT_LOADED;
        else if (state == "ASSEMBLED")
          tier = detail::RoleResidencyTier::ASSEMBLED;
        else if (state == "ABSENT_ACQUIRABLE" && entry.value("acquirable", false) &&
                 repoRates.count(profile.provider)) {
          const auto bytes = jointUnsigned(entry.value("missing_verified_bytes", NativeJson{}));
          if (!bytes || *bytes == 0)
            continue;
          tier = detail::RoleResidencyTier::COLD;
          acquisitionMs = repoRates.at(profile.provider).estimateMs(*bytes);
        }
        else
          continue;
        if (!entry.contains("device_set") || !entry.at("device_set").is_array())
          continue;
        const auto& devArr = entry.at("device_set");
        const auto backend = entry.value("backend", std::string{});
        if (useCuda) {
          if (!(tier == detail::RoleResidencyTier::COLD && devArr.empty()) &&
              (devArr.size() != 1 || !devArr.at(0).is_string() ||
               devArr.at(0).get<std::string>() != profile.deviceId))
            continue;
          if (backend != profile.backend && (isGgufFolder || backend != "onnxruntime"))
            continue;
        }
        else {
          if (!devArr.empty())
            continue;
          if (backend != "onnxruntime" && backend != "onnxruntime-cpu" &&
              backend != preferredBackend)
            continue;
        }
        const auto artifact = entry.value("artifact_digest", std::string{});
        const auto roleName = entry.value("role", std::string{});
        const auto rowRank = jointUnsigned(entry.value("rank", NativeJson{}));
        const auto rowManifest = entry.value("model_manifest_digest", std::string{});
        const auto rowGraph = entry.value("graph_digest", std::string{});
        const auto rowEpoch = entry.value("protection_epoch", std::string{});
        if (!rowRank || artifact.empty() || roleName.empty())
          continue;
        for (const auto& prepared : runtime.residencyCandidates().candidates) {
          for (const auto& known : prepared.roles) {
            if (known.artifactDigest != artifact || known.role != roleName ||
                known.rank != *rowRank || known.graphDigest != rowGraph ||
                known.protectionEpoch != rowEpoch)
              continue;
            const auto& expectedManifest = manifest.empty() ?
              known.modelManifestDigest : manifest;
            if (rowManifest != expectedManifest || known.layerEnd <= known.layerBegin)
              continue;
            request.anchors.push_back(NativeJointAnchor{
              known.role, known.layerBegin, known.layerEnd, known.rank,
              profile.provider, tier, std::max<std::uint64_t>(1, known.tensorParallelDegree),
              acquisitionMs});
          }
        }
      }
    }
    request.providers.push_back(std::move(profile));
  }
  if (!runtime.sampling) {
    using Coordinator = NativeJointSplitPlacementCoordinator;
    for (const auto& skeleton : Coordinator::defaultSkeletons(request.layerProfile.totalLayers)) {
      if (isGgufFolder && (skeleton.stageCount > 2 ||
          std::any_of(skeleton.stageTensorDegrees.begin(),
                      skeleton.stageTensorDegrees.end(),
                      [] (std::uint64_t d) { return d != 1; }))) {
        continue;
      }
      bool supported = true;
      for (const auto d : skeleton.stageTensorDegrees) {
        if (d > 1) {
          const auto cpuIt = cpuPeersByDegree.find(d);
          const auto cudaIt = cudaPeersByDegree.find(d);
          const std::size_t bestPeers = std::max(
            cpuIt == cpuPeersByDegree.end() ? std::size_t{0} : cpuIt->second,
            cudaIt == cudaPeersByDegree.end() ? std::size_t{0} : cudaIt->second);
          if (bestPeers < d) {
            supported = false;
            break;
          }
        }
      }
      if (supported)
        request.skeletons.push_back(skeleton);
    }
  }
  // The prepared catalog alone proves no residency on an individual
  // Provider. V4 scores actual materialized identities against signed rows.
  return request;
}

NativeJson
jointLayoutJson(const NativeJointCandidate& candidate, std::uint64_t expectedTurns)
{
  NativeJson stageLayers = NativeJson::array();
  NativeJson degrees = NativeJson::array();
  NativeJson weights = NativeJson::array();
  NativeJson stageProviders = NativeJson::array();
  for (std::size_t index = 0; index < candidate.stageLayers.size(); ++index) {
    stageLayers.push_back(NativeJson::array(
      {candidate.stageLayers[index].first, candidate.stageLayers[index].second}));
    std::uint64_t degree = 1;
    std::vector<std::uint64_t> rankWeights;
    std::vector<std::string> providers;
    for (const auto& role : candidate.roles) {
      if (role.stage != candidate.stageOrder.at(index)) continue;
      degree = std::max(degree, role.tensorDegree);
      if (rankWeights.size() < role.tensorDegree) rankWeights.resize(role.tensorDegree, 1);
      if (role.rank < rankWeights.size()) rankWeights[role.rank] = role.rankWeight;
      if (providers.size() <= role.rank) providers.resize(role.rank + 1);
      providers[role.rank] = role.provider;
    }
    degrees.push_back(degree);
    NativeJson providerRow = NativeJson::array();
    for (const auto& provider : providers) providerRow.push_back(provider);
    stageProviders.push_back(std::move(providerRow));
    if (degree > 1) {
      NativeJson row = NativeJson::array();
      for (const auto weight : rankWeights) row.push_back(weight);
      weights.push_back(std::move(row));
    }
    else {
      weights.push_back(NativeJson::array());
    }
  }
  return NativeJson{
    {"schema", "ndnsf-di-joint-layout-v1"},
    {"stage_layers", std::move(stageLayers)},
    {"tensor_degrees", std::move(degrees)},
    {"rank_weights", std::move(weights)},
    // Advisory coordinator assignment; the authoritative placement policy still
    // re-checks feasibility and may choose another feasible provider order.
    {"stage_providers", std::move(stageProviders)},
    {"expected_turns", expectedTurns}};
}

} // namespace

NativePlannedRequest planNativeRequestImpl(
  const NativeRequestRuntime& runtime, const NativeRequestOptions& options,
  const NativeInspectedModel& model, const NativeEncodedRequest& encoded,
  const NativeStrategyPorts& ports,
  const NativeRequestPreparation& preparation, const NativeOfferAdmission& admission,
  const ndn_service_framework::CollaborationAckClosure& closure,
  const NativeRequestControl& control, std::uint64_t wireDeadlineMs,
  std::shared_ptr<const std::atomic<bool>> cancelled,
  const NativeConversationTurn* conversationTurn,
  const NativePlacementProbeRoundV1* placementProbeRound,
  bool observationFallback = false,
  NativeOfferDecodeCache* decodeCache = nullptr)
{
  const detail::ScopedFixedAssignmentWork fixedWork(control.requestId, "user-plan");
  NativeWorkScope planningWork(control.workStatistics, "request-planning",
                               NativeWorkKind::UNCLASSIFIED);
  const auto contextCopyTiming = planPhaseStarted();
  control.requireActive();
  validateNativeAutomaticRequestBinding(encoded, model.descriptor, runtime.contract, control.requestId,
                                        control.attempt, options.generation);
  runtime.budget.validate();
  ports.splitterIdentity.validate();
  ports.placementIdentity.validate();
  // A training request is planned only by the bounded full-replica strategy and
  // never mixes generation, streaming or conversation state.
  const bool trainingRequest = encoded.training.has_value();
  if (trainingRequest) {
    if (!runtime.training ||
        runtime.training->canonicalJson() != encoded.training->canonicalJson())
      throw std::invalid_argument("DI_TRAINING_REQUEST_BINDING_MISMATCH");
    if ((options.generation && options.generation->enabled) || options.stream ||
        options.conversation)
      throw std::invalid_argument("DI_TRAINING_OPTIONS_CONFLICT");
    // TrainingReplicaStrategy::identity() name; the ordinary source-partition
    // strategy must never plan a training request.
    if (ports.splitterIdentity.name != "training-replica")
      throw std::invalid_argument("DI_TRAINING_SPLITTER_REQUIRED");
    if (!encoded.trainingDiscovery)
      throw std::invalid_argument("DI_TRAINING_DISCOVERY_REQUIRED");
    encoded.trainingDiscovery->validate();
    // The training group capability is sealed by the requester's own ECDSA
    // certificate. Fail at the planning boundary instead of inside projection.
    if (runtime.trainingSealerCertificateName.empty() ||
        runtime.trainingSealerKeyChain == nullptr)
      throw std::invalid_argument("DI_TRAINING_SEALER_REQUIRED");
  }
  else if (runtime.training) {
    throw std::invalid_argument("DI_TRAINING_RUNTIME_BINDING_UNBOUND");
  }
  // The prepared FULL planning cache and the V4 placement snapshot are bound to
  // the source-partition splitter identity, which a training request never uses.
  if (trainingRequest && runtime.planningCache &&
      sameStrategyIdentity(runtime.planningCache->splitter, ports.splitterIdentity))
    throw std::invalid_argument("DI_TRAINING_PLANNING_CACHE_FORBIDDEN");
  if (model.descriptor.adapterId == GGUF_CHAT_ADAPTER &&
      ((options.generation && options.generation->enabled) || options.stream)) {
    throw std::invalid_argument("DI_GGUF_CHAT_REQUIRES_FULL_RESULT");
  }
  const bool ggufGeneration = model.descriptor.modelFormat == "gguf" &&
    (model.descriptor.adapterId == "deepseek-v41" ||
     model.descriptor.adapterId == GGUF_FOLDER_ADAPTER);
  if (ggufGeneration && (!options.generation || !options.generation->enabled))
    throw std::invalid_argument("DI_GGUF_REQUIRES_GENERATION");
  if (options.generation) {
    const auto& generation = *options.generation;
    const bool finalOnly = runtime.contract.generationMode == "TOKEN_FINAL";
    if (!generation.enabled || generation.mode != runtime.contract.generationMode ||
        (finalOnly ? (!closure.invocationV3 || options.stream || options.outputMode != "FULL" ||
                      !generation.committedPrefixTokenIds.empty() || options.conversation ||
                      conversationTurn)
                   : (closure.invocationV3 || !options.stream || generation.mode != "TOKEN_STREAMING")))
      throw std::invalid_argument("generation mode differs from request delivery");
  }
  // The prepared model owns the token, position and context contract. Check
  // it before the Planner admits any offers or allocates a grant.
  if ((ggufGeneration || model.descriptor.adapterId == "deepseek-v41") && options.generation &&
      options.generation->enabled) {
    if (ggufGeneration) {
      const auto& generation = *options.generation;
      if (!generation.stateInputNames.empty() || !generation.stateOutputNames.empty() ||
          !generation.stateSuccessorMap.empty()) {
        throw std::invalid_argument("DI_GGUF_GENERATION_STATE_FROM_CATALOG");
      }
      const auto prepared = runtime.planningCache ?
        runtime.planningCache->validatedTemplate(model, &ports.splitter) : nullptr;
      if (!prepared || !prepared->ggufGeneration()) {
        throw std::invalid_argument("DI_GGUF_GENERATION_REQUIRES_PREPARED_MODEL");
      }
      (void)deepseek::validateDeepSeekV41GenerationRequest(
        *prepared->ggufGeneration(), *options.generation, encoded, control);
    }
    else {
      const auto* sealed =
        dynamic_cast<const deepseek::DeepSeekV41SplitStrategy*>(&ports.splitter);
      if (sealed == nullptr)
        throw std::invalid_argument(
          "deepseek generation requires the prepared DeepSeek facts owner");
      (void)deepseek::validateDeepSeekV41GenerationRequest(
        sealed->frozenFacts(), *options.generation, encoded, control);
      control.requireActive();
      if (!runtime.planningCache ||
          !sameStrategyIdentity(runtime.planningCache->splitter, ports.splitterIdentity))
        throw std::invalid_argument(
          "deepseek generation requires the prepared planning cache");
      for (const auto& prepared : runtime.planningCache->candidates) {
        if (prepared.candidate.model.adapterId != "deepseek-v41")
          continue;
        deepseek::validateDeepSeekV41RequestInputBytes(
          sealed->frozenFacts(), prepared.candidate, prepared.roles);
      }
    }
  }
  if (closure.requestId != ndn::Name(control.requestId) || closure.digest.empty() ||
      wireDeadlineMs <= epochMs() || !runtime.grants || !runtime.security.requireProtectedArtifacts ||
      runtime.requesterIdentity.empty() ||
      (!encoded.probeScopeDigest.empty() &&
       runtime.requesterIdentity != encoded.requesterIdentity) ||
      runtime.protectionEpoch.empty())
    throw std::invalid_argument("native request runtime/ACK binding is incomplete");
  NativeOfferBindingContext context;
  context.requestId = control.requestId;
  context.attempt = control.attempt;
  context.serviceName = runtime.contract.serviceName;
  context.modelDigest = encoded.modelIntentDigest;
  context.graphDigest = model.graph.graphDigest;
  context.deadlineMs = wireDeadlineMs;
  context.residencyManifestDigest = runtime.residencyManifestDigest;
  context.storedAcquisition = runtime.storedAcquisition;
  context.candidateArtifacts = encoded.candidateArtifacts;
  context.candidateArtifactSetDigest = encoded.candidateArtifactSetDigest;
  context.candidateProviders = encoded.candidateProviders;
  context.candidateSetDigest = encoded.candidateSetDigest;
  context.probeScopeDigest = encoded.probeScopeDigest;
  context.requesterIdentity = encoded.requesterIdentity;
  context.trainingDiscovery = encoded.trainingDiscovery;
  context.computeBenchmarkRequested = encoded.computeBenchmarkRequested;
  context.requireResourceEvidence = runtime.requireResourceEvidence;
  context.allowedRttPairs = encoded.allowedRttPairs;
  context.allowedGoodputEdges = encoded.allowedGoodputEdges;
  context.placementOfferObjects = runtime.placementOfferObjects;
  const bool hasTensorRound = placementProbeRound && placementProbeRound->roundCount > 0;
  context.placementProbeRoundCompleted = hasTensorRound || observationFallback;
  if (observationFallback)
    context.placementObservationFallbackReason = "SNAPSHOT_STALE";
  context.preferredProvidersByRole = options.preferredProvidersByRole;
  if (conversationTurn && conversationTurn->attempt == 1 &&
      conversationTurn->parent.parentContextEpoch > 0)
    context.preferredProvidersByRole = conversationTurn->providersByRole;
  const bool reusePinnedConversationPlacement = [&] {
    if (!conversationTurn || conversationTurn->attempt != 1 || encoded.recovery ||
        conversationTurn->parent.parentContextEpoch == 0 ||
        conversationTurn->providersByRole.empty() || !conversationTurn->grantLease)
      return false;
    const auto& parent = conversationTurn->parent;
    const auto& scope = conversationTurn->grantLease->scope;
    return parent.serviceName == runtime.contract.serviceName &&
      parent.requestContractDigest == encoded.requestContractDigest &&
      conversationTurn->executionRequestId == context.requestId &&
      conversationRoleMapDigest(conversationTurn->providersByRole) == parent.planRoleMapDigest &&
      scope.providerByRole == conversationTurn->providersByRole &&
      scope.conversationId == parent.conversationId &&
      scope.requesterIdentity == runtime.requesterIdentity &&
      scope.serviceName == runtime.contract.serviceName &&
      scope.securityPolicySnapshotDigest == runtime.security.policyDigest &&
      scope.protectionEpoch == runtime.protectionEpoch &&
      scope.expiresAtMs > context.deadlineMs;
  }();
  logPlanPhase(control.requestId, "request_context_copy", contextCopyTiming);
  std::vector<NativeAdmittedOfferV3> offers;
  std::map<std::string, std::uint64_t> authenticatedTransportByProvider;
  std::map<std::string, std::uint64_t> authenticatedManifestByProvider;
  const bool stateless = !options.generation || !options.generation->enabled;
  auto phaseStarted = planPhaseStarted();
  for (const auto& ack : closure.candidates) {
    if (!ack.ack.getStatus() ||
        (encoded.recovery && ack.providerName.toUri() == encoded.recovery->failedProvider))
      continue;
    auto admitted = admission.verify(ack, context, epochMs());
    if (closure.invocationV3 && (ack.ack.hasSelectionInputKeyOffer() ||
        (!admitted.observation().tensorRecipientV1.empty() &&
         !NativeGroupKeyAdmission::tensorRecipient(admitted))))
      continue;
    const auto& capabilities = admitted.observation().capabilities;
    const bool conflictPermitRequired = std::find(capabilities.begin(), capabilities.end(),
      detail::NATIVE_CONFLICT_LEASE_CAPABILITY) != capabilities.end();
    if (runtime.conflictAdmission) {
      if (!conflictPermitRequired ||
          !runtime.conflictAdmission->providers.count(admitted.observation().provider) ||
          std::find(capabilities.begin(), capabilities.end(), NATIVE_EXECUTION_LEASE_CAPABILITY) ==
            capabilities.end())
        continue;
    }
    else if (conflictPermitRequired) {
      continue;
    }
    if (runtime.requireResourceEvidence &&
        std::find(capabilities.begin(), capabilities.end(),
                  NATIVE_EXECUTION_LEASE_CAPABILITY) == capabilities.end())
      continue;
    if (runtime.requiresStoredModelParts &&
        std::find(capabilities.begin(), capabilities.end(),
                  NATIVE_STORED_MODEL_PARTS_CAPABILITY) == capabilities.end())
      continue;
    offers.push_back(std::move(admitted));
    // The enclosing admitted ACK authenticates the transport declaration. Older
    // Providers may advertise chunks without supporting generation manifest bindings.
    if (ack.ack.hasProviderCapabilityOffer()) {
      const auto& fields = ack.ack.getProviderCapabilityOffer();
      if (fields.hasField(NATIVE_PROVIDER_TENSOR_TRANSPORT_V1_FIELD)) {
        const auto bytes = detail::nativeTensorTransportSegmentBytesV1(
          fields.getField(NATIVE_PROVIDER_TENSOR_TRANSPORT_V1_FIELD), ndn::MAX_NDN_PACKET_SIZE,
          stateless ? std::string{} : offers.back().observation().bootEpoch);
        if (bytes != 0) {
          const auto& provider = offers.back().observation().provider;
          authenticatedTransportByProvider.emplace(provider, bytes);
          if (fields.hasField(NATIVE_PROVIDER_SEGMENT_MANIFEST_V1_FIELD) &&
              fields.getField(NATIVE_PROVIDER_SEGMENT_MANIFEST_V1_FIELD) ==
                (stateless ? NATIVE_PROVIDER_SEGMENT_MANIFEST_V1_VALUE :
                             NATIVE_GENERATION_SEGMENT_MANIFEST_CAPABILITY)) {
            authenticatedManifestByProvider.emplace(provider, bytes);
          }
        }
      }
    }
  }
  if (runtime.requiresStoredModelParts && offers.empty())
    throw std::runtime_error("DI_STORED_MODEL_PROVIDER_CAPABILITY_MISSING");
  // V4 is a whole-request profile. A missing, duplicate, stale, or invalid
  // Provider offer drops the complete observation set and leaves the request
  // on its existing V3 admission path.
  std::string snapshotUnavailableReason;
  if (runtime.planningCache &&
      sameStrategyIdentity(runtime.planningCache->splitter, ports.splitterIdentity))
    context.preparedPlanningTemplate =
      runtime.planningCache->validatedTemplate(model, &ports.splitter);
  std::optional<NativePlacementObservationSnapshotV4> placementSnapshot;
  NativeJson requestTransferProfile;
  const auto tokenInputName = options.generation && options.generation->enabled ?
    options.generation->tokenInputName : std::string{};
  if (runtime.planningCache && options.generation && options.generation->enabled &&
      !encoded.recovery) {
    for (const auto& profile : runtime.planningCache->requestTransferProfiles) {
      if ((!conversationTurn || conversationTurn->parent.parentContextEpoch == 0) &&
          profile.value("input_digest", std::string{}) == encoded.logicalInputDigest &&
          profile.value("source_digest", std::string{}) == model.canonicalSourceDigest) {
        requestTransferProfile = profile;
        requestTransferProfile["request_contract_digest"] = encoded.requestContractDigest;
        break;
      }
    }
    if (requestTransferProfile.is_null()) {
      for (const auto& profile : runtime.planningCache->requestTransferProfiles) {
        if (auto bound = bindNativeRequestTransferProfileV1(
              profile, model.canonicalSourceDigest, encoded, conversationTurn,
              control.workStatistics)) {
          requestTransferProfile = std::move(*bound);
          requestTransferProfile["request_contract_digest"] = encoded.requestContractDigest;
          break;
        }
      }
    }
  }
  // A conversation pins ownership only. Each turn must use its own signed resource facts.
  if (!observationFallback && !encoded.recovery && runtime.planningCache &&
      sameStrategyIdentity(runtime.planningCache->splitter, ports.splitterIdentity)) {
    const auto decodeReusesBefore = decodeCache ? decodeCache->decodeReuseCount() : 0;
    placementSnapshot = trySelectNativePlacementObservationSnapshotV4(
      context, closure, admission, runtime.residencyCandidates(),
      runtime.budget.maxCandidates, epochMs(), &model.graph,
      &snapshotUnavailableReason,
      requestTransferProfile.is_null() ? nullptr : &requestTransferProfile, decodeCache,
      !conversationTurn || conversationTurn->parent.parentContextEpoch == 0 ? &encoded : nullptr,
      tokenInputName);
    if (decodeCache)
      logRuntimeEvidence("NDNSF_DI_NATIVE_V4_DECODE_REUSE requestId=" + control.requestId +
        " reused=" + std::to_string(decodeCache->decodeReuseCount() - decodeReusesBefore));
    if (placementSnapshot) {
      // Keep the JSON request-owned until freshness and probe merging finish.
      // These checks consume context's scope fields, not its snapshot payload.
      context.placementObservationSnapshotDigest = placementSnapshot->digest;
    }
  }
  else if (observationFallback) {
    snapshotUnavailableReason = "SNAPSHOT_STALE";
  }
  else if (encoded.recovery) {
    snapshotUnavailableReason = "RECOVERY_REQUEST";
  }
  else if (!runtime.planningCache) {
    snapshotUnavailableReason = "PREPARED_PLANNING_CACHE_UNAVAILABLE";
  }
  else {
    snapshotUnavailableReason = "SPLITTER_CACHE_IDENTITY_MISMATCH";
  }
  logPlanPhase(control.requestId, "admission_verify", phaseStarted);
  if (offers.empty()) throw std::runtime_error("DI_NATIVE_NO_ADMITTED_PROVIDER");
  const auto observationMergeTiming = planPhaseStarted();
  const auto policyStart = std::chrono::steady_clock::now();
  const auto budgetDeadline = policyStart +
    std::chrono::milliseconds(runtime.budget.maxPolicyMs);
  auto strategyDeadline = control.deadline == std::chrono::steady_clock::time_point{} ?
    budgetDeadline : std::min(control.deadline, budgetDeadline);
  if (placementProbeRound && placementProbeRound->placementDeadline !=
      std::chrono::steady_clock::time_point{})
    strategyDeadline = std::min(strategyDeadline, placementProbeRound->placementDeadline);
  if (runtime.advice) {
    auto& first = runtime.advice->deadline;
    if (first == std::chrono::steady_clock::time_point{} || strategyDeadline < first)
      first = strategyDeadline;
    strategyDeadline = first;
  }
  const auto snapshotCheckedAtMs = epochMs();
  if (!context.placementObservationSnapshotDigest.empty()) {
    const auto nowMs = snapshotCheckedAtMs;
    const auto snapshotExpiry = placementSnapshot->value.value(
      "expires_at_ms", std::uint64_t{0});
    if (snapshotExpiry > context.deadlineMs)
      throw std::runtime_error("DI_NATIVE_OBSERVATION_SNAPSHOT_EXPIRED");
    if (snapshotExpiry <= nowMs) {
      context.placementObservationSnapshot = nullptr;
      context.placementObservationSnapshotDigest.clear();
      context.placementObservationFallbackReason = "SNAPSHOT_STALE";
      snapshotUnavailableReason = "SNAPSHOT_STALE";
    }
  }
  if (placementProbeRound && !observationFallback) {
    std::vector<const NativePlacementProbeRoundV1*> rounds;
    for (const auto* cursor = placementProbeRound; cursor != nullptr && rounds.size() < 3;
         cursor = cursor->previousRound.get()) {
      rounds.push_back(cursor);
    }
    std::reverse(rounds.begin(), rounds.end());
    for (const auto* round : rounds) {
      validatePlacementProbeIntent(round->intent, context);
      if (placementSnapshot && !context.placementObservationSnapshotDigest.empty()) {
        mergeTargetedPlacementProbeRound(
          *placementSnapshot, *round, context, snapshotCheckedAtMs);
        context.placementObservationSnapshotDigest = placementSnapshot->digest;
      }
    }
    if (placementSnapshot && !context.placementObservationSnapshotDigest.empty() &&
        placementSnapshot->expiresAtMs <= snapshotCheckedAtMs) {
      context.placementObservationSnapshot = nullptr;
      context.placementObservationSnapshotDigest.clear();
      context.placementObservationFallbackReason = "TARGETED_PROBE_SNAPSHOT_STALE";
      snapshotUnavailableReason = "TARGETED_PROBE_SNAPSHOT_STALE";
    }
  }
  if (placementSnapshot && !context.placementObservationSnapshotDigest.empty())
    context.placementObservationSnapshot = std::move(placementSnapshot->value);
  // Policy/cancellation and observation freshness are distinct bounds. Check
  // the original epoch expiry at each decision/publication boundary; never
  // turn an old sample into a shorter deadline for the whole request.
  const auto requireFreshObservation = [&] {
    if (!context.placementObservationSnapshotDigest.empty() &&
        context.placementObservationSnapshot.at("expires_at_ms").get<std::uint64_t>() <= epochMs())
      throw detail::NativePlacementObservationExpired();
  };
  const ExtensionControl extensionControl{strategyDeadline, control.cancelled};
  extensionControl.requireActive();
  logPlanPhase(control.requestId, "observation_merge_control", observationMergeTiming);
  std::vector<NativeSplitCandidate> candidates;
  // Spec 295 adaptive joint split/placement: derive ranked joint layouts from
  // the admitted offers and frozen observation snapshot, materialize Top-B
  // through the catalog-owned port, and extend the snapshot's prepared role
  // graph without touching any frozen observation field. Legacy paths leave
  // adaptiveSplitter false and execute the historical block unchanged.
  if (runtime.adaptiveSplitter && !trainingRequest && !encoded.recovery &&
      !runtime.dynamicLayoutMaterializer)
    throw std::invalid_argument("DI_ADAPTIVE_SPLIT_MATERIALIZER_MISSING");
  const bool adaptiveDynamic = runtime.adaptiveSplitter && runtime.dynamicLayoutMaterializer &&
    !trainingRequest && !reusePinnedConversationPlacement && !encoded.recovery &&
    context.placementObservationSnapshot.is_object() &&
    runtime.jointLayerProfile.totalLayers > 0;
  if (!placementProbeRound && !observationFallback && !trainingRequest &&
      !reusePinnedConversationPlacement && !encoded.recovery) {
    auto acquisition = nativeRepoProbeIntentV1(context);
    if (!acquisition.observers.empty()) {
      requireFreshObservation();
      NativePlannedRequest deferred;
      deferred.placementDeadline = strategyDeadline;
      deferred.placementProbeIntent = std::move(acquisition);
      deferred.placementProbeCacheContext =
        std::make_shared<const NativeOfferBindingContext>(std::move(context));
      return deferred;
    }
  }
  const bool preparedSampling = runtime.sampling && stateless && !trainingRequest &&
    !encoded.recovery && !adaptiveDynamic && closure.invocationV3 &&
    ports.splitterIdentity.name == "native-wan-canonical" &&
    context.placementObservationSnapshot.is_object() && context.preparedPlanningTemplate;
  if (runtime.sampling && ((!adaptiveDynamic && !preparedSampling) || conversationTurn ||
      ports.placementIdentity.name != "native-observation-aware-v4")) {
    if (!context.placementObservationSnapshot.is_object() && !snapshotUnavailableReason.empty())
      throw std::invalid_argument("DI_SAMPLING_OBSERVATION_UNAVAILABLE:" + snapshotUnavailableReason);
    throw std::invalid_argument("DI_SAMPLING_REQUIRES_ADAPTIVE_V4");
  }
  std::optional<NativeFeasibleSampler::Draw> sampled;
  const auto probePeers = [&](NativeJointSplitPlacementRequest& jointRequest)
    -> std::optional<NativePlannedRequest> {
    auto linkContext = context;
    if (jointRequest.providers.size() >= 4 && placementProbeRound &&
        placementProbeRound->roundCount < 2 && !observationFallback)
      linkContext.placementProbeRoundCompleted = false;
    const auto preferred = runtime.sampling ? runtime.sampling->fixedProbePairs()
                                            : std::vector<NativePlacementProbeEdgeV1>{};
    auto missing = bindJointPlacementLinks(jointRequest, linkContext, snapshotCheckedAtMs,
                                           runtime.sampling != nullptr, preferred);
    if (!missing.observers.empty()) {
      requireFreshObservation();
      validatePlacementProbeIntent(missing, context);
      NativePlannedRequest deferred;
      deferred.placementDeadline = strategyDeadline;
      deferred.placementProbeIntent = std::move(missing);
      deferred.placementProbeCacheContext =
        std::make_shared<const NativeOfferBindingContext>(std::move(context));
      return deferred;
    }
    return std::nullopt;
  };
  std::string drawSnapshot;
  const auto logSamplingInput = [&] {
    drawSnapshot = context.placementObservationSnapshotDigest;
    if (isRuntimeEvidenceEnabled()) {
      logRuntimeEvidence("NDNSF_DI_SAMPLING_INPUT requestId=" + control.requestId +
        " snapshot=" + context.placementObservationSnapshotDigest + " snapshotJson=" +
        nativePlacementObservationCanonicalJson(context.placementObservationSnapshot,
                                                 context.preparedPlanningTemplate.get()));
    }
  };
  const auto logSamplingDraw = [&] {
    logRuntimeEvidence("NDNSF_DI_SAMPLING_DRAW requestId=" + control.requestId +
      " snapshot=" + context.placementObservationSnapshotDigest +
      " receiptJson=" + nativeCanonicalJson(sampled->receipt));
  };
  const auto bindCandidate = [&](const NativeSplitCandidate& candidate) {
    context.requiredExecutionCapabilities = nativePlanRequiredCapabilities(candidate);
    context.requireTensorRecipient = closure.invocationV3 &&
      (!candidate.executionPlan.dependencies.empty() || !stateless || context.storedAcquisition);
    context.distinctProviderPairs = nativeDistinctProviderPairs(candidate);
    context.placementCandidateDigest = candidate.candidateDigest;
  };
  const auto roleOrder = [](const NativeSplitCandidate& candidate) {
    std::vector<std::string> order;
    for (const auto& stage : candidate.executionPlan.stageLayout)
      order.insert(order.end(), stage.unitRoleIds.begin(), stage.unitRoleIds.end());
    return order;
  };
  bool dynamicCandidates = false;
  std::map<std::string, std::vector<NativeSelectionRoleV3>> dynamicRolesByCandidate;
  if (adaptiveDynamic) {
    const auto adaptiveStart = planPhaseStarted();
    const auto remainingPolicyMs = strategyDeadline == std::chrono::steady_clock::time_point{} ?
      static_cast<double>(runtime.budget.maxPolicyMs) :
      std::max<double>(0.0, static_cast<double>(std::chrono::duration_cast<std::chrono::milliseconds>(
        strategyDeadline - std::chrono::steady_clock::now()).count()));
    if (remainingPolicyMs <= 0.0)
      throw std::runtime_error("DI_NATIVE_POLICY_BUDGET_EXCEEDED");
    auto jointRequest = buildJointSplitPlacementRequest(
      runtime, model.descriptor, context, encoded, options, offers, remainingPolicyMs);
    if (auto deferred = probePeers(jointRequest)) return std::move(*deferred);
    NativeJointSplitPlacementCoordinator coordinator;
    NativeJointSplitPlacementResult jointResult;
    if (runtime.sampling) {
      logSamplingInput();
      sampled = runtime.sampling->choose(std::move(jointRequest),
        model.descriptor.adapterId == GGUF_FOLDER_ADAPTER, [&] {
          extensionControl.requireActive();
          requireFreshObservation();
        });
      logSamplingDraw();
      jointResult.candidates.push_back(sampled->candidate);
    }
    else {
      jointResult = coordinator.run(jointRequest);
    }
    control.requireActive();
    if (jointResult.budgetExhausted)
      throw std::runtime_error("DI_NATIVE_POLICY_BUDGET_EXCEEDED");
    if (jointResult.candidates.empty())
      throw std::runtime_error("DI_ADAPTIVE_SPLIT_NO_FEASIBLE_LAYOUT");
    NativePlacementObservationSnapshotV4 extended;
    extended.value = context.placementObservationSnapshot;
    extended.digest = context.placementObservationSnapshotDigest;
    extended.expiresAtMs = extended.value.value("expires_at_ms", std::uint64_t{0});
    extended.capturedAtMs = extended.value.value("captured_at_ms", std::uint64_t{0});
    const double bestJointCostMs = jointResult.candidates.front().estimatedCostMs;
    if (!sampled) logRuntimeEvidence("NDNSF_DI_ADAPTIVE_JOINT_CANDIDATES requestId=" + control.requestId +
      " count=" + std::to_string(jointResult.candidates.size()) +
      " top=" + [&] {
        std::string text;
        const auto limit = std::min<std::size_t>(jointResult.candidates.size(), 4);
        for (std::size_t idx = 0; idx < limit; ++idx) {
          const auto& c = jointResult.candidates[idx];
          if (idx != 0) text += ";";
          text += c.skeletonLabel + "@" + std::to_string(static_cast<long long>(c.estimatedCostMs)) + "ms";
          for (const auto& lr : c.stageLayers)
            text += "[" + std::to_string(lr.first) + "," + std::to_string(lr.second) + "]";
        }
        return text;
      }());
    for (const auto& joint : jointResult.candidates) {
      control.requireActive();
      if (!candidates.empty()) {
        // Keep a feasible whole-model control in the final comparison. A cheap
        // coarse split can change rank after exact role and transfer binding.
        if (candidates.size() >= 2 && joint.roles.size() > 1 && std::isfinite(bestJointCostMs) &&
            bestJointCostMs > 0.0 && joint.estimatedCostMs > bestJointCostMs * 1.15)
          continue;
        if (strategyDeadline != std::chrono::steady_clock::time_point{}) {
          const auto leftMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            strategyDeadline - std::chrono::steady_clock::now()).count();
          if (leftMs < 900)
            break;
        }
      }
      NativeDynamicLayoutRequest materializeRequest;
      materializeRequest.layout = jointLayoutJson(joint, runtime.expectedTurns);
      materializeRequest.expectedTurns = runtime.expectedTurns;
      auto materialized = runtime.dynamicLayoutMaterializer(materializeRequest, control);
      if (!materialized) {
        logRuntimeEvidence("NDNSF_DI_ADAPTIVE_SPLIT_SKIPPED requestId=" + control.requestId +
          " skeleton=" + joint.skeletonLabel +
          " cost_ms=" + std::to_string(joint.estimatedCostMs));
        continue;
      }
      auto& candidate = materialized->candidate;
      auto& roles = materialized->roles;
      if (!sameStrategyIdentity(candidate.splitter, ports.splitterIdentity) ||
          candidate.graphDigest != model.graph.graphDigest || roles.empty())
        throw std::invalid_argument("DI_ADAPTIVE_SPLIT_MATERIALIZER_IDENTITY_MISMATCH");
      if (dynamicRolesByCandidate.count(candidate.candidateDigest))
        continue;
      extendObservationSnapshotPreparedRoleGraph(
        extended, context, candidate, roles, &model.graph,
        requestTransferProfile.is_null() ? nullptr : &requestTransferProfile,
        (!conversationTurn || conversationTurn->parent.parentContextEpoch == 0) ?
          &encoded : nullptr, tokenInputName);
      const auto candidateDigest = candidate.candidateDigest;
      dynamicRolesByCandidate.emplace(candidateDigest, roles);
      candidates.push_back(std::move(candidate));
      if (!sampled) logRuntimeEvidence("NDNSF_DI_ADAPTIVE_SPLIT_DECISION requestId=" + control.requestId +
        " skeleton=" + joint.skeletonLabel + " cost_ms=" + std::to_string(joint.estimatedCostMs) +
        " prepare_ms=" + std::to_string(joint.estimatedPrepareMs) +
        " wait_ms=" + std::to_string(joint.estimatedQueueWaitMs) +
        " transfer_ms=" + std::to_string(joint.estimatedTransferMs) +
        " providers=" + [&] {
          std::string text;
          for (const auto& provider : joint.stageProviders) {
            if (!text.empty()) text += ",";
            text += provider;
          }
          return text;
        }() +
        " candidate=" + candidateDigest);
    }
    control.requireActive();
    if (candidates.empty())
      throw std::runtime_error("DI_ADAPTIVE_SPLIT_MATERIALIZATION_FAILED");
    dynamicCandidates = true;
    logPlanPhase(control.requestId, "adaptive_joint_placement", adaptiveStart);
  }
  bool usingPreparedPlanningCache = false;
  std::shared_ptr<const NativePreparedPlanningTemplate> preparedTemplate;
  if (!dynamicCandidates) {
  phaseStarted = planPhaseStarted();
  if (runtime.planningCache &&
      sameStrategyIdentity(runtime.planningCache->splitter, ports.splitterIdentity)) {
    usingPreparedPlanningCache = true;
    preparedTemplate = runtime.planningCache->validatedTemplate(model, &ports.splitter);
    if (!preparedTemplate) {
      const auto& prepared = runtime.planningCache->candidates;
      const auto count = std::min(prepared.size(), runtime.budget.maxCandidates);
      candidates.reserve(count);
      for (std::size_t i = 0; i < count; ++i)
        candidates.push_back(prepared[i].candidate);
    }
  }
  else {
    candidates = ports.splitter.enumerate(model.descriptor, model.graph, runtime.budget,
                                          extensionControl);
  }
  logPlanPhase(control.requestId, "candidate_enumeration", phaseStarted);
  }
  control.requireActive();
  const auto policyUsed = std::chrono::steady_clock::now() - policyStart;
  const auto policyLimit = std::chrono::milliseconds(runtime.budget.maxPolicyMs);
  if (policyUsed > policyLimit)
    throw std::runtime_error("DI_NATIVE_POLICY_BUDGET_EXCEEDED");
  const auto candidateCount = preparedTemplate
    ? std::min(preparedTemplate->candidates().size(), runtime.budget.maxCandidates)
    : candidates.size();
  if (candidateCount == 0 || candidateCount > runtime.budget.maxCandidates)
    throw std::runtime_error("DI_NATIVE_CANDIDATE_BUDGET_REJECTED");
  if (preparedTemplate)
    logRuntimeEvidence("NDNSF_DI_NATIVE_PLANNING_TEMPLATE requestId=" + control.requestId +
      " reused=1 candidates=" + std::to_string(candidateCount));

  if (preparedSampling) {
    if (!preparedTemplate || candidateCount != preparedTemplate->candidates().size())
      throw std::invalid_argument("DI_SAMPLING_INCOMPLETE_CATALOG");
    const auto& layouts = preparedTemplate->candidates();
    std::vector<std::string> providers;
    NativeJointSplitPlacementRequest peers;
    for (const auto& offer : offers) {
      providers.push_back(offer.observation().provider);
      peers.providers.emplace_back().provider = providers.back();
    }
    if (auto deferred = probePeers(peers)) return std::move(*deferred);
    logSamplingInput();
    const auto admit = [&](std::size_t index, const std::vector<std::string>& owners)
      -> std::optional<std::vector<NativeJointRolePlacement>> {
      const auto& layout = layouts.at(index);
      const auto order = roleOrder(layout.candidate);
      std::map<std::string, std::string> fixed;
      for (std::size_t i = 0; i < order.size(); ++i)
        fixed.emplace(order[i], owners.at(i));
      bindCandidate(layout.candidate);
      try {
        auto proposal = NativeFixedProviderPlacement(fixed).proposeRoles(
          context, closure.digest, layout.roles, offers, epochMs(), extensionControl);
        validateNativeRolePlacement(proposal, layout.roles, offers, epochMs());
        std::vector<NativeJointRolePlacement> result;
        for (const auto& name : order) {
          const auto role = std::find_if(proposal.roles.begin(), proposal.roles.end(),
            [&](const auto& item) { return item.selectedRole == name; });
          if (role == proposal.roles.end() || role->deviceSet.size() > 1)
            throw std::invalid_argument("DI_SAMPLING_PLACEMENT_MISMATCH");
          auto& assignment = result.emplace_back();
          assignment.role = name;
          assignment.provider = proposal.providerByRole.at(name);
          assignment.backend = role->backend;
          assignment.deviceId = role->deviceSet.empty() ? "cpu" : role->deviceSet.front();
        }
        return result;
      }
      catch (const NativeNoFeasiblePlacement&) {
        return std::nullopt;
      }
    };
    sampled = runtime.sampling->choosePrepared(layouts, std::move(providers), admit, [&] {
      extensionControl.requireActive();
      requireFreshObservation();
    });
    logSamplingDraw();
  }
  const bool compareCandidates = !sampled && runtime.budget.maxCandidates > 1 &&
    !reusePinnedConversationPlacement &&
    ports.placementIdentity.name != "native-fixed-provider-map";
  auto placementControl = extensionControl;
  NativePlacementCostInput costInput;
  if (runtime.placementCalibration && options.generation && options.generation->enabled &&
      !reusePinnedConversationPlacement && !encoded.recovery) {
    costInput.calibration = runtime.placementCalibration.get();
    costInput.sourceDigest = model.descriptor.contentDigest;
    costInput.precision = model.descriptor.precision;
    costInput.quantization = model.descriptor.quantizationSubtype;
    costInput.generatedTokens = options.generation->maxGeneratedTokens;
    costInput.tokenName = options.generation->tokenInputName;
    costInput.inputTokens = prefillTokenCount(encoded, costInput.tokenName);
    costInput.expectedTurns = std::max<std::uint64_t>(1, runtime.expectedTurns);
    placementControl.costInput = &costInput;
  }
  placementControl.allowPlacementBudgetFallback = !compareCandidates;
  struct ValidatedPlacement
  {
    std::size_t index;
    NativeSplitCandidate candidate;
    std::vector<NativeSelectionRoleV3> roles;
    NativeRolePlacementProposalV3 proposal;
    std::shared_ptr<const NativeFixedPlacementCoreV1> previousFixedCore;
    NativeCandidateCostObservation cost;
    std::string scoreMode;
    std::optional<double> peerRtt;
    bool policyBudgetFallback;
  };
  std::optional<ValidatedPlacement> best;
  bool collectAdvice = runtime.advisor != NativePlacementAdvisorMode::Off &&
    runtime.advice && placementControl.costInput && !conversationTurn && compareCandidates &&
    !observationFallback && candidateCount >= 2 && candidateCount <= 8;
  std::vector<ValidatedPlacement> alternatives;
  std::optional<ValidatedPlacement> modelBest;
  bool incompleteModel = false;
  bool shadowModel = true;
  NativeJson modelScores = NativeJson::array();
  std::optional<std::size_t> firstFeasible;
  std::size_t evaluatedCandidates = 0;
  NativeJson scoredCandidates = NativeJson::array();
  std::vector<NativePlacementProbeIntentV1> probeIntents;
  bool publicationStarted = false;
  try {
  for (std::size_t candidateIndex = 0; candidateIndex < candidateCount; ++candidateIndex) {
    control.requireActive();
    if (compareCandidates && std::chrono::steady_clock::now() >= strategyDeadline)
      break;
    if (preparedSampling && preparedTemplate->candidates()[candidateIndex].candidate.candidateDigest
        != sampled->receipt.at("prepared_candidate"))
      continue;
    const auto candidateCopyTiming = planPhaseStarted();
    // Keep one request-local candidate before handing it to publication
    // callbacks. Their mutable aliases must never poison the static template.
    auto candidate = preparedTemplate
      ? preparedTemplate->candidates()[candidateIndex].candidate : std::move(candidates[candidateIndex]);
    control.requireActive();
    if (!sameStrategyIdentity(candidate.splitter, ports.splitterIdentity))
      throw std::invalid_argument("native splitter returned a foreign strategy identity");
    std::vector<NativeSelectionRoleV3> roles;
    const bool dynamicCandidate = dynamicCandidates;
    if (dynamicCandidate) {
      // Dynamic candidates were already bound to catalog state contracts and
      // prepared by the catalog-owned materializer. They bypass preparedTemplate
      // and the prepared planning cache entirely (C5).
      const auto foundRoles = dynamicRolesByCandidate.find(candidate.candidateDigest);
      if (foundRoles == dynamicRolesByCandidate.end())
        throw std::invalid_argument("DI_ADAPTIVE_SPLIT_DYNAMIC_ROLE_MISSING");
      candidate.validate(model.graph);
      roles = foundRoles->second;
      NativeRequestPreparation::validateRoles(model, candidate, roles);
    }
    else if (preparedTemplate) {
      // The factory owns exactly this model/splitter/candidate/role contract.
      // Keep a local role copy before invoking the external placement port.
      roles = preparedTemplate->candidates()[candidateIndex].roles;
    }
    else if (usingPreparedPlanningCache) {
      const auto found = std::find_if(runtime.planningCache->candidates.begin(),
        runtime.planningCache->candidates.end(), [&](const auto& prepared) {
          return prepared.candidate.candidateDigest == candidate.candidateDigest;
        });
      if (found == runtime.planningCache->candidates.end())
        throw std::invalid_argument("native prepared planning cache candidate is missing");
      candidate.validate(model.graph);
      roles = found->roles;
      NativeRequestPreparation::validateRoles(model, candidate, roles);
    }
    else {
      if (runtime.catalog) {
        candidate = runtime.catalog->bindCatalogStateContracts(
          model, candidate, runtime.stateMapping, control);
      }
      roles = preparation.prepareRoles(model, candidate, control);
    }
    if (compareCandidates && std::chrono::steady_clock::now() >= strategyDeadline)
      break;
    logPlanPhase(control.requestId, "candidate_role_copy", candidateCopyTiming);
    bindCandidate(candidate);
    if (trainingRequest) {
      if (!candidate.executionPlan.training)
        throw std::invalid_argument("DI_TRAINING_CANDIDATE_REQUIRED");
      if (roles.size() != encoded.trainingDiscovery->replicas)
        throw std::invalid_argument("DI_TRAINING_ROLE_COUNT_MISMATCH");
    }
    // A non-training candidate always clears the sealed training template.
    context.trainingPlan = candidate.executionPlan.training;
    if (runtime.queryChatCacheHint && candidateCount == 1 && !conversationTurn &&
        !encoded.recovery && roles.size() == 1 &&
        !roles.front().ggufMaterialIndexDigest.empty() &&
        !context.preferredProvidersByRole.count(roles.front().role)) {
      auto hintControl = control;
      hintControl.deadline = std::min(control.deadline,
        strategyDeadline - std::chrono::milliseconds(50));
      if (auto provider = runtime.queryChatCacheHint(offers, roles.front(), hintControl))
        context.preferredProvidersByRole.emplace(roles.front().role, std::move(*provider));
    }
    // The authenticated conversation lease owns its role contracts even after
    // the shorter, requester-wide placement cache evicts the cold plan.
    std::shared_ptr<const NativeFixedPlacementCoreV1> previousFixedCore;
    if (reusePinnedConversationPlacement) {
      const auto& lease = *conversationTurn->grantLease;
      if (lease.fixedContext && lease.fixedContext->scope().scopeDigest == lease.scope.scopeDigest)
        previousFixedCore = lease.fixedContext->fixedCore();
    }
    if (!previousFixedCore && runtime.fixedRoleAssignments) {
      previousFixedCore = runtime.fixedRoleAssignments->placementCore(runtime.requesterIdentity,
        runtime.contract.serviceName, control.workStatistics);
    }
    context.pinnedConversationDeviceBudget.clear();
    if (reusePinnedConversationPlacement && previousFixedCore) {
      for (const auto& role : roles) {
        const auto previous = previousFixedCore->roles().find(role.role);
        // A resident CUDA Provider owns the weight material for both pipeline
        // ranges and tensor ranks, so the next conversation turn may charge
        // only the non-weight working set on the same pinned device.
        const bool residentRankRole = role.roleKind == "PIPELINE_RANGE" ||
          role.roleKind == "TENSOR_RANK" || role.roleKind == "HYBRID_RANK";
        if (previous == previousFixedCore->roles().end() ||
            previous->second.backend != "onnxruntime-cuda" ||
            previous->second.deviceSet.size() != 1 ||
            !residentRankRole)
          continue;
        auto selected = role;
        selected.backend = previous->second.backend;
        selected.deviceSet = previous->second.deviceSet;
        // Publication rebinds the manifest and recipe certificates. Compare
        // the exact source, artifact and interface before that step.
        if (!nativeSelectionRoleContractsEqualExceptCertificatesV3(
              selected, previous->second, true, true))
          continue;
        const auto requirement = candidate.requirementsByRole.find(role.role);
        if (requirement == candidate.requirementsByRole.end()) continue;
        auto workingSet = requirement->second;
        workingSet.weightBytes = 0;
        if (const auto peak = workingSet.estimatedPeakGpuMemoryBytes()) {
          constexpr std::uint64_t MIB = 1024 * 1024;
          const auto memoryMb = *peak / MIB + (*peak % MIB != 0);
          context.pinnedConversationDeviceBudget.emplace(
            role.role, std::make_pair(selected.deviceSet.front(), memoryMb));
          logRuntimeEvidence("NDNSF_DI_RESIDENT_CONVERSATION_DEVICE_BUDGET requestId=" +
            control.requestId + " role=" + role.role + " memoryMiB=" + std::to_string(memoryMb));
        }
      }
    }
    NativeRolePlacementProposalV3 proposal;
    NativePlacementPrediction prediction;
    costInput.prediction = &prediction;
    auto expectedPlacementIdentity = ports.placementIdentity;
    const auto placementStart = std::chrono::steady_clock::now();
    const PlanPhaseTiming placementTiming{placementStart, threadCpuTimeNs()};
    ++evaluatedCandidates;
    const bool allowSecondProbeRound = !adaptiveDynamic && roles.size() >= 4 &&
      offers.size() >= 4 && placementProbeRound != nullptr &&
      placementProbeRound->roundCount < 2 && !observationFallback;
    struct ScopedProbeRoundFlag
    {
      bool& flag;
      bool saved;
      ScopedProbeRoundFlag(bool& target, const bool enable)
        : flag(target), saved(target)
      {
        if (enable)
          flag = false;
      }
      ~ScopedProbeRoundFlag()
      {
        flag = saved;
      }
    };
    ScopedProbeRoundFlag probeRoundGuard(
      context.placementProbeRoundCompleted, allowSecondProbeRound);
    try {
      if (sampled) {
        const auto& plan = candidate.executionPlan;
        const auto& assignment = sampled->candidate.roles;
        auto order = roleOrder(candidate);
        if (order.empty()) order = plan.roles;
        if (order.size() != assignment.size() || roles.size() != order.size())
          throw std::invalid_argument("DI_SAMPLING_ROLE_COUNT_MISMATCH");
        std::map<std::string, std::string> fixed;
        for (std::size_t i = 0; i < order.size(); ++i) {
          if (!fixed.emplace(order[i], assignment[i].provider).second)
            throw std::invalid_argument("DI_SAMPLING_DUPLICATE_ROLE");
        }
        const NativeFixedProviderPlacement pinnedPlacement(fixed);
        expectedPlacementIdentity = pinnedPlacement.identity();
        proposal = pinnedPlacement.proposeRoles(
          context, closure.digest, roles, offers, epochMs(), extensionControl);
        for (const auto& role : proposal.roles) {
          const auto index = std::find(order.begin(), order.end(), role.selectedRole);
          if (index == order.end())
            throw std::invalid_argument("DI_SAMPLING_UNKNOWN_ROLE");
          const auto& expected = assignment.at(index - order.begin());
          const auto device = role.deviceSet.empty() ? "cpu" : role.deviceSet.front();
          if (role.deviceSet.size() > 1 || expected.deviceId != device ||
              expected.backend != role.backend ||
              proposal.providerByRole.at(role.selectedRole) != expected.provider)
            throw std::invalid_argument("DI_SAMPLING_PLACEMENT_MISMATCH");
        }
        logRuntimeEvidence("NDNSF_DI_SAMPLING_BOUND requestId=" + control.requestId +
          " candidate=" + candidate.candidateDigest + " order=" + nativeCanonicalJson(order) +
          " roles=" + nativeCanonicalJson(fixed));
      }
      else if (reusePinnedConversationPlacement) {
        // The Conversation owner already pinned this assignment. Current ACK
        // admission and feasibility remain authoritative for this new turn.
        const NativeFixedProviderPlacement pinnedPlacement(conversationTurn->providersByRole);
        expectedPlacementIdentity = pinnedPlacement.identity();
        proposal = pinnedPlacement.proposeRoles(
          context, closure.digest, roles, offers, epochMs(), extensionControl);
        logRuntimeEvidence("NDNSF_DI_NATIVE_WARM_PLAN_REUSE requestId=" + control.requestId +
          " status=REUSED_PINNED_CONVERSATION_PLACEMENT");
      }
      else {
        if (placementControl.costInput) {
          const auto& plan = candidate.executionPlan;
          costInput.plan = &plan;
          costInput.elementsPerToken.clear();
          for (const auto& edge : plan.dependencies) {
            const auto elements = detail::stepElements(candidate, edge.dependencyId, 1);
            if (elements && !edge.producerSlotId.empty())
              costInput.elementsPerToken[{edge.producerStepId, edge.producerSlotId}] = elements;
          }
          costInput.outputRole = candidate.resultEgressRole;
          costInput.tokenConsumers.clear();
          if (plan.stepPlanVersion == NATIVE_STEP_PLAN_VERSION_V2 || plan.tensorDegree > 1) {
            const auto feedback = projectedGenerationFeedback(plan, candidate.resultEgressRole,
                                                               roles, costInput.tokenName);
            costInput.outputRole = feedback.producerRole;
            costInput.tokenConsumers = feedback.consumerRoles;
          }
          else {
            costInput.tokenConsumers = {candidate.inputIngressRole};
          }
        }
        proposal = ports.placement.proposeRoles(context, closure.digest, roles, offers, epochMs(),
                                                placementControl);
      }
    }
    catch (const NativeNoFeasiblePlacement& error) {
      control.requireActive();
      logRuntimeEvidence("NDNSF_DI_PLACEMENT_CANDIDATE_REJECTED requestId=" +
        control.requestId + " candidate=" + std::to_string(candidateIndex) +
        " reason=" + error.what());
      if (compareCandidates && std::chrono::steady_clock::now() >= strategyDeadline)
        break;
      extensionControl.requireActive();
      continue;
    }
    const bool policyBudgetFallback = proposal.placementDecisionV4 &&
      proposal.placementDecisionV4->value("fallback_reason", std::string{}) ==
        "POLICY_BUDGET_EXHAUSTED";
    control.requireActive();
    if (compareCandidates && std::chrono::steady_clock::now() >= strategyDeadline)
      break;
    // A strategy can observe cancellation/deadline through ExtensionControl
    // and still return a partial proposal. Honor the control outcome before
    // interpreting that proposal as a request-snapshot violation.
    if (policyBudgetFallback) control.requireActive();
    else extensionControl.requireActive();
    const auto checkIdentity = [&](NativeRolePlacementProposalV3& choice) {
      if (!sameStrategyIdentity(choice.strategy, expectedPlacementIdentity))
        throw std::invalid_argument("native placement returned a foreign strategy identity");
      if (!sameOfferBindingContext(choice.context, context))
        throw std::invalid_argument("native placement modified the admitted request snapshot");
      // A legacy strategy need not carry the optional encoding hint. Reattach
      // our pin only after its actual current context has passed equality.
      choice.context.preparedPlanningTemplate = context.preparedPlanningTemplate;
    };
    checkIdentity(proposal);
    if (prediction.proposal)
      checkIdentity(*prediction.proposal);
    const auto validateChoice = [&](const NativeRolePlacementProposalV3& choice) {
      if (choice.ackClosedDigest != closure.digest)
        throw std::invalid_argument("native placement returned a different ACK closure");
      if (previousFixedCore)
        validateNativeRolePlacementWithFixedCore(choice, roles, *previousFixedCore, offers, epochMs());
      else
        validateNativeRolePlacement(choice, roles, offers, epochMs());
    };
    try {
      validateChoice(proposal);
      if (prediction.proposal)
        validateChoice(*prediction.proposal);
    }
    catch (const std::invalid_argument& error) {
      if (!compareCandidates) throw;
      logRuntimeEvidence("NDNSF_DI_PLACEMENT_CANDIDATE_REJECTED requestId=" +
        control.requestId + " candidate=" + std::to_string(candidateIndex) +
        " reason=" + error.what());
      continue;
    }
    control.requireActive();
    if (compareCandidates && std::chrono::steady_clock::now() >= strategyDeadline)
      break;
    requireFreshObservation();
    logPlanPhase(control.requestId, "placement_and_role_validation", placementTiming);
    if (proposal.placementProbeIntent) {
      if (!proposal.placementProbeIntent->repoSource.empty())
        throw std::invalid_argument("strategy may not select a stored-model source");
      if ((!allowSecondProbeRound && hasTensorRound) ||
          context.placementProbeRoundCompleted)
        throw std::invalid_argument("placement strategy requested a second probe round");
      validatePlacementProbeIntent(*proposal.placementProbeIntent, context);
      probeIntents.push_back(std::move(*proposal.placementProbeIntent));
      if (!compareCandidates)
        break;
      continue;
    }
    if (!firstFeasible)
      firstFeasible = candidateIndex;
    auto cost = proposal.placementDecisionV4
      ? nativeCandidateCostFromDecision(*proposal.placementDecisionV4)
      : NativeCandidateCostObservation{};
    std::string scoreMode;
    if (cost.complete) {
      const auto mode = proposal.placementDecisionV4->find("score_mode");
      if (mode != proposal.placementDecisionV4->end() && mode->is_string())
        scoreMode = mode->get<std::string>();
    }
    if (scoreMode != "network-only" && scoreMode != "preparation-and-network" &&
        scoreMode != "request-cost" && scoreMode != "request-cost-v2")
      cost = {};
    if (compareCandidates && cost.complete) {
      scoredCandidates.push_back(NativeJson{{"index", candidateIndex},
        {"candidate_digest", candidate.candidateDigest}, {"score_mode", scoreMode},
        {"score_ms", *cost.scoreMs}});
    }
    if (prediction.proposal) {
      auto& model = *prediction.proposal;
      const auto& decision = model.placementDecisionV4.value();
      const auto modelCost = nativeCandidateCostFromDecision(decision);
      const auto mode = decision.at("score_mode").get<std::string>();
      if (!cost.complete || !modelCost.complete || (mode != "learned-cost" &&
          mode != "linear-rank") || (modelBest && modelBest->scoreMode != mode))
        throw std::invalid_argument("invalid placement model comparison");
      shadowModel = prediction.shadow;
      modelScores.push_back(NativeJson{{"index", candidateIndex},
        {"candidate_digest", candidate.candidateDigest}, {"score_mode", mode},
        {"score_ms", *modelCost.scoreMs}});
      if (!modelBest || preferCandidateCost(modelCost, modelBest->cost))
        modelBest = ValidatedPlacement{candidateIndex, candidate, roles, std::move(model),
          previousFixedCore, modelCost, mode, std::nullopt, policyBudgetFallback};
    }
    else if (cost.complete) {
      incompleteModel = true;
    }
    std::optional<double> peerRtt;
    if (proposal.placementDecisionV4) {
      const auto& decision = *proposal.placementDecisionV4;
      const auto value = decision.find("peer_rtt_max_ms");
      if (value != decision.end() && value->is_number()) {
        const auto ms = value->get<double>();
        if (std::isfinite(ms) && ms > 0) peerRtt = ms;
      }
    }
    if (collectAdvice && cost.complete &&
        ((scoreMode != "request-cost" && scoreMode != "request-cost-v2" &&
          scoreMode != "preparation-and-network") ||
         proposal.placementDecisionV4->value("truncated", true)))
      collectAdvice = false;
    const bool lowerPeerRtt = best && cost.scoreMs == best->cost.scoreMs &&
      scoreMode == best->scoreMode && peerRtt && best->peerRtt && *peerRtt < *best->peerRtt;
    if (!best || lowerPeerRtt || ((!best->cost.complete || scoreMode == best->scoreMode) &&
                                 preferCandidateCost(cost, best->cost))) {
      if (collectAdvice && best && best->cost.complete)
        alternatives.push_back(std::move(*best));
      best = ValidatedPlacement{candidateIndex, std::move(candidate), std::move(roles),
        std::move(proposal), std::move(previousFixedCore), cost, scoreMode, peerRtt,
        policyBudgetFallback};
    }
    else if (collectAdvice && cost.complete) {
      alternatives.push_back({candidateIndex, std::move(candidate), std::move(roles),
        std::move(proposal), std::move(previousFixedCore), cost, scoreMode, peerRtt,
        policyBudgetFallback});
    }
    if (!compareCandidates)
      break;
  }
  if (!probeIntents.empty() && std::chrono::steady_clock::now() < strategyDeadline) {
    const auto executionPrepareTiming = planPhaseStarted();
    control.requireActive();
    requireFreshObservation();
    NativePlannedRequest deferred;
    if (runtime.placementCalibration)
      deferred.placementDeadline = strategyDeadline;
    deferred.placementProbeIntent = combinePlacementProbeIntents(
      std::move(probeIntents), bool(runtime.placementCalibration));
    if (!context.placementObservationSnapshotDigest.empty())
      deferred.placementProbeCacheContext =
        std::make_shared<const NativeOfferBindingContext>(std::move(context));
    logPlanPhase(control.requestId, "execution_prepare", executionPrepareTiming);
    return deferred;
  }
  if (collectAdvice && best && best->cost.complete && !alternatives.empty() &&
      evaluatedCandidates == candidateCount && !runtime.advice->attempted &&
      !context.placementObservationSnapshotDigest.empty() && placementSnapshot &&
      std::chrono::steady_clock::now() < strategyDeadline) {
    const auto localWinner = best->index;
    std::vector<const NativeRolePlacementProposalV3*> choices{&best->proposal};
    for (const auto& alternative : alternatives)
      choices.push_back(&alternative.proposal);
    std::optional<NativeAdviceTable> table;
    try {
      table = makeAdviceTable(choices, costInput.inputTokens, costInput.generatedTokens);
    }
    catch (const std::exception&) {
      logRuntimeEvidence("NDNSF_DI_ADVICE_REJECTED requestId=" + control.requestId +
                         " reason=UNSUPPORTED_TABLE");
    }
    if (table) {
      using namespace std::chrono;
      auto& state = *runtime.advice;
      const auto start = steady_clock::now();
      const auto now = epochMs();
      auto expiry = std::min(placementSnapshot->expiresAtMs, context.deadlineMs);
      for (const auto& offer : offers)
        expiry = std::min(expiry, offer.observation().expiresAtMs);
      const auto remaining = std::min(runtime.noProgressMs, expiry > now ? expiry - now : 0);
      const auto until = std::min(start + milliseconds(1500),
        std::min(strategyDeadline, start + milliseconds(remaining)) - milliseconds(500));
      NativePlacementAdviceResult advice;
      if (runtime.advisor == NativePlacementAdvisorMode::Shadow) {
        state.attempted = true;
        advice.status = "SHADOW";
      }
      else if (until > steady_clock::now()) {
        const ExtensionControl budget{until, control.cancelled};
        advice = requestPlacementAdvice(table->values, state, budget);
      }
      else {
        state.attempted = true;
        advice.status = "SKIPPED";
      }
      control.requireActive();
      requireFreshObservation();
      auto permutation = NativeJson::array();
      for (const auto i : table->indices)
        permutation.push_back(i == 0 ? localWinner : alternatives.at(i - 1).index);
      if (advice.choice) {
        const auto& rows = table->values.at("choices");
        const auto row = std::find_if(rows.begin(), rows.end(), [&](const auto& item) {
          return item.at("id") == *advice.choice;
        });
        const auto index = table->indices.at(row - rows.begin());
        if (index != 0) best = std::move(alternatives.at(index - 1));
        const auto& chosen = best->proposal;
        if (epochMs() >= expiry || chosen.ackClosedDigest != closure.digest ||
            chosen.context.placementCandidateDigest != best->candidate.candidateDigest ||
            chosen.context.placementObservationSnapshotDigest !=
              context.placementObservationSnapshotDigest ||
            !sameStrategyIdentity(chosen.strategy, ports.placementIdentity))
          throw std::runtime_error("DI_NATIVE_ADVICE_BINDING_EXPIRED");
        if (best->previousFixedCore)
          validateNativeRolePlacementWithFixedCore(chosen, best->roles, *best->previousFixedCore,
                                                   offers, epochMs());
        else
          validateNativeRolePlacement(chosen, best->roles, offers, epochMs());
      }
      const auto wire = nativeCanonicalJson(table->values);
      logRuntimeEvidence("NDNSF_DI_ADVICE requestId=" + control.requestId +
        " localWinner=" + std::to_string(localWinner) + " selected=" + std::to_string(best->index) +
        " status=" + advice.status + " http=" + std::to_string(advice.http) +
        " elapsedUs=" + std::to_string(duration_cast<microseconds>(steady_clock::now()-start).count()) +
        " choice=" + advice.choice.value_or("none") + " usage=" + nativeCanonicalJson(advice.usage) +
        " version=v1 permutation=" + nativeCanonicalJson(permutation) +
        " digest=" + nativePlanningDigest(wire) + " table=" + wire);
    }
  }
  if (modelBest && best) {
    const bool adopt = !shadowModel && !incompleteModel &&
                       std::chrono::steady_clock::now() < strategyDeadline;
    logRuntimeEvidence("NDNSF_DI_PLACEMENT_MODEL requestId=" + control.requestId +
      " analytical=" + std::to_string(best->index) +
      " predicted=" + std::to_string(modelBest->index) +
      " status=" + (adopt ? "APPLIED" : incompleteModel ? "INCOMPLETE" :
                    shadowModel ? "SHADOW" : "DEADLINE"));
    if (adopt) {
      best = std::move(modelBest);
      scoredCandidates = std::move(modelScores);
    }
  }
  if (compareCandidates) {
    logRuntimeEvidence("NDNSF_DI_PLAN_CANDIDATE_COMPARISON requestId=" +
      control.requestId + " candidates=" + std::to_string(candidateCount) +
      " evaluated=" + std::to_string(evaluatedCandidates) +
      " policyDeadlineReached=" +
        (std::chrono::steady_clock::now() >= strategyDeadline ? "1" : "0") +
      " scoreAvailable=" + ((best && best->cost.complete) ? "1" : "0") +
      " firstFeasible=" + (firstFeasible ? std::to_string(*firstFeasible) : std::string("none")) +
      " comparedWinner=" + (best ? std::to_string(best->index) : std::string("none")) +
      " agree=" + ((best && firstFeasible && best->index == *firstFeasible) ? "1" : "0") +
      " scoredCandidatesJson=" + nativeCanonicalJson(scoredCandidates));
  }
  if (!best) {
    control.requireActive();
    if (std::chrono::steady_clock::now() >= strategyDeadline)
      throw std::runtime_error("DI_NATIVE_POLICY_BUDGET_EXCEEDED");
    throw std::runtime_error("DI_NATIVE_NO_FEASIBLE_CANDIDATE");
  }
  {
    const auto& candidate = best->candidate;
    const auto& roles = best->roles;
    auto& proposal = best->proposal;
    const auto candidateIndex = best->index;
    const auto& previousFixedCore = best->previousFixedCore;
    const bool sealWithinRequestBudget = compareCandidates || best->policyBudgetFallback;
    context = proposal.context;
    const auto executionPrepareTiming = planPhaseStarted();
    const auto matchesPreparedExecution = [&] {
      if (!preparedTemplate) return false;
      const auto& expected = preparedTemplate->execution(candidateIndex).roles;
      if (expected.size() != proposal.roles.size()) return false;
      for (std::size_t i = 0; i < expected.size(); ++i)
        if (expected[i] != proposal.roles[i].selectedRole) return false;
      return true;
    }();
    NativeExecutionPlan execution = matchesPreparedExecution
      ? preparedTemplate->execution(candidateIndex) : candidate.executionPlan;
    if (closure.invocationV3 && conversationTurn && conversationTurn->protectedKvReferences)
      throw NativeDiError("UNSUPPORTED_FEATURE", "planning", "dependencies",
                          "protected KV recovery is unavailable for this invocation",
                          control.requestId, control.attempt);
    execution.serviceName = runtime.contract.serviceName;
    execution.modelName = model.descriptor.modelName;
    if (!matchesPreparedExecution) {
      execution.roles.clear();
      std::map<std::string, std::vector<std::string>> selectedByStage;
      for (const auto& role : proposal.roles) {
        execution.roles.push_back(role.selectedRole);
        selectedByStage[role.role].push_back(role.selectedRole);
      }
      const auto expand = [&](const std::vector<std::string>& stages) {
        std::vector<std::string> result;
        for (const auto& stage : stages) {
          const auto& selected = selectedByStage.at(stage);
          result.insert(result.end(), selected.begin(), selected.end());
        }
        return result;
      };
      for (auto& dependency : execution.dependencies) {
        dependency.producers = expand(dependency.producers);
        dependency.consumers = expand(dependency.consumers);
      }
    }
    auto generationContract = options.generation;
    if (generationContract) {
      if (selectedProvidersSupportCapability(proposal, offers,
                                              NATIVE_SHARED_TP_PARTIAL_CAPABILITY_V1)) {
        if (selectedProvidersSupportCapability(proposal, offers,
                                               NATIVE_RECEIVING_STAGE_SUM_CAPABILITY_V1)) {
          if (auto receivingSum = makeReceivingStageReduction(execution, candidate.resultEgressRole))
            execution = std::move(*receivingSum);
        }
        detail::coalesceSharedTensorPartials(execution);
      }
      std::set<std::string> sources(execution.roles.begin(), execution.roles.end());
      std::set<std::string> terminals = sources;
      for (const auto& edge : execution.dependencies) {
        if (edge.operationKind == "TOKEN_FEEDBACK")
          throw std::invalid_argument("candidate cannot supply requester-owned generation feedback");
        for (const auto& role : edge.consumers) sources.erase(role);
        for (const auto& role : edge.producers) terminals.erase(role);
      }
      // A tensor-parallel plan is not a pipeline: every rank produces partials
      // for the other, so neither set is non-empty. C6 requires feedback to be
      // generated per receiving unit instead, with the terminal owner taken from
      // the sealed projection. Refusing that plan here would mean tensor
      // parallelism cannot generate at all, which is the case this records.
      auto& generation = *generationContract;
      if (ggufGeneration) {
        auto state = deepseek::deepSeekV41PreparedStateContract(candidate, proposal.roles);
        generation.stateInputNames = std::move(state.stateInputNames);
        generation.stateOutputNames = std::move(state.stateOutputNames);
        generation.stateSuccessorMap = std::move(state.stateSuccessorMap);
      }
      const bool stepPlanV2 = execution.stepPlanVersion == NATIVE_STEP_PLAN_VERSION_V2;
      const bool tensorParallel = !stepPlanV2 && execution.tensorDegree > 1;
      NativeGenerationFeedbackTopology stepFeedback;
      if (stepPlanV2 || tensorParallel) {
        stepFeedback = projectedGenerationFeedback(execution, candidate.resultEgressRole,
                                                   proposal.roles, generation.tokenInputName);
      }
      else if (sources.size() != 1 || terminals.size() != 1) {
        throw std::invalid_argument("generation requires one pipeline source and terminal");
      }
      if (generation.tokenInputName.empty() || generation.stateInputNames.empty() ||
          generation.stateInputNames.size() != generation.stateOutputNames.size() ||
          std::set<std::string>(generation.stateInputNames.begin(), generation.stateInputNames.end()).size() != generation.stateInputNames.size() ||
          std::set<std::string>(generation.stateOutputNames.begin(), generation.stateOutputNames.end()).size() != generation.stateOutputNames.size())
        throw std::invalid_argument("generation state input/output contract is incomplete");
      std::set<std::string> observedStateInputs;
      std::set<std::string> observedStateOutputs;
      for (const auto& role : proposal.roles) {
        const auto includes = [](const auto& tensors, const std::string& name) {
          return std::any_of(tensors.begin(), tensors.end(), [&](const auto& tensor) { return tensor.name == name; });
        };
        // V2 uses declared token ports, including any downstream unit that actually
        // needs tokens. Legacy TP delivers to every rank; legacy PP has one source.
        const bool consumesToken = stepPlanV2
          ? std::find(stepFeedback.consumerRoles.begin(), stepFeedback.consumerRoles.end(),
                      role.selectedRole) != stepFeedback.consumerRoles.end()
          : tensorParallel || role.selectedRole == *sources.begin();
        if (consumesToken && !includes(role.expectedInputs, generation.tokenInputName))
          throw std::invalid_argument("generation source omits the token input");
        std::size_t localStateCount = 0;
        for (std::size_t index = 0; index < generation.stateInputNames.size(); ++index) {
          const auto hasInput = includes(role.expectedInputs, generation.stateInputNames[index]);
          const auto hasOutput = includes(role.expectedOutputs, generation.stateOutputNames[index]);
          if (hasInput != hasOutput)
            throw std::invalid_argument("generation role has an incomplete state pair");
          if (hasInput) {
            ++localStateCount;
            observedStateInputs.insert(generation.stateInputNames[index]);
            observedStateOutputs.insert(generation.stateOutputNames[index]);
          }
        }
        if (localStateCount == 0 &&
            (role.selectedRole == stepFeedback.producerRole ||
             !nativeCanonicalOnnxUsesRemoteGenerationLineage(execution, role)))
          throw std::invalid_argument("generation role omits all sealed state pairs");
      }
      if (observedStateInputs.size() != generation.stateInputNames.size() ||
          observedStateOutputs.size() != generation.stateOutputNames.size()) {
        throw std::invalid_argument("generation state contract has an unbound role state");
      }
      if (candidate.model.adapterId == "deepseek-v41") {
        // C5: the request may not reorder, rename or re-pair the prepared state.
        // Two same-dtype/same-shape successor pairs swapped here would otherwise
        // silently bind the wrong next-epoch tensor.
        try {
          deepseek::validateDeepSeekV41RequestStateContract(
            deepseek::deepSeekV41PreparedStateContract(candidate, proposal.roles), generation);
        }
        catch (const std::invalid_argument& error) {
          throw std::invalid_argument(std::string("deepseek generation state contract: ") +
                                      error.what());
        }
      }
      // C6: one feedback edge per receiving unit, each bound to its own consumer
      // and its own operation index. Reusing the owner's bundle for the peer would
      // hand it a name and lineage that belong to another rank, so each edge is
      // built separately even though the token value is the same.
      if (!stepPlanV2 && !tensorParallel)
        stepFeedback = {*terminals.begin(), {*sources.begin()}};
      bindNativeGenerationFeedback(execution, stepFeedback,
        generation.tokenInputName, control.requestId, control.attempt, proposal.providerByRole);
    }
    if (closure.invocationV3 && !execution.dependencies.empty()) {
      for (auto& edge : execution.dependencies) {
        // Source and pipeline adapters declare the cut before invocation
        // negotiation. Seal their transport with the projected endpoints.
        if (edge.operationKind == "ACTIVATION" || edge.operationKind == "PIPELINE")
          edge.useNdnsfDataV1 = true;
        if (!edge.useNdnsfDataV1)
          throw NativeDiError("UNSUPPORTED_FEATURE", "planning", "dependencies",
                              "v3 requires named tensor dependencies", control.requestId,
                              control.attempt);
      }
      if (!context.requireTensorRecipient)
        throw std::invalid_argument("v3 dependency lacks recipient admission");
    }
    if (sealWithinRequestBudget) control.requireActive();
    else extensionControl.requireActive();
    requireFreshObservation();
    NativePlanSealingInputs sealing;
    logPlanPhase(control.requestId, "execution_prepare", executionPrepareTiming);
    phaseStarted = planPhaseStarted();
    publicationStarted = true;
    sealing.artifacts = preparation.ensureArtifacts(model, candidate, proposal, control);
    if (!runtime.residencyManifestDigest.empty() &&
        sealing.artifacts.manifestDigest != runtime.residencyManifestDigest)
      throw std::runtime_error("DI_NATIVE_RESIDENCY_PUBLICATION_MISMATCH");
    logPlanPhase(control.requestId, "artifact_binding", phaseStarted);
    const auto sealingInputTiming = planPhaseStarted();
    sealing.requesterIdentity = runtime.requesterIdentity;
    sealing.protectionEpoch = runtime.protectionEpoch;
    // Observation expiry bounds the placement decision. Once that decision is
    // sealed while the snapshot is fresh, the selected request keeps the
    // original wire deadline for its execution and dataflow leases.
    sealing.expiresAtMs = context.deadlineMs;
    sealing.requestContractDigest = encoded.requestContractDigest;
    sealing.automaticShapeSeed = encoded.automaticShapeSeed;
    sealing.placementObservationSnapshotDigest =
      context.placementObservationSnapshotDigest;
    if (generationContract) {
      sealing.generationContract = std::move(*generationContract);
      sealing.generationContract.streamingOperationStride = execution.streamingOperationStride;
    }
    // The sealer consumes this isolated vector synchronously; it never stores
    // the borrowed pointer in the returned core or its immutable cache.
    sealing.borrowedPreparedRoles = &roles;
    sealing.previousFixedCore = previousFixedCore;
    if (sealWithinRequestBudget) control.requireActive();
    else extensionControl.requireActive();
    requireFreshObservation();
    logPlanPhase(control.requestId, "sealing_input_prepare", sealingInputTiming);
    phaseStarted = planPhaseStarted();
    auto core = NativePlanSealer::sealCore(model, candidate, proposal, execution, offers, closure.digest, sealing);
    // Stored-model keys use the selected offer's authenticated RSA recipient.
    // The older owner-recovery path has no such stored-publication binding.
    const bool hasStoredModelObjects = core.artifacts.modelObjectKeyIndex &&
      core.artifacts.modelObjectKeyIndex->storedPublication.has_value();
    if (closure.invocationV3 && (core.artifacts.ownerRecoverableObjects ||
        (hasStoredModelObjects && (!context.storedAcquisition || !context.requireTensorRecipient))))
      throw NativeDiError("UNSUPPORTED_FEATURE", "planning", "model-keys",
                          "model key distribution requires recipient key admission",
                          control.requestId, control.attempt);
    if (runtime.fixedRoleAssignments) {
      const auto& previous = sealing.previousFixedCore;
      core = NativePlanSealer::shareFixedCore(std::move(core), previous);
      runtime.fixedRoleAssignments->rememberPlacementCore(runtime.requesterIdentity, runtime.contract.serviceName,
        core.fixedCoreOwner, control.workStatistics);
      logRuntimeEvidence("NDNSF_DI_FIXED_CORE_OWNER requestId=" + control.requestId +
        " reused=" + (previous == core.fixedCoreOwner ? "1" : "0") +
        " sealed_from_cache=" + (core.reusedFixedCore ? "1" : "0"));
    }
    requireFreshObservation();
    logPlanPhase(control.requestId, "plan_seal_core", phaseStarted);
    const auto evidenceRenderTiming = planPhaseStarted();
    // Only an accepted sealed decision is final evidence. Discarded attempts
    // must not be mistaken for the baseline pass's committed placement.
    logPlacementObservationSnapshot(control.requestId,
      context.placementObservationSnapshot,
      context.placementObservationSnapshotDigest, epochMs(),
      snapshotUnavailableReason);
    if (proposal.placementDecisionV4) {
      logRuntimeEvidence(
        "NDNSF_DI_NATIVE_PLACEMENT_DECISION requestId=" + control.requestId +
        " strategy=" + proposal.strategy.name +
        " decisionJson=" + nativeCanonicalJson(*proposal.placementDecisionV4));
    }
    else {
      // Fixed and other non-V4 strategies seal their identity into the plan core
      // digest; record which strategy and role map was accepted as evidence.
      logRuntimeEvidence(
        "NDNSF_DI_NATIVE_PLACEMENT_SELECTED requestId=" + control.requestId +
        " strategy=" + proposal.strategy.name +
        " version=" + proposal.strategy.version +
        " state=" + proposal.strategy.configurationDigest +
        " providerByRoleJson=" + nativeCanonicalJson(proposal.providerByRole));
    }
    logPlanPhase(control.requestId, "placement_evidence_render", evidenceRenderTiming);
    std::optional<NativeGrantLeaseScope> grantLeaseScope;
    std::optional<NativeGrantLease> grantLease;
    bool reusedGrantLease = false;
    if (conversationTurn) {
      const auto previous = conversationTurn->grantLease ? &*conversationTurn->grantLease : nullptr;
      const bool scopeReused = previous && previous->fixedContext && previous->fixedContext->matches(
        core, *conversationTurn, runtime.security, previous->scope);
      auto wanted = scopeReused ? previous->fixedContext->scope()
        : makeGrantLeaseScope(core, *conversationTurn, runtime.security);
      logRuntimeEvidence("NDNSF_DI_GRANT_SCOPE requestId=" + control.requestId +
        " reused=" + (scopeReused ? "1" : "0"));
      if (wanted.expiresAtMs <= sealing.expiresAtMs)
        throw std::runtime_error("DI_NATIVE_CONVERSATION_RETENTION_SHORTER_THAN_REQUEST");
      if (conversationTurn->grantLease && grantLeaseCovers(
            *conversationTurn->grantLease, wanted, core.expiresAtMs, core)) {
        grantLease = *conversationTurn->grantLease;
        if (!scopeReused)
          grantLease->fixedContext = std::make_shared<const NativeGrantLeaseFixedContext>(core, wanted);
        grantLeaseScope = grantLease->scope;
        reusedGrantLease = true;
      }
      else {
        grantLeaseScope = std::move(wanted);
        grantLease.emplace();
        grantLease->scope = *grantLeaseScope;
        grantLease->fixedContext = scopeReused ? previous->fixedContext
          : std::make_shared<const NativeGrantLeaseFixedContext>(core, *grantLeaseScope);
      }
    }
    std::vector<NativeGrantBinding> grants;
    NativeGrantControl grantControl{std::chrono::system_clock::time_point(
      std::chrono::milliseconds(core.expiresAtMs)), cancelled, control.workStatistics};
    if (control.workStatistics) {
      control.workStatistics->addCount("grant.leaseHitRoles",
                                       reusedGrantLease ? execution.roles.size() : 0);
      control.workStatistics->addCount("grant.leaseMissRoles",
                                       reusedGrantLease ? 0 : execution.roles.size());
    }
    phaseStarted = planPhaseStarted();
    if (reusedGrantLease) {
      grants = grantLease->grants;
      logPlanPhase(control.requestId, "grant_lease_hit", phaseStarted);
    }
    else {
      // Grant acquisition is independently bound to each selected role. Start
      // all role-local authority/publication operations together, but collect
      // them in execution order so the sealed plan and every downstream
      // digest remain deterministic.
      std::vector<std::future<NativeGrantBinding>> grantFutures;
      grantFutures.reserve(execution.roles.size());
      for (const auto& role : execution.roles) {
        control.requireActive();
        const auto offer = std::find_if(offers.begin(), offers.end(), [&](const auto& value) {
          return value.observation().provider == core.assignment.providerByRole.at(role);
        });
        if (offer == offers.end()) {
          throw std::invalid_argument("selected role Provider is outside the admitted offers");
        }
        const auto grantsClient = runtime.grants;
        const auto selectedOffer = *offer;
        const auto security = runtime.security;
        const auto selectedRole = role;
        const auto leaseScope = grantLeaseScope;
        grantFutures.emplace_back(std::async(std::launch::async,
          [grantsClient, &core, selectedOffer, security, grantControl, selectedRole, leaseScope] {
            if (leaseScope)
              return grantsClient->acquire(core, selectedOffer, security, grantControl,
                                           selectedRole, *leaseScope);
            return grantsClient->acquire(core, selectedOffer, security, grantControl,
                                         selectedRole);
          }));
      }
      grants.resize(grantFutures.size());
      std::exception_ptr firstGrantError;
      for (std::size_t index = 0; index < grantFutures.size(); ++index) {
        try {
      NativeWorkScope grantWait(control.workStatistics, "request-grant-join",
                                NativeWorkKind::WAIT);
          grants[index] = grantFutures[index].get();
      grantWait.finish();
        }
        catch (...) {
          if (!firstGrantError)
            firstGrantError = std::current_exception();
        }
      }
      if (firstGrantError) std::rethrow_exception(firstGrantError);
      if (grantLease) grantLease->grants = grants;
    }
    control.requireActive();
    logPlanPhase(control.requestId,
                 reusedGrantLease ? "grant_lease_reuse" : "grant_acquire",
                 phaseStarted);
    NativePlannedRequest result;
    phaseStarted = planPhaseStarted();
    const auto ownedSealed = NativePlanSealer::finalizeSecurityOwned(
      core, grants, runtime.security, grantLeaseScope);
    // Only current values are copied; fixed roles stay pinned in their owner.
    // This public context does not carry the owned sealed-plan proof.
    result.sealed = ownedSealed.invocationContext();
    logPlanPhase(control.requestId, "security_finalize", phaseStarted);
    NativeProjectionContext projection{epochMs(), runtime.noProgressMs, runtime.maxSegments};
    projection.publicRequestId = control.publicRequestId;
    projection.logicalInputDigest = encoded.logicalInputDigest;
    projection.inputLayoutDigest = runtime.inputLayoutDigest;
    projection.inlineFirstSegment = true;
    if (grantLease) projection.layoutOwner = &grantLease->projectionLayout;
    projection.tensorSegmentBytesByProvider = std::move(authenticatedTransportByProvider);
    projection.segmentManifestDependencyId = runtime.segmentManifestDependencyId;
    projection.requireTensorSegmentManifests = options.requireTensorSegmentManifests;
    projection.manifestSegmentBytesByProvider = std::move(authenticatedManifestByProvider);
    if (context.placementObservationSnapshot.is_object() &&
        context.placementObservationSnapshot.contains("provider_offers")) {
      for (const auto& offer : context.placementObservationSnapshot.at("provider_offers")) {
        if (offer.contains("tensor_segment_payload_bytes") &&
            offer.at("tensor_segment_payload_bytes").is_number_unsigned()) {
          const auto bytes = offer.at("tensor_segment_payload_bytes").get<std::uint64_t>();
          if (bytes != 0 && bytes <= ndn::MAX_NDN_PACKET_SIZE)
            projection.tensorSegmentBytesByProvider.emplace(
              offer.at("provider").get<std::string>(), bytes);
        }
      }
    }
    if (!requestTransferProfile.is_null()) {
      for (std::size_t index = 0; index < execution.dependencies.size(); ++index) {
        const auto& dependency = execution.dependencies[index];
        const auto bytes = estimateRequestTransferBytes(
          requestTransferProfile, model.canonicalSourceDigest,
          encoded.logicalInputDigest, dependency, proposal.roles, true, core.candidateDigest);
        if (!bytes) continue;
        const auto& row = *requestTransferRow(requestTransferProfile, dependency,
                                              core.candidateDigest);
        std::vector<std::string> names;
        for (const auto& tensor : row.at("tensors"))
          names.push_back(tensor.at("name").get<std::string>());
        std::sort(names.begin(), names.end());
        projection.tensorPrefetchByDependency.emplace(index,
          NativeTensorPrefetchEstimate{*bytes, std::move(names)});
      }
    }
    std::map<std::string, NativeRoleProjectionInputs> projections;
    const bool restoring = conversationTurn && conversationTurn->protectedKvReferences;
    const bool finalGeneration = !stateless && options.generation->mode == "TOKEN_FINAL";
    projection.compactGenerationEndpoints = finalGeneration || runtime.fixedRoleSourcePublisher;
    if (!stateless && projection.compactGenerationEndpoints && !restoring) {
      projection.prefillTokenCount = prefillTokenCount(encoded, options.generation->tokenInputName);
    }
    projection.workStatistics = control.workStatistics;
    NativeWorkScope projectionWork(control.workStatistics, "projection-build", NativeWorkKind::LOCAL);
    phaseStarted = planPhaseStarted();
    std::unique_ptr<NativeGroupKeyAdmission> recipientKeys;
    if (!execution.dependencies.empty() || restoring || core.artifacts.ownerRecoverableObjects ||
        hasStoredModelObjects) {
      std::vector<ndn_service_framework::AckSelectionCandidate> selectedAcks;
      for (const auto& ack : closure.candidates)
        if (core.offerDigestByProvider.count(ack.providerName.toUri())) selectedAcks.push_back(ack);
      // A manifest-authenticated (training) capability is sealed by the
      // requester's own ECDSA certificate. Ordinary inference keeps the
      // request-scoped default authenticator and passes no sealer.
      recipientKeys = std::make_unique<NativeGroupKeyAdmission>(admission, selectedAcks,
        context, epochMs(), runtime.trainingSealerCertificateName,
        runtime.trainingSealerKeyChain);
    }
    if (execution.dependencies.empty())
      projections = NativePlanProjectionBuilder::build(ownedSealed, candidate, offers, projection);
    else
      projections = NativeGroupProjectionBuilder::build(ownedSealed, candidate, *recipientKeys, projection);
    projectionWork.finish();
    // Cost each unique remote publication at its actual Producer, including
    // all roles colocated there. Validate before building any Selection.
    std::map<std::string, std::uint64_t> retainedByProvider;
    if (finalGeneration) {
      for (const auto& [role, inputs] : projections) {
        if (!inputs.retainedPacketBytes) continue;
        const auto& provider = core.assignment.providerByRole.at(role);
        auto& bytes = retainedByProvider[provider];
        const auto budget = recipientKeys->offer(provider).observation().tensorRetentionBytes;
        if (bytes > budget || inputs.retainedPacketBytes > budget - bytes)
          throw std::invalid_argument("DI_SELECTION_RETENTION_CAPACITY");
        bytes += inputs.retainedPacketBytes;
      }
    }
    if (control.workStatistics) {
      for (const auto& item : projections) {
        control.workStatistics->addCount("projection.publishEndpointSlots",
                                         item.second.dataflow.mayPublish.size());
        control.workStatistics->addCount("projection.fetchEndpointSlots",
                                         item.second.dataflow.mustFetch.size());
        control.workStatistics->addCount("projection.capabilityHexEncodedBytes",
                                         item.second.groupCapabilityV1.size());
      }
    }
    logPlanPhase(control.requestId, "projection_build", phaseStarted);
    result.grantLease = grantLease;
    if (conversationTurn) {
      NativeWorkScope bindingWork(control.workStatistics, "conversation-projection-bind",
                                  NativeWorkKind::LOCAL);
      phaseStarted = planPhaseStarted();
      bindConversationProjections(projections, result.sealed, *conversationTurn,
        encoded.requestContractDigest, runtime.contract.serviceName,
        core.assignment.providerByRole);
      logPlanPhase(control.requestId, "conversation_projection_binding", phaseStarted);
    }
    if (restoring) {
      if (!runtime.kvOwnerKeys || !runtime.kvOwnerKeys->wrap || !recipientKeys)
        throw std::invalid_argument("conversation recovery Owner key port unavailable");
      const auto expected = std::make_shared<const NativeJson>(*conversationTurn->protectedKvReferences);
      result.recoveryParent = expected;
      const auto current = [weakOwner = runtime.conversationOwner, expected, control,
                            conversation = conversationTurn->parent.conversationId,
                            checkpoint = conversationTurn->parent.parentCheckpointDigest] {
        control.requireActive();
        const auto owner = weakOwner.lock();
        const auto head = owner ? owner->find(conversation) : std::nullopt;
        if (!head || head->checkpoint.checkpointDigest != checkpoint ||
            !head->protectedKvReferences || *head->protectedKvReferences != *expected)
          throw std::runtime_error("conversation recovery current parent changed");
      };
      current();
      for (auto& item : projections) {
        current();
        const auto& provider = core.assignment.providerByRole.at(item.first);
        const auto grant = std::find_if(result.sealed.grants.begin(), result.sealed.grants.end(),
          [&](const auto& value) { return value.provider == provider && value.role == item.first; });
        if (grant == result.sealed.grants.end())
          throw std::invalid_argument("conversation recovery role grant missing");
        const auto saved = nativeReadSavedKvRole(expected->at(item.first));
        const auto& key = recipientKeys->recipient(provider);
        const auto projected = NativePlanSealer::projectInvocation(
          ownedSealed, provider, item.second);
        const auto expires = std::min({wireDeadlineMs, core.expiresAtMs,
          conversationTurn->parent.retentionDeadlineMs, grant->expiresAtMs,
          recipientKeys->offer(provider).observation().expiresAtMs});
        auto binding = nativeKvRestoreRecipientBinding(projected,
          ndn::Name(runtime.requesterIdentity), ndn::Name(runtime.contract.serviceName),
          key.certificateName, key.publicKeyDigest, expires, epochMs());
        // The authorized packet root joins the capsule's AAD whenever the record carries one, so a capsule cannot be
        // rebound to a different packet set that shares the underlying checkpoint bytes.
        if (saved.rootName.size() >= 4 &&
            saved.rootName[-1] == ndn::name::Component("MANIFEST") &&
            saved.rootName[-3] == ndn::name::Component("rep"))
          binding.packetRoot = saved.rootName;
        const auto capsule = runtime.kvOwnerKeys->wrap(saved.protection,
          ndn::Buffer(key.publicKey.begin(), key.publicKey.end()), binding, control.deadline, current);
        current();
        item.second.protectedKvRestore = nativeKvRestoreToJson(saved, capsule, binding);
        (void)nativeReadKvRestore(*item.second.protectedKvRestore, projected,
          ndn::Name(runtime.requesterIdentity), ndn::Name(runtime.contract.serviceName), epochMs());
        result.recoveryExpectations.emplace(item.first, NativeConversationRecoveryExpectationV1{
          NativePlanSealer::projectInvocation(ownedSealed, provider, item.second),
          recipientKeys->offer(provider).observation().bootEpoch});
      }
    }
    phaseStarted = planPhaseStarted();
    auto& plan = result.corePlan;
    plan.ackCollectionTimeMs = static_cast<int>(options.ackTimeoutMs);
    plan.timeoutMs = static_cast<int>(options.timeoutMs);
    std::vector<ndn_service_framework::SelectedParticipant> selected;
    std::map<std::string, std::vector<std::uint8_t>> roleWires;
    NativeWorkScope selectionWork(control.workStatistics, "selection-build",
                                  NativeWorkKind::LOCAL);
    if (!runtime.fixedRoleSourcePublisher) {
      if (core.artifacts.ownerRecoverableObjects || hasStoredModelObjects)
        throw std::invalid_argument("protected model objects require the fixed role source path");
      roleWires = NativePlanSealer::projectAndEncodeAll(ownedSealed, projections);
    }
    else {
      if (!runtime.fixedRoleAssignments)
        throw std::invalid_argument("fixed role publisher requires its runtime cache");
      for (const auto& role : execution.roles) {
        control.requireActive();
        const auto& provider = core.assignment.providerByRole.at(role);
        auto fixed = runtime.fixedRoleAssignments->findMatching(
          runtime.requesterIdentity, runtime.contract.serviceName, provider,
          core.roleContracts().at(role), control.workStatistics);
        auto invocation = NativePlanSealer::projectInvocation(
          ownedSealed, provider, projections.at(role), fixed.get());
        if (fixed && !fixed->matchesExecutionTemplate(invocation)) fixed.reset();
        const bool hit = bool(fixed);
        if (!fixed) {
          fixed = runtime.fixedRoleAssignments->remember(runtime.requesterIdentity,
            runtime.contract.serviceName, nativeFixedRoleAssignmentV1FromProjection(invocation),
            control.workStatistics);
          invocation.fixedRoleOwner = fixed->roleOwner();
          invocation.fixedExecutionTemplateOwner = fixed->executionTemplate();
          invocation.selectedRole = {};
          invocation.assembly = {};
        }
        if (core.artifacts.ownerRecoverableObjects || hasStoredModelObjects) {
          if (core.artifacts.ownerRecoverableObjects && hasStoredModelObjects)
            throw std::invalid_argument("stored and Owner model-object key sources cannot be mixed");
          if (!runtime.modelObjectKeyPublisher || !recipientKeys)
            throw std::invalid_argument("protected model objects require their current recipient key port");
          const auto grant = std::find_if(result.sealed.grants.begin(), result.sealed.grants.end(),
            [&](const auto& value) { return value.provider == provider && value.role == role; });
          if (grant == result.sealed.grants.end())
            throw std::invalid_argument("protected model object role grant is missing");
          const auto& recipient = recipientKeys->recipient(provider);
          const auto& offered = recipientKeys->offer(provider).observation();
          const auto expires = std::min({wireDeadlineMs, core.expiresAtMs,
                                         grant->expiresAtMs, offered.expiresAtMs});
          invocation.modelKeyPath = nativeModelPathFacts(model.descriptor,
            invocation.plan.modelFamily, invocation.selectedRoleContract().quantization);
          const auto table = runtime.modelObjectKeyPublisher(core.artifacts, invocation, *fixed,
            recipient, offered.bootEpoch, expires, control);
          if (!table.success || !table.servingLease)
            throw std::invalid_argument("protected model object key publication failed");
          invocation.modelObjectKeys = NativeJson{
            {"schema", hasStoredModelObjects
              ? "ndnsf-di-stored-model-object-keys-reference-v1"
              : "ndnsf-di-model-object-keys-reference-v1"},
            {"dataName", table.encryptedDataName.toUri(ndn::name::UriFormat::CANONICAL)},
            {"plaintextDigest", table.contentDigest}, {"plaintextBytes", table.plaintextSize},
            {"context", nativeModelObjectKeyContext(invocation, ndn::Name(runtime.requesterIdentity),
              ndn::Name(runtime.contract.serviceName), offered.bootEpoch, recipient.certificateName,
              recipient.publicKeyDigest, expires, epochMs())}};
          result.modelObjectKeyTables.push_back(table);
        }
        auto source = runtime.fixedRoleAssignments->source(
          runtime.requesterIdentity, runtime.contract.serviceName, *fixed, control.workStatistics);
        if (control.workStatistics) {
          control.workStatistics->addCount(hit ? "fixedRole.cacheHits" : "fixedRole.cacheMisses", 1);
          control.workStatistics->addCount(source ? "fixedSource.cacheHits" : "fixedSource.cacheMisses", 1);
        }
        if (!source) {
          NativeWorkScope publicationWork(control.workStatistics, "fixed-source-publication",
                                          NativeWorkKind::UNCLASSIFIED);
          auto published = runtime.fixedRoleSourcePublisher(invocation, *fixed, control);
          publicationWork.finish();
          control.requireActive();
          source = runtime.fixedRoleAssignments->rememberSource(runtime.requesterIdentity,
            runtime.contract.serviceName, *fixed, std::move(published), control.workStatistics);
        }
        NativeWorkScope encodingWork(control.workStatistics, "selection-codec-encode",
                                     NativeWorkKind::LOCAL);
        const auto wire = invocation.dataflow.endpointRange ?
          nativeSelectionInvocationV3ToJson(invocation, *fixed, source.get()) :
          nativeSelectionInvocationV2ToJson(invocation, *fixed, source.get());
        encodingWork.finish();
        if (wire.size() > (4U << 20))
          throw std::invalid_argument("invocation exceeds external assignment wire limit");
        roleWires.emplace(role, std::vector<std::uint8_t>(wire.begin(), wire.end()));
        result.fixedRoleSources.push_back(source);
        result.fixedAssignments.push_back(fixed);
        NativeWorkScope evidenceWork(control.workStatistics, "runtime-evidence",
                                     NativeWorkKind::UNCLASSIFIED);
        logRuntimeEvidence("NDNSF_DI_FIXED_ROLE_USER requestId=" + control.requestId +
          " role=" + role + " cacheHit=" + (hit ? "1" : "0") + " digest=" + fixed->digest());
      }
    }
    for (const auto& role : execution.roles) {
      const auto& provider = core.assignment.providerByRole.at(role);
      const auto ack = std::find_if(closure.candidates.begin(), closure.candidates.end(), [&](const auto& value) {
        return value.providerName.toUri() == provider;
      });
      if (ack == closure.candidates.end()) throw std::invalid_argument("selected provider is outside ACK closure");
      ndn_service_framework::CollaborationRoleSpec spec;
      spec.role = role; spec.service = ndn::Name(runtime.contract.serviceName);
      spec.requiredArtifact = ndn::Name(core.artifacts.artifactNameByRole.at(role));
      spec.assignmentPayload.swap(roleWires.at(role));
      if (control.workStatistics) {
        control.workStatistics->addCount("selection.assignmentPlaintextBytes",
                                         spec.assignmentPayload.size());
        control.workStatistics->addCount("selection.assignmentObjects", 1);
      }
      spec.terminalResponseOwner = projections.at(role).dataflow.terminalResponseOwner;
      if (spec.terminalResponseOwner) result.terminalProvider = provider;
      ndn_service_framework::SelectedParticipant participant;
      participant.role = role; participant.service = spec.service; participant.provider = ndn::Name(provider);
      participant.assignedArtifact = spec.requiredArtifact; participant.assignmentPayload = spec.assignmentPayload;
      participant.ack = *ack;
      participant.artifactDataName = core.artifacts.artifactPrefetchRequired
        ? ndn::Name(core.artifacts.sourceByRole.at(role)) : ndn::Name();
      plan.roles.push_back(std::move(spec));
      selected.push_back(std::move(participant));
    }
    selectionWork.finish();
    logPlanPhase(control.requestId, "selection_roles_build", phaseStarted);
    phaseStarted = planPhaseStarted();
    std::map<std::string, std::set<std::string>> scopes;
    for (const auto& edge : execution.dependencies) {
      plan.dependencies.push_back({edge.producers, edge.consumers, edge.keyScope, ndn::Name(edge.topicPrefix), true});
      scopes[edge.keyScope].insert(edge.producers.begin(), edge.producers.end());
      scopes[edge.keyScope].insert(edge.consumers.begin(), edge.consumers.end());
    }
    for (const auto& scope : scopes)
      plan.keyScopes.push_back({scope.first, std::vector<std::string>(scope.second.begin(), scope.second.end())});
    const auto exactRetentionSupported = [&](const auto& role) {
      const auto& provider = core.assignment.providerByRole.at(role);
      return std::any_of(offers.begin(), offers.end(), [&](const auto& offer) {
        const auto& observed = offer.observation();
        return observed.provider == provider &&
          observed.offerDigest == core.offerDigestByProvider.at(provider) &&
          (!finalGeneration || observed.tensorRetentionBytes != 0) &&
          std::find(observed.capabilities.begin(), observed.capabilities.end(),
                    detail::NATIVE_EXACT_RETENTION_SCOPE) != observed.capabilities.end();
      });
    };
    if (scopes.count(detail::NATIVE_EXACT_RETENTION_SCOPE))
      throw std::invalid_argument("execution dataflow uses reserved exact retention scope");
    const bool statelessExact = stateless &&
      execution.stepPlanVersion == NATIVE_STEP_PLAN_VERSION_V2 &&
      std::any_of(execution.dependencies.begin(), execution.dependencies.end(),
                  [](const auto& edge) { return edge.useNdnsfDataV1; });
    const bool settleExactRetention = !conversationTurn && !options.stream &&
      execution.roles.size() >= 2 && (statelessExact || !retainedByProvider.empty()) &&
      std::all_of(execution.roles.begin(), execution.roles.end(), exactRetentionSupported);
    if (!retainedByProvider.empty() && !settleExactRetention)
      throw std::invalid_argument("DI_SELECTION_RETENTION_CAPABILITY");
    if (settleExactRetention)
      plan.keyScopes.push_back({detail::NATIVE_EXACT_RETENTION_SCOPE, execution.roles});
    const bool generation = options.generation && options.generation->enabled;
    if (!conversationTurn && (options.enableRemoteCancellation || settleExactRetention ||
                              !stateless || generation ||
                              execution.stepPlanVersion == NATIVE_STEP_PLAN_VERSION_V2)) {
      if (scopes.count(detail::NATIVE_CANCELLATION_SCOPE))
        throw std::invalid_argument("execution dataflow uses reserved cancellation scope");
      plan.keyScopes.push_back({detail::NATIVE_CANCELLATION_SCOPE, execution.roles});
    }
    if (conversationTurn) {
      plan.keyScopes.push_back({"ndnsf-di-conversation-state-v1", execution.roles});
    }
    for (const auto& offer : offers) {
      const auto& row = offer.observation();
      if (core.offerDigestByProvider.count(row.provider) &&
          core.offerDigestByProvider.at(row.provider) == row.offerDigest &&
          std::find(row.capabilities.begin(), row.capabilities.end(),
                    NATIVE_EXECUTION_LEASE_CAPABILITY) != row.capabilities.end()) {
        result.executionLeaseBootByProvider.emplace(row.provider, row.bootEpoch);
        result.onnxCpuThreadsByProvider.emplace(row.provider, row.onnxCpuThreads);
      }
    }
    if (runtime.probeRefresh == NativeRequestRuntime::ProbeRefresh::PairedShort &&
        context.placementObservationSnapshot.contains("repo_path_observations") &&
        proposal.placementDecisionV4 && proposal.placementDecisionV4->contains("role_costs")) {
      const auto& costs = proposal.placementDecisionV4->at("role_costs");
      for (const auto& entry : context.placementObservationSnapshot.at("repo_path_observations")) {
        const auto& row = entry.at("row");
        if (row.at("kind") != "ACTIVE_PROBE_RTT")
          continue;
        const auto observer = row.at("src_peer").get<std::string>();
        const auto boot = result.executionLeaseBootByProvider.find(observer);
        if (boot == result.executionLeaseBootByProvider.end() || boot->second != row.at("src_boot_epoch"))
          continue;
        if (std::any_of(costs.begin(), costs.end(), [&](const NativeJson& role) {
              return role.contains("provider") && role.at("provider") == observer &&
                     role.contains("missing_verified_bytes") &&
                     role.at("missing_verified_bytes").is_number_unsigned() &&
                     role.at("missing_verified_bytes").get<std::uint64_t>() > 0;
            })) {
          result.repoRefresh.push_back({observer, row.at("dst_peer").get<std::string>(),
                                       row.at("dst_boot_epoch").get<std::string>()});
        }
      }
    }
    if (dynamicCandidates && !conversationTurn) {
      result.adaptiveLayout = std::make_shared<const NativePreparedPlanningCandidate>(
        NativePreparedPlanningCandidate{candidate,
          std::move(dynamicRolesByCandidate.at(candidate.candidateDigest))});
    }
    if (sampled && !runtime.sampling->controlAction()) {
      const auto rounds = placementProbeRound ? placementProbeRound->roundCount : 0;
      NativeJson paths;
      auto follow = sampledDependencyProbes(core.executionPlan, core.assignment, context,
                                          snapshotCheckedAtMs, rounds < 2, paths);
      if (!paths.empty()) {
        NativeJson evidence{{"snapshot", drawSnapshot}, {"plan", result.sealed.planDigest},
                            {"paths", std::move(paths)}, {"prior_rounds", rounds},
                            {"observations", NativeJson::array()}};
        if (!follow.observers.empty()) {
          validatePlacementProbeIntent(follow, context);
          result.placementProbeCacheContext =
            std::make_shared<const NativeOfferBindingContext>(std::move(context));
        }
        result.followUp.emplace(NativePlannedRequest::FollowUp{
          std::move(follow), std::move(evidence)});
      }
    }
    plan.participantSelector = nativeFrozenParticipantSelection(std::move(selected));
    control.requireActive();
    logPlanPhase(control.requestId, "core_plan_finalize", phaseStarted);
    return result;
  }
  }
  catch (const detail::NativePlacementObservationExpired&) {
    // One full, independently validated baseline pass. Publication can already
    // have happened, but no grants or final plan have been issued before seal.
    // Carry the original absolute policy deadline into the fallback pass.
    control.requireActive();
    if (observationFallback || (compareCandidates && publicationStarted)) throw;
    extensionControl.requireActive();
    auto fallbackControl = control;
    fallbackControl.deadline = strategyDeadline;
    logRuntimeEvidence("NDNSF_DI_NATIVE_PLACEMENT_OBSERVATION_FALLBACK requestId=" +
      control.requestId + " reason=SNAPSHOT_STALE");
    return planNativeRequestImpl(runtime, options, model, encoded, ports, preparation,
      admission, closure, fallbackControl, wireDeadlineMs, cancelled,
      conversationTurn, nullptr, true, decodeCache);
  }
}

} // namespace

NativeCandidateCostObservation
nativeCandidateCostFromDecision(const NativeJson& decision)
{
  if (!decision.is_object() ||
      decision.value("status", std::string{}) != "SCORED" ||
      !decision.contains("score_ms") || !decision.at("score_ms").is_number())
    return NativeCandidateCostObservation{};
  const auto score = decision.at("score_ms").get<double>();
  if (!std::isfinite(score) || score < 0)
    return NativeCandidateCostObservation{};
  return NativeCandidateCostObservation{score, true};
}

std::optional<std::size_t>
chooseNativePlanningCandidate(const std::vector<NativeCandidateCostObservation>& candidates)
{
  if (candidates.empty())
    return std::nullopt;
  std::size_t best = 0;
  for (std::size_t index = 1; index < candidates.size(); ++index) {
    if (preferCandidateCost(candidates[index], candidates[best]))
      best = index;
  }
  return best;
}


std::optional<NativeJson> bindNativeRequestTransferProfileV1(
  const NativeJson& profile, const std::string& sourceDigest,
  const NativeEncodedRequest& request)
{
  return bindNativeRequestTransferProfileV1(profile, sourceDigest, request, nullptr);
}

std::optional<NativeJson> bindNativeRequestTransferProfileV1(
  const NativeJson& profile, const std::string& sourceDigest,
  const NativeEncodedRequest& request, const NativeConversationTurn* turn,
  const std::shared_ptr<NativeWorkStatistics>& workStatistics)
{
  NativeWorkScope bindWork(workStatistics, "request-profile-bind",
                           NativeWorkKind::LOCAL);
  try {
    if (request.recovery || !isDigestValue(sourceDigest) ||
        !isDigestValue(request.logicalInputDigest) ||
        profile.value("schema", std::string{}) != "ndnsf-di-request-transfer-profile-v1" ||
        profile.at("source_digest") != sourceDigest ||
        !profile.value("initial_context", false) || !profile.contains("shape_template") ||
        request.wire.size() > (32ULL << 20)) return std::nullopt;
    const auto& shapeTemplate = profile.at("shape_template");
    const auto& bindings = shapeTemplate.at("bindings");
    const auto& constants = shapeTemplate.at("constants");
    const auto& dependencies = shapeTemplate.at("dependencies");
    if (!bindings.is_array() || bindings.size() > 32 ||
        !constants.is_object() || constants.size() > 32 ||
        !dependencies.is_array() || dependencies.empty() || dependencies.size() > 64)
      return std::nullopt;
    const auto parsedEnvelope = parseNativeRequestEnvelope(
      std::string(request.wire.begin(), request.wire.end()));
    if (!parsedEnvelope) return std::nullopt;
    const auto& envelope = *parsedEnvelope;
    std::uint64_t pastTokens = 0;
    const bool continued = turn && turn->parent.parentContextEpoch > 0;
    if (continued) {
      if (turn->aborted || turn->ticket.empty() || turn->attempt != 1 ||
          turn->parent.mode != "APPEND_DELTA" ||
          turn->parent.requestContractDigest != request.requestContractDigest ||
          !isDigestValue(request.requestContractDigest) ||
          !isDigestValue(turn->parent.parentCheckpointDigest) ||
          turn->parent.parentCheckpointWire.size() > (4ULL << 20)) return std::nullopt;
      const auto checkpoint = NativeJson::parse(turn->parent.parentCheckpointWire);
      if (checkpoint.at("conversationId") != turn->parent.conversationId ||
          checkpoint.at("contextEpoch") != turn->parent.parentContextEpoch ||
          checkpoint.at("checkpointDigest") != turn->parent.parentCheckpointDigest ||
          checkpoint.at("planRoleMapDigest") != turn->parent.planRoleMapDigest ||
          !checkpoint.at("prefixTokenCount").is_number_integer()) return std::nullopt;
      const auto count = checkpoint.at("prefixTokenCount").get<std::int64_t>();
      if (count <= 0 || count > 1024 * 1024) return std::nullopt;
      pastTokens = static_cast<std::uint64_t>(count);
      if (envelope.at("request_id") != turn->requestId ||
          nativePlanningDigest(request.wire.data(), request.wire.size()) != request.requestContractDigest)
        return std::nullopt;
    }
    const auto payload = inlineRequestPayload(envelope, request.logicalInputDigest);
    if (!payload) return std::nullopt;
    const auto tensors = decodeTensorBundle(*payload, workStatistics);
    std::map<std::string, std::int64_t> values;
    for (auto it = constants.begin(); it != constants.end(); ++it) {
      if (it.key().empty() || it.key().size() > 128 || !it.value().is_number_integer())
        return std::nullopt;
      const auto value = it.value().get<std::int64_t>();
      if (value < 0) return std::nullopt;
      values.emplace(it.key(), value);
    }
    if (continued) {
      const auto symbol = shapeTemplate.at("past_sequence_symbol").get<std::string>();
      const auto value = values.find(symbol);
      if (symbol.empty() || value == values.end() || value->second != 0) return std::nullopt;
      value->second = static_cast<std::int64_t>(pastTokens);
    }
    for (const auto& binding : bindings) {
      const auto symbol = binding.at("symbol").get<std::string>();
      const auto name = binding.at("tensor").get<std::string>();
      if (symbol.empty() || symbol.size() > 128 || !binding.at("axis").is_number_integer())
        return std::nullopt;
      const auto signedAxis = binding.at("axis").get<std::int64_t>();
      if (signedAxis < 0) return std::nullopt;
      const auto axis = static_cast<std::size_t>(signedAxis);
      const auto tensor = std::find_if(tensors.begin(), tensors.end(),
        [&](const auto& candidate) { return candidate.name == name; });
      if (tensor == tensors.end() || axis >= tensor->shape.size() || tensor->shape[axis] <= 0 ||
          !values.emplace(symbol, tensor->shape[axis]).second) return std::nullopt;
    }
    std::size_t expressionNodes = 0;
    std::function<std::int64_t(const NativeJson&, unsigned)> resolve;
    resolve = [&](const NativeJson& expression, unsigned depth) -> std::int64_t {
      if (depth > 16 || ++expressionNodes > 4096)
        throw std::invalid_argument("shape expression budget exceeded");
      if (expression.is_number_integer()) {
        const auto value = expression.get<std::int64_t>();
        if (value < 0) throw std::invalid_argument("negative shape expression");
        return value;
      }
      if (expression.is_string()) return values.at(expression.get<std::string>());
      if (!expression.is_object() || expression.size() != 1 ||
          !expression.contains("add") || !expression.at("add").is_array() ||
          expression.at("add").size() != 2)
        throw std::invalid_argument("unsupported shape expression");
      const auto left = resolve(expression.at("add")[0], depth + 1);
      const auto right = resolve(expression.at("add")[1], depth + 1);
      if (right > std::numeric_limits<std::int64_t>::max() - left)
        throw std::invalid_argument("shape expression overflow");
      return left + right;
    };
    auto bound = profile;
    bound.erase("shape_template");
    bound["input_digest"] = request.logicalInputDigest;
    bound["dependencies"] = dependencies;
    if (continued) {
      bound["schema"] = "ndnsf-di-request-transfer-profile-v2";
      bound["initial_context"] = false;
      bound["request_contract_digest"] = request.requestContractDigest;
      bound["parent_context_epoch"] = turn->parent.parentContextEpoch;
      bound["parent_checkpoint_digest"] = turn->parent.parentCheckpointDigest;
      bound["past_sequence_length"] = pastTokens;
    }
    for (auto& dependency : bound["dependencies"]) {
      auto& members = dependency.at("tensors");
      if (!members.is_array() || members.empty() || members.size() > 128) return std::nullopt;
      for (auto& member : members) {
        auto& shape = member.at("shape");
        if (!shape.is_array() || shape.size() > 16) return std::nullopt;
        for (auto& dimension : shape) {
          const auto size = resolve(dimension, 0);
          if (size <= 0) return std::nullopt;
          dimension = size;
        }
      }
    }
    return bound;
  }
  catch (const std::exception&) { return std::nullopt; }
}

namespace {

using TransferTensors = std::map<std::string, NativeAssemblyTensorContractV3>;

TransferTensors
sharedTransferTensors(const NativeDependencySpec& dependency,
                      const std::vector<NativeSelectionRoleV3>& roles)
{
  if (dependency.producers.size() != 1 || dependency.consumers.size() != 1 ||
      dependency.tensors.size() != 1 || !dependency.redistributions.empty() ||
      dependency.operationKind != "ACTIVATION")
    return {};
  const NativeSelectionRoleV3* producer = nullptr;
  const NativeSelectionRoleV3* consumer = nullptr;
  for (const auto& role : roles) {
    if (role.selectedRole == dependency.producers.front()) {
      if (producer) return {};
      producer = &role;
    }
    if (role.selectedRole == dependency.consumers.front()) {
      if (consumer) return {};
      consumer = &role;
    }
  }
  if (!producer || !consumer) return {};
  // Match the production projection's shared output/input bundle rule.
  TransferTensors shared;
  const auto append = [&](const auto& tensor) {
    const auto match = std::find_if(consumer->expectedInputs.begin(),
      consumer->expectedInputs.end(), [&](const auto& input) {
        return tensor.name == input.name && tensor.dtype == input.dtype &&
          tensor.shape == input.shape;
      });
    if (match != consumer->expectedInputs.end()) shared.emplace(tensor.name, tensor);
  };
  for (const auto& tensor : producer->expectedOutputs) append(tensor);
  for (const auto& tensor : producer->expectedInputs) append(tensor);
  if (shared.empty() || shared.size() > 128) return {};
  return shared;
}

/** Resolve physical bundle members, including residuals and forwarded inputs.
 * The planning graph's one hidden tensor can represent several ONNX ports. */
std::pair<NativeJson, std::string>
pipelineByteEstimate(const NativeDependencySpec& dependency, const NativeGraphSnapshot& graph,
                     const TransferTensors& tensors, const GraphInputDimensions& dimensions)
{
  const auto logical = dependencyByteEstimate(dependency, &graph, &dimensions);
  if (dimensions.empty() || tensors.empty()) return logical;
  std::vector<TensorBundleEncodingMember> members;
  bool complete = true;
  try {
    for (const auto& [name, tensor] : tensors) {
      std::vector<std::int64_t> shape;
      for (const auto& dim : tensor.shape) {
        if (const auto* fixed = std::get_if<std::int64_t>(&dim)) {
          shape.push_back(*fixed);
        }
        else {
          const auto& symbol = std::get<std::string>(dim);
          auto it = dimensions.find(symbol);
          if (it == dimensions.end() && symbol == "batch_size")
            it = dimensions.find("batch");
          if (it == dimensions.end() && symbol == "sequence_length")
            it = dimensions.find("sequence");
          if (it == dimensions.end()) break;
          shape.push_back(it->second);
        }
        if (shape.back() <= 0) return logical;
      }
      // An auxiliary input can have unknown rank or unbound ONNX dimensions.
      // Retain its known framing and the other members' resolved payloads.
      const bool known = !shape.empty() && shape.size() == tensor.shape.size();
      complete = complete && known;
      const auto bytes = known ?
        tensorStorageByteSize(tensorElementTypeFromName(tensor.dtype), shape) : 0;
      members.push_back({name.size(), tensor.shape.size(), bytes});
    }
    const auto bytes = tensorBundleEncodedSize(members);
    if (complete)
      return {NativeJson(bytes), "request-bound-physical-tensor-bundle"};
    if (!logical.first.is_null() && bytes > logical.first.get<std::uint64_t>())
      return {NativeJson(bytes), "request-bound-partial-tensor-bundle"};
  }
  catch (const std::invalid_argument&) {
    return logical;
  }
  return logical;
}

std::optional<std::uint64_t> estimateRequestTransferBytes(
  const NativeJson& profile, const std::string& sourceDigest,
  const std::string& inputDigest, const NativeDependencySpec& dependency,
  const std::vector<NativeSelectionRoleV3>& roles, bool includeFraming,
  const std::string& candidateDigest, bool decode)
{
  try {
    const auto schema = profile.value("schema", std::string{});
    const bool initial = schema == "ndnsf-di-request-transfer-profile-v1" &&
      profile.value("initial_context", false);
    const bool continued = schema == "ndnsf-di-request-transfer-profile-v2" &&
      !profile.value("initial_context", true) &&
      isDigestValue(profile.value("request_contract_digest", std::string{})) &&
      isDigestValue(profile.value("parent_checkpoint_digest", std::string{})) &&
      profile.at("parent_context_epoch").is_number_integer() &&
      profile.at("parent_context_epoch").get<std::int64_t>() > 0 &&
      profile.at("past_sequence_length").is_number_integer() &&
      profile.at("past_sequence_length").get<std::int64_t>() > 0 &&
      profile.at("past_sequence_length").get<std::int64_t>() <= 1024 * 1024;
    if ((!initial && !continued) || !isDigestValue(sourceDigest) ||
        !isDigestValue(inputDigest) || profile.at("source_digest") != sourceDigest ||
        profile.at("input_digest") != inputDigest)
      return std::nullopt;
    const auto shared = sharedTransferTensors(dependency, roles);
    if (shared.empty()) return std::nullopt;
    const auto* selected = requestTransferRow(profile, dependency, candidateDigest);
    if (!selected) return std::nullopt;
    const auto& tensors = selected->at(decode ? "decode_tensors" : "tensors");
    if (!tensors.is_array() || tensors.size() != shared.size()) return std::nullopt;
    std::set<std::string> seen;
    std::uint64_t total = 0;
    std::vector<TensorBundleEncodingMember> members;
    if (includeFraming) members.reserve(shared.size());
    for (const auto& tensor : tensors) {
      const auto name = tensor.at("name").get<std::string>();
      const auto found = shared.find(name);
      const auto dtype = tensor.at("dtype").get<std::string>();
      if (found == shared.end() || !seen.insert(name).second ||
          dtype != found->second.dtype ||
          !tensor.at("shape").is_array() ||
          tensor.at("shape").size() != found->second.shape.size()) return std::nullopt;
      std::uint64_t bytes = tensorElementByteSize(tensorElementTypeFromName(dtype));
      for (std::size_t i = 0; i < found->second.shape.size(); ++i) {
        const auto& dimension = tensor.at("shape")[i];
        if (!dimension.is_number_integer()) return std::nullopt;
        const auto size = dimension.get<std::int64_t>();
        if (size <= 0 || (std::holds_alternative<std::int64_t>(found->second.shape[i]) &&
            std::get<std::int64_t>(found->second.shape[i]) != size) ||
            static_cast<std::uint64_t>(size) > std::numeric_limits<std::uint64_t>::max() / bytes)
          return std::nullopt;
        bytes *= static_cast<std::uint64_t>(size);
      }
      if (bytes > std::numeric_limits<std::uint64_t>::max() - total) return std::nullopt;
      total += bytes;
      if (includeFraming)
        members.push_back({name.size(), found->second.shape.size(), bytes});
    }
    return includeFraming ? tensorBundleEncodedSize(members) : total;
  }
  catch (const std::exception&) { return std::nullopt; }
}

} // namespace

std::optional<std::uint64_t> estimateNativeRequestTransferBytesV1(
  const NativeJson& profile, const std::string& sourceDigest,
  const std::string& inputDigest, const NativeDependencySpec& dependency,
  const std::vector<NativeSelectionRoleV3>& roles)
{
  return estimateRequestTransferBytes(profile, sourceDigest, inputDigest, dependency, roles, false);
}

std::optional<std::uint64_t> estimateNativeRequestTransferEncodedBytesV1(
  const NativeJson& profile, const std::string& sourceDigest,
  const std::string& inputDigest, const NativeDependencySpec& dependency,
  const std::vector<NativeSelectionRoleV3>& roles)
{
  return estimateRequestTransferBytes(profile, sourceDigest, inputDigest, dependency, roles, true);
}

NativePlacementProbeIntentV1
nativeRepoProbeIntentV1(const NativeOfferBindingContext& context)
{
  NativePlacementProbeIntentV1 intent;
  const auto& snapshot = context.placementObservationSnapshot;
  if (!context.storedAcquisition || context.storedAcquisition->repoProvider.empty() ||
      !snapshot.contains("provider_offers"))
    return intent;
  const auto source = ndn::Name(context.storedAcquisition->repoProvider).toUri();
  // Never add a second spelling of the same actor to the measurement roster.
  for (const auto& provider : context.candidateProviders) {
    if (ndn::Name(provider) == ndn::Name(source))
      return intent;
  }
  std::vector<std::pair<std::uint64_t, std::string>> misses;
  for (const auto& offer : snapshot.at("provider_offers")) {
    const auto& values = offer.at("values");
    if (!values.contains("residency") || !values.at("residency").is_array())
      continue;
    std::uint64_t largest = 0;
    for (const auto& row : values.at("residency")) {
      if (row.value("state", std::string{}) == "ABSENT_ACQUIRABLE" &&
          row.value("acquirable", false) && row.contains("missing_verified_bytes") &&
          row.at("missing_verified_bytes").is_number_unsigned())
        largest = std::max(largest, row.at("missing_verified_bytes").get<std::uint64_t>());
    }
    if (largest > 0)
      misses.emplace_back(largest, offer.at("provider").get<std::string>());
  }
  if (misses.empty())
    return intent;
  // Spend two directed edges per receiver. Prioritize large transfers, then
  // restore canonical observer order independently of offer arrival order.
  std::sort(misses.rbegin(), misses.rend());
  if (misses.size() > MAX_PLACEMENT_PROBE_EDGES / 2)
    misses.resize(MAX_PLACEMENT_PROBE_EDGES / 2);
  std::sort(misses.begin(), misses.end(),
    [](const auto& a, const auto& b) { return a.second < b.second; });
  intent.repoSource = source;
  for (const auto& [bytes, provider] : misses)
    intent.observers.push_back({provider, {{provider, source}}, {{source, provider}}});
  validatePlacementProbeIntent(intent, context);
  return intent;
}

NativePlacementObservationSnapshotV4
mergeNativePlacementProbeRoundV1(
  const NativePlacementObservationSnapshotV4& original,
  const NativePlacementProbeRoundV1& round,
  const NativeOfferBindingContext& context,
  const std::uint64_t nowMs)
{
  auto result = original;
  mergeTargetedPlacementProbeRound(result, round, context, nowMs);
  return result;
}

NativePlacementProbeIntentV1 selectNativePlacementProbeRemeasurementV1(
  const NativeOfferBindingContext& context,
  const NativePlacementProbeRoundV1& round,
  const std::uint64_t nowMs)
{
  NativePlacementProbeIntentV1 selected;
  if (!round.intent.repoSource.empty())
    return selected;
  try {
    const auto& ack = context.placementObservationSnapshot;
    if (context.deadlineMs <= nowMs ||
        ack.at("expires_at_ms").get<std::uint64_t>() <= nowMs)
      return selected;
    NativePlacementObservationSnapshotV4 snapshot;
    snapshot.value = {{"provider_offers", ack.at("provider_offers")},
                      {"eligible_link_observations", NativeJson::array()}};
    snapshot.expiresAtMs = ack.at("expires_at_ms").get<std::uint64_t>();
    const auto admitted = mergeNativePlacementProbeRoundV1(snapshot, round, context, nowMs);
    if (admitted.expiresAtMs <= nowMs) return selected;
    for (const auto& observer : round.intent.observers) {
      std::size_t rows = 0;
      bool unstable = false;
      for (const auto& item : admitted.value.at("eligible_link_observations")) {
        if (item.at("source_kind") != "TARGETED_RESPONSE" ||
            item.at("reported_by") != observer.observerProvider) continue;
        ++rows;
        const auto& row = item.at("row");
        const auto reason = row.value("probe_rate_reason", std::string{});
        const auto rateStatus = row.value("probe_rate_status", std::string{});
        unstable = unstable || (row.at("kind") == "ACTIVE_PROBE_GOODPUT" &&
          (rateStatus == "UNKNOWN" || rateStatus == "CONSERVATIVE_BOUND") &&
          (reason == "ARRIVAL_DISPERSION_UNSTABLE" || reason == "ARRIVAL_GAP_DOMINATED" ||
           reason == "CLOCK_RESOLUTION"));
      }
      if (unstable && rows == observer.rttPairs.size() + observer.goodputEdges.size())
        selected.observers.push_back(observer);
    }
  }
  catch (const std::exception&) { selected.observers.clear(); }
  return selected;
}

bool isCompleteNativePlacementProbeCacheResponseV1(
  const NativeOfferBindingContext& context,
  const NativePlacementProbeObserverV1& observer,
  const std::string& nonce, const NativeJson& response,
  const std::uint64_t nowMs)
{
  try {
    const auto& ack = context.placementObservationSnapshot;
    if (context.placementObservationSnapshotDigest.empty() ||
        context.deadlineMs <= nowMs ||
        ack.at("expires_at_ms").get<std::uint64_t>() <= nowMs ||
        !response.at("cache_complete").get<bool>() ||
        response.at("omitted_rtt_count").get<std::uint64_t>() != 0 ||
        response.at("omitted_goodput_count").get<std::uint64_t>() != 0)
      return false;
    for (const auto& offer : ack.at("provider_offers"))
      if (offer.at("expires_at_ms").get<std::uint64_t>() <= nowMs)
        return false;
    for (const auto& row : response.at("observations")) {
      const auto observed = row.at("observed_at_ms").get<std::uint64_t>();
      if (observed > nowMs || nowMs - observed >=
            ndn_service_framework::NETWORK_PROBE_CACHE_MAX_AGE_MS)
        return false;
    }

    NativePlacementProbeRoundV1 round;
    round.intent.observers.push_back(observer);
    round.intentNonceByObserver.emplace(observer.observerProvider, nonce);
    round.responseByObserver.emplace(observer.observerProvider, response);
    NativePlacementObservationSnapshotV4 snapshot;
    // Count only rows admitted from this reply, never previously cached ACK rows.
    snapshot.value = {{"provider_offers", ack.at("provider_offers")},
                      {"eligible_link_observations", NativeJson::array()}};
    snapshot.expiresAtMs = ack.at("expires_at_ms").get<std::uint64_t>();
    const auto merged = mergeNativePlacementProbeRoundV1(snapshot, round, context, nowMs);
    if (merged.expiresAtMs <= nowMs) return false;
    std::set<std::pair<std::string, std::string>> rtt, goodput;
    for (const auto& item : merged.value.at("eligible_link_observations")) {
      if (item.at("source_kind") != "TARGETED_RESPONSE" ||
          item.at("reported_by") != observer.observerProvider)
        return false;
      const auto& row = item.at("row");
      const auto edge = std::make_pair(row.at("src_peer").get<std::string>(),
                                      row.at("dst_peer").get<std::string>());
      if (row.at("kind") == "ACTIVE_PROBE_RTT") {
        if (!rtt.insert(edge).second) return false;
      }
      else if (row.at("kind") == "ACTIVE_PROBE_GOODPUT") {
        if (row.value("probe_rate_status", std::string{}) != "MEASURED_GOODPUT" ||
            !goodput.insert(edge).second)
          return false;
      }
      else return false;
    }
    std::set<std::pair<std::string, std::string>> expectedRtt, expectedGoodput;
    for (const auto& edge : observer.rttPairs)
      expectedRtt.emplace(edge.sourceProvider, edge.destinationProvider);
    for (const auto& edge : observer.goodputEdges)
      expectedGoodput.emplace(edge.sourceProvider, edge.destinationProvider);
    return rtt == expectedRtt && goodput == expectedGoodput;
  }
  catch (const std::exception&) { return false; }
}

NativeJson
buildPreparedRoleGraphEntry(const NativeOfferBindingContext& context,
                            const NativeSplitCandidate& candidate,
                            const std::vector<NativeSelectionRoleV3>& candidateRoles,
                            NativeJson roles,
                            const NativeGraphSnapshot* modelGraph,
                            const NativeJson* requestTransferProfile,
                            const NativeEncodedRequest* initialRequest,
                            const std::string& tokenInputName,
                            std::optional<BoundInputShapes>& inputDimensions)
{
  NativeJson dependencyEdges = NativeJson::array();
  for (const auto& dependency : candidate.executionPlan.dependencies) {
    auto byteEstimate = dependencyByteEstimate(dependency, modelGraph);
    NativeJson decodeBytes = byteEstimate.first;
    if (byteEstimate.first.is_null() && requestTransferProfile) {
      const auto bytes = estimateRequestTransferBytes(
        *requestTransferProfile,
        requestTransferProfile->value("source_digest", std::string{}),
        requestTransferProfile->value("input_digest", std::string{}),
        dependency, candidateRoles, true, candidate.candidateDigest);
      if (bytes) {
        byteEstimate = {NativeJson(*bytes), "request-bound-encoded-tensor-bundle"};
        if (auto next = estimateRequestTransferBytes(
              *requestTransferProfile, requestTransferProfile->at("source_digest"),
              requestTransferProfile->at("input_digest"), dependency, candidateRoles,
              true, candidate.candidateDigest, true))
          decodeBytes = *next;
      }
    }
    if (byteEstimate.first.is_null() && modelGraph && initialRequest) {
      if (!inputDimensions)
        inputDimensions = bindGraphInputDimensions(*modelGraph, *initialRequest, tokenInputName);
      const auto shared = sharedTransferTensors(dependency, candidateRoles);
      byteEstimate = pipelineByteEstimate(dependency, *modelGraph, shared, inputDimensions->prefill);
      if (!byteEstimate.first.is_null() && !inputDimensions->decode.empty())
        decodeBytes = pipelineByteEstimate(
          dependency, *modelGraph, shared, inputDimensions->decode).first;
    }
    if (byteEstimate.first.is_null()) {
      // Every derivation path failed, so the edge cannot be priced and the
        // placement will fall back. Name the dependency on the evidence channel
        // a qualification run already keeps, so the next run can tell which
        // dependency lacked a verified byte estimate instead of reading an empty
        // edge list. This observes only; it changes no decision.
        std::string producers;
        for (const auto& role : dependency.producers) {
          if (!producers.empty()) producers += ",";
          producers += role;
        }
        std::string consumers;
        for (const auto& role : dependency.consumers) {
          if (!consumers.empty()) consumers += ",";
          consumers += role;
        }
        // Name each tensor and what the source graph knows about it, so the
        // next run shows which derivation step fails instead of only that all
        // of them did. Bounded: two tensors, truncated names and shapes.
        std::string tensorDetail;
        for (std::size_t index = 0; index < dependency.tensors.size() && index < 2; ++index) {
          const auto& name = dependency.tensors[index];
          std::size_t matches = 0;
          std::string dtype = "?";
          std::string shape;
          bool hasBytes = false;
          if (modelGraph) {
            for (const auto& edge : modelGraph->edges) {
              if (edge.tensor.name != name) continue;
              ++matches;
              dtype = edge.tensor.dtype;
              hasBytes = edge.tensor.estimatedBytes.has_value();
              for (std::size_t dim = 0; dim < edge.tensor.shape.size() && dim < 4; ++dim) {
                if (!shape.empty()) shape += "x";
                if (const auto* constant = std::get_if<std::int64_t>(&edge.tensor.shape[dim]))
                  shape += std::to_string(*constant);
                else
                  shape += std::get<std::string>(edge.tensor.shape[dim]);
              }
            }
          }
          tensorDetail += " [tensor=" + name.substr(0, 40) +
            " graph_edges=" + std::to_string(matches) +
            " dtype=" + dtype + " shape=" + shape +
            " estimated_bytes=" + (hasBytes ? "yes" : "no") + "]";
        }
        logRuntimeEvidence(
          "NDNSF_DI_PLAN_DEPENDENCY_BYTES_UNKNOWN requestId=" + context.requestId +
          " candidate=" + candidate.candidateDigest +
          " producers=" + producers + " consumers=" + consumers +
          " tensors=" + std::to_string(dependency.tensors.size()) +
          " operation=" + dependency.operationKind +
          " graph=" + (modelGraph ? "yes" : "no") +
          " expected_bytes=" + std::to_string(dependency.expectedBytes) +
          " redistributions=" + std::to_string(dependency.redistributions.size()) +
          tensorDetail);
    }
    for (const auto& producer : dependency.producers) {
        for (const auto& consumer : dependency.consumers) {
          dependencyEdges.push_back(NativeJson{
            {"producer_role", producer}, {"consumer_role", consumer},
            {"tensors", dependency.tensors},
            {"estimated_bytes", byteEstimate.first},
            {"decode_estimated_bytes", decodeBytes},
            {"estimated_bytes_source", byteEstimate.second.empty()
              ? NativeJson(nullptr) : NativeJson(byteEstimate.second)},
            {"expected_segments", dependency.expectedSegments},
            {"operation_kind", dependency.operationKind},
            // Step binding is projected so a strategy can see the real
            // per-step communication event instead of one coarse role edge.
            // Legacy pipeline dependencies carry empty values and keep their
            // original object shape.
            {"producer_step_id", dependency.producerStepId},
            {"consumer_step_id", dependency.consumerStepId},
            {"producer_slot_id", dependency.producerSlotId},
            {"consumer_slot_id", dependency.consumerSlotId}});
        }
      }
  }
  return NativeJson{
    {"candidate_digest", candidate.candidateDigest},
    {"graph_digest", candidate.graphDigest},
    {"node_roles", candidate.nodeRoles},
    {"stage_order", candidate.executionPlan.roles},
    {"roles", std::move(roles)},
    {"dependencies", std::move(dependencyEdges)}};
}

NativePlacementObservationSnapshotV4
buildNativePlacementObservationSnapshotV4(
  const NativeOfferBindingContext& context,
  const std::string& ackClosedDigest,
  const std::vector<NativeAdmittedOfferV4>& offers,
  const std::vector<NativeJson>& requesterProviderSamples,
  const NativePreparedPlanningCache& planningCache,
  std::size_t maxCandidates,
  std::uint64_t nowMs,
  const NativeGraphSnapshot* modelGraph,
  const NativeJson* requestTransferProfile,
  const NativeEncodedRequest* initialRequest, const std::string& tokenInputName)
{
  constexpr std::uint64_t MAX_PROVIDER_OBSERVATION_AGE_MS = 30000;
  if (context.requestId.empty() || context.attempt == 0 ||
      context.requesterIdentity.empty() ||
      ndn::Name(context.requesterIdentity).toUri() != context.requesterIdentity ||
      context.serviceName.empty() ||
      !isDigestValue(context.modelDigest) || !isDigestValue(context.graphDigest) ||
      !isDigestValue(ackClosedDigest) || context.deadlineMs <= nowMs ||
      !isDigestValue(context.candidateSetDigest) ||
      !isDigestValue(context.candidateArtifactSetDigest) ||
      !isDigestValue(context.probeScopeDigest) ||
      context.probeScopeDigest != placementProbeScopeDigest(context) ||
      context.candidateProviders.empty() || context.candidateProviders.size() > 16 ||
      !std::is_sorted(context.candidateProviders.begin(), context.candidateProviders.end()) ||
      std::adjacent_find(context.candidateProviders.begin(), context.candidateProviders.end()) !=
        context.candidateProviders.end() ||
      offers.size() != context.candidateProviders.size() ||
      requesterProviderSamples.size() != context.candidateProviders.size())
    throw std::invalid_argument("incomplete V4 observation snapshot input");
  if (modelGraph && modelGraph->graphDigest != context.graphDigest)
    throw std::invalid_argument("V4 tensor byte source has a foreign graph digest");

  const auto preparedInventory = buildNativeCandidateArtifactInventoryV4(
    planningCache, maxCandidates, context.residencyManifestDigest,
    context.storedAcquisition.get());
  if (!preparedInventory || preparedInventory->digest != context.candidateArtifactSetDigest)
    throw std::invalid_argument("V4 prepared graph differs from the advertised inventory");

  const auto preparedArtifactWire = nativeCanonicalJson(NativeJson(preparedInventory->identities));
  const NativeJson candidateArtifacts(context.candidateArtifacts);
  // Both checks bind the same immutable invocation-local inventory. Preserve
  // exact canonical equality and digest verification without rendering twice.
  const auto candidateArtifactWire = nativeCanonicalJson(candidateArtifacts);
  if (preparedArtifactWire != candidateArtifactWire)
    throw std::invalid_argument("V4 prepared graph differs from the advertised inventory");
  if (candidateArtifacts.empty() ||
      candidateArtifacts.size() > MAX_NATIVE_PLACEMENT_CANDIDATE_ARTIFACTS ||
      nativePlanningDigest(candidateArtifactWire) !=
        context.candidateArtifactSetDigest ||
      nativePlanningDigest(nativeCanonicalJson(NativeJson(context.candidateProviders))) !=
        context.candidateSetDigest)
    throw std::invalid_argument("V4 observation snapshot candidate binding is invalid");

  std::vector<const NativeAdmittedOfferV4*> orderedOffers;
  orderedOffers.reserve(offers.size());
  for (const auto& offer : offers) orderedOffers.push_back(&offer);
  std::sort(orderedOffers.begin(), orderedOffers.end(), [](const auto* left, const auto* right) {
    return left->observation().provider < right->observation().provider;
  });
  std::map<std::string, std::string> bootByProvider;
  std::map<std::string, std::string> topologyByProvider;
  std::uint64_t expiresAtMs = context.deadlineMs;
  NativeJson providerOfferValues = NativeJson::array();
  for (std::size_t i = 0; i < orderedOffers.size(); ++i) {
    const auto& admitted = *orderedOffers[i];
    const auto& offer = admitted.observation();
    if (offer.provider != context.candidateProviders[i] ||
        offer.requestId != context.requestId || offer.attempt != context.attempt ||
        offer.service != context.serviceName || offer.modelDigest != context.modelDigest ||
        offer.graphDigest != context.graphDigest ||
        offer.candidateSetDigest != context.candidateSetDigest ||
        offer.candidateArtifactSetDigest != context.candidateArtifactSetDigest ||
        offer.probeScopeDigest != context.probeScopeDigest ||
        admitted.signerIdentity() != offer.provider ||
        admitted.signerKeyLocator().empty() || !isDigestValue(admitted.ackWireDigest()) ||
        offer.bootEpoch.empty() || offer.capturedAtMs == 0 || offer.capturedAtMs > nowMs ||
        nowMs - offer.capturedAtMs > MAX_PROVIDER_OBSERVATION_AGE_MS ||
        offer.expiresAtMs <= nowMs || offer.expiresAtMs > context.deadlineMs ||
        offer.capturedAtMs > std::numeric_limits<std::uint64_t>::max() -
          MAX_PROVIDER_OBSERVATION_AGE_MS ||
        !bootByProvider.emplace(offer.provider, offer.bootEpoch).second)
      throw std::invalid_argument("V4 observation snapshot offer binding is invalid");
    expiresAtMs = std::min(expiresAtMs, offer.expiresAtMs);
    expiresAtMs = std::min(expiresAtMs,
      offer.capturedAtMs + MAX_PROVIDER_OBSERVATION_AGE_MS);
    const auto& resources = offer.values.at("resources");
    if (resources.is_object()) {
      if (resources.contains("topology_digest") &&
          resources.at("topology_digest").is_string())
        topologyByProvider.emplace(offer.provider,
          resources.at("topology_digest").get<std::string>());
      const auto measuredAt = resources.value("measured_at_ms", std::uint64_t{0});
      if (measuredAt == 0 || measuredAt > nowMs || measuredAt >
            std::numeric_limits<std::uint64_t>::max() - MAX_PROVIDER_OBSERVATION_AGE_MS)
        throw std::invalid_argument("V4 provider resource sample time is invalid");
      expiresAtMs = std::min(expiresAtMs,
        measuredAt + MAX_PROVIDER_OBSERVATION_AGE_MS);
    }
    const auto& residency = offer.values.at("residency");
    if (residency.is_array()) {
      for (const auto& row : residency) {
        const auto rowExpiry = row.at("expires_at_ms").get<std::uint64_t>();
        const auto rowCapturedAt = row.at("captured_at_ms").get<std::uint64_t>();
        if (rowCapturedAt == 0 || rowCapturedAt > nowMs ||
            rowCapturedAt > std::numeric_limits<std::uint64_t>::max() -
              MAX_PROVIDER_OBSERVATION_AGE_MS)
          throw std::invalid_argument("V4 residency sample time is invalid");
        expiresAtMs = std::min(expiresAtMs, rowExpiry);
        expiresAtMs = std::min(expiresAtMs,
          rowCapturedAt + MAX_PROVIDER_OBSERVATION_AGE_MS);
      }
    }
    providerOfferValues.push_back(NativeJson{
      {"provider", offer.provider},
      {"boot_epoch", offer.bootEpoch},
      {"captured_at_ms", offer.capturedAtMs},
      {"expires_at_ms", offer.expiresAtMs},
      {"offer_digest", offer.offerDigest},
      {"signer_key_id", offer.signerKeyId},
      {"signer_identity", admitted.signerIdentity()},
      {"signer_key_locator", admitted.signerKeyLocator()},
      {"ack_wire_digest", admitted.ackWireDigest()},
      {"values", offer.values}});
    if (admitted.tensorSegmentBytes() != 0)
      providerOfferValues.back()["tensor_segment_payload_bytes"] =
        admitted.tensorSegmentBytes();
  }

  std::vector<NativeJson> orderedSamples = requesterProviderSamples;
  std::sort(orderedSamples.begin(), orderedSamples.end(), [](const auto& left, const auto& right) {
    return left.value("provider", std::string{}) < right.value("provider", std::string{});
  });
  NativeJson requesterSamples = NativeJson::array();
  for (std::size_t i = 0; i < orderedSamples.size(); ++i) {
    const auto& sample = orderedSamples[i];
    if (!sample.is_object() || sample.value("provider", std::string{}) !=
          context.candidateProviders[i] || !sample.contains("sample"))
      throw std::invalid_argument("requester telemetry snapshot roster mismatch");
    if (!sample.at("sample").is_null()) {
      const auto& value = sample.at("sample");
      if (!value.is_object() || !value.contains("observed_at_ms") ||
          !value.at("observed_at_ms").is_number_unsigned() ||
          !value.contains("provider") || !value.at("provider").is_string() ||
          value.at("provider").get<std::string>() != context.candidateProviders[i] ||
          !value.contains("service") || !value.at("service").is_string() ||
          value.at("service").get<std::string>() != context.serviceName)
        throw std::invalid_argument("requester telemetry snapshot time is invalid");
      const auto observedAt = value.at("observed_at_ms").get<std::uint64_t>();
      if (observedAt == 0 || observedAt > nowMs ||
          nowMs - observedAt > MAX_REQUESTER_SAMPLE_AGE_MS ||
          observedAt > std::numeric_limits<std::uint64_t>::max() -
            MAX_REQUESTER_SAMPLE_AGE_MS)
        throw std::invalid_argument("requester telemetry snapshot is stale");
      expiresAtMs = std::min(expiresAtMs, observedAt + MAX_REQUESTER_SAMPLE_AGE_MS);
    }
    requesterSamples.push_back(sample);
  }

  auto eligibleLinkObservations = NativeJson::array();
  std::size_t ineligibleLinkObservationCount = 0;
  for (const auto* admitted : orderedOffers) {
    const auto& offer = admitted->observation();
    const auto& rows = offer.values.at("link_observations");
    for (const auto& row : rows) {
      const auto src = row.at("src_peer").get<std::string>();
      const auto dst = row.at("dst_peer").get<std::string>();
      const auto srcBoot = row.at("src_boot_epoch");
      const auto dstBoot = row.at("dst_boot_epoch");
      const auto topology = row.at("topology_digest");
      const auto ownTopology = topologyByProvider.find(offer.provider);
      const bool endpointBootsMatch = srcBoot.is_string() && dstBoot.is_string() &&
        bootByProvider.count(src) && bootByProvider.count(dst) &&
        srcBoot.get<std::string>() == bootByProvider.at(src) &&
        dstBoot.get<std::string>() == bootByProvider.at(dst);
      const bool topologyMatches = topology.is_string() &&
        isDigestValue(topology.get<std::string>()) && ownTopology != topologyByProvider.end() &&
        ownTopology->second == topology.get<std::string>();
      if (!endpointBootsMatch || !topologyMatches) {
        ++ineligibleLinkObservationCount;
        continue;
      }
      const auto rowCapturedAt = row.at("captured_at_ms").get<std::uint64_t>();
      if (rowCapturedAt == 0 || rowCapturedAt > nowMs ||
          rowCapturedAt > std::numeric_limits<std::uint64_t>::max() -
            MAX_PROVIDER_OBSERVATION_AGE_MS)
        throw std::invalid_argument("V4 link sample time is invalid");
      // Apply the targeted probe cache age limit before ACK history can
      // shorten the whole snapshot or suppress a new directed measurement.
      const auto& kind = row.at("kind");
      if ((kind == "ACTIVE_PROBE_RTT" || kind == "ACTIVE_PROBE_GOODPUT") &&
          nowMs - rowCapturedAt >= ndn_service_framework::NETWORK_PROBE_CACHE_MAX_AGE_MS) {
        ++ineligibleLinkObservationCount;
        continue;
      }
      eligibleLinkObservations.push_back(NativeJson{
        {"reported_by", offer.provider}, {"source_kind", "ACK_CACHE"}, {"row", row}});
      expiresAtMs = std::min(expiresAtMs,
        row.at("expires_at_ms").get<std::uint64_t>());
      expiresAtMs = std::min(expiresAtMs,
        rowCapturedAt + MAX_PROVIDER_OBSERVATION_AGE_MS);
    }
  }

  const auto preparedCandidateCount = std::min(
    planningCache.candidates.size(), maxCandidates);
  std::optional<BoundInputShapes> inputDimensions;
  NativeJson preparedRoleGraph = NativeJson::array();
  for (std::size_t i = 0; i < preparedCandidateCount; ++i) {
    const auto& prepared = planningCache.candidates[i];
    const auto& candidate = prepared.candidate;
    if (!isDigestValue(candidate.candidateDigest) ||
        !isDigestValue(candidate.graphDigest))
      throw std::invalid_argument("V4 prepared candidate graph identity is invalid");
    NativeJson roles = NativeJson::array();
    if (const auto* cached = planningCache.preparedRoleJson(i)) roles = *cached;
    else for (const auto& role : prepared.roles)
      roles.push_back(nativeAssemblyJson(role));
    preparedRoleGraph.push_back(buildPreparedRoleGraphEntry(
      context, candidate, prepared.roles, roles, modelGraph, requestTransferProfile,
      initialRequest, tokenInputName, inputDimensions));
  }
  if (expiresAtMs <= nowMs)
    throw std::invalid_argument("V4 observation snapshot is already expired");

  NativePlacementObservationSnapshotV4 result;
  result.capturedAtMs = nowMs;
  result.expiresAtMs = expiresAtMs;
  result.value = NativeJson{
    {"schema", "ndnsf-placement-observation-snapshot-v4"},
    {"request_id", context.requestId},
    {"attempt", context.attempt},
    {"requester_identity", context.requesterIdentity},
    {"service", context.serviceName},
    {"model_digest", context.modelDigest},
    {"graph_digest", context.graphDigest},
    {"ack_closed_digest", ackClosedDigest},
    {"candidate_set_digest", context.candidateSetDigest},
    {"candidate_artifact_set_digest", context.candidateArtifactSetDigest},
    {"probe_scope_digest", context.probeScopeDigest},
    {"candidate_artifacts", std::move(candidateArtifacts)},
    {"provider_roster", context.candidateProviders},
    {"rtt_pairs", context.allowedRttPairs},
    {"goodput_edges", context.allowedGoodputEdges},
    {"prepared_role_graph", std::move(preparedRoleGraph)},
    {"requester_provider_samples", std::move(requesterSamples)},
    {"provider_offers", std::move(providerOfferValues)},
    {"eligible_link_observations", std::move(eligibleLinkObservations)},
    {"ineligible_link_observation_count", ineligibleLinkObservationCount},
    {"plan_deadline_ms", context.deadlineMs},
    {"captured_at_ms", result.capturedAtMs},
    {"expires_at_ms", result.expiresAtMs}};
  if (requestTransferProfile) {
    if (!isDigestValue(requestTransferProfile->value("request_contract_digest", std::string{})))
      throw std::invalid_argument("request transfer profile lacks request binding");
    result.value["request_transfer_profile"] = *requestTransferProfile;
  }
  result.digest = nativePlanningDigest(nativePlacementObservationCanonicalJson(
    result.value, context.preparedPlanningTemplate.get()));
  return result;
}

void
extendObservationSnapshotPreparedRoleGraph(
  NativePlacementObservationSnapshotV4& snapshot,
  NativeOfferBindingContext& context,
  const NativeSplitCandidate& candidate,
  const std::vector<NativeSelectionRoleV3>& roles,
  const NativeGraphSnapshot* modelGraph,
  const NativeJson* requestTransferProfile,
  const NativeEncodedRequest* initialRequest, const std::string& tokenInputName)
{
  if (!snapshot.value.is_object() || !snapshot.value.contains("prepared_role_graph") ||
      !snapshot.value.at("prepared_role_graph").is_array() ||
      !snapshot.value.contains("candidate_artifacts") ||
      !snapshot.value.contains("candidate_artifact_set_digest") ||
      !snapshot.value.contains("provider_offers") ||
      !snapshot.value.contains("eligible_link_observations"))
    throw std::invalid_argument("C4 snapshot extension requires a complete V4 snapshot");
  if (!isDigestValue(candidate.candidateDigest) || !isDigestValue(candidate.graphDigest) ||
      roles.empty() || candidate.graphDigest != context.graphDigest ||
      candidate.graphDigest != snapshot.value.value("graph_digest", std::string{}))
    throw std::invalid_argument("C4 dynamic candidate is not bound to the snapshot graph");
  // C4 invariants: candidate_artifacts, the artifact-set digest, provider offers
  // and eligible link observations are frozen signed observations. Capture them
  // so a violation is rejected before the snapshot digest is recomputed.
  const auto frozenArtifacts = nativeCanonicalJson(snapshot.value.at("candidate_artifacts"));
  const auto frozenArtifactDigest = snapshot.value.at("candidate_artifact_set_digest");
  const auto frozenOffers = nativeCanonicalJson(snapshot.value.at("provider_offers"));
  const auto frozenLinks =
    nativeCanonicalJson(snapshot.value.at("eligible_link_observations"));
  auto& graph = snapshot.value["prepared_role_graph"];
  const auto exists = std::any_of(graph.begin(), graph.end(), [&](const auto& entry) {
    return entry.is_object() &&
           entry.value("candidate_digest", std::string{}) == candidate.candidateDigest;
  });
  if (!exists) {
    NativeJson rolesJson = NativeJson::array();
    for (const auto& role : roles)
      rolesJson.push_back(nativeAssemblyJson(role));
    std::optional<BoundInputShapes> inputDimensions;
    graph.push_back(buildPreparedRoleGraphEntry(context, candidate, roles,
      std::move(rolesJson), modelGraph, requestTransferProfile, initialRequest,
      tokenInputName, inputDimensions));
  }
  // The cached canonical subtrees belong to the previous prepared template; the
  // appended entry has no precomputed canonical form, so the digest is rebuilt
  // from the actual snapshot contents with no template hint.
  context.preparedPlanningTemplate = nullptr;
  if (nativeCanonicalJson(snapshot.value.at("candidate_artifacts")) != frozenArtifacts ||
      snapshot.value.at("candidate_artifact_set_digest") != frozenArtifactDigest ||
      nativeCanonicalJson(snapshot.value.at("provider_offers")) != frozenOffers ||
      nativeCanonicalJson(snapshot.value.at("eligible_link_observations")) != frozenLinks)
    throw std::logic_error("C4 snapshot extension modified frozen observation fields");
  snapshot.digest = nativePlanningDigest(nativePlacementObservationCanonicalJson(
    snapshot.value, context.preparedPlanningTemplate.get()));
  context.placementObservationSnapshot = snapshot.value;
  context.placementObservationSnapshotDigest = snapshot.digest;
}

std::optional<NativePlacementObservationSnapshotV4>
trySelectNativePlacementObservationSnapshotV4(
  const NativeOfferBindingContext& context,
  const ndn_service_framework::CollaborationAckClosure& closure,
  const NativeOfferAdmission& admission,
  const NativePreparedPlanningCache& planningCache,
  const std::size_t maxCandidates,
  const std::uint64_t nowMs,
  const NativeGraphSnapshot* modelGraph,
  std::string* unavailableReason,
  const NativeJson* requestTransferProfile)
{
  return trySelectNativePlacementObservationSnapshotV4(context, closure, admission,
    planningCache, maxCandidates, nowMs, modelGraph, unavailableReason,
    requestTransferProfile, nullptr);
}

std::optional<NativePlacementObservationSnapshotV4>
trySelectNativePlacementObservationSnapshotV4(
  const NativeOfferBindingContext& context,
  const ndn_service_framework::CollaborationAckClosure& closure,
  const NativeOfferAdmission& admission,
  const NativePreparedPlanningCache& planningCache,
  const std::size_t maxCandidates, const std::uint64_t nowMs,
  const NativeGraphSnapshot* modelGraph, std::string* unavailableReason,
  const NativeJson* requestTransferProfile, NativeOfferDecodeCache* decodeCache,
  const NativeEncodedRequest* initialRequest, const std::string& tokenInputName)
{
  if (unavailableReason)
    unavailableReason->clear();
  const auto reject = [unavailableReason] (const char* reason)
      -> std::optional<NativePlacementObservationSnapshotV4> {
    if (unavailableReason)
      *unavailableReason = reason;
    return std::nullopt;
  };

  const bool closureDigestPresent = !closure.digest.empty();
  const bool closureRequestMatches =
    closure.requestId == ndn::Name(context.requestId);
  const bool candidateArtifactSetDigestPresent =
    !context.candidateArtifactSetDigest.empty();
  const bool probeScopeDigestPresent = !context.probeScopeDigest.empty();
  const bool candidateProvidersNonEmpty = !context.candidateProviders.empty();
  const bool candidateProvidersWithinLimit =
    context.candidateProviders.size() <= 16;
  const bool candidateProvidersSorted = std::is_sorted(
    context.candidateProviders.begin(), context.candidateProviders.end());
  const bool candidateProvidersUnique = std::adjacent_find(
    context.candidateProviders.begin(), context.candidateProviders.end()) ==
      context.candidateProviders.end();
  const bool ackCandidateCountMatches =
    closure.candidates.size() == context.candidateProviders.size();
  if (!closureDigestPresent || !closureRequestMatches ||
      !candidateArtifactSetDigestPresent || !probeScopeDigestPresent ||
      !candidateProvidersNonEmpty || !candidateProvidersWithinLimit ||
      !candidateProvidersSorted || !candidateProvidersUnique ||
      !ackCandidateCountMatches) {
    try {
      std::ostringstream diagnostic;
      diagnostic << "DEBUG-SPEC194-R16 ACK_CLOSURE_INVALID requestId="
                 << context.requestId
                 << " closureDigestPresent=" << closureDigestPresent
                 << " closureRequestMatches=" << closureRequestMatches
                 << " candidateArtifactSetDigestPresent="
                 << candidateArtifactSetDigestPresent
                 << " probeScopeDigestPresent=" << probeScopeDigestPresent
                 << " candidateProvidersNonEmpty=" << candidateProvidersNonEmpty
                 << " candidateProvidersWithinLimit="
                 << candidateProvidersWithinLimit
                 << " candidateProvidersSorted=" << candidateProvidersSorted
                 << " candidateProvidersUnique=" << candidateProvidersUnique
                 << " ackCandidateCount=" << closure.candidates.size()
                 << " candidateProviderCount="
                 << context.candidateProviders.size()
                 << " ackCandidateCountMatches=" << ackCandidateCountMatches;
      logRuntimeEvidence(diagnostic.str());
    }
    catch (...) {
      // The diagnostic must never change V4-to-V3 fallback behavior.
    }
    return reject("ACK_CLOSURE_INVALID");
  }

  std::vector<std::string> ackProviders;
  ackProviders.reserve(closure.candidates.size());
  for (const auto& ack : closure.candidates) {
    ackProviders.push_back(ack.providerName.toUri());
  }
  std::sort(ackProviders.begin(), ackProviders.end());
  if (ackProviders != context.candidateProviders ||
      std::adjacent_find(ackProviders.begin(), ackProviders.end()) !=
        ackProviders.end()) {
    return reject("ACK_PROVIDER_ROSTER_MISMATCH");
  }

  std::vector<NativeAdmittedOfferV4> verifiedOffers;
  try {
    std::string offerUnavailableReason;
    auto admitted = admission.tryVerifyV4Batch(
      closure.candidates, context, nowMs, &offerUnavailableReason, decodeCache);
    if (!admitted) return reject(offerUnavailableReason.c_str());
    verifiedOffers = std::move(*admitted);
  }
  catch (const std::exception&) {
    return reject("PROVIDER_V4_OFFER_REJECTED");
  }

  std::vector<NativeJson> requesterSamples;
  try {
    std::map<std::string, std::string> providerBootByName;
    for (const auto& admitted : verifiedOffers) {
      const auto& offer = admitted.observation();
      providerBootByName.emplace(offer.provider, offer.bootEpoch);
    }
    std::vector<const ndn_service_framework::AckSelectionCandidate*> orderedAcks;
    orderedAcks.reserve(closure.candidates.size());
    for (const auto& ack : closure.candidates) {
      orderedAcks.push_back(&ack);
    }
    std::sort(orderedAcks.begin(), orderedAcks.end(),
      [] (const auto* left, const auto* right) {
        return left->providerName.toUri() < right->providerName.toUri();
      });
    requesterSamples.reserve(orderedAcks.size());
    for (const auto* ack : orderedAcks) {
      const auto boot = providerBootByName.find(ack->providerName.toUri());
      if (boot == providerBootByName.end())
        return reject("REQUESTER_ACK_PROVIDER_BOOT_MISSING");
      requesterSamples.push_back(snapshotAckTelemetry(*ack, nowMs, boot->second));
    }
  }
  catch (const std::exception&) {
    return reject("REQUESTER_ACK_TELEMETRY_INVALID");
  }

  try {
    return buildNativePlacementObservationSnapshotV4(
      context, closure.digest, verifiedOffers, requesterSamples,
      planningCache, maxCandidates, nowMs, modelGraph, requestTransferProfile, initialRequest,
      tokenInputName);
  }
  catch (const std::exception&) {
    return reject("V4_SNAPSHOT_BUILD_REJECTED");
  }
}

NativePlannedRequest planNativeRequestCooperative(
  const NativeRequestRuntime& runtime, const NativeRequestOptions& options,
  const NativeInspectedModel& model, const NativeEncodedRequest& encoded,
  const CooperativeModelSplitStrategy& splitter,
  const CooperativePlacementStrategy& placement,
  const NativeRequestPreparation& preparation, const NativeOfferAdmission& admission,
  const ndn_service_framework::CollaborationAckClosure& closure,
  const NativeRequestControl& control, std::uint64_t wireDeadlineMs,
  std::shared_ptr<const std::atomic<bool>> cancelled,
  const NativeConversationTurn* conversationTurn,
  const NativePlacementProbeRoundV1* placementProbeRound)
{
  return planNativeRequestCooperative(runtime, options, model, encoded, splitter,
    placement, preparation, admission, closure, control, wireDeadlineMs,
    std::move(cancelled), conversationTurn, placementProbeRound, nullptr);
}

NativePlannedRequest planNativeRequestCooperative(
  const NativeRequestRuntime& runtime, const NativeRequestOptions& options,
  const NativeInspectedModel& model, const NativeEncodedRequest& encoded,
  const CooperativeModelSplitStrategy& splitter,
  const CooperativePlacementStrategy& placement,
  const NativeRequestPreparation& preparation, const NativeOfferAdmission& admission,
  const ndn_service_framework::CollaborationAckClosure& closure,
  const NativeRequestControl& control, std::uint64_t wireDeadlineMs,
  std::shared_ptr<const std::atomic<bool>> cancelled,
  const NativeConversationTurn* conversationTurn,
  const NativePlacementProbeRoundV1* placementProbeRound,
  NativeOfferDecodeCache* decodeCache)
{
  const NativeStrategyPorts ports{splitter, placement, splitter.identity(), placement.identity()};
  return planNativeRequestImpl(runtime, options, model, encoded, ports, preparation,
                               admission, closure, control, wireDeadlineMs,
                               std::move(cancelled), conversationTurn,
                               placementProbeRound, false, decodeCache);
}
} // namespace ndnsf::di
