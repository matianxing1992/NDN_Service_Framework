#include "NDNSF-DistributedInference/cpp/ndnsf-di/NdnsfCollaborationDependencyIo.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/RuntimeTiming.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/request-work-statistics.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativePhaseTiming.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/collaboration-work-observer.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/member-poll-wakeup.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/pipeline-activation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/pipeline-recovery.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/work-ready-notification.hpp"
#include "ndn-service-framework/ProducerDataNaming.hpp"

#include <ndn-cxx/util/scope.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <exception>
#include <functional>
#include <future>
#include <limits>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace ndnsf::di {
namespace {

using CollaborationTransferMetrics =
  ndn_service_framework::CollaborationTransferMetrics;

// Bound simultaneous bursts at the receiving Face as well as retained wire bytes.
std::uint64_t
tensorReadWindow(const DependencyEdge& edge, std::uint64_t wireLimit, bool membersOnly)
{
  const auto packets = wireLimit / ndn::MAX_NDN_PACKET_SIZE;
  // Fixed TP contributions are published together. Reserve by bytes, including
  // the manifest and its pages, instead of dividing a fixed packet window.
  if (edge.operationKind == "TENSOR_PARTIAL")
    return packets;
  // Bound queued MAC validation for large sparse returns.
  return membersOnly ? std::min<std::uint64_t>(packets, 32) : packets;
}

std::uint64_t
inferenceEpochForEdge(const DependencyEdge& edge)
{
  return edge.namingOperationStride == 0 ? 0 : edge.round / edge.namingOperationStride;
}

std::uint64_t
publicationInferenceEpochForEdge(const DependencyEdge& edge)
{
  const auto targetEpoch = inferenceEpochForEdge(edge);
  // Feedback names the next consumer epoch; publication belongs to its producer.
  return edge.operationKind == "TOKEN_FEEDBACK" && targetEpoch > 0
    ? targetEpoch - 1 : targetEpoch;
}

bool
isCanonicalYoloMergeInput(const DependencyEdge& edge)
{
  auto consumerRole = edge.consumerRole;
  while (!consumerRole.empty() && consumerRole.front() == '/') {
    consumerRole.erase(consumerRole.begin());
  }
  return consumerRole == "Merge" && edge.tensors.size() == 1 &&
    edge.tensors.front().rfind("/model/model.23/one2one_", 0) == 0;
}

void
validateCanonicalYoloMergeInput(const DependencyEdge& edge,
                                const TensorBundle& bundle,
                                const std::shared_ptr<NativeWorkStatistics>& workStatistics)
{
  if (!isCanonicalYoloMergeInput(edge)) {
    return;
  }
  if (!isEncodedTensorBundle(bundle.payload)) {
    throw std::runtime_error(
      "YOLO_MERGE_DEPENDENCY_NOT_ENCODED: " + edge.tensors.front());
  }
  NativeWorkScope work(workStatistics, "dependency-merge-validation",
                       NativeWorkKind::LOCAL);
  const auto tensors = decodeTensorBundle(bundle.payload, workStatistics);
  auto expectedNames = edge.bundleTensorNames.empty() ?
    edge.tensors : edge.bundleTensorNames;
  auto actualNames = std::vector<std::string>{};
  actualNames.reserve(tensors.size());
  for (const auto& tensor : tensors) {
    actualNames.push_back(tensor.name);
  }
  std::sort(expectedNames.begin(), expectedNames.end());
  std::sort(actualNames.begin(), actualNames.end());
  auto endpointNames = edge.tensors;
  std::sort(endpointNames.begin(), endpointNames.end());
  if (std::adjacent_find(expectedNames.begin(), expectedNames.end()) !=
        expectedNames.end() ||
      std::adjacent_find(endpointNames.begin(), endpointNames.end()) !=
        endpointNames.end() ||
      !std::all_of(expectedNames.begin(), expectedNames.end(), [] (const auto& name) {
        return name.rfind("/model/model.23/one2one_", 0) == 0;
      }) ||
      !std::all_of(endpointNames.begin(), endpointNames.end(), [&] (const auto& name) {
        return std::binary_search(expectedNames.begin(), expectedNames.end(), name);
      }) ||
      actualNames != expectedNames) {
    throw std::runtime_error(
      "YOLO_MERGE_DEPENDENCY_TENSOR_SELECTION_MISMATCH: " + edge.tensors.front());
  }
}

const GroupMemberV1*
memberForRank(const GroupCapabilityV1& capability,
              const std::string& producerRank)
{
  const auto member = std::find_if(
    capability.orderedMembers.begin(), capability.orderedMembers.end(),
    [&producerRank] (const auto& item) {
      return std::to_string(item.rank) == producerRank;
    });
  return member == capability.orderedMembers.end() ? nullptr : &*member;
}

void
addTransferMetric(std::optional<std::size_t>& target,
                  const std::optional<std::size_t>& value)
{
  if (!value) {
    return;
  }
  target = target.value_or(0) + *value;
}

void
mergeTransferMetrics(CollaborationTransferMetrics& target,
                     const CollaborationTransferMetrics& source)
{
  addTransferMetric(target.transportPayloadBytes, source.transportPayloadBytes);
  addTransferMetric(target.metadataBytes, source.metadataBytes);
  addTransferMetric(target.wireBytes, source.wireBytes);
  addTransferMetric(target.interestCount, source.interestCount);
  addTransferMetric(target.retryCount, source.retryCount);
  target.manifestCertificateValidations += source.manifestCertificateValidations;
  target.manifestVerifiedMembers += source.manifestVerifiedMembers;
  target.manifestControlWireBytes += source.manifestControlWireBytes;
  if (source.localCopyBytes) {
    target.localCopyBytes = target.localCopyBytes.value_or(0) +
      *source.localCopyBytes;
  }
}

void
populateLineageObservation(StageTransferObservation& observation,
                           const std::optional<GenerationEpochLineageV1>& lineage)
{
  observation.lineagePresent = false;
  observation.lineageIdentity.clear();
  observation.transitionKind.clear();
  observation.positionDigest.clear();
  if (lineage) {
    observation.lineagePresent = true;
    observation.positionDigest = lineage->positionDigest;
    observation.transitionKind = lineage->transitionKind;
    observation.lineageIdentity = lineage->requestId + "|" +
      lineage->generationId + "|" + std::to_string(lineage->streamEpoch) +
      "|" + std::to_string(lineage->inferenceEpoch) + "|" +
      lineage->transitionKind + "|" + lineage->positionDigest + "|" +
      lineage->producerRole + "|" + lineage->consumerRole + "|" +
      std::to_string(lineage->operationIndex);
  }
}

void
attachTransferObservation(const DependencyEdge& edge,
                          const TensorBundle& bundle,
                          const std::string& direction,
                          const CollaborationTransferMetrics& metrics,
                          bool collect)
{
  if (!collect) return;
  if (!bundle.transferObservation) {
    bundle.transferObservation = std::make_shared<StageTransferObservation>();
  }
  auto& observation = *bundle.transferObservation;
  observation.edgeScope = edge.scope;
  observation.plannedDataName = edge.plannedDataName;
  observation.actualDataName = metrics.actualDataName;
  observation.direction = direction;
  observation.phase = canonicalStagePhase(edge.operationKind);
  observation.identity = edge.requestId + "|" +
    std::to_string(edge.attemptEpoch) + "|" + edge.scope + "|" +
    edge.plannedDataName + "|" + direction + "|" + edge.operationKind +
    "|" + std::to_string(edge.round) + "|" +
    std::to_string(edge.microbatch);
  const auto metadata = inspectTensorBundleForTransfer(bundle);
  populateLineageObservation(observation, metadata.lineage);
  if (!observation.lineageIdentity.empty()) {
    observation.identity += "|" + observation.lineageIdentity;
  }
  observation.tensorBytes = metadata.tensorBytes;
  observation.encodedPayloadBytes = bundle.payload.size();
  observation.transportPayloadBytes = metrics.transportPayloadBytes;
  observation.metadataBytes = metrics.metadataBytes;
  observation.wireBytes = metrics.wireBytes;
  observation.interestCount = metrics.interestCount;
  observation.retryCount = metrics.retryCount;
  if (metrics.localCopyBytes) {
    observation.transportLocalCopyBytes = metrics.localCopyBytes;
  }
}

void
observeNetworkTransfer(const std::shared_ptr<NativeWorkStatistics>& statistics,
                       std::uint64_t epoch, NativeNetworkTransferKind kind,
                       const CollaborationTransferMetrics& metrics,
                       const StageTransferObservation* observation = nullptr) noexcept
{
  if (!statistics) return;
  statistics->observeNetworkTransfer(epoch, kind,
    observation ? std::string_view(observation->transitionKind) : std::string_view{},
    observation ? std::optional<std::size_t>(observation->tensorBytes) : std::nullopt,
    metrics.wireBytes, metrics.interestCount, metrics.retryCount);
}

std::string
producerRankForEdge(const GroupCapabilityV1& capability,
                    const DependencyEdge& edge)
{
  if (!edge.producerProvider.empty()) {
    const ndn::Name producer(edge.producerProvider);
    const auto member = std::find_if(
      capability.orderedMembers.begin(), capability.orderedMembers.end(),
      [&producer] (const auto& item) {
        return ndn::Name(item.provider) == producer;
      });
    if (member != capability.orderedMembers.end()) {
      if (!edge.collectiveProducerRank.empty() &&
          edge.collectiveProducerRank != std::to_string(member->rank))
        throw std::runtime_error("tensor Producer rank conflicts with its complete namespace");
      return std::to_string(member->rank);
    }
    throw std::runtime_error("tensor Producer is not present in the capability");
  }
  return edge.collectiveProducerRank;
}

std::optional<ProviderGroupCoordinator::MemberBinding>
findProducerForEdge(const ProviderGroupCoordinator& coordinator, const DependencyEdge& edge)
{
  if (edge.producerProvider.empty()) {
    return coordinator.findMemberBinding(std::string_view(edge.collectiveProducerRank));
  }
  const auto producer = coordinator.findMemberBindingByProviderUri(edge.producerProvider);
  if (!producer) {
    throw std::runtime_error("tensor Producer is not present in the capability");
  }
  if (!edge.collectiveProducerRank.empty() && edge.collectiveProducerRank != producer->rank) {
    throw std::runtime_error("tensor Producer rank conflicts with its complete namespace");
  }
  return producer;
}

GroupOperationV1
operationForEdge(const ProviderGroupCoordinator& coordinator,
                 std::uint64_t operationIndex,
                 const std::shared_ptr<NativeWorkStatistics>& workStatistics)
{
  // Reuse the coordinator-owned capability lookup while keeping the transport's
  // existing work-statistics owner for the shared lookup metric.
  return coordinator.findOperation(operationIndex, workStatistics);
}

bool
dependencyObjectTraceEnabled()
{
  const auto enabled = [] (const char* key) {
    const auto* value = std::getenv(key);
    return value != nullptr && *value != '\0' && *value != '0';
  };
  return enabled("NDNSF_DI_RUNTIME_TIMING") ||
         enabled("NDNSF_DI_DEPENDENCY_OBJECT_TRACE");
}

std::uint64_t
nowEpochMs()
{
  return static_cast<std::uint64_t>(std::chrono::duration_cast<
    std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
}

std::string
canonicalSha256(std::string value)
{
  if (value.compare(0, 7, "sha256:") != 0) {
    value = "sha256:" + value;
  }
  return value;
}

bool
isGenericNameComponent(const ndn::name::Component& component, std::string_view value)
{
  if (component.type() != ndn::tlv::GenericNameComponent ||
      component.value_size() != value.size()) {
    return false;
  }
  if (value.empty()) {
    return true;
  }
  const auto* bytes = reinterpret_cast<const char*>(component.value());
  return std::string_view(bytes, component.value_size()) == value;
}

bool
isCanonicalDecimalComponent(const ndn::name::Component& component, std::uint64_t value)
{
  // std::to_chars produces the same canonical decimal spelling as to_string()
  // without allocating a temporary string or Name component.
  std::array<char, std::numeric_limits<std::uint64_t>::digits10 + 1> buffer;
  const auto converted = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
  if (converted.ec != std::errc{}) {
    return false;
  }
  return isGenericNameComponent(component,
    std::string_view(buffer.data(), static_cast<std::size_t>(converted.ptr - buffer.data())));
}

ndn::Name
exactTensorSegmentName(const DependencyEdge& edge, std::size_t segment,
                       const ndn::Name& plannedName)
{
  if (edge.plannedDataName.empty() || edge.maxSegments == 0 ||
      segment >= edge.maxSegments) {
    throw std::invalid_argument("V3 tensor segment is outside mayPublish/mustFetch");
  }
  return makeTensorSegmentDataName(plannedName, segment);
}

ndn_service_framework::SegmentManifestScope
tensorManifestScope(const DependencyEdge& edge, const ndn::Name& producer,
                    const ndn::Name& plannedName)
{
  using namespace ndn_service_framework;
  SegmentManifestScope scope{producer, plannedName};
  const auto binding = makeNamingDigestComponent(edge.executionObjectDigest);
  if (binding.value_size() != scope.bindingDigest.size()) {
    throw std::invalid_argument("invalid tensor manifest binding");
  }
  std::copy(binding.value_begin(), binding.value_end(), scope.bindingDigest.begin());
  return scope;
}

struct ValidatedTensorNames
{
  ndn::Name plannedName;
  ndn::Name manifestName;
};

ValidatedTensorNames
validateTensorReference(const DependencyEdge& edge, const GroupMemberV1& member,
                        const ndn::Name& producerName,
                        const GroupCapabilityV1& capability, const GroupOperationV1& operation,
                        const std::shared_ptr<NativeWorkStatistics>& statistics = {},
                        bool directionMac = false)
{
  NativeWorkScope validationWork(statistics, "tensor-reference-validate", NativeWorkKind::LOCAL);
  using namespace ndn_service_framework;
  if (!edge.declaredByV3 || edge.tensors.size() != 1 || edge.producerRole.empty() ||
      edge.endpointDigest.size() != 71 || edge.endpointDigest.substr(0, 7) != "sha256:" ||
      edge.namingOperationStride > (1U << 20) ||
      edge.round != edge.collectiveOperationIndex || edge.plannedDataName.empty())
    throw std::invalid_argument("C04 tensor reference is incomplete");
  const auto* geometry = edge.segmentManifest ? &*edge.segmentManifest : nullptr;
  const bool sealedMembers = geometry && geometry->memberBytes != 0;
  if (sealedMembers && !edge.memberOnlyDataPlane)
    throw std::invalid_argument("sealed directional transfer lost its authentication mode");
  if (edge.memberOnlyDataPlane) {
    const bool expert = edge.operationKind == "EXPERT_RETURN" ||
                        edge.operationKind == "EXPERT_DISPATCH";
    const auto members = capability.orderedMembers.size();
    const bool shared = sealedMembers && capability.groupMac && edge.namingOperationStride &&
                        edge.operationKind == "TENSOR_PARTIAL" && edge.consumerRoles.size() > 1;
    if (!geometry || edge.inlineFirstSegment ||
        (!shared && (members != 2 || edge.consumerRoles.size() != 1)) ||
        std::find(edge.consumerRoles.begin(), edge.consumerRoles.end(), edge.consumerRole) ==
          edge.consumerRoles.end() ||
        edge.expectedSegments < ((directionMac || sealedMembers) ? 1U : 2U) ||
        edge.expectedBytes == 0 || !member.supportsEdgeSalt ||
        capability.wrappedEdgeSaltDigestByProvider.size() != members)
      throw std::invalid_argument("exact transfer lacks geometry or edge authority");
    if (sealedMembers) {
      // Each caller already resolved this operation from the admitted capability.
      if (directionMac || geometry->discoverSourceSegments ||
          (!detail::isPipelineActivationTransfer(edge.operationKind) &&
           edge.operationKind != "TENSOR_PARTIAL") ||
          geometry->segmentPayloadBytes == 0 ||
          geometry->segmentPayloadBytes > ndn::MAX_NDN_PACKET_SIZE ||
          edge.expectedBytes != geometry->memberBytes ||
          edge.expectedBytes > operation.maxBytes ||
          edge.expectedSegments != geometry->sourceSegments ||
          edge.expectedSegments != 1 + (edge.expectedBytes - 1) / geometry->segmentPayloadBytes ||
          operation.producerRanks.size() != 1 ||
          operation.producerRanks.front() != std::to_string(member.rank) ||
          operation.consumerRanks.size() != edge.consumerRoles.size() ||
          std::find(operation.consumerRanks.begin(), operation.consumerRanks.end(),
                    operation.producerRanks.front()) != operation.consumerRanks.end())
        throw std::invalid_argument("tensor direction or sealed geometry mismatch");
    }
    else if (!expert || !geometry->discoverSourceSegments) {
      throw std::invalid_argument("only an admitted expert dispatch can derive member geometry");
    }
  }
  // The sealed projection may carry the exact Name TLV it already built. Reuse
  // it only for the same canonical URI; a stale or aliased public name keeps
  // the ordinary URI parse and undergoes the same checks as before.
  const bool reuseProjected =
    edge.projectedTensorName && edge.projectedTensorName->uri() == edge.plannedDataName;
  ndn::Name plannedName = reuseProjected
    ? ndn::Name(edge.projectedTensorName->wire())
    : ndn::Name(edge.plannedDataName);
  const auto prefixSize = producerName.size();
  const auto suffixOffset = prefixSize + 2;
  // Validate the trusted Producer prefix and the fixed NDNSF-DI/tensor envelope
  // in place; getSubName() would copy the suffix Name on the validation path.
  const bool tensorPrefix =
    !producerName.empty() && producerName.isPrefixOf(plannedName) &&
    plannedName.size() >= suffixOffset + 1 &&
    isGenericNameComponent(plannedName.get(prefixSize), "NDNSF-DI") &&
    isGenericNameComponent(plannedName.get(prefixSize + 1), "tensor");
  const auto suffixSize = tensorPrefix ? plannedName.size() - suffixOffset : 0;
  const bool n5 = tensorPrefix &&
    isGenericNameComponent(plannedName.get(suffixOffset), "request");
  static const ndn::name::Component kManifestComp("MANIFEST");
  static const auto canonicalManifestSuffix =
    ndn::Name().append(kManifestComp).toUri(ndn::name::UriFormat::CANONICAL);
  const std::string_view manifestUri(edge.manifestDataName);
  const std::string_view plannedUri(edge.plannedDataName);
  const bool manifestMatchesSuffix = manifestUri.substr(0, plannedUri.size()) == plannedUri &&
    (manifestUri.substr(plannedUri.size()) == canonicalManifestSuffix ||
     manifestUri.substr(plannedUri.size()) == "/MANIFEST");
  // Exact members never request a root. Only materialize its Name for a
  // noncanonical URI comparison or when the transport needs the root.
  ndn::Name manifestName;
  if (!edge.memberOnlyDataPlane || !manifestMatchesSuffix) {
    manifestName = plannedName;
    manifestName.append(kManifestComp);
  }
  if (!tensorPrefix || (!n5 && suffixSize != 18) ||
      (!manifestMatchesSuffix && ndn::Name(edge.manifestDataName) != manifestName))
    throw std::invalid_argument("C04 tensor reference category or Producer mismatch");
  if ((n5 || !edge.namingCapabilityDigest.empty()) &&
      edge.namingCapabilityDigest != canonicalSha256(capability.capabilityDigest))
    throw std::invalid_argument("C04 tensor reference protection capability mismatch");
  const auto stride = edge.namingOperationStride;
  const auto round = stride == 0 ? 0 : edge.round / stride;
  const auto index = stride == 0 ? edge.round : edge.round % stride;
  const auto publicationRound = tensorPublicationRound(edge.operationKind, round,
                                                        edge.namingCapabilityDigest);
  // The same semantic facts the producer named, rebuilt from the sealed edge; the endpoint digest is not part of
  // the representation, so a consumer cannot be made to depend on transport sizing or on the plan digest.
  NativeTensorSemanticFacts facts;
  facts.requestId = edge.requestId;
  facts.attempt = edge.attemptEpoch;
  facts.round = round;
  facts.index = index;
  facts.phase = stride == 0 ? "execute" : (publicationRound == 0 ? "prefill" : "continuation");
  facts.role = edge.producerRole;
  facts.step = edge.namingStepId;
  facts.layerBegin = edge.namingLayerBegin;
  facts.layerEnd = edge.namingLayerEnd;
  facts.port = edge.namingPortId;
  facts.operation = edge.operationKind;
  facts.rank = member.rank;
  facts.microbatch = edge.microbatch;
  facts.tensorId = edge.tensors.front();
  facts.tensorDigest = edge.tensorDigest;
  facts.layoutDigest = edge.layoutDigest;
  facts.targetLayoutDigest = edge.collectiveTargetLayoutDigest;
  facts.securityProfile = edge.securityProfile;
  // Framing facts come from the sealed edge: the plan-time segment bound, the selected bundle and the inline rule.
  facts.segmentCount = edge.maxSegments;
  facts.bundleTensorNamesDigest = computeTensorBundleNamesDigest(edge);
  facts.inlineFirstSegment = edge.inlineFirstSegment ? 1 : 0;
  facts.segmentManifest = edge.segmentManifest;
  facts.namingCapabilityDigest = edge.namingCapabilityDigest;
  facts.publicRequestId = edge.publicRequestId;
  const auto commitment = computeTensorRepresentationCommitmentComponent(facts);
  const auto suffixAt = [&plannedName, suffixOffset] (std::size_t index)
                          -> const ndn::name::Component& {
    return plannedName.get(suffixOffset + index);
  };
  if (n5) {
    // N5 fixed schema: request/<R>/attempt/<A>/round/<Round>/phase/<P>/role/<Role>/step/<Step>
    //   /layers/<L0>/<L1>/op/<Op>/rank/<Rank>/batch/<M>/port/<Port>/rep/<RepresentationId>
    static const std::array<std::string_view, 6> kN5Markers{
      "request", "attempt", "round", "phase", "role", "step"};
    if (suffixSize != 25)
      throw std::invalid_argument("C04 N5 tensor reference field count mismatch");
    for (std::size_t idx = 0; idx < kN5Markers.size(); ++idx)
      if (!isGenericNameComponent(suffixAt(idx * 2), kN5Markers[idx]))
        throw std::invalid_argument("C04 N5 tensor reference field order mismatch");
    const bool requestIdMatches = edge.publicRequestId.empty()
      ? isGenericNameComponent(suffixAt(1), edge.requestId)
      : suffixAt(1) == makePublicNamingLabelComponent(edge.publicRequestId);
    if (!requestIdMatches ||
        !isCanonicalDecimalComponent(suffixAt(3), edge.attemptEpoch) ||
        !isCanonicalDecimalComponent(suffixAt(5), publicationRound) ||
        !isGenericNameComponent(suffixAt(7), facts.phase) ||
        !isGenericNameComponent(suffixAt(9), edge.producerRole) ||
        !isGenericNameComponent(suffixAt(11), edge.namingStepId) ||
        !isGenericNameComponent(suffixAt(12), "layers"))
      throw std::invalid_argument("C04 N5 tensor reference readable fields mismatch");
    if (edge.namingLayerEnd == 0) {
      if (!isGenericNameComponent(suffixAt(13), "none") ||
          !isGenericNameComponent(suffixAt(14), "none"))
        throw std::invalid_argument("C04 N5 tensor reference layer interval mismatch");
    }
    else if (!isCanonicalDecimalComponent(suffixAt(13), edge.namingLayerBegin) ||
             !isCanonicalDecimalComponent(suffixAt(14), edge.namingLayerEnd)) {
      throw std::invalid_argument("C04 N5 tensor reference layer interval mismatch");
    }
    if (!isGenericNameComponent(suffixAt(15), "op") ||
        !isGenericNameComponent(suffixAt(16), edge.operationKind) ||
        !isGenericNameComponent(suffixAt(17), "rank") ||
        !isCanonicalDecimalComponent(suffixAt(18), member.rank) ||
        !isGenericNameComponent(suffixAt(19), "batch") ||
        !isCanonicalDecimalComponent(suffixAt(20), edge.microbatch) ||
        !isGenericNameComponent(suffixAt(21), "port") ||
        !isGenericNameComponent(suffixAt(22), edge.namingPortId) ||
        !isGenericNameComponent(suffixAt(23), "rep") ||
        suffixAt(24) != commitment)
      throw std::invalid_argument("C04 N5 tensor reference commitment mismatch");
    checkNamingNameSize(plannedName);
    return {std::move(plannedName), std::move(manifestName)};
  }
  static const std::array<std::string_view, 8> kLegacyMarkers{
    "REQUEST", "ATTEMPT", "ROUND", "POSITION",
    "OP", "INDEX", "RANK", "BATCH"};
  for (std::size_t i = 0; i < kLegacyMarkers.size(); ++i)
    if (!isGenericNameComponent(suffixAt(i * 2), kLegacyMarkers[i]))
      throw std::invalid_argument("C04 tensor reference field order mismatch");
  if (suffixAt(1) != makeNamingLabelComponent(
        ndn::Name(edge.requestId).toUri(ndn::name::UriFormat::CANONICAL)) ||
      !isCanonicalDecimalComponent(suffixAt(3), edge.attemptEpoch) ||
      !isCanonicalDecimalComponent(suffixAt(5), round) ||
      suffixAt(7) != makeNamingLabelComponent(edge.producerRole) ||
      !isGenericNameComponent(suffixAt(9), edge.operationKind) ||
      !isCanonicalDecimalComponent(suffixAt(11), index) ||
      !isCanonicalDecimalComponent(suffixAt(13), member.rank) ||
      !isCanonicalDecimalComponent(suffixAt(15), edge.microbatch) ||
      suffixAt(16) != makeNamingLabelComponent(edge.tensors.front()) ||
      suffixAt(17) != commitment)
    throw std::invalid_argument("C04 tensor readable fields or commitment mismatch");
  checkNamingNameSize(plannedName);
  return {std::move(plannedName), std::move(manifestName)};
}

std::uint64_t
remainingDeadlineMs(std::chrono::steady_clock::time_point deadline)
{
  const auto now = std::chrono::steady_clock::now();
  if (now >= deadline) {
    return 0;
  }
  return static_cast<std::uint64_t>(std::max<std::int64_t>(
    1, std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count()));
}

void
logDependencyObject(const std::string& sessionId,
                    const DependencyEdge& edge,
                    const char* direction,
                    std::size_t payloadBytes,
                    const char* status,
                    std::size_t encodedPayloadBytes = 0)
{
  if (!dependencyObjectTraceEnabled()) {
    return;
  }
  std::ostringstream record;
  record << "NDNSF_DI_DEPENDENCY_OBJECT"
         << " session=" << sessionId
         // The fetch receipt logs the transport scope when one is declared;
         // use the same spelling so the oracle can bind receipts to objects.
         << " scope=" << (edge.transportScope.empty() ? edge.scope : edge.transportScope)
         << " producer=" << edge.producerRole
         << " consumer=" << edge.consumerRole
         << " direction=" << direction
         << " payload_bytes=" << payloadBytes
         << " encoded_payload_bytes=" << (encodedPayloadBytes == 0 ?
                                             payloadBytes : encodedPayloadBytes)
         << " planned_name=" << (edge.plannedDataName.empty() ? "none" : edge.plannedDataName)
         << " status=" << status;
  logRuntimeEvidence(record.str());
}

struct FetchQueueTiming
{
  std::optional<std::int64_t> rootNs;
  std::optional<std::int64_t> membersNs;
};

void
logDependencyStageMarker(const char* status,
                         const std::string& sessionId,
                         const DependencyEdge& edge,
                         const ndn::Name& provider,
                         const FetchQueueTiming* timing = nullptr)
{
  if (!isRuntimeEvidenceEnabled()) return;
  const auto steadyUs = std::chrono::duration_cast<std::chrono::microseconds>(
    std::chrono::steady_clock::now().time_since_epoch()).count();
  std::ostringstream record;
  record << "NDNSF_DI_PROVIDER_STAGE"
         << " stage=DEPENDENCY_FETCH"
         << " status=" << status
         // The coordinator session is attempt-scoped (request/attempt),
         // while the provider-stage identity is the authenticated request
         // identity shared by Selection and the other stage markers.
         << " requestId=" << (edge.requestId.empty() ? sessionId : edge.requestId)
         << " provider=" << provider.toUri()
         << " role=" << edge.consumerRole
         << " planDigest=" << edge.planDigest
         << " attemptEpoch=" << edge.attemptEpoch
         << " steady_us=" << steadyUs
         << " sessionId=" << sessionId
         << " scope=" << edge.scope
         << " plannedName=" << (edge.plannedDataName.empty() ? "none" : edge.plannedDataName)
         << " operationIndex=" << edge.collectiveOperationIndex
         << " round=" << edge.round
         << " microbatch=" << edge.microbatch;
  if (timing && timing->rootNs)
    record << " root_queue_ns=" << *timing->rootNs;
  if (timing && timing->membersNs)
    record << " members_queue_ns=" << *timing->membersNs;
  logRuntimeEvidence(record.str());
}

using ExactOperation = ndn_service_framework::ServiceProvider::ExactDataFetchOperation;
using ReadClock = std::chrono::steady_clock;
using ProgressDeadline = std::atomic<ReadClock::duration::rep>;

struct AuthorizedTensorRead
{
  GroupOperationV1 operation;
  std::string producerRank;
  const GroupMemberV1* producer = nullptr;
  ReadClock::time_point deadline;
  std::shared_ptr<detail::ActivationPublicationWait> publication;
  ndn::Name plannedName;
  ndn::Name manifestName;
  ndn::Name producerName;
};

struct PrefetchReadyNotification
{
  detail::WorkReadyNotification result;
  std::atomic_bool neededByStep{false};
};

} // namespace

TensorSegmentManifestGeometry
exactMemberGeometry(const DependencyEdge& edge, std::size_t encodedBytes, bool packedExpert)
{
  if (!edge.segmentManifest || !encodedBytes || !edge.maxSegments ||
      (packedExpert && !edge.segmentManifest->discoverSourceSegments))
    throw std::invalid_argument("invalid exact member geometry");
  std::size_t capacity = edge.segmentManifest->segmentPayloadBytes;
  if (packedExpert || edge.segmentManifest->memberBytes) {
    const auto& projected = edge.projectedTensorName;
    const auto last = edge.maxSegments - 1;
    const auto nameBytes = projected && projected->uri() == edge.plannedDataName
      ? projected->segmentWireSize(last)
      : makeTensorSegmentDataName(ndn::Name(edge.plannedDataName), last).wireEncode().size();
    const auto limit = ProviderGroupCoordinator::memberCapacity(nameBytes, packedExpert);
    if (packedExpert) {
      if (!limit) throw std::invalid_argument("DI_EP_NAME_TOO_LONG");
      capacity = limit;
    }
    else if (std::min(capacity, encodedBytes) > limit)
      throw std::invalid_argument("DI_TENSOR_MEMBER_TOO_LARGE");
  }
  if (!capacity || capacity > ndn::MAX_NDN_PACKET_SIZE)
    throw std::invalid_argument("invalid exact member payload");
  const auto count = 1 + (encodedBytes - 1) / capacity;
  const auto& sealed = *edge.segmentManifest;
  if ((!packedExpert && !sealed.memberBytes && count < 2) ||
      count > edge.maxSegments || count > sealed.sourceSegments ||
      (edge.expectedSegments && count != edge.expectedSegments) ||
      (sealed.memberBytes && (sealed.memberBytes != encodedBytes ||
                              count != sealed.sourceSegments || sealed.discoverSourceSegments)))
    throw std::invalid_argument("member geometry exceeds its admitted contract");
  // Packed expert replies balance the final slice. Ordinary members retain
  // the exact segment size sealed by the plan.
  if (packedExpert) capacity = 1 + (encodedBytes - 1) / count;
  return {static_cast<std::uint32_t>(count), static_cast<std::uint32_t>(capacity)};
}

struct TensorReadCredit
{
  std::string producer;
  std::uint64_t bytes;
};

std::shared_ptr<const TensorReadCredit>
NdnsfCollaborationDependencyIo::reserveRead(const DependencyEdge& edge)
{
  if (!edge.segmentManifest || !edge.useNdnsfDataV1 || !m_groupCoordinator ||
      !m_groupCoordinator->hasCapability()) return {};
  const auto budget = std::min<std::uint64_t>(m_groupCoordinator->capability().maxInflightBytes,
                                              64ULL << 20);
  if (budget < ndn::MAX_NDN_PACKET_SIZE)
    throw std::length_error("tensor read cannot reserve one packet");
  const auto& shape = *edge.segmentManifest;
  const auto sources = edge.memberOnlyDataPlane && edge.expectedSegments
    ? edge.expectedSegments : shape.sourceSegments;
  using ndn_service_framework::SegmentManifestVerifier;
  if (!sources || sources > SegmentManifestVerifier::MAX_SOURCE_PACKETS)
    throw std::invalid_argument("invalid tensor credit geometry");
  const auto packets = sources + (edge.memberOnlyDataPlane ? 0 :
    1 + SegmentManifestVerifier::pageCountFor(static_cast<std::uint32_t>(sources)));
  // Core also enforces the actual aggregate wire limit. A short tail need
  // not occupy a full packet when the entire budget belongs to this read.
  const auto bytes = std::min<std::uint64_t>(budget, packets * ndn::MAX_NDN_PACKET_SIZE);
  std::lock_guard lock(m_readMutex);
  auto available = budget;
  for (auto it = m_reads.begin(); it != m_reads.end();) {
    if (auto active = it->lock()) {
      if (active->producer == edge.producerProvider) available -= std::min(available, active->bytes);
      ++it;
    }
    else it = m_reads.erase(it);
  }
  if (bytes > available) throw ReadCreditExhausted();
  auto credit = std::make_shared<const TensorReadCredit>(
    TensorReadCredit{edge.producerProvider, bytes});
  m_reads.push_back(credit);
  return credit;
}

struct NdnsfCollaborationDependencyIo::PendingRoot
{
  struct ReadSnapshot
  {
    ReadSnapshot(const std::string& sessionId, const DependencyEdge& edge)
      : sessionId(sessionId)
      , edge(edge)
    {
    }

    std::string sessionId;
    DependencyEdge edge;
  };
  // The projection seals the endpoint. Include the concrete read's local
  // admission limits and tensor selection as well as its immutable name.
  static bool
  sameRead(const ReadSnapshot& a, const ReadSnapshot& b)
  {
    const auto identity = [](const DependencyEdge& e) {
      return std::tie(e.requestId, e.attemptEpoch, e.planDigest, e.endpointDigest,
                      e.executionObjectDigest, e.manifestContractDigest, e.round,
                      e.plannedDataName, e.manifestDataName, e.scope, e.transportScope,
                      e.producerProvider, e.producerRole, e.consumerRole, e.consumerRoles,
                      e.collectiveOperationIndex, e.collectiveProducerRank, e.operationKind,
                      e.tensors, e.bundleTensorNames, e.tensorDigest, e.layoutDigest,
                      e.collectiveSourceLayoutDigest, e.collectiveTargetLayoutDigest,
                      e.collectiveTensorDigest, e.microbatch, e.namingOperationStride,
                      e.securityProfile, e.namingCapabilityDigest, e.publicRequestId,
                      e.segmentManifest, e.inlineFirstSegment, e.expectedSegments, e.expectedBytes,
                      e.maxSegments, e.noProgressDeadlineMs, e.hardDeadlineMs);
    };
    return a.sessionId == b.sessionId && identity(a.edge) == identity(b.edge);
  }

  // All subscribers share one issuance barrier, with one observer each.
  struct FirstRead
  {
    void
    attach(const std::shared_ptr<detail::WorkReadyNotification>& next)
    {
      {
        std::lock_guard lock(mutex);
        if (!reported) {
          listeners.push_back(next);
          return;
        }
      }
      next->complete();
    }

    void
    complete(std::exception_ptr error)
    {
      decltype(listeners) notify;
      {
        std::lock_guard lock(mutex);
        if (reported) return;
        if (error) result.set_exception(error);
        else result.set_value();
        reported = true;
        notify.swap(listeners);
      }
      for (const auto& listener : notify) listener->complete();
    }

    std::mutex mutex;
    bool reported = false;
    std::promise<void> result;
    std::shared_future<void> started = result.get_future().share();
    std::vector<std::shared_ptr<detail::WorkReadyNotification>> listeners;
  };

  struct ExactMembers
  {
    // An exact segment wire may share its owner with an inline manifest. The
    // offset and length identify the bounded segment slice as values, so the
    // view stays valid when this owner is moved through the parked request.
    struct Segment
    {
      Segment(ndn::Name exactName, std::vector<std::uint8_t> bytes,
              std::size_t start, std::size_t size)
        : name(std::move(exactName))
        , owner(std::move(bytes))
        , offset(start)
        , length(size)
      {
        if (offset > owner.size() || length > owner.size() - offset) {
          throw std::invalid_argument(
            "exact tensor segment view exceeds its owning wire");
        }
      }

      ndn::span<const std::uint8_t>
      view() const
      {
        return length == 0 ? ndn::span<const std::uint8_t>{} :
          ndn::span<const std::uint8_t>(owner.data() + offset, length);
      }

      ndn::Name name;
      std::vector<std::uint8_t> owner;
      std::size_t offset = 0;
      std::size_t length = 0;
    };

    std::vector<Segment> segments;
    std::vector<std::string> ciphertextDigests;
    std::uint64_t fetchedBytes = 0;
    std::size_t pendingCount = 0;
    std::size_t maximumBatchSize = 0;
    std::size_t batchCalls = 0;
    bool inlineFirstReceived = false;
    detail::NativePhaseTiming timing;
  };

  struct AdmittedManifest
  {
    TensorObjectManifestV1 manifest;
    ReadClock::time_point fetchedAt;
    ReadClock::time_point membersStartedAt;
    CollaborationTransferMetrics metrics;
    ExactMembers exactMembers;
  };

  AuthorizedTensorRead authority;
  std::shared_ptr<ProgressDeadline> progressDeadline;
  std::shared_ptr<std::atomic<bool>> batchCancelled;
  // A deferred root is inserted before its read operation exists. The optional
  // keeps move-only ExactDataFetchOperation lifetime owned by this request.
  std::optional<ExactOperation> operation;
  // One-shot initialization phase. The queue moves and clears it before the
  // executor calls it, so a retired request never borrows the invocation.
  std::function<ExactOperation(PendingRoot&)> arm;
  detail::NativePhaseTiming timing;
  FetchQueueTiming queueTiming;
  std::shared_ptr<detail::WorkReadyNotification> membersReady;
  std::function<std::optional<TensorBundle>(PendingRoot*)> fetch;
  struct Subscriber
  {
    std::shared_ptr<std::promise<TensorBundle>> result;
    std::shared_ptr<PrefetchReadyNotification> readiness;
    std::shared_ptr<const TensorReadCredit> credit;
  };
  std::vector<Subscriber> subscribers;
  std::shared_ptr<const ReadSnapshot> snapshot;
  std::shared_ptr<FirstRead> first;

  void
  succeed(TensorBundle bundle)
  {
    for (auto& subscriber : subscribers) {
      try {
        bundle.readCredit = std::move(subscriber.credit);
        if (&subscriber == &subscribers.back()) subscriber.result->set_value(std::move(bundle));
        else subscriber.result->set_value(bundle);
      }
      catch (...) {
        subscriber.result->set_exception(std::current_exception());
      }
    }
    // An inline completion can inspect the other futures immediately.
    for (auto& subscriber : subscribers) subscriber.readiness->result.complete();
  }

  void
  fail(std::exception_ptr error)
  {
    for (auto& subscriber : subscribers) {
      subscriber.credit.reset();
      subscriber.result->set_exception(error);
    }
    if (first) first->complete(error);
    for (auto& subscriber : subscribers) subscriber.readiness->result.complete();
  }
  std::optional<AdmittedManifest> admittedManifest;
  std::shared_ptr<NativeWorkStatistics> statistics;
  std::shared_ptr<std::atomic_bool> neededByStep;
  // Protected by the prefetch queue mutex. Queued work does not borrow the
  // invocation and can be retired without scheduling the executor again.
  bool queued = false;
  bool running = false;
};

NdnsfCollaborationDependencyIo::PrefetchQueue::PrefetchQueue(
  std::size_t limit, std::shared_ptr<ndn_service_framework::BoundedWorkerPool> sharedReadyWorkers,
  ProviderRoleWorker::DependencyReadySubmitter applicationReady)
  : readLimit(limit)
  , ownsReady(!sharedReadyWorkers && !applicationReady)
  , ready(std::move(sharedReadyWorkers))
  , applicationReady(std::move(applicationReady))
{
  if (ownsReady) {
    ready = std::make_shared<ndn_service_framework::BoundedWorkerPool>(
      "DI ready dependency processing", limit);
    ready->setThreadCount(1);
  }
}

void
NdnsfCollaborationDependencyIo::PrefetchQueue::watch(
  const std::shared_ptr<PendingRoot>& request, bool members)
{
  auto notify = [owner = weak_from_this(), waiting = std::weak_ptr<PendingRoot>(request)] {
    if (const auto queue = owner.lock()) {
      if (auto operation = waiting.lock()) queue->dispatch(std::move(operation));
    }
  };
  if (members && request->membersReady) request->membersReady->subscribe(std::move(notify));
  else request->operation->notifyWhenReadable(std::move(notify));
}

void
NdnsfCollaborationDependencyIo::PrefetchQueue::dispatch(std::shared_ptr<PendingRoot> request)
{
  const auto statistics = request->statistics;
  // The notification can also be delivered inline when the read is already ready.
  const auto notified = statistics ? ReadClock::now() : ReadClock::time_point{};
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (stopped || pendingRoots.count(request) == 0 || request->queued || request->running) return;
    request->queued = true;
  }
  // The application may invoke the continuation inline.
  try {
    const auto submitted = statistics ? ReadClock::now() : ReadClock::time_point{};
    auto task = [weakQueue = weak_from_this(), weakRoot = std::weak_ptr<PendingRoot>(request),
                 notified, submitted] {
      const auto queue = weakQueue.lock();
      if (!queue) return;
      std::shared_ptr<PendingRoot> request;
      {
        std::lock_guard<std::mutex> lock(queue->mutex);
        if (queue->stopped) return;
        request = weakRoot.lock();
        if (!request || !request->queued || queue->pendingRoots.count(request) == 0) return;
        request->queued = false;
        request->running = true;
        ++queue->activeReadyTasks;
      }
      queue->run(std::move(request), notified, submitted);
    };
    bool accepted;
    if (applicationReady) {
      accepted = applicationReady({std::move(task), request->neededByStep});
    }
    else accepted = ready->post(std::move(task));
    if (!accepted) {
      throw std::runtime_error("dependency ready queue is full or stopped");
    }
  }
  catch (...) {
    {
      std::lock_guard lock(mutex);
      if (!request->queued || !pendingRoots.erase(request)) return;
    }
    request->fail(std::current_exception());
  }
}

bool
NdnsfCollaborationDependencyIo::PrefetchQueue::postCompatibility(std::function<void()> task)
{
  if (!blocking) {
    auto workers = std::make_unique<ndn_service_framework::BoundedWorkerPool>(
      "DI compatibility dependency prefetch", readLimit);
    workers->setThreadCount(readLimit);
    blocking = std::move(workers);
  }
  return blocking->post(std::move(task));
}

void
NdnsfCollaborationDependencyIo::PrefetchQueue::run(std::shared_ptr<PendingRoot> request,
                                                 ReadClock::time_point notified,
                                                 ReadClock::time_point submitted)
{
  struct DrainOnExit
  {
    PrefetchQueue& queue;
    std::shared_ptr<PendingRoot>& request;
    ~DrainOnExit()
    {
      // Release task-owned read handles before closing the invocation's fence.
      request.reset();
      std::lock_guard<std::mutex> lock(queue.mutex);
      if (--queue.activeReadyTasks == 0) queue.drained.notify_all();
    }
  } drain{*this, request};
  try {
    if (auto arm = std::exchange(request->arm, {})) {
      auto operation = arm(*request);
      {
        std::lock_guard<std::mutex> lock(mutex);
        if (stopped)
          throw std::runtime_error("dependency prefetch was cancelled");
        request->operation.emplace(std::move(operation));
        request->running = false;
      }
      // The operation may already have settled while we installed its handle.
      watch(request, false);
      return;
    }
    if (const auto& statistics = request->statistics) {
      const bool members = request->admittedManifest.has_value();
      const auto started = ReadClock::now();
      const auto dispatchNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
        submitted - notified).count();
      const auto queueNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
        started - submitted).count();
      // A rolling read may resume more than once. Keep the queue time for
      // this dependency even if the request exhausts its span budget.
      auto& total = members ? request->queueTiming.membersNs : request->queueTiming.rootNs;
      total = total.value_or(0) + queueNs;
      statistics->addCount(members ? "tensor.ready.members.tasks" : "tensor.ready.root.tasks", 1);
      statistics->addCount(members ? "tensor.ready.members.dispatchNs"
                                  : "tensor.ready.root.dispatchNs", dispatchNs);
      statistics->addCount(members ? "tensor.ready.members.queueNs"
                                  : "tensor.ready.root.queueNs", queueNs);
      statistics->observeMaximum(members ? "tensor.ready.members.queueMaxNs"
                                        : "tensor.ready.root.queueMaxNs", queueNs);
      if (request->neededByStep && request->neededByStep->load(std::memory_order_relaxed)) {
        statistics->addCount(members ? "tensor.ready.members.neededTasks"
                                     : "tensor.ready.root.neededTasks", 1);
        statistics->addCount(members ? "tensor.ready.members.neededQueueNs"
                                     : "tensor.ready.root.neededQueueNs", queueNs);
      }
    }
    auto bundle = request->fetch(request.get());
    if (bundle) {
      {
        std::lock_guard<std::mutex> lock(mutex);
        pendingRoots.erase(request);
      }
      request->succeed(std::move(*bundle));
    }
    else {
      {
        std::lock_guard<std::mutex> lock(mutex);
        if (stopped) throw std::runtime_error("dependency prefetch was cancelled");
        request->running = false;
      }
      // Core can already have completed the batch. Registration then posts inline.
      watch(request, true);
    }
  }
  catch (...) {
    const auto error = std::current_exception();
    bool owned;
    {
      std::lock_guard<std::mutex> lock(mutex);
      owned = pendingRoots.erase(request) != 0;
    }
    if (owned) request->fail(error);
  }
}

std::size_t
validateLocalPipelineOperation(const DependencyEdge& edge, const std::string& provider,
                               const GroupCapabilityV1& capability)
{
  const auto& operation = capability.operation(edge.collectiveOperationIndex);
  const auto rank = producerRankForEdge(capability, edge);
  const auto* member = memberForRank(capability, rank);
  if (member == nullptr || member->provider != provider || !edge.useNdnsfDataV1 ||
      edge.producerProvider != provider || operation.kind != edge.operationKind ||
      edge.consumerRoles != std::vector<std::string>{edge.consumerRole} ||
      std::find(operation.producerRanks.begin(), operation.producerRanks.end(), rank) ==
        operation.producerRanks.end() ||
      std::find(operation.consumerRanks.begin(), operation.consumerRanks.end(), rank) ==
        operation.consumerRanks.end()) {
    throw std::invalid_argument("DI_LOCAL_DEPENDENCY_CAPABILITY_MISMATCH");
  }
  validateTensorReference(edge, *member, ndn::Name(member->provider), capability, operation);
  return std::min<std::uint64_t>({operation.maxBytes, capability.maxInflightBytes, 64ULL << 20});
}

NdnsfCollaborationDependencyIo::NdnsfCollaborationDependencyIo(
  ndn_service_framework::ServiceProvider::CollaborationContext& ctx,
  int fetchTimeoutMs,
  std::size_t maxSegmentSize,
  int freshnessMs,
  std::shared_ptr<ProviderGroupCoordinator> groupCoordinator,
  std::shared_ptr<ProtectedRuntime> protectedRuntime,
  std::size_t prefetchWorkerCount,
  std::shared_ptr<NativeWorkStatistics> workStatistics,
  std::uint64_t exactPacketDiskBudget)
  : NdnsfCollaborationDependencyIo(ctx, fetchTimeoutMs, maxSegmentSize, freshnessMs,
      std::move(groupCoordinator), std::move(protectedRuntime), prefetchWorkerCount,
      std::move(workStatistics), exactPacketDiskBudget, {})
{
}

NdnsfCollaborationDependencyIo::NdnsfCollaborationDependencyIo(
  ndn_service_framework::ServiceProvider::CollaborationContext& ctx,
  int fetchTimeoutMs, std::size_t maxSegmentSize, int freshnessMs,
  std::shared_ptr<ProviderGroupCoordinator> groupCoordinator,
  std::shared_ptr<ProtectedRuntime> protectedRuntime,
  std::size_t prefetchWorkerCount, std::shared_ptr<NativeWorkStatistics> workStatistics,
  std::uint64_t exactPacketDiskBudget,
  std::shared_ptr<ndn_service_framework::BoundedWorkerPool> sharedReadyWorkers)
  : NdnsfCollaborationDependencyIo(ctx, fetchTimeoutMs, maxSegmentSize, freshnessMs,
      std::move(groupCoordinator), std::move(protectedRuntime), prefetchWorkerCount,
      std::move(workStatistics), exactPacketDiskBudget, std::move(sharedReadyWorkers), {})
{
}

NdnsfCollaborationDependencyIo::NdnsfCollaborationDependencyIo(
  ndn_service_framework::ServiceProvider::CollaborationContext& ctx,
  int fetchTimeoutMs, std::size_t maxSegmentSize, int freshnessMs,
  std::shared_ptr<ProviderGroupCoordinator> groupCoordinator,
  std::shared_ptr<ProtectedRuntime> protectedRuntime,
  std::size_t prefetchWorkerCount, std::shared_ptr<NativeWorkStatistics> workStatistics,
  std::uint64_t exactPacketDiskBudget,
  std::shared_ptr<ndn_service_framework::BoundedWorkerPool> sharedReadyWorkers,
  ProviderRoleWorker::DependencyReadySubmitter applicationReady,
  bool collectTransferObservations,
  bool deferInlineRootSetup)
  : m_ctx(ctx)
  , m_requesterCanonicalUri(m_ctx.requesterName().toUri(ndn::name::UriFormat::CANONICAL))
  , m_fetchTimeoutMs(fetchTimeoutMs)
  , m_maxSegmentSize(maxSegmentSize)
  , m_freshnessMs(freshnessMs)
  , m_groupCoordinator(std::move(groupCoordinator))
  , m_protectedRuntime(std::move(protectedRuntime))
  , m_workStatistics(std::move(workStatistics))
  , m_collectTransferObservations(collectTransferObservations)
  , m_deferInlineRootSetup(deferInlineRootSetup)
  , m_exactPacketDiskBudget(exactPacketDiskBudget)
  , m_prefetchReadLimit(prefetchWorkerCount)
  , m_prefetchQueue(prefetchWorkerCount != 0
      ? std::make_shared<PrefetchQueue>(prefetchWorkerCount, std::move(sharedReadyWorkers),
                                      std::move(applicationReady)) : nullptr)
{
}

NdnsfCollaborationDependencyIo::~NdnsfCollaborationDependencyIo()
{
  if (m_prefetchQueue) {
    cancelPendingPrefetches();
    drainPendingPrefetches();
  }
}

void
NdnsfCollaborationDependencyIo::enableExpertDirectionMac(bool gather)
{
  if (m_dispatchMacKey || m_signaturePathOnly || m_sessionMacKey || !m_groupCoordinator ||
      !m_groupCoordinator->hasCapability())
    throw std::logic_error("DI_EP_DIRECTION_MAC_STATE");
  const auto& cap = m_groupCoordinator->capability();
  if (cap.groupMac || cap.orderedMembers.size() != 2 ||
      cap.wrappedEdgeSaltDigestByProvider.size() != 2 ||
      cap.operation(0).kind != "EXPERT_DISPATCH" || cap.operation(1).kind != "EXPERT_RETURN")
    throw std::invalid_argument("DI_EP_DIRECTION_MAC_SCOPE");
  const auto salt = m_groupCoordinator->unwrapEdgeSalt(0);
  if (!salt || salt->size() != 32)
    throw std::invalid_argument("DI_EP_DIRECTION_MAC_SALT");

  // The signed capability digest covers request, attempt, epoch, plan, ordered
  // Providers and both layouts. Projection removes only the other key envelopes.
  const auto derive = [&](const char* direction) {
    ndn::Name context("/ndnsf/ep/direction-mac/v2");
    context.append(cap.capabilityDigest).append(direction);
    return std::make_shared<const std::vector<std::uint8_t>>(
      ndn_service_framework::ServiceProvider::deriveCollaborationMacKey(*salt, context));
  };
  auto dispatch = derive("EXPERT_DISPATCH");
  m_returnMacKey = derive("EXPERT_RETURN");
  m_dispatchMacKey = std::move(dispatch);
  m_gather = gather;
}

void
NdnsfCollaborationDependencyIo::configureAuthentication(
  const DependencyEdge& edge, CollaborationTransferMetrics& metrics,
  std::shared_ptr<const std::vector<std::uint8_t>> key) const
{
  metrics.signatureKeyType = m_signatureKeyType;
  if (!key)
    return;
  using Mode = CollaborationTransferMetrics::MemberAuthMode;
  // DirectionMac consumes an already derived 32-byte key, including a group key.
  const bool direction = m_dispatchMacKey || m_groupCoordinator->capability().groupMac ||
    (edge.segmentManifest && edge.segmentManifest->memberBytes);
  metrics.memberAuthMode = direction ? Mode::DirectionMac : Mode::SessionMac;
  metrics.sessionMacKey = std::move(key);
  metrics.rootUsesMemberMac = true;
}

std::shared_ptr<const std::vector<std::uint8_t>>
NdnsfCollaborationDependencyIo::memberKey(const DependencyEdge& edge) const
{
  if (m_dispatchMacKey) {
    // The fetch and publication paths check the signed operation kind before lookup.
    if (edge.operationKind == "EXPERT_DISPATCH")
      return m_dispatchMacKey;
    if (edge.operationKind == "EXPERT_RETURN")
      return m_returnMacKey;
    throw std::invalid_argument("DI_EP_DIRECTION_MAC_OPERATION");
  }
  const bool exact = edge.segmentManifest && edge.segmentManifest->memberBytes;
  const auto& cap = m_groupCoordinator->capability();
  if (cap.groupMac || exact) {
    if (m_signaturePathOnly || m_sessionMacKey)
      throw std::invalid_argument("tensor MAC conflicts with local signature policy");
    const auto rank = cap.groupMac ? std::string{} : producerRankForEdge(cap, edge);
    std::lock_guard<std::mutex> lock(m_directionMutex);
    const auto direction = cap.capabilityDigest + "/" + rank;
    const auto existing = m_directionKeys.find(direction);
    if (existing != m_directionKeys.end()) return existing->second;
    const auto salt = m_groupCoordinator->unwrapEdgeSalt(edge.collectiveOperationIndex);
    if (!salt || salt->size() != 32)
      throw std::invalid_argument("missing admitted tensor key material");
    ndn::Name context(cap.groupMac ? "/ndnsf/di/group-mac/v1" : "/ndnsf/di/direction-mac/v1");
    context.append(cap.capabilityDigest);
    if (!cap.groupMac)
      context.append(rank);
    auto key = std::make_shared<const std::vector<std::uint8_t>>(
      ndn_service_framework::ServiceProvider::deriveCollaborationMacKey(*salt, context));
    if (m_directionKeys.size() == 2) m_directionKeys.clear();
    m_directionKeys.emplace(direction, key);
    return key;
  }
  if (m_signaturePathOnly)
    return {};
  if (m_sessionMacKey)
    return m_sessionMacKey;
  if (!m_memberOnly && edge.operationKind != "EXPERT_DISPATCH" &&
      edge.operationKind != "EXPERT_RETURN")
    return {};
  auto salt = m_groupCoordinator->unwrapEdgeSalt(edge.collectiveOperationIndex);
  if (!salt || salt->empty())
    return {};
  return std::make_shared<const std::vector<std::uint8_t>>(std::move(*salt));
}

void
NdnsfCollaborationDependencyIo::retireSerialMemberOutput(std::uint64_t operationIndex)
{
  std::lock_guard<std::mutex> lock(m_tensorPublicationMutex);
  const auto count = m_tensorPublications.size();
  if (!count || count > (m_gather ? 2U : 1U))
    throw std::logic_error("unexpected serial publication count");
  auto oldest = m_tensorPublications.begin();
  auto remaining = m_tensorPublicationBytes;
  if (count == 2) {
    auto other = std::next(oldest);
    if (!oldest->second.serial || !other->second.serial)
      throw std::logic_error("missing serial publication");
    if (other->second.serial->operationIndex < oldest->second.serial->operationIndex)
      std::swap(oldest, other);
    if (other->second.wireBytes > remaining)
      throw std::logic_error("invalid serial publication size");
    remaining -= other->second.wireBytes;
  }
  const auto& entry = oldest->second;
  if (!entry.serial || entry.serial->operationIndex != operationIndex ||
      (entry.originals.empty() && !entry.manifest) || entry.wireBytes != remaining)
    throw std::logic_error("unmatched serial member acknowledgement");
  if (entry.manifest) {
    m_ctx.retireManifestAuthenticatedExactData(entry.serial->manifestScope, *entry.manifest);
  }
  else if (entry.serial->exactMembers) {
    m_ctx.retireMemberAuthenticatedExactData(entry.originals);
  }
  m_retiredThrough = operationIndex;
  m_tensorPublicationBytes -= entry.wireBytes;
  m_tensorPublications.erase(oldest);
}

void
NdnsfCollaborationDependencyIo::closeSerialMemberStream(bool retainFinalReply)
{
  std::lock_guard<std::mutex> lock(m_tensorPublicationMutex);
  if (!m_groupCoordinator || m_exactPacketDiskBudget ||
      m_tensorPublications.size() > (m_gather && !retainFinalReply ? 2U : 1U))
    throw std::logic_error("expected a serial in-memory stream");
  if (m_tensorPublications.empty())
    return;
  for (const auto& item : m_tensorPublications) {
    const auto& entry = item.second;
    if (entry.manifest)
      m_ctx.retireManifestAuthenticatedExactData(m_groupCoordinator->capability().groupId,
                                                 *entry.manifest, retainFinalReply);
    else if (!entry.originals.empty() &&
             entry.originals.front()->getSignatureType() == ndn::tlv::SignatureHmacWithSha256)
      m_ctx.retireMemberAuthenticatedExactData(entry.originals, retainFinalReply);
  }
  m_retiredThrough = std::numeric_limits<std::uint64_t>::max();
  m_tensorPublications.clear();
  m_tensorPublicationBytes = 0;
}

std::future<TensorBundle>
NdnsfCollaborationDependencyIo::prefetchInput(const std::string& sessionId,
                                              const DependencyEdge& edge)
{
  auto operation = startPrefetch(sessionId, edge, Notify::NONE);
  return std::move(operation.result);
}

struct NdnsfCollaborationDependencyIo::SerialRead
{
  const std::string& sessionId;
  const DependencyEdge& edge;
  const std::function<void()>& checkActive;
  const std::function<void()>& afterStart;
  TensorBundle result;
};

TensorBundle
NdnsfCollaborationDependencyIo::readSerialMemberInput(
  const std::string& sessionId, const DependencyEdge& edge,
  const std::function<void()>& checkActive, const std::function<void()>& afterStart)
{
  if (!edge.useNdnsfDataV1 || !edge.memberOnlyDataPlane || !edge.expectedSegments || !checkActive)
    throw std::invalid_argument("serial read requires an exact member batch and activity guard");
  SerialRead read{sessionId, edge, checkActive, afterStart, {}};
  startPrefetch(sessionId, edge, Notify::NONE, &read);
  return std::move(read.result);
}

PromptCancellableDependencyIo::PrefetchOperation
NdnsfCollaborationDependencyIo::prefetchInputWithFirstReadBarrier(
  const std::string& sessionId,
  const DependencyEdge& edge)
{
  return startPrefetch(sessionId, edge, Notify::FIRST_READ);
}

PromptCancellableDependencyIo::PrefetchOperation
NdnsfCollaborationDependencyIo::prefetchInputWithCompletion(const std::string& sessionId,
                                                           const DependencyEdge& edge)
{
  return startPrefetch(sessionId, edge, Notify::RESULT);
}

PromptCancellableDependencyIo::PrefetchOperation
NdnsfCollaborationDependencyIo::startPrefetch(const std::string& sessionId,
                                            const DependencyEdge& edge,
                                            Notify notify, SerialRead* serial)
{
  const bool observeFirstRead = notify == Notify::FIRST_READ;
  if (edge.plannedDataName.empty() && !edge.useNdnsfDataV1) {
    throw std::invalid_argument(
      "NdnsfCollaborationDependencyIo requires plannedDataName for input " +
      edge.scope);
  }
  // A serial expert exchange can derive exact member geometry from its
  // admitted phase or dispatch. Other streams use the mode selected by their owner.
  const bool memberOnly = m_memberOnly || edge.memberOnlyDataPlane;
  const auto cancelled = m_pendingPrefetchCancelled;
  if (std::getenv("NDNSF_MEMBER_ONLY_DIAG") != nullptr) {
    std::cout << "NDNSF_START_PREFETCH role=" << edge.consumerRole
              << " member_only=" << (memberOnly ? 1 : 0)
              << " segment_manifest=" << (edge.segmentManifest ? 1 : 0)
              << " v1=" << (edge.useNdnsfDataV1 ? 1 : 0) << std::endl;
  }
  std::shared_future<void> firstReadStarted;
  PrefetchOperation::ReadyRegistration notifyFirstRead;
  std::function<void(std::exception_ptr)> reportFirstRead;
  std::shared_ptr<PendingRoot::FirstRead> first;
  std::shared_ptr<detail::WorkReadyNotification> issued;
  if (observeFirstRead || (m_prefetchQueue && m_prefetchReadLimit > 1 && !serial &&
      edge.useNdnsfDataV1 && !memberOnly && (edge.segmentManifest || edge.inlineFirstSegment))) {
    first = std::make_shared<PendingRoot::FirstRead>();
    reportFirstRead = [first](std::exception_ptr error) { first->complete(error); };
    if (observeFirstRead) {
      firstReadStarted = first->started;
      issued = std::make_shared<detail::WorkReadyNotification>();
      first->attach(issued);
      notifyFirstRead = [issued](std::function<void()> observer) {
        issued->subscribe(std::move(observer));
      };
    }
  }
  // deadlineBase is the submission instant of this read, not the instant the
  // arm phase happens to run; a queued start still spends the same budget.
  const auto authorize = [this, cancelled](const std::string& sessionId,
                                           const DependencyEdge& edge,
                                           std::optional<ReadClock::time_point> deadlineBase = {})
                                           -> AuthorizedTensorRead {
    if (cancelled->load(std::memory_order_acquire)) {
      throw std::runtime_error("dependency prefetch was cancelled");
    }
    logDependencyStageMarker("begin", sessionId, edge, m_ctx.localProvider());
    if (edge.useNdnsfDataV1 && !edge.declaredByV3)
      throw std::invalid_argument("C04 tensor endpoint is required for network dependency fetch");
    // Cross-role feedback is a signed endpoint; same-role feedback is served
    // exclusively by LocalDependencyIo and never reaches this network path.
    if (m_protectedRuntime) {
      m_protectedRuntime->authorizeDataflow(
        ProtectedDataflowDirection::Fetch, edge.endpointDigest,
        edge.producerRole, edge.consumerRole, nowEpochMs(), edge.round, m_workStatistics);
    }
    if (edge.useNdnsfDataV1) {
      if (!m_groupCoordinator || !m_groupCoordinator->hasCapability()) {
        throw std::runtime_error(
          "NDNSF_DATA_V1 dependency requires an installed group capability");
      }
      const auto& capability = m_groupCoordinator->capability();
      auto operation = operationForEdge(
        *m_groupCoordinator, edge.collectiveOperationIndex, m_workStatistics);
      if (operation.kind != edge.operationKind)
        throw std::invalid_argument("tensor operation differs from the signed capability");
      if (edge.memberOnlyDataPlane ||
          (edge.operationKind == "TENSOR_PARTIAL" && edge.consumerRoles.size() > 1) ||
          edge.operationKind == "EXPERT_DISPATCH" || edge.operationKind == "EXPERT_RETURN") {
        const auto receiver = std::find_if(capability.orderedMembers.begin(),
          capability.orderedMembers.end(), [&](const auto& member) {
            return member.provider == m_ctx.localProvider().toUri();
          });
        if (edge.consumerRole != m_ctx.assignment().role ||
            receiver == capability.orderedMembers.end() ||
            std::find(operation.consumerRanks.begin(), operation.consumerRanks.end(),
                      std::to_string(receiver->rank)) == operation.consumerRanks.end() ||
            std::find(edge.consumerRoles.begin(), edge.consumerRoles.end(), edge.consumerRole) ==
              edge.consumerRoles.end()) {
          throw std::invalid_argument(edge.operationKind == "TENSOR_PARTIAL"
            ? "shared TP partial receiver is not in the signed audience"
            : "expert tensor receiver is not in the signed audience");
        }
      }
      const auto producer = findProducerForEdge(*m_groupCoordinator, edge);
      if (!producer)
        throw std::invalid_argument("tensor Producer rank is not in the capability");
      auto validatedNames = validateTensorReference(edge, producer->member, producer->name,
                                                     capability, operation, m_workStatistics,
                                                     m_dispatchMacKey != nullptr);
      if (!m_groupCoordinator->beginOperation(nowEpochMs())) {
        throw std::runtime_error(
          "NDNSF_DATA_V1 group cannot begin dependency operation");
      }
      if (edge.manifestDataName.empty() || edge.maxSegments == 0 || edge.endpointDigest.empty() ||
          edge.manifestContractDigest.empty() || edge.securityProfile != "NDNSF_DATA_V1" ||
          edge.noProgressDeadlineMs == 0 || edge.hardDeadlineMs == 0) {
        throw std::runtime_error(
          "V3 mustFetch endpoint is incomplete or targets the wrong producer");
      }
      const auto start = deadlineBase.value_or(ReadClock::now());
      const auto deadline = start + std::chrono::milliseconds(edge.hardDeadlineMs);
      return {std::move(operation), std::string(producer->rank), &producer->member, deadline,
              detail::activationPublicationWait(start, deadline, edge.operationKind,
                                                inferenceEpochForEdge(edge), m_fetchTimeoutMs,
                                                m_ctx.assignment().ownsStreamTerminal),
              std::move(validatedNames.plannedName),
              std::move(validatedNames.manifestName),
              producer->name};
    }
    return {};
  };
  const auto startManifestRead =
    [this, cancelled, reportFirstRead](const DependencyEdge& edge,
                                            const AuthorizedTensorRead& authority,
                                            std::shared_ptr<ProgressDeadline> progressDeadline,
                                            std::shared_ptr<std::atomic<bool>> batchCancelled,
                                            std::function<void()> onComplete = {}) {
      const auto& geometry = *edge.segmentManifest;
      if (edge.inlineFirstSegment || geometry.sourceSegments < 2 ||
          geometry.sourceSegments > authority.operation.maxSegments ||
          geometry.sourceSegments > edge.maxSegments ||
          geometry.sourceSegments >
            ndn_service_framework::SegmentManifestVerifier::MAX_SOURCE_PACKETS ||
          geometry.segmentPayloadBytes == 0 ||
          geometry.segmentPayloadBytes > ndn::MAX_NDN_PACKET_SIZE) {
        throw std::invalid_argument("manifest-authenticated tensor exceeds sealed geometry");
      }
      const auto wireLimit =
        std::min<std::uint64_t>(m_groupCoordinator->capability().maxInflightBytes, 64U << 20);
      const auto window = tensorReadWindow(edge, wireLimit, false);
      // Discovery seals only the upper bound. Core reserves that bound but
      // admits members from the authenticated root's actual source count.
      const std::optional<std::uint32_t> expectedSources =
        geometry.discoverSourceSegments
          ? std::optional<std::uint32_t>{}
          : std::optional<std::uint32_t>(geometry.sourceSegments);
      CollaborationTransferMetrics memberAuthMetrics;
      configureAuthentication(edge, memberAuthMetrics, memberKey(edge));
      memberAuthMetrics.prefetchWhole = edge.operationKind == "TENSOR_PARTIAL" &&
        m_prefetchManifestMembers && expectedSources.has_value();
      return m_ctx.startVerifiedManifestAuthenticatedExactData(
        edge.transportScope.empty() ? edge.scope : edge.transportScope,
        tensorManifestScope(edge, authority.producerName, authority.plannedName),
        {geometry.sourceSegments, wireLimit, expectedSources}, authority.deadline,
        [cancelled, batchCancelled, coordinator = m_groupCoordinator, progressDeadline,
         publication = authority.publication] {
          const auto ticks = progressDeadline->load(std::memory_order_acquire);
          return cancelled->load(std::memory_order_acquire) ||
            batchCancelled->load(std::memory_order_acquire) || coordinator->terminal() ||
            (ticks == 0 ? publication && publication->stopIfExpired(ReadClock::now())
                        : ReadClock::now().time_since_epoch().count() >= ticks);
        }, reportFirstRead,
        [coordinator = m_groupCoordinator, progressDeadline, hardDeadline = authority.deadline,
         noProgressMs = edge.noProgressDeadlineMs] {
          if (!coordinator->recordProgress(nowEpochMs())) return false;
          progressDeadline->store(std::min(hardDeadline, ReadClock::now() +
            std::chrono::milliseconds(noProgressMs)).time_since_epoch().count(),
            std::memory_order_release);
          return true;
        }, static_cast<std::size_t>(window),
        detail::makeCollaborationWorkObserver(m_workStatistics, inferenceEpochForEdge(edge)),
        std::move(onComplete), &memberAuthMetrics, m_prefetchManifestMembers);
    };
  // Only the synchronous serial read can borrow the caller's inputs. Async
  // arm and fetch callbacks share an immutable snapshot.
  const auto snapshot = serial ? nullptr : std::make_shared<const PendingRoot::ReadSnapshot>(sessionId, edge);
  auto fetch = [this, snapshot, serial, cancelled, reportFirstRead, authorize,
                startManifestRead, memberOnly](PendingRoot* ready = nullptr) -> std::optional<TensorBundle> {
   const std::string& sessionId = serial ? serial->sessionId : snapshot->sessionId;
   const DependencyEdge& edge = serial ? serial->edge : snapshot->edge;
   NativeWorkScope workerWork(m_workStatistics, "dependency-prefetch-worker",
                              NativeWorkKind::LOCAL, inferenceEpochForEdge(edge));
   if (ready && m_prefetchQueue->applicationReady && m_workStatistics) {
     m_workStatistics->addCount("tensor.applicationReadyTasks", 1);
   }
   CollaborationTransferMetrics transportMetrics;
   try {
    const auto standaloneAuthority = [&] {
      if (std::getenv("NDNSF_MEMBER_ONLY_DIAG") != nullptr) {
        std::cout << "NDNSF_AUTHORIZE_BEGIN role=" << edge.consumerRole << std::endl;
      }
      try {
        auto value = ready ? AuthorizedTensorRead{} : authorize(sessionId, edge);
        if (std::getenv("NDNSF_MEMBER_ONLY_DIAG") != nullptr) {
          std::cout << "NDNSF_AUTHORIZE_OK role=" << edge.consumerRole << std::endl;
        }
        return value;
      }
      catch (const std::exception& error) {
        if (std::getenv("NDNSF_MEMBER_ONLY_DIAG") != nullptr) {
          std::cout << "NDNSF_AUTHORIZE_FAILED role=" << edge.consumerRole
                    << " what=" << error.what() << std::endl;
        }
        throw;
      }
    }();
    const auto& authority = ready ? ready->authority : standaloneAuthority;
    if (cancelled->load(std::memory_order_acquire)) {
      throw std::runtime_error("dependency prefetch was cancelled");
    }
    if (std::getenv("NDNSF_MEMBER_ONLY_DIAG") != nullptr) {
      std::cout << "NDNSF_MEMBER_ONLY_ENTRY member_only=" << (memberOnly ? 1 : 0)
                << " segment_manifest=" << (edge.segmentManifest ? 1 : 0)
                << " v1=" << (edge.useNdnsfDataV1 ? 1 : 0)
                << " role=" << edge.consumerRole << std::endl;
    }
    // Compact members carry the same operation commitment. Freeze its bindings
    // once per fetch. Only EP direction authentication omits the inner HMAC.
    std::optional<ProviderGroupCoordinator::SegmentBatch> segmentBatch;
    const auto bindSegment = [&] (SealedCollectiveOperationV1& decoded,
                                  const GroupCapabilityV1& capability, std::uint64_t count,
                                  std::uint64_t segmentSize, std::uint64_t totalBytes,
                                  std::uint64_t createdAtMs) -> const CollectiveOperationManifestV1& {
      auto& wire = decoded.manifest;
      if (!wire.externalSegmentDigests)
        return wire;
      if (wire.producerRank != authority.producerRank ||
          (segmentBatch &&
           wire.transportManifestDigest != segmentBatch->manifest.transportManifestDigest))
        throw std::runtime_error("compact operation or rank changed");
      if (!segmentBatch) {
        wire.capabilityDigest = capability.capabilityDigest;
        wire.epochKeyId = capability.epochKeyId;
        wire.requestId = capability.requestId;
        wire.attemptId = capability.attemptId;
        wire.planDigest = capability.planDigest;
        wire.groupId = capability.groupId;
        wire.epoch = capability.epoch;
        wire.operationIndex = edge.collectiveOperationIndex;
        wire.operationKind = edge.operationKind;
        wire.segmentCount = count;
        wire.segmentSize = segmentSize;
        wire.totalBytes = totalBytes;
        wire.sourceLayoutDigest = edge.collectiveSourceLayoutDigest;
        wire.targetLayoutDigest = edge.collectiveTargetLayoutDigest;
        wire.tensorDigest = edge.tensorDigest;
        wire.createdAtMs = createdAtMs;
        // The Selection may tighten deadlines but cannot rewrite the sealed AAD.
        wire.noProgressMs = capability.noProgressMs;
        wire.hardDeadlineMs = capability.hardDeadlineMs;
        segmentBatch.emplace(*m_groupCoordinator, std::move(wire), m_dispatchMacKey != nullptr);
      }
      const auto& manifest = segmentBatch ? segmentBatch->manifest : wire;
      auto& descriptor = decoded.segments.front().descriptor;
      descriptor.requestId = manifest.requestId;
      descriptor.attemptId = manifest.attemptId;
      descriptor.planDigest = manifest.planDigest;
      descriptor.groupId = manifest.groupId;
      descriptor.epoch = manifest.epoch;
      descriptor.operationKind = manifest.operationKind;
      descriptor.tensorDigest = manifest.tensorDigest;
      descriptor.operationIndex = manifest.operationIndex;
      descriptor.segmentCount = manifest.segmentCount;
      descriptor.totalBytes = manifest.totalBytes;
      descriptor.segmentSize = manifest.segmentSize;
      descriptor.noProgressMs = manifest.noProgressMs;
      descriptor.hardDeadlineMs = manifest.hardDeadlineMs;
      return manifest;
    };
    if (memberOnly && (edge.expectedSegments > 0 || edge.segmentManifest)) {
      // Member-only salt+MAC data plane: the per-segment MAC authenticates
      // each member; the explicit expected member count is the transport
      // geometry. A signed manifest timeline is not required in this path.
      const auto& memberCapability = m_groupCoordinator->capability();
      const auto& memberProducerRank = authority.producerRank;
      const auto& memberPlannedName = authority.plannedName;
      const auto& memberProducerName = authority.producerName;
      const auto count = edge.expectedSegments > 0
        ? edge.expectedSegments
        : edge.segmentManifest->sourceSegments;
      const bool packedExpert = m_dispatchMacKey && edge.memberOnlyDataPlane;
      const auto segmentPayloadBytes = edge.memberOnlyDataPlane
        ? exactMemberGeometry(edge, edge.expectedBytes, packedExpert).segmentPayloadBytes
        : (edge.segmentManifest ? edge.segmentManifest->segmentPayloadBytes :
                                  edge.prefetchSegmentBytes);
      const auto key = memberKey(edge);
      if (count < ((packedExpert || (edge.segmentManifest && edge.segmentManifest->memberBytes)) ? 1U : 2U) ||
          count > authority.operation.maxSegments || count > edge.maxSegments ||
          count > ndn_service_framework::SegmentManifestVerifier::MAX_SOURCE_PACKETS ||
          segmentPayloadBytes == 0 ||
          segmentPayloadBytes > ndn::MAX_NDN_PACKET_SIZE || !key) {
        throw std::invalid_argument("member-only tensor exceeds sealed geometry or has no edge salt");
      }
      std::vector<ndn::Name> memberNames;
      memberNames.reserve(count);
      for (std::uint32_t index = 0; index < count; ++index) {
        memberNames.push_back(exactTensorSegmentName(edge, index, memberPlannedName));
      }
      CollaborationTransferMetrics memberAuthMetrics;
      configureAuthentication(edge, memberAuthMetrics, key);
      memberAuthMetrics.prefetchWhole = edge.operationKind == "TENSOR_PARTIAL";
      const auto memberWireLimit =
        std::min<std::uint64_t>(memberCapability.maxInflightBytes, 64U << 20);
      const auto memberWindow = tensorReadWindow(edge, memberWireLimit, true);
      if (memberWindow == 0) throw std::length_error("member read cannot reserve one packet");
      const auto noProgress = std::chrono::milliseconds(edge.noProgressDeadlineMs);
      // A directional PP/TP read may start before the producer loads its rank.
      // As with manifest readiness, start the idle timer on the first verified
      // member. Keep the group deadline, cancellation and expert return policy.
      const bool awaitFirstMember = (!m_gather && edge.operationKind == "EXPERT_DISPATCH") ||
        (edge.segmentManifest && edge.segmentManifest->memberBytes &&
         edge.operationKind != "EXPERT_DISPATCH" && edge.operationKind != "EXPERT_RETURN");
      const auto progress = edge.memberOnlyDataPlane ? std::make_shared<ProgressDeadline>(
        awaitFirstMember ? 0 :
          std::min(authority.deadline, ReadClock::now() + noProgress).time_since_epoch().count())
        : nullptr;
      const auto stalled = [progress] (ReadClock::time_point now) {
        const auto ticks = progress ? progress->load(std::memory_order_acquire) : 0;
        return ticks != 0 && now.time_since_epoch().count() >= ticks;
      };
      // Large single-trunk returns often arrive after the polling window. Let
      // the Face validate the first member before the reader starts assisting.
      constexpr std::size_t MIN_DEFERRED_MEMBERS = 5;
      std::shared_ptr<detail::MemberPollWakeup> wakeup;
      std::function<void()> onComplete;
      if (serial && m_pollSerial && packedExpert && !m_gather &&
          edge.operationKind == "EXPERT_RETURN" && count >= MIN_DEFERRED_MEMBERS) {
        wakeup = std::make_shared<detail::MemberPollWakeup>();
        onComplete = [wakeup] { wakeup->notify(); };
      }
      auto memberOperation = m_ctx.startMemberAuthenticatedExactData(
        edge.transportScope.empty() ? edge.scope : edge.transportScope,
        memberNames, memberProducerName, authority.deadline,
        [cancelled, coordinator = m_groupCoordinator, stalled] {
          return cancelled->load(std::memory_order_acquire) || coordinator->terminal() ||
            stalled(ReadClock::now());
        },
        reportFirstRead, [progress, wakeup, noProgress, deadline = authority.deadline,
                          coordinator = m_groupCoordinator] {
          if (!progress) return true;
          const auto now = ReadClock::now();
          const auto ticks = progress->load(std::memory_order_acquire);
          if (ticks == 0 ? !coordinator->beginOperation(nowEpochMs()) :
              (now.time_since_epoch().count() >= ticks || !coordinator->recordProgress(nowEpochMs())))
            return false;
          progress->store(std::min(deadline, now + noProgress).time_since_epoch().count(),
                          std::memory_order_release);
          if (wakeup)
            wakeup->notify();
          return true;
        },
        static_cast<std::size_t>(memberWindow),
        detail::makeCollaborationWorkObserver(m_workStatistics, inferenceEpochForEdge(edge)),
        std::move(onComplete), &memberAuthMetrics, false,
        static_cast<std::size_t>(memberWireLimit));
      const bool memberDiag = std::getenv("NDNSF_MEMBER_ONLY_DIAG") != nullptr;
      if (memberDiag) {
        std::cout << "NDNSF_MEMBER_ONLY_FETCH role=" << edge.consumerRole
                  << " count=" << count << " first=" << memberNames.front().toUri()
                  << std::endl;
      }
      struct DecodedMember
      {
        using ExactName = ProviderGroupCoordinator::ExactSegmentName;

        DecodedMember(ndn::Name&& name, const ExactName* first)
          : exactName(std::move(name), first)
        {
        }

        ExactName exactName;
        SealedCollectiveOperationV1 decoded;
        ndn::span<const std::uint8_t> ciphertext;
      };
      std::vector<DecodedMember> decodedMembers;
      // Core owns a copy of the requested names. Prepare their canonical forms
      // while the read is in flight, without inspecting any unverified content.
      const auto prepareMembers = [&] {
        decodedMembers.reserve(count);
        for (auto& name : memberNames) {
          const auto* first = decodedMembers.empty() ? nullptr : &decodedMembers.front().exactName;
          decodedMembers.emplace_back(std::move(name), first);
        }
      };
      if (serial && serial->afterStart)
        serial->afterStart();
      // The full set is already in flight. Prepare the exact names on this
      // reader while waiting for Core verification, including non-serial TP.
      if (count <= memberWindow)
        prepareMembers();
      if (serial) {
        constexpr auto POLL_BUDGET = std::chrono::microseconds(800);
        constexpr auto ARRIVAL_BUDGET = std::chrono::microseconds(2000);
        const auto until = m_pollSerial
          ? std::min(authority.deadline, ReadClock::now() +
                     (wakeup ? ARRIVAL_BUDGET : POLL_BUDGET))
          : authority.deadline;
        if (wakeup) {
          if (wakeup->waitUntil(until))
            memberOperation.pollMemberDataUntil(std::min(until, ReadClock::now() + POLL_BUDGET));
        }
        else if (m_pollSerial) {
          memberOperation.pollMemberDataUntil(until);
        }
        // Preserve the stream's activity checks and the exact operation's
        // own deadline/abort path in get(). Unwinding cancels the operation.
        while (ReadClock::now() < authority.deadline &&
               memberOperation.wait_for(std::chrono::milliseconds(20)) != std::future_status::ready)
          serial->checkActive();
      }
      auto memberBatch = memberOperation.get();
      if (memberDiag) {
        std::cout << "NDNSF_MEMBER_ONLY_FETCH_DONE has=" << (memberBatch ? 1 : 0)
                  << " contents=" << (memberBatch ? memberBatch->contents.size() : 0)
                  << std::endl;
      }
      if (!memberBatch || memberBatch->contents.size() != count) {
        if (stalled(ReadClock::now()))
          throw std::runtime_error(edge.operationKind == "EXPERT_RETURN" ?
            "exact expert return exceeded its no-progress deadline" :
            edge.operationKind == "EXPERT_DISPATCH" ?
            "exact expert dispatch exceeded its no-progress deadline" :
            "exact tensor transfer exceeded its no-progress deadline");
        throw std::runtime_error("member-only tensor batch incomplete");
      }
      const auto openStarted = detail::nativePhaseStarted();
      // Pass 1: decode every member. The sealed AAD binds the plaintext
      // totals, so they must be known exactly before any segment is accepted;
      // this AEAD does not expand, so each segment's ciphertext size is its
      // plaintext size.
      if (decodedMembers.empty())
        prepareMembers();
      std::uint64_t sealedTotalBytes = 0;
      std::uint64_t sealedSegmentSize = 0;
      for (std::size_t index = 0; index < memberBatch->contents.size(); ++index) {
        const auto& content = memberBatch->contents[index];
        if (memberDiag) {
          std::cout << "NDNSF_MEMBER_ONLY_CONTENT index=" << index
                    << " bytes=" << content.size() << std::endl;
        }
        // Core charged the full authenticated wire against memberWireLimit.
        // memberBatch owns the Content bytes through both passes.
        auto& member = decodedMembers[index];
        ndn::span<const std::uint8_t> borrowedCiphertext;
        auto& decoded = member.decoded;
        decoded = ProviderGroupCoordinator::decodeSegmentImpl(
          ndn::span<const std::uint8_t>(content.data(), content.size()),
          member.exactName.uri(), &borrowedCiphertext, m_dispatchMacKey != nullptr);
        if (decoded.segments.size() != 1) {
          throw std::runtime_error("NDNSF_DATA_V1 segment inner manifest mismatch");
        }
        const auto ciphertext = borrowedCiphertext.data() != nullptr ? borrowedCiphertext
          : ndn::span<const std::uint8_t>(decoded.segments.front().ciphertext.data(),
                                          decoded.segments.front().ciphertext.size());
        if (edge.memberOnlyDataPlane) {
          const auto remaining = edge.expectedBytes - sealedTotalBytes;
          if (ciphertext.size() != std::min<std::size_t>(segmentPayloadBytes, remaining))
            throw std::runtime_error("segment length differs from the admitted geometry");
        }
        sealedTotalBytes += ciphertext.size();
        sealedSegmentSize = std::max<std::uint64_t>(sealedSegmentSize, ciphertext.size());
        member.ciphertext = ciphertext;
      }
      if (sealedTotalBytes > authority.operation.maxBytes ||
          (edge.expectedBytes != 0 && edge.expectedBytes != sealedTotalBytes) ||
          (edge.memberOnlyDataPlane && sealedSegmentSize !=
           std::min<std::uint64_t>(segmentPayloadBytes, edge.expectedBytes)))
        throw std::runtime_error("member-only byte count differs from the admitted operation");
      // Pass 2: restore the sealed geometry and assemble the authenticated
      // members in the same exact-name order as the read.
      TensorBundle memberBundle;
      memberBundle.name = edge.tensors.size() == 1 ? edge.tensors.front() : edge.plannedDataName;
      if (count > 1)
        memberBundle.payload.reserve(static_cast<std::size_t>(sealedTotalBytes));
      for (std::size_t index = 0; index < decodedMembers.size(); ++index) {
        auto& member = decodedMembers[index];
        const auto& decodedManifest = bindSegment(member.decoded, memberCapability, count,
                                                   sealedSegmentSize, sealedTotalBytes, 0);
        const auto& decodedSegment = member.decoded.segments.front();
        if (decodedSegment.descriptor.segmentNo != index ||
            decodedSegment.descriptor.producerRank != memberProducerRank ||
            decodedManifest.segmentCount != count ||
            decodedManifest.tensorDigest != edge.tensorDigest ||
            decodedManifest.requestId != memberCapability.requestId ||
            decodedManifest.attemptId != memberCapability.attemptId ||
            decodedManifest.planDigest != memberCapability.planDigest ||
            decodedManifest.groupId != memberCapability.groupId ||
            decodedManifest.epoch != memberCapability.epoch ||
            decodedManifest.operationIndex != edge.collectiveOperationIndex ||
            decodedManifest.producerRank != memberProducerRank ||
            decodedManifest.sourceLayoutDigest != edge.collectiveSourceLayoutDigest ||
            decodedManifest.targetLayoutDigest != edge.collectiveTargetLayoutDigest) {
          throw std::runtime_error("member-only segment binding mismatch");
        }
        if (memberDiag) {
          std::cout << "NDNSF_MEMBER_ONLY_ACCEPT_BEGIN index=" << index
                    << " ciphertext=" << member.ciphertext.size() << std::endl;
        }
        auto accepted = m_groupCoordinator->acceptAndOpenSegmentWithNameBorrowed(
          decodedManifest, decodedSegment, member.ciphertext, member.exactName,
          segmentBatch ? &*segmentBatch : nullptr);
        if (memberDiag) {
          std::cout << "NDNSF_MEMBER_ONLY_ACCEPT_OK index=" << index << std::endl;
        }
        if (count == 1) {
          memberBundle.payload = std::move(accepted.second);
        }
        else {
          memberBundle.payload.insert(memberBundle.payload.end(),
                                      accepted.second.begin(), accepted.second.end());
        }
      }
      if (memberBundle.payload.size() != sealedTotalBytes) {
        throw std::runtime_error("member-only reconstructed content mismatch");
      }
      if (!isEncodedTensorBundle(memberBundle.payload)) {
        throw std::invalid_argument("member-only payload is not an encoded tensor bundle");
      }
      memberBundle.expectedSegments = count;
      memberBundle.expectedBytes = memberBundle.payload.size();
      detail::logNativeWorkPhase(edge.requestId, "tensor_members_decode_open", openStarted,
                                 edge.consumerRole);
      attachTransferObservation(edge, memberBundle, "receive", memberBatch->metrics,
                                m_collectTransferObservations);
      logDependencyStageMarker("complete", sessionId, edge, m_ctx.localProvider());
      if (memberBundle.transferObservation) {
        memberBundle.transferObservation->readySteadyNs = std::chrono::duration_cast<
          std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
      }
      observeNetworkTransfer(m_workStatistics, inferenceEpochForEdge(edge),
        NativeNetworkTransferKind::RECEIVE, memberBatch->metrics,
        memberBundle.transferObservation.get());
      return memberBundle;
    }
    if (edge.useNdnsfDataV1) {
      const auto& capability = m_groupCoordinator->capability();
      const auto& operation = authority.operation;
      const auto& producerRank = authority.producerRank;
      const auto* producerMember = authority.producer;
      const auto& plannedName = authority.plannedName;
      const auto& producerName = authority.producerName;
      if (edge.declaredByV3) {
        const auto hardDeadline = authority.deadline;
        const auto started = hardDeadline - std::chrono::milliseconds(edge.hardDeadlineMs);
        const auto checkPublicationTimeout = [&] {
          if (authority.publication &&
              authority.publication->expired.load(std::memory_order_acquire) &&
              !cancelled->load(std::memory_order_acquire) && !m_groupCoordinator->terminal()) {
            throw std::runtime_error(detail::pipelineInputTimeout(
              edge.planDigest, edge.producerRole, edge.consumerRole));
          }
        };
        auto fetchExact = [this, &edge, &producerName, &hardDeadline, &authority,
                           &checkPublicationTimeout,
                           &transportMetrics, cancelled, reportFirstRead](
                            const ndn::Name& name,
                            bool initialProducerReadiness) {
          if (cancelled->load(std::memory_order_acquire)) {
            throw std::runtime_error(
              "NDNSF_DATA_V1 dependency fetch was cancelled");
          }
          if (m_groupCoordinator->terminal()) {
            throw std::runtime_error(
              "NDNSF_DATA_V1 group is terminal before exact fetch");
          }
          const auto remaining = remainingDeadlineMs(hardDeadline);
          if (remaining == 0) {
            throw std::runtime_error("NDNSF_DATA_V1 hard deadline expired");
          }
          const auto fetchBudget = initialProducerReadiness
            ? static_cast<std::uint64_t>(remaining)
            : std::min<std::uint64_t>(edge.noProgressDeadlineMs, m_fetchTimeoutMs);
          const auto bounded = static_cast<int>(std::min<std::uint64_t>(
            {remaining, fetchBudget, std::numeric_limits<int>::max()}));
          CollaborationTransferMetrics segmentMetrics;
          segmentMetrics.localWorkObserver =
            detail::makeCollaborationWorkObserver(m_workStatistics, inferenceEpochForEdge(edge));
          configureAuthentication(edge, segmentMetrics, memberKey(edge));

          NativeWorkScope fetchWait(m_workStatistics,
                                    initialProducerReadiness ? "tensor-manifest-readiness-wait" :
                                      "dependency-exact-data-fetch-wait",
                                    NativeWorkKind::WAIT);
          auto content = m_ctx.fetchSignedExactData(
            edge.transportScope.empty() ? edge.scope : edge.transportScope,
            name,
            producerName,
            std::max(1, bounded),
            [coordinator = m_groupCoordinator, cancelled,
             publication = initialProducerReadiness ? authority.publication : nullptr] {
              return cancelled->load(std::memory_order_acquire) || coordinator->terminal() ||
                     (publication && publication->stopIfExpired(ReadClock::now()));
            },
            &segmentMetrics,
            reportFirstRead,
            initialProducerReadiness
              ? ndn_service_framework::ServiceProvider::ExactDataFetchPhase::AwaitPublication
              : ndn_service_framework::ServiceProvider::ExactDataFetchPhase::Published);
          fetchWait.finish();
          mergeTransferMetrics(transportMetrics, segmentMetrics);
          if (!content) {
            if (initialProducerReadiness) {
              checkPublicationTimeout();
            }
            if (cancelled->load(std::memory_order_acquire)) {
              throw std::runtime_error(
                "NDNSF_DATA_V1 dependency fetch was cancelled");
            }
            throw std::runtime_error(
              "failed to fetch signed exact Data: " + name.toUri());
          }
          if (initialProducerReadiness) {
            // The first manifest fetch is a producer-readiness wait.  It is
            // explicitly allowed to outlive noProgressMs while the producer
            // prepares its runner; only once the manifest is available does
            // the operation's transport no-progress window begin.
            if (!m_groupCoordinator->beginOperation(nowEpochMs())) {
              throw std::runtime_error(
                "NDNSF_DATA_V1 readiness ended after group deadline or cancellation");
            }
          }
          else if (!m_groupCoordinator->recordProgress(nowEpochMs())) {
            throw std::runtime_error(
              "NDNSF_DATA_V1 no-progress/hard deadline or cancellation");
          }
          return std::vector<std::uint8_t>(std::move(*content));
        };

        struct SegmentFetchResult
        {
          std::vector<std::uint8_t> wire;
          CollaborationTransferMetrics metrics;
          bool received = false;
          std::exception_ptr failure;
        };
        const auto batchCancelled = ready ? ready->batchCancelled :
          std::make_shared<std::atomic<bool>>(false);
        using SteadyClock = std::chrono::steady_clock;
        const auto speculativeDeadline = ready ? ready->progressDeadline :
          std::make_shared<ProgressDeadline>(0);
        auto speculativeExpired = [speculativeDeadline] {
          const auto ticks = speculativeDeadline->load(std::memory_order_acquire);
          return ticks != 0 && SteadyClock::now().time_since_epoch().count() >= ticks;
        };
        std::optional<ExactOperation> speculativeFirst;
        std::optional<ExactOperation> speculativeWhole;
        // Signal abort before futures drain on every exit, including an
        // exception. Workers borrow this prefetch's context and deadline.
        struct AbortOnExit
        {
          std::shared_ptr<std::atomic<bool>> cancelled;
          ~AbortOnExit()
          {
            if (cancelled) cancelled->store(true, std::memory_order_release);
          }
        } abortOnExit{batchCancelled};
        auto fetchSegment =
          [this, &edge, &producerName, hardDeadline, cancelled,
           batchCancelled, reportFirstRead,
           speculativeDeadline, speculativeExpired,
           coordinator = m_groupCoordinator](const ndn::Name& dataName,
                                             bool producerReadiness = false) {
            NativeWorkScope segmentWorkerWork(
              m_workStatistics, "dependency-segment-fetch-worker",
              NativeWorkKind::LOCAL, inferenceEpochForEdge(edge));
            const auto remaining = remainingDeadlineMs(hardDeadline);
            if (remaining == 0 || cancelled->load(std::memory_order_acquire) ||
                batchCancelled->load(std::memory_order_acquire) || coordinator->terminal() ||
                (producerReadiness && speculativeExpired())) {
              throw std::runtime_error("NDNSF_DATA_V1 segment fetch aborted");
            }
            auto budget = std::min<std::uint64_t>(remaining,
              producerReadiness ? static_cast<std::uint64_t>(m_fetchTimeoutMs) :
                std::min<std::uint64_t>(edge.noProgressDeadlineMs,
                  static_cast<std::uint64_t>(m_fetchTimeoutMs)));
            if (producerReadiness) {
              const auto ticks = speculativeDeadline->load(std::memory_order_acquire);
              if (ticks != 0) {
                budget = std::min(budget, remainingDeadlineMs(
                  SteadyClock::time_point(SteadyClock::duration(ticks))));
              }
              if (budget == 0) {
                throw std::runtime_error("NDNSF_DATA_V1 speculative window expired");
              }
            }
            SegmentFetchResult result;
            try {
              const auto fetchTiming = detail::nativePhaseStarted();
              result.metrics.localWorkObserver =
                detail::makeCollaborationWorkObserver(m_workStatistics, inferenceEpochForEdge(edge));
              configureAuthentication(edge, result.metrics, memberKey(edge));

              NativeWorkScope fetchWait(m_workStatistics,
                                        "dependency-segment-fetch-wait",
                                        NativeWorkKind::WAIT);
              auto content = m_ctx.fetchSignedExactData(
                edge.transportScope.empty() ? edge.scope : edge.transportScope,
                dataName, producerName,
                std::max(1, static_cast<int>(budget)),
                [cancelled, batchCancelled, coordinator, hardDeadline,
                 producerReadiness, speculativeExpired] {
                  return cancelled->load(std::memory_order_acquire) ||
                         batchCancelled->load(std::memory_order_acquire) ||
                         coordinator->terminal() || remainingDeadlineMs(hardDeadline) == 0 ||
                         (producerReadiness && speculativeExpired());
                }, &result.metrics, producerReadiness ? nullptr : reportFirstRead,
                producerReadiness
                  ? ndn_service_framework::ServiceProvider::ExactDataFetchPhase::AwaitPublication
                  : ndn_service_framework::ServiceProvider::ExactDataFetchPhase::Published);
              fetchWait.finish();
              if (!content) {
                throw std::runtime_error(
                  "failed to fetch signed exact Data: " + dataName.toUri());
              }
              if (producerReadiness && content->size() > ndn::MAX_NDN_PACKET_SIZE) {
                throw std::runtime_error("speculative first segment exceeds packet budget");
              }
              result.wire = std::move(*content);
              result.received = true;
              detail::logNativeWorkPhase(edge.requestId, "tensor_segment_fetch_wait",
                                        fetchTiming, edge.consumerRole);
            }
            catch (...) {
              if (!producerReadiness) throw;
              // Early transport is optional. Preserve the failed attempt's
              // metrics; the owner decides whether the original fetch still
              // fits the fixed post-manifest window before any fallback.
              result.failure = std::current_exception();
            }
            return result;
          };
        // Prefill and decode can have different shapes. Only a fully validated
        // immediately preceding decode may supply a local transport hint.
        const bool decodeSizingEligible = edge.namingOperationStride != 0 &&
          edge.round / edge.namingOperationStride != 0 &&
          operation.producerRanks.size() == 1 && operation.consumerRanks.size() == 1 &&
          detail::isPipelineActivationTransfer(operation.kind);
        const auto sizingKey = decodeSizingEligible ? nativeCanonicalJson(NativeJson{
          {"capability", capability.capabilityDigest}, {"session", sessionId},
          {"scope", edge.scope}, {"transportScope", edge.transportScope},
          {"producer", producerMember->provider}, {"producerRole", edge.producerRole},
          {"consumerRole", edge.consumerRole}, {"consumers", edge.consumerRoles},
          {"tensors", edge.tensors}, {"bundleTensors", edge.bundleTensorNames},
          {"tensorDigest", edge.tensorDigest}, {"layout", edge.layoutDigest},
          {"sourceLayout", edge.collectiveSourceLayoutDigest},
          {"targetLayout", edge.collectiveTargetLayoutDigest},
          {"microbatch", edge.microbatch}, {"operation", operation.kind},
          {"index", edge.round % edge.namingOperationStride},
          {"stride", edge.namingOperationStride}}) : std::string{};
        auto prefetchBytes = edge.prefetchBundleBytes;
        auto prefetchSegmentBytes = edge.prefetchSegmentBytes;
        bool observedSizingUsed = false;
        if (!sizingKey.empty() && prefetchBytes == 0 && prefetchSegmentBytes == 0) {
          std::lock_guard<std::mutex> lock(m_decodedSizingMutex);
          if (m_decodedSizing && m_decodedSizing->key == sizingKey &&
              edge.round > m_decodedSizing->round &&
              edge.round - m_decodedSizing->round == edge.namingOperationStride) {
            prefetchBytes = m_decodedSizing->bytes;
            prefetchSegmentBytes = m_decodedSizing->segmentBytes;
            observedSizingUsed = true;
          }
        }
        const auto prefetchCount = prefetchBytes != 0 && prefetchSegmentBytes != 0
          ? 1 + (prefetchBytes - 1) / prefetchSegmentBytes : 0;
        const bool speculativeWholeStarted = !edge.segmentManifest && prefetchCount > (edge.inlineFirstSegment ? 1U : 0U) &&
          prefetchSegmentBytes <= ndn::MAX_NDN_PACKET_SIZE &&
          prefetchCount <= edge.maxSegments && prefetchCount <= operation.maxSegments &&
          prefetchBytes <= operation.maxBytes &&
          capability.maxInflightBytes / ndn::MAX_NDN_PACKET_SIZE > prefetchCount;
        CollaborationTransferMetrics exactAuth;
        if (!edge.segmentManifest)
          configureAuthentication(edge, exactAuth, memberKey(edge));
        bool speculativeWholeUsed = false;
        bool speculativeWholeFallback = false;
        if (speculativeWholeStarted) {
          std::vector<ndn::Name> names;
          names.reserve(prefetchCount);
          for (std::size_t index = edge.inlineFirstSegment ? 1U : 0U; index < prefetchCount; ++index)
            names.push_back(exactTensorSegmentName(edge, index, plannedName));
          speculativeWhole.emplace(m_ctx.startAuthenticatedExactDataBatch(
            edge.transportScope.empty() ? edge.scope : edge.transportScope,
            names, producerName,
            std::max(1, static_cast<int>(std::min<std::uint64_t>(
              remainingDeadlineMs(hardDeadline), static_cast<std::uint64_t>(m_fetchTimeoutMs)))),
            [cancelled, batchCancelled, coordinator = m_groupCoordinator,
             hardDeadline, speculativeExpired] {
              return cancelled->load(std::memory_order_acquire) ||
                batchCancelled->load(std::memory_order_acquire) || coordinator->terminal() ||
                remainingDeadlineMs(hardDeadline) == 0 || speculativeExpired();
            }, {}, ndn_service_framework::ServiceProvider::ExactDataFetchPhase::AwaitPublication,
            [cancelled, batchCancelled, coordinator = m_groupCoordinator,
             hardDeadline, speculativeDeadline, noProgressMs = edge.noProgressDeadlineMs] {
              if (cancelled->load(std::memory_order_acquire) ||
                  batchCancelled->load(std::memory_order_acquire) ||
                  remainingDeadlineMs(hardDeadline) == 0 || coordinator->terminal()) return false;
              // Producer readiness ends only when the manifest is available.
              // The transport progress window then advances on validated Data.
              if (speculativeDeadline->load(std::memory_order_acquire) != 0) {
                if (!coordinator->recordProgress(nowEpochMs())) return false;
                speculativeDeadline->store(std::min(hardDeadline, SteadyClock::now() +
                  std::chrono::milliseconds(noProgressMs)).time_since_epoch().count(),
                  std::memory_order_release);
              }
              return true;
            }, names.size(),
            detail::makeCollaborationWorkObserver(m_workStatistics, inferenceEpochForEdge(edge)),
            &exactAuth));
        }
        const bool speculativeFirstStarted = !edge.segmentManifest && !edge.inlineFirstSegment && !speculativeWholeStarted && capability.maxInflightBytes >=
          2 * static_cast<std::uint64_t>(ndn::MAX_NDN_PACKET_SIZE);
        bool speculativeFirstUsed = false;
        bool speculativeFirstFallback = false;
        if (speculativeFirstStarted) {
          // Queue readiness on the same Face as the manifest. The operation
          // retains handlers; no extra waiting worker is needed for overlap.
          speculativeFirst.emplace(m_ctx.startAuthenticatedExactDataBatch(
            edge.transportScope.empty() ? edge.scope : edge.transportScope,
            {exactTensorSegmentName(edge, 0, plannedName)}, producerName,
            std::max(1, static_cast<int>(std::min<std::uint64_t>(
              remainingDeadlineMs(hardDeadline), static_cast<std::uint64_t>(m_fetchTimeoutMs)))),
            [cancelled, batchCancelled, coordinator = m_groupCoordinator,
             hardDeadline, speculativeExpired] {
              return cancelled->load(std::memory_order_acquire) ||
                batchCancelled->load(std::memory_order_acquire) || coordinator->terminal() ||
                remainingDeadlineMs(hardDeadline) == 0 || speculativeExpired();
            }, {}, ndn_service_framework::ServiceProvider::ExactDataFetchPhase::AwaitPublication,
            {}, 1,
            detail::makeCollaborationWorkObserver(m_workStatistics, inferenceEpochForEdge(edge)),
            &exactAuth));
        }

        const auto segmentBatchLimit = [] (std::uint64_t availableBytes, bool reserveFirst) {
          if (reserveFirst && availableBytes > ndn::MAX_NDN_PACKET_SIZE) {
            availableBytes -= ndn::MAX_NDN_PACKET_SIZE;
          }
          return std::max<std::uint64_t>(1, availableBytes / ndn::MAX_NDN_PACKET_SIZE);
        };
        auto startExactMembers = [&] (std::size_t firstIndex, std::size_t count,
                                      bool constrainToRootDeadline) {
          const auto remaining = remainingDeadlineMs(hardDeadline);
          if (remaining == 0) {
            throw std::runtime_error("NDNSF_DATA_V1 hard deadline expired");
          }
          std::vector<ndn::Name> names;
          names.reserve(count);
          for (std::size_t offset = 0; offset < count; ++offset) {
            names.push_back(exactTensorSegmentName(edge, firstIndex + offset, plannedName));
          }
          const auto batchStarted = SteadyClock::now();
          const auto noProgressMs = edge.noProgressDeadlineMs;
          auto batchDeadline = std::min(hardDeadline, batchStarted +
            std::chrono::milliseconds(noProgressMs));
          if (constrainToRootDeadline) {
            // A queue handoff does not count as progress on the authenticated root.
            const auto rootDeadline = SteadyClock::time_point(SteadyClock::duration(
              speculativeDeadline->load(std::memory_order_acquire)));
            batchDeadline = std::min(batchDeadline, rootDeadline);
          }
          if (batchDeadline <= batchStarted) {
            throw std::runtime_error("NDNSF_DATA_V1 segment batch deadline expired in queue");
          }
          auto progressDeadline = std::make_shared<ProgressDeadline>(
            batchDeadline.time_since_epoch().count());
          auto batch = m_ctx.startAuthenticatedExactDataBatch(
            edge.transportScope.empty() ? edge.scope : edge.transportScope,
            names, producerName,
            std::max(1, static_cast<int>(std::min<std::uint64_t>(
              remaining, static_cast<std::uint64_t>(m_fetchTimeoutMs)))),
            [cancelled, batchCancelled, coordinator = m_groupCoordinator,
             hardDeadline, progressDeadline] {
              return cancelled->load(std::memory_order_acquire) ||
                batchCancelled->load(std::memory_order_acquire) ||
                coordinator->terminal() || remainingDeadlineMs(hardDeadline) == 0 ||
                SteadyClock::now().time_since_epoch().count() >=
                  progressDeadline->load(std::memory_order_acquire);
            }, reportFirstRead,
            ndn_service_framework::ServiceProvider::ExactDataFetchPhase::Published,
            [coordinator = m_groupCoordinator, progressDeadline, hardDeadline, noProgressMs] {
              if (remainingDeadlineMs(hardDeadline) == 0 ||
                  !coordinator->recordProgress(nowEpochMs())) return false;
              progressDeadline->store(std::min(hardDeadline, SteadyClock::now() +
                std::chrono::milliseconds(noProgressMs)).time_since_epoch().count(),
                std::memory_order_release);
              return true;
            }, names.size(),
            detail::makeCollaborationWorkObserver(m_workStatistics, inferenceEpochForEdge(edge)),
            &exactAuth);
          return std::make_pair(std::move(batch), std::move(progressDeadline));
        };

        std::optional<ExactOperation> authenticatedBatch;
        std::vector<std::uint8_t> manifestWire;
        std::size_t inlineFirstOffset = 0;
        std::size_t inlineFirstLength = 0;
        bool inlineFirstReceived = false;
        TensorObjectManifestV1 manifest;
        PendingRoot::ExactMembers collected;
        ReadClock::time_point manifestFetchedAt;
        auto segmentsStartedAt = ReadClock::now();
        const bool resumingManifest = ready && ready->admittedManifest.has_value();
        const bool resumingMembers = resumingManifest && ready->membersReady;
        const bool resumingExactMembers = resumingManifest && !resumingMembers;
        if (resumingManifest) {
          manifest = std::move(ready->admittedManifest->manifest);
          manifestFetchedAt = ready->admittedManifest->fetchedAt;
          segmentsStartedAt = ready->admittedManifest->membersStartedAt;
          if (resumingMembers) authenticatedBatch.emplace(std::move(*ready->operation));
          if (resumingExactMembers) {
            transportMetrics = std::move(ready->admittedManifest->metrics);
            collected = std::move(ready->admittedManifest->exactMembers);
          }
          else if (m_workStatistics) {
            const auto parked = std::chrono::duration_cast<std::chrono::nanoseconds>(
              ReadClock::now() - segmentsStartedAt).count();
            m_workStatistics->addCount("tensor.manifestMemberSuspensions", 1);
            m_workStatistics->addCount("tensor.manifestMemberSuspendedNs", parked);
          }
        }
        else {
          const auto expectedConsumers = edge.consumerRoles.empty()
            ? std::vector<std::string>{edge.consumerRole} : edge.consumerRoles;
          const auto manifestFetchTiming = ready ? ready->timing : detail::nativePhaseStarted();
          if (edge.segmentManifest) {
            authenticatedBatch.emplace(ready ? std::move(*ready->operation) :
              startManifestRead(edge, authority, speculativeDeadline, batchCancelled));
            NativeWorkScope wait(m_workStatistics, "tensor-manifest-readiness-wait",
                                 NativeWorkKind::WAIT);
            auto content = authenticatedBatch->getVerifiedManifest();
            if (!content) {
              checkPublicationTimeout();
            }
            if (!content || !m_groupCoordinator->beginOperation(nowEpochMs())) {
              throw std::runtime_error("failed to admit signed tensor manifest root");
            }
            manifestWire = std::move(*content);
          }
          else if (ready) {
            auto root = ready->operation->get();
            if (!root) {
              checkPublicationTimeout();
            }
            if (!root || root->contents.size() != 1 ||
                !m_groupCoordinator->beginOperation(nowEpochMs())) {
              throw std::runtime_error("failed to admit signed tensor manifest root");
            }
            mergeTransferMetrics(transportMetrics, root->metrics);
            manifestWire = std::move(root->contents.front());
          }
          else {
            manifestWire = fetchExact(authority.manifestName, true);
          }
          ndn::span<const std::uint8_t> manifestView(manifestWire);
          if (edge.inlineFirstSegment) {
            const auto object = splitTensorManifestWithFirstSegment(
              manifestWire, ndn::MAX_NDN_PACKET_SIZE);
            manifestView = object.first;
            inlineFirstReceived = !object.second.empty();
            if (inlineFirstReceived) {
              inlineFirstOffset =
                static_cast<std::size_t>(object.second.data() - manifestWire.data());
              inlineFirstLength = object.second.size();
            }
          }
          detail::logNativeWorkPhase(edge.requestId, "tensor_manifest_fetch_wait",
                                    manifestFetchTiming, edge.consumerRole);
          manifestFetchedAt = std::chrono::steady_clock::now();
          speculativeDeadline->store(std::min(hardDeadline,
            manifestFetchedAt + std::chrono::milliseconds(edge.noProgressDeadlineMs))
              .time_since_epoch().count(), std::memory_order_release);
          const auto manifestDecodeTiming = detail::nativePhaseStarted();
          NativeWorkScope decodeManifestWork(m_workStatistics, "tensor-manifest-decode-validate",
                                             NativeWorkKind::LOCAL);
          manifest = decodeTensorObjectManifestView(manifestView);
          std::size_t parsedProducerRank = 0;
          try {
            parsedProducerRank = static_cast<std::size_t>(
              std::stoull(producerRank));
          }
          catch (const std::exception&) {
            throw std::runtime_error("V3 producer rank is not numeric");
          }
          if (manifest.compactContextRequired) {
            // The authenticated Selection edge and group capability are the
            // authority for these bindings.  The context-compact wire only
            // carries the content/segment commitment and producer signature;
            // restore the signed manifest before normal validation below.
            manifest.capabilityDigest = canonicalSha256(capability.capabilityDigest);
            manifest.epochKeyId = capability.epochKeyId;
            manifest.requester = m_requesterCanonicalUri;
            manifest.requestId = edge.requestId;
            manifest.attemptId = std::to_string(edge.attemptEpoch);
            manifest.planDigest = edge.planDigest;
            manifest.groupId = capability.groupId;
            manifest.epoch = std::to_string(capability.epoch);
            manifest.operationIndex = edge.collectiveOperationIndex;
            manifest.round = edge.round;
            manifest.operationKind = edge.operationKind;
            manifest.producerRole = edge.producerRole;
            manifest.producerRank = parsedProducerRank;
            manifest.consumerRoles = expectedConsumers;
            manifest.microbatch = edge.microbatch;
            manifest.sourceLayoutDigest = edge.collectiveSourceLayoutDigest;
            manifest.targetLayoutDigest = edge.collectiveTargetLayoutDigest;
            manifest.tensorId = edge.tensors.empty() ? edge.scope : edge.tensors.front();
            manifest.tensorDigest = edge.tensorDigest;
            manifest.endpointDigest = edge.endpointDigest;
            manifest.manifestContractDigest = edge.manifestContractDigest;
            manifest.noProgressMs = edge.noProgressDeadlineMs;
            manifest.hardDeadlineMs = edge.hardDeadlineMs;
          }
          const auto consumerPresent = std::find(
            manifest.consumerRoles.begin(), manifest.consumerRoles.end(),
            edge.consumerRole) != manifest.consumerRoles.end();
          // Fixed geometry is exact. Discovery admits only the actual count
          // inside the signed upper bound and always requires at least two
          // source segments, matching every manifest-authenticated object.
          const bool manifestGeometryValid = !edge.segmentManifest ||
            (manifest.segmentSize == edge.segmentManifest->segmentPayloadBytes &&
             manifest.unpackedBytes == 0 &&
             (edge.segmentManifest->discoverSourceSegments
               ? manifest.segmentCount >= 2 &&
                   manifest.segmentCount <= edge.segmentManifest->sourceSegments
               : manifest.segmentCount == edge.segmentManifest->sourceSegments));
          if (manifest.capabilityDigest !=
                canonicalSha256(capability.capabilityDigest) ||
              manifest.epochKeyId != capability.epochKeyId ||
              ndn::Name(manifest.requester) != m_ctx.requesterName() ||
              manifest.requestId != edge.requestId ||
              manifest.attemptId != std::to_string(edge.attemptEpoch) ||
              manifest.planDigest != edge.planDigest ||
              manifest.planDigest != capability.planDigest ||
              manifest.groupId != capability.groupId ||
              manifest.epoch != std::to_string(capability.epoch) ||
              manifest.operationIndex != edge.collectiveOperationIndex ||
              manifest.round != edge.round ||
              manifest.operationKind != edge.operationKind ||
              manifest.producerRole != edge.producerRole ||
              manifest.producerRank != parsedProducerRank ||
              manifest.consumerRoles != expectedConsumers ||
              !consumerPresent || manifest.microbatch != edge.microbatch ||
              manifest.sourceLayoutDigest != edge.collectiveSourceLayoutDigest ||
              manifest.targetLayoutDigest != edge.collectiveTargetLayoutDigest ||
              manifest.tensorId != (edge.tensors.empty() ? edge.scope : edge.tensors.front()) ||
              manifest.tensorDigest != edge.tensorDigest ||
              manifest.segmentCount == 0 ||
              manifest.segmentCount > edge.maxSegments ||
              manifest.segmentCount > operation.maxSegments ||
              manifest.totalBytes > operation.maxBytes ||
              manifest.totalBytes > capability.maxInflightBytes ||
              manifest.unpackedBytes > operation.maxBytes ||
              manifest.unpackedBytes > capability.maxInflightBytes ||
              manifest.segmentSize > ndn::MAX_NDN_PACKET_SIZE ||
              !manifestGeometryValid ||
              manifest.endpointDigest != edge.endpointDigest ||
              manifest.manifestContractDigest != edge.manifestContractDigest ||
              manifest.noProgressMs != edge.noProgressDeadlineMs ||
              manifest.hardDeadlineMs != edge.hardDeadlineMs ||
              (!manifest.compactContextRequired &&
               !m_groupCoordinator->verifyTensorObjectManifest(
                 manifest.signingBytes(), manifest.producerSignature, producerRank))) {
            throw std::runtime_error(
              "TensorObjectManifestV1 does not match mustFetch authority");
          }

          decodeManifestWork.finish();
          detail::logNativeWorkPhase(edge.requestId, "tensor_manifest_decode_validate",
                                    manifestDecodeTiming, edge.consumerRole);
          segmentsStartedAt = ReadClock::now();
          if (authenticatedBatch) {
            if (!authenticatedBatch->continueAfterManifest(
                  static_cast<std::uint32_t>(manifest.segmentCount))) {
              throw std::runtime_error("tensor manifest authority or source count rejected");
            }
            // Never park the worker on a pending network read. An already
            // settled batch can proceed to get() and recheck authority here.
            if (ready && ready->membersReady) {
              if (authenticatedBatch->wait_for(std::chrono::milliseconds(0)) !=
                  std::future_status::ready) {
                ready->admittedManifest.emplace(PendingRoot::AdmittedManifest{
                  std::move(manifest), manifestFetchedAt, segmentsStartedAt, {}, {}});
                ready->operation.emplace(std::move(*authenticatedBatch));
                abortOnExit.cancelled.reset();
                return std::nullopt;
              }
              if (m_workStatistics) m_workStatistics->addCount("tensor.membersAlreadyReady", 1);
            }
          }
          else if (ready && (manifest.segmentCount > 1 || !inlineFirstReceived)) {
            if (m_workStatistics) m_workStatistics->addCount("tensor.inlineRootFallbacks", 1);
          }
          collected.inlineFirstReceived = inlineFirstReceived;
        }

        collected.segments.reserve(manifest.segmentCount);
        collected.ciphertextDigests.reserve(manifest.segmentCount);
        if (!resumingExactMembers) collected.timing = detail::nativePhaseStarted();
        std::vector<ndn::Buffer> batchWires;
        std::optional<ExactOperation> pendingBatch;
        std::shared_ptr<std::atomic<SteadyClock::duration::rep>> batchProgressDeadline;
        auto batchFetchTiming = detail::nativePhaseStarted();
        std::size_t batchOffset = 0;
        if (speculativeFirst) {
          speculativeFirst->confirmPublication();
        }
        if (speculativeWholeStarted) {
          // Hints schedule exact names, not content acceptance. Generation
          // lineage can change the encoded byte count without changing those
          // names. Authenticate and validate every packet against the actual
          // manifest below instead of discarding a useful same-count batch.
          const bool matches = manifest.segmentCount == prefetchCount;
          if (matches) {
            speculativeWhole->confirmPublication();
            {
              NativeWorkScope wait(m_workStatistics,
                                   "dependency-speculative-batch-wait",
                                   NativeWorkKind::WAIT);
              while (speculativeWhole->wait_for(std::chrono::milliseconds(5)) !=
                     std::future_status::ready) {
                if (cancelled->load(std::memory_order_acquire) ||
                    m_groupCoordinator->terminal() || remainingDeadlineMs(hardDeadline) == 0 ||
                    speculativeExpired())
                  throw std::runtime_error("NDNSF_DATA_V1 speculative batch fetch aborted");
              }
            }
            auto result = speculativeWhole->get();
            const auto expectedContents = manifest.segmentCount -
              (edge.inlineFirstSegment ? 1U : 0U);
            if (result && result->contents.size() == expectedContents) {
              mergeTransferMetrics(transportMetrics, result->metrics);
              batchWires = std::move(result->contents);
              // On an inline opt-in this batch contains only segments 1..N-1.
              // Segment 0 is consumed from the in-band owner before any batch
              // wire, and a plain-root fallback fetches it on its own authority
              // instead of copying it into this batch.
              speculativeWholeUsed = true;
              collected.maximumBatchSize = expectedContents;
              collected.batchCalls = 1;
            }
          }
          if (!speculativeWholeUsed) {
            speculativeWhole->cancel();
            speculativeWholeFallback = true;
          }
          speculativeWhole.reset();
        }
        auto fetchBatch = [&](std::size_t firstIndex, bool reserveFirst) {
          const auto count = std::min<std::uint64_t>(manifest.segmentCount - firstIndex,
            segmentBatchLimit(capability.maxInflightBytes - collected.fetchedBytes, reserveFirst));
          batchFetchTiming = detail::nativePhaseStarted();
          auto batch = startExactMembers(firstIndex, count, ready && collected.batchCalls == 0);
          pendingBatch.emplace(std::move(batch.first));
          batchProgressDeadline = std::move(batch.second);
          batchWires.clear();
          batchOffset = 0;
          collected.pendingCount = count;
          collected.maximumBatchSize = std::max(collected.maximumBatchSize, collected.pendingCount);
          ++collected.batchCalls;
        };
        // Queue the rolling window before waiting for segment0.
        // Core owns the asynchronous handlers; this edge already has a worker.
        const auto firstBatchIndex = (speculativeFirstStarted ||
          (!speculativeWholeUsed && collected.inlineFirstReceived)) ? 1U : 0U;
        if (authenticatedBatch) {
          NativeWorkScope wait(m_workStatistics, "dependency-next-batch-wait", NativeWorkKind::WAIT);
          auto result = authenticatedBatch->get();
          if (!result || result->contents.size() != manifest.segmentCount) {
            if (std::getenv("NDNSF_MANIFEST_ROOT_MAC_DIAG") != nullptr) {
              std::cout << "NDNSF_MEMBER_BATCH_DIAG has_result=" << (result ? 1 : 0)
                        << " contents=" << (result ? result->contents.size() : 0)
                        << " expected=" << manifest.segmentCount
                        << " cancelled=" << (batchCancelled && batchCancelled->load() ? 1 : 0)
                        << std::endl;
            }
            throw std::runtime_error("failed manifest-authenticated tensor batch");
          }
          mergeTransferMetrics(transportMetrics, result->metrics);
          batchWires = std::move(result->contents);
          // DI receives a single verified batch. Core reports its actual
          // Interest flight separately, including manifest and page slots.
          collected.maximumBatchSize = batchWires.size();
          ++collected.batchCalls;
        }
        else if (resumingExactMembers) {
          auto result = ready->operation->get();
          if (!result || result->contents.size() != collected.pendingCount) {
            throw std::runtime_error("failed signed exact Data batch");
          }
          mergeTransferMetrics(transportMetrics, result->metrics);
          batchWires = std::move(result->contents);
          detail::logNativeWorkPhase(edge.requestId, "tensor_segment_batch_fetch_wait",
                                    ready->timing, edge.consumerRole);
        }
        else if (!speculativeWholeUsed && firstBatchIndex < manifest.segmentCount) {
          fetchBatch(firstBatchIndex, speculativeFirstStarted || collected.inlineFirstReceived);
        }
        for (std::size_t index = collected.segments.size(); index < manifest.segmentCount; ++index) {
          if (cancelled->load(std::memory_order_acquire) ||
              m_groupCoordinator->terminal() || remainingDeadlineMs(hardDeadline) == 0) {
            throw std::runtime_error("NDNSF_DATA_V1 segment fetch aborted");
          }
          SegmentFetchResult fetched;
          const bool useInlineFirst = index == 0 && collected.inlineFirstReceived;
          if (useInlineFirst) {
            fetched.received = true;
          }
          else if (index == 0 && speculativeFirstStarted) {
            {
              NativeWorkScope wait(m_workStatistics,
                                   "dependency-first-segment-wait",
                                   NativeWorkKind::WAIT);
              while (speculativeFirst->wait_for(std::chrono::milliseconds(5)) !=
                     std::future_status::ready) {
                if (cancelled->load(std::memory_order_acquire) ||
                    m_groupCoordinator->terminal() || remainingDeadlineMs(hardDeadline) == 0 ||
                    speculativeExpired()) {
                  throw std::runtime_error("NDNSF_DATA_V1 segment fetch aborted");
                }
              }
            }
            auto firstResult = speculativeFirst->get();
            if (firstResult) {
              fetched.wire = std::move(firstResult->contents.front());
              fetched.metrics = std::move(firstResult->metrics);
              fetched.received = true;
              if (fetched.wire.size() > ndn::MAX_NDN_PACKET_SIZE) {
                throw std::runtime_error("speculative first segment exceeds packet budget");
              }
            }
            else {
              fetched.failure = std::make_exception_ptr(
                std::runtime_error("failed speculative exact first segment"));
            }
            if (speculativeExpired()) {
              throw std::runtime_error("NDNSF_DATA_V1 speculative window expired");
            }
            if (!fetched.received) {
              mergeTransferMetrics(transportMetrics, fetched.metrics);
              if (cancelled->load(std::memory_order_acquire) ||
                  m_groupCoordinator->terminal() || remainingDeadlineMs(hardDeadline) == 0 ||
                  speculativeExpired()) {
                if (fetched.failure) std::rethrow_exception(fetched.failure);
                throw std::runtime_error("NDNSF_DATA_V1 speculative fetch aborted");
              }
              speculativeFirstFallback = true;
              if (dependencyObjectTraceEnabled()) {
                std::ostringstream miss;
                miss << "NDNSF_DI_DEPENDENCY_FETCH_PHASE session=" << sessionId
                     << " scope=" << edge.scope
                     << " phase=speculative_first_miss fallback=bounded-normal-fetch";
                logRuntimeEvidence(miss.str());
              }
              fetched = fetchSegment(exactTensorSegmentName(edge, 0, plannedName), true);
              if (!fetched.received) {
                mergeTransferMetrics(transportMetrics, fetched.metrics);
                if (fetched.failure) std::rethrow_exception(fetched.failure);
                throw std::runtime_error("failed to fetch signed exact first segment");
              }
            }
            else {
              speculativeFirstUsed = true;
            }
          }
          else if (index == 0 && speculativeWholeUsed && edge.inlineFirstSegment) {
            // A plain root omits the inline segment while the speculative
            // batch starts at segment 1. Retrieve segment 0 under its own
            // exact-name/hard-deadline authority before consuming that batch.
            fetched.wire = fetchExact(exactTensorSegmentName(edge, 0, plannedName), false);
            fetched.received = true;
          }
          else {
            if (batchOffset == batchWires.size()) {
              if (!pendingBatch || !batchWires.empty()) fetchBatch(index, false);
              if (ready) {
                // A resumed batch can run on a different worker.
                batchFetchTiming.threadCpuNs = -1;
                collected.timing.threadCpuNs = -1;
                ready->timing = batchFetchTiming;
                ready->operation.emplace(std::move(*pendingBatch));
                ready->admittedManifest.emplace(PendingRoot::AdmittedManifest{
                  std::move(manifest), manifestFetchedAt, segmentsStartedAt,
                  std::move(transportMetrics), std::move(collected)});
                // Keep the same read slot and cancellation flag through the next notification.
                abortOnExit.cancelled.reset();
                return std::nullopt;
              }
              {
                NativeWorkScope wait(m_workStatistics,
                                     "dependency-next-batch-wait",
                                     NativeWorkKind::WAIT);
                while (pendingBatch->wait_for(std::chrono::milliseconds(5)) !=
                       std::future_status::ready) {
                  if (cancelled->load(std::memory_order_acquire) ||
                      m_groupCoordinator->terminal() || remainingDeadlineMs(hardDeadline) == 0 ||
                      SteadyClock::now().time_since_epoch().count() >=
                        batchProgressDeadline->load(std::memory_order_acquire)) {
                    throw std::runtime_error("NDNSF_DATA_V1 batch fetch aborted");
                  }
                }
              }
              auto batchResult = pendingBatch->get();
              if (!batchResult || batchResult->contents.size() != collected.pendingCount) {
                throw std::runtime_error("failed signed exact Data batch");
              }
              mergeTransferMetrics(transportMetrics, batchResult->metrics);
              batchWires = std::move(batchResult->contents);
              batchOffset = 0;
              detail::logNativeWorkPhase(edge.requestId, "tensor_segment_batch_fetch_wait",
                                        batchFetchTiming, edge.consumerRole);
            }
            fetched.wire = std::move(batchWires[batchOffset++]);
            fetched.received = true;
          }
          mergeTransferMetrics(transportMetrics, fetched.metrics);
          if (!m_groupCoordinator->recordProgress(nowEpochMs())) {
            throw std::runtime_error(
              "NDNSF_DATA_V1 no-progress/hard deadline or cancellation");
          }
          auto dataName = exactTensorSegmentName(edge, index, plannedName);
          const auto wire = useInlineFirst
            ? ndn::span<const std::uint8_t>(manifestWire.data() + inlineFirstOffset,
                                           inlineFirstLength)
            : ndn::span<const std::uint8_t>(fetched.wire);
          if (wire.size() > capability.maxInflightBytes - collected.fetchedBytes) {
            throw std::runtime_error("exact tensor ciphertext exceeds inflight bound");
          }
          collected.fetchedBytes += wire.size();
          const auto ciphertextDigest = sha256TensorBytesView(wire);
          if (!manifest.compactContextRequired) {
            if (ciphertextDigest != manifest.orderedSegmentDigests[index]) {
              throw std::runtime_error(
                "TensorObjectManifestV1 ciphertext segment digest mismatch");
            }
          }
          else {
            collected.ciphertextDigests.push_back(ciphertextDigest);
          }
          if (useInlineFirst) {
            collected.segments.emplace_back(std::move(dataName),
                                            std::move(manifestWire),
                                            inlineFirstOffset, inlineFirstLength);
          }
          else {
            collected.segments.emplace_back(std::move(dataName),
                                            std::move(fetched.wire), 0, wire.size());
          }
        }
        detail::logNativeWorkPhase(edge.requestId, "tensor_segments_collect",
                                  collected.timing, edge.consumerRole);
        if (dependencyObjectTraceEnabled()) {
          const auto segmentsFetchedAt = std::chrono::steady_clock::now();
          std::ostringstream record;
          record << "NDNSF_DI_DEPENDENCY_FETCH_PHASE"
                 << " session=" << sessionId << " scope=" << edge.scope
                 << " phase=exact_segments segment_count=" << manifest.segmentCount
                 << " window_limit=" << collected.maximumBatchSize
                 << " batch_calls=" << collected.batchCalls
                 << " speculative_first_started=" << speculativeFirstStarted
                 << " speculative_first_used=" << speculativeFirstUsed
                 << " speculative_first_fallback=" << speculativeFirstFallback
                 << " speculative_prefetch_count=" << prefetchCount
                 << " speculative_prefetch_started=" << speculativeWholeStarted
                 << " speculative_prefetch_used=" << speculativeWholeUsed
                 << " speculative_prefetch_fallback=" << speculativeWholeFallback
                 << " speculative_prefetch_observed=" << observedSizingUsed
                 << " prefetch_bundle_bytes=" << prefetchBytes
                 << " prefetch_segment_bytes=" << prefetchSegmentBytes
                 << " manifest_total_bytes=" << manifest.totalBytes
                 << " inline_first_received=" << collected.inlineFirstReceived
                 << " manifest_segment_bytes=" << manifest.segmentSize
                 << " segment_manifest=" << edge.segmentManifest.has_value()
                 << " manifest_certificate_validations=" << transportMetrics.manifestCertificateValidations
                 << " manifest_hash_verified_members=" << transportMetrics.manifestVerifiedMembers
                 << " manifest_control_wire_bytes=" << transportMetrics.manifestControlWireBytes
                 << " manifest_fetch_us=" << std::chrono::duration_cast<
                      std::chrono::microseconds>(manifestFetchedAt - started).count()
                 << " segment_fetch_us=" << std::chrono::duration_cast<
                      std::chrono::microseconds>(segmentsFetchedAt - segmentsStartedAt).count();
          logRuntimeEvidence(record.str());
        }
        const auto manifestCommitmentTiming = detail::nativePhaseStarted();
        NativeWorkScope commitmentWork(m_workStatistics, "tensor-ciphertext-commitment",
                                       NativeWorkKind::LOCAL);
        if (manifest.compactContextRequired) {
          std::vector<std::uint8_t> digestCommitmentInput;
          for (const auto& digest : collected.ciphertextDigests) {
            digestCommitmentInput.insert(
              digestCommitmentInput.end(), digest.begin(), digest.end());
          }
          if (sha256TensorBytes(digestCommitmentInput) !=
                manifest.compactSegmentDigestCommitment) {
            throw std::runtime_error(
              "TensorObjectManifestV1 ciphertext commitment mismatch");
          }
          manifest.orderedSegmentDigests = std::move(collected.ciphertextDigests);
          const auto signingBytes = manifest.completeCompactContext();
          if (!m_groupCoordinator->verifyTensorObjectManifest(
                signingBytes, manifest.producerSignature, producerRank)) {
            throw std::runtime_error(
              "TensorObjectManifestV1 producer signature mismatch");
          }
        }
        commitmentWork.finish();
        detail::logNativeWorkPhase(edge.requestId, "tensor_manifest_commitment_validate",
                                  manifestCommitmentTiming, edge.consumerRole);

        const auto segmentsDecodeTiming = detail::nativePhaseStarted();
        NativeWorkScope decodeSegmentsWork(m_workStatistics, "tensor-segments-decode-open",
                                           NativeWorkKind::LOCAL);
        // All ciphertext is owned by this read. GCM preserves length, so
        // the actual received bytes also bound the contiguous plaintext.
        if (collected.segments.size() != manifest.segmentCount ||
            manifest.totalBytes > collected.fetchedBytes)
          throw std::runtime_error("NDNSF_DATA_V1 exact tensor object is incomplete");
        TensorBundle bundle;
        bundle.name = edge.tensors.size() == 1 ? edge.tensors.front() : edge.plannedDataName;
        if (manifest.segmentCount > 1)
          bundle.payload.reserve(manifest.totalBytes);
        // Diagnostic only (NDNSF_DI_DECODE_TIMING): split the per-segment cost
        // into inner-manifest decode and everything else in the loop.
        const bool timeDecode = std::getenv("NDNSF_DI_DECODE_TIMING") != nullptr;
        std::chrono::steady_clock::duration decodeImplTime{};
        std::chrono::steady_clock::duration decodeRestTime{};
        using ExactName = ProviderGroupCoordinator::ExactSegmentName;
        std::optional<ExactName> firstName;
        const auto decodeLoopStarted = std::chrono::steady_clock::now();
        for (std::size_t segmentIndex = 0;
             segmentIndex < collected.segments.size(); ++segmentIndex) {
          const auto segmentStarted = std::chrono::steady_clock::now();
          auto& fetched = collected.segments[segmentIndex];
          // The bounded view is rebuilt from the stored owner and offset, so
          // it stays valid after this request has been parked and resumed.
          const auto wire = fetched.view();
          // Keep the exact fetched identities authoritative. ExactName reuses
          // the first URI prefix only after comparing the typed components.
          std::optional<ExactName> sibling;
          const auto& exactName = firstName
            ? sibling.emplace(std::move(fetched.name), &*firstName)
            : firstName.emplace(std::move(fetched.name));
          // The outer signed TensorObject manifest is the authority for the
          // complete ciphertext object. Compact inner segments therefore
          // carry only the operation digest and crypto envelope; restore the
          // non-wire edge bindings before passing them to the coordinator.
          // Secure compact decode borrows ciphertext directly from this stable
          // fetched wire. `decoded` and `wire` remain alive until acceptance
          // below; the span is never retained beyond this synchronous loop.
          ndn::span<const std::uint8_t> borrowedCiphertext;
          auto decoded = ProviderGroupCoordinator::decodeSegmentImpl(
            wire, exactName.uri(), &borrowedCiphertext, m_dispatchMacKey != nullptr);
          if (timeDecode) {
            decodeImplTime += std::chrono::steady_clock::now() - segmentStarted;
          }
          if (decoded.segments.size() != 1) {
            throw std::runtime_error(
              "NDNSF_DATA_V1 segment inner manifest mismatch");
          }
          auto& decodedSegment = decoded.segments.front();
          const auto ciphertext = borrowedCiphertext.data() != nullptr ? borrowedCiphertext
            : ndn::span<const std::uint8_t>(decodedSegment.ciphertext.data(),
                                          decodedSegment.ciphertext.size());
          const auto expectedBytes = segmentIndex + 1 == manifest.segmentCount
            ? manifest.totalBytes - segmentIndex * manifest.segmentSize
            : manifest.segmentSize;
          if (decodedSegment.descriptor.segmentNo != segmentIndex ||
              decodedSegment.descriptor.producerRank != producerRank ||
              ciphertext.size() != expectedBytes) {
            throw std::runtime_error("exact tensor segment index/rank/size mismatch");
          }
          const auto& decodedManifest = bindSegment(decoded, capability, manifest.segmentCount,
                                                     manifest.segmentSize, manifest.totalBytes,
                                                     manifest.createdAtMs);
          if (decodedManifest.requestId != capability.requestId ||
              decodedManifest.attemptId != capability.attemptId ||
              decodedManifest.planDigest != capability.planDigest ||
              decodedManifest.groupId != capability.groupId ||
              decodedManifest.epoch != capability.epoch ||
              decodedManifest.operationIndex != edge.collectiveOperationIndex ||
              decodedManifest.producerRank != producerRank ||
              decodedManifest.sourceLayoutDigest !=
                edge.collectiveSourceLayoutDigest ||
              decodedManifest.targetLayoutDigest !=
                edge.collectiveTargetLayoutDigest ||
              decodedManifest.tensorDigest != edge.tensorDigest ||
              decodedManifest.segmentCount != manifest.segmentCount ||
              decodedManifest.totalBytes != manifest.totalBytes ||
              (decodedManifest.externalSegmentDigests &&
               decodedManifest.transportManifestDigest !=
                 decodedSegment.descriptor.manifestDigest)) {
            throw std::runtime_error(
              "NDNSF_DATA_V1 segment inner manifest mismatch");
          }
          const auto& segment = decodedSegment;
          auto accepted =
            m_groupCoordinator->acceptAndOpenSegmentWithNameBorrowed(
              decodedManifest, segment, ciphertext, exactName,
              segmentBatch ? &*segmentBatch : nullptr);
          // The authenticated descriptor above must match the next index.
          auto& plaintext = accepted.second;
          if (plaintext.size() > manifest.totalBytes - bundle.payload.size())
            throw std::runtime_error("TensorObjectManifestV1 reconstructed content mismatch");
          if (manifest.segmentCount == 1)
            bundle.payload = std::move(plaintext);
          else
            bundle.payload.insert(bundle.payload.end(), plaintext.begin(), plaintext.end());
        }
        if (timeDecode) {
          const auto loopTotal = std::chrono::steady_clock::now() - decodeLoopStarted;
          const auto ms = [] (auto d) {
            return std::chrono::duration<double, std::milli>(d).count();
          };
          std::cout << "NDNSF_DI_DECODE_SPLIT_MS decode_impl=" << ms(decodeImplTime)
                    << " loop_total=" << ms(loopTotal)
                    << " rest=" << ms(loopTotal - decodeImplTime)
                    << " segments=" << collected.segments.size() << std::endl;
        }
        decodeSegmentsWork.finish();
        detail::logNativeWorkPhase(edge.requestId, "tensor_segments_decode_decrypt",
                                  segmentsDecodeTiming, edge.consumerRole);
        const auto reconstructTiming = detail::nativePhaseStarted();
        NativeWorkScope reconstructWork(m_workStatistics, "tensor-reconstruct-validate",
                                        NativeWorkKind::LOCAL);
        if (bundle.payload.size() != manifest.totalBytes ||
            sha256TensorBytes(bundle.payload) != manifest.contentDigest) {
          throw std::runtime_error(
            "TensorObjectManifestV1 reconstructed content mismatch");
        }
        // Authenticate the complete encoded object before allocating its
        // bounded expansion. Local consumers retain the original tensor wire.
        if (manifest.unpackedBytes != 0) {
          bundle.payload = unpackTensorBundleFromTransport(bundle.payload, manifest.unpackedBytes);
          if (bundle.payload.size() != manifest.unpackedBytes ||
              !isEncodedTensorBundle(bundle.payload)) {
            throw std::invalid_argument("packed tensor bundle does not match signed expansion");
          }
        }
        bundle.expectedSegments = manifest.segmentCount;
        bundle.expectedBytes = bundle.payload.size();
        attachTransferObservation(edge, bundle, "receive", transportMetrics,
                                  m_collectTransferObservations);
        validateCanonicalYoloMergeInput(edge, bundle, m_workStatistics);
        if (authenticatedBatch && m_workStatistics) {
          m_workStatistics->addCount("tensor.manifest.certificateValidations",
                                     transportMetrics.manifestCertificateValidations);
          m_workStatistics->addCount("tensor.manifest.hashVerifiedMembers",
                                     transportMetrics.manifestVerifiedMembers);
        }
        reconstructWork.finish();
        detail::logNativeWorkPhase(edge.requestId, "tensor_reconstruct_validate",
                                  reconstructTiming, edge.consumerRole);
        logDependencyObject(sessionId, edge, "fetch-exact-ndn",
                            bundle.payload.size(), "ok", manifest.totalBytes);
        logDependencyStageMarker("complete", sessionId, edge, m_ctx.localProvider(),
                                 ready ? &ready->queueTiming : nullptr);
        if (!sizingKey.empty() && !m_groupCoordinator->terminal()) {
          std::lock_guard<std::mutex> lock(m_decodedSizingMutex);
          if (!cancelled->load(std::memory_order_acquire)) {
            m_decodedSizing = DecodedTensorSizing{
              sizingKey, edge.round, manifest.totalBytes, manifest.segmentSize};
          }
        }
        if (bundle.transferObservation) {
          bundle.transferObservation->readySteadyNs = std::chrono::duration_cast<
            std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        }
        observeNetworkTransfer(m_workStatistics, inferenceEpochForEdge(edge),
          NativeNetworkTransferKind::RECEIVE, transportMetrics, bundle.transferObservation.get());
        return bundle;
      }
      throw std::invalid_argument("C04 tensor endpoint is required for network dependency fetch");
    }
    if (const auto* trace = std::getenv("NDNSF_DI_RUNTIME_TIMING");
        trace != nullptr && *trace != '\0' && *trace != '0') {
      std::ostringstream record;
      record << "NDNSF_DI_DEPENDENCY_FETCH_BEGIN session=" << sessionId
             << " scope=" << edge.scope
             << " key_scope=" << edge.transportScope
             << " planned_name=" << edge.plannedDataName
             << " use_data_v1=" << (edge.useNdnsfDataV1 ? 1 : 0);
      logRuntimeEvidence(record.str());
    }
    auto payload = m_ctx.fetchLarge(
      ndn::Name(edge.plannedDataName),
      edge.transportScope.empty() ? edge.scope : edge.transportScope,
      m_fetchTimeoutMs,
      edge.expectedSegments,
      &transportMetrics);
    if (!payload) {
      throw std::runtime_error(
        "failed to fetch planned dependency object: " +
        edge.plannedDataName);
    }
    TensorBundle bundle;
    bundle.name = edge.tensors.size() == 1 ? edge.tensors.front() : edge.plannedDataName;
    bundle.payload.assign(payload->data(), payload->data() + payload->size());
    bundle.expectedSegments = edge.expectedSegments;
    bundle.expectedBytes = edge.expectedBytes;
    attachTransferObservation(edge, bundle, "receive", transportMetrics,
                              m_collectTransferObservations);
    validateCanonicalYoloMergeInput(edge, bundle, m_workStatistics);
    logDependencyObject(sessionId, edge, "fetch", bundle.payload.size(), "ok");
    logDependencyStageMarker("complete", sessionId, edge, m_ctx.localProvider());
    if (bundle.transferObservation) {
      bundle.transferObservation->readySteadyNs = std::chrono::duration_cast<
        std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    observeNetworkTransfer(m_workStatistics, inferenceEpochForEdge(edge),
      NativeNetworkTransferKind::RECEIVE, transportMetrics, bundle.transferObservation.get());
    return bundle;
   }
   catch (...) {
     observeNetworkTransfer(m_workStatistics, inferenceEpochForEdge(edge),
       NativeNetworkTransferKind::RECEIVE_FAILED, transportMetrics);
     try {
       logDependencyStageMarker("failed", sessionId, edge, m_ctx.localProvider());
     }
     catch (...) {
       // Preserve the original transport/validation exception.
     }
     if (reportFirstRead) reportFirstRead(std::current_exception());
     throw;
   }
  };
  if (serial) {
    auto credit = reserveRead(edge);
    serial->result = fetch().value();
    serial->result.readCredit = std::move(credit);
    return {};
  }
  if (std::getenv("NDNSF_MEMBER_ONLY_DIAG") != nullptr) {
    std::cout << "NDNSF_PREFETCH_DISPATCH queue=" << (m_prefetchQueue ? 1 : 0) << std::endl;
  }
  // Step reads need a synchronous admission decision before the worker
  // removes a speculative edge from its deferred set.
  auto stepCredit = notify == Notify::RESULT ? reserveRead(edge) : nullptr;
  if (!m_prefetchQueue) {
    auto result = std::async(std::launch::async, [this, snapshot, reportFirstRead,
                                                  credit = std::move(stepCredit), notify,
                                                  fetch = std::move(fetch)]() mutable {
      try {
        if (notify != Notify::RESULT) credit = reserveRead(snapshot->edge);
      }
      catch (...) {
        if (reportFirstRead) reportFirstRead(std::current_exception());
        throw;
      }
      auto bundle = fetch().value();
      bundle.readCredit = std::move(credit);
      return bundle;
    });
    return {std::move(result), std::move(firstReadStarted), {}, {}, std::move(notifyFirstRead)};
  }
  auto resultPromise = std::make_shared<std::promise<TensorBundle>>();
  auto result = resultPromise->get_future();
  // Exact member reads with only a future have no ready queue or subscriber.
  const auto readiness = memberOnly && notify == Notify::NONE ? nullptr :
    std::make_shared<PrefetchReadyNotification>();
  const auto fail = [resultPromise, reportFirstRead, readiness](std::exception_ptr error) {
    if (reportFirstRead) reportFirstRead(error);
    resultPromise->set_exception(std::move(error));
    if (readiness) readiness->result.complete();
  };
  const auto succeed = [resultPromise, readiness](TensorBundle bundle) {
    resultPromise->set_value(std::move(bundle));
    if (readiness) readiness->result.complete();
  };
  const auto queue = m_prefetchQueue;
  // Preserve learned sizing and multi-segment speculation on their existing
  // path. The ready queue can begin with only the signed root for other reads.
  const bool mayLearnSizes = edge.namingOperationStride != 0 &&
    edge.round / edge.namingOperationStride != 0 &&
    detail::isPipelineActivationTransfer(edge.operationKind) &&
    edge.prefetchBundleBytes == 0 && edge.prefetchSegmentBytes == 0;
  const bool inlineRoot = edge.inlineFirstSegment &&
    !mayLearnSizes &&
    (edge.prefetchSegmentBytes == 0 || edge.prefetchBundleBytes <= edge.prefetchSegmentBytes);
  // Member-only reads have no root object to wait for, so they never enter
  // the ready queue: the task runs the member batch directly.
  const bool useReadyQueue = edge.useNdnsfDataV1 && (edge.segmentManifest || inlineRoot) &&
    !memberOnly;
  auto neededByStep = useReadyQueue
    ? std::shared_ptr<std::atomic_bool>(readiness, &readiness->neededByStep) : nullptr;
  const auto startInlineRoot =
    [this, cancelled, reportFirstRead](const DependencyEdge& edge,
                                       const AuthorizedTensorRead& authority) {
      const auto remaining = remainingDeadlineMs(authority.deadline);
      if (remaining == 0 || cancelled->load(std::memory_order_acquire) ||
          m_groupCoordinator->terminal()) {
        throw std::runtime_error("NDNSF_DATA_V1 exact root deadline or cancellation");
      }
      CollaborationTransferMetrics exactAuth;
      configureAuthentication(edge, exactAuth, memberKey(edge));
      return m_ctx.startAuthenticatedExactDataBatch(
        edge.transportScope.empty() ? edge.scope : edge.transportScope,
        {authority.manifestName}, authority.producerName,
        static_cast<int>(std::min<std::uint64_t>(remaining, std::numeric_limits<int>::max())),
        [coordinator = m_groupCoordinator, cancelled, publication = authority.publication] {
          return cancelled->load(std::memory_order_acquire) || coordinator->terminal() ||
                 (publication && publication->stopIfExpired(ReadClock::now()));
        }, reportFirstRead,
        ndn_service_framework::ServiceProvider::ExactDataFetchPhase::AwaitPublication,
        {}, 1, detail::makeCollaborationWorkObserver(
          m_workStatistics, inferenceEpochForEdge(edge)), &exactAuth);
    };
  std::shared_ptr<PendingRoot> pending;
  try {
    if (useReadyQueue) {
      auto root = std::make_shared<PendingRoot>();
      root->progressDeadline = std::make_shared<ProgressDeadline>(0);
      root->batchCancelled = std::make_shared<std::atomic<bool>>(false);
      root->fetch = std::move(fetch);
      root->snapshot = snapshot;
      root->first = first;
      root->subscribers.push_back({resultPromise, readiness, {}});
      root->statistics = m_workStatistics;
      root->neededByStep = neededByStep;
      const bool deferArm = m_deferInlineRootSetup && queue->applicationReady &&
        edge.operationKind == "TENSOR_PARTIAL" && inlineRoot &&
        !edge.segmentManifest && !observeFirstRead;
      if (deferArm) {
        root->arm = [this, snapshot, authorize, startInlineRoot,
                     submittedAt = ReadClock::now()](PendingRoot& target) {
          const std::string& sessionId = snapshot->sessionId;
          const DependencyEdge& edge = snapshot->edge;
          NativeWorkScope setup(m_workStatistics, "dependency-prefetch-start",
                                 NativeWorkKind::LOCAL, inferenceEpochForEdge(edge));
          if (ReadClock::now() >= submittedAt + std::chrono::milliseconds(edge.hardDeadlineMs))
            throw std::runtime_error("NDNSF_DATA_V1 exact root hard deadline expired in queue");
          target.authority = authorize(sessionId, edge, submittedAt);
          target.timing = detail::nativePhaseStarted();
          target.timing.threadCpuNs = -1;
          return startInlineRoot(edge, target.authority);
        };
      }
      else {
        root->authority = authorize(sessionId, edge);
        if (edge.segmentManifest)
          root->membersReady = std::make_shared<detail::WorkReadyNotification>();
      }
      {
        std::unique_lock lock(queue->mutex);
        std::size_t reservations = 0;
        std::shared_ptr<PendingRoot> shared;
        for (const auto& active : queue->pendingRoots) {
          reservations += active->subscribers.size();
          if (active->snapshot->sessionId == sessionId &&
              active->snapshot->edge.plannedDataName == edge.plannedDataName &&
              active->snapshot->edge.consumerRole == edge.consumerRole) {
            if (!PendingRoot::sameRead(*active->snapshot, *snapshot))
              throw std::invalid_argument("conflicting in-flight tensor projection");
            if (first && active->first) shared = active;
          }
        }
        if (queue->stopped || reservations >= m_prefetchReadLimit) {
          throw std::runtime_error("dependency root prefetch limit reached or stopped");
        }
        root->subscribers.front().credit = notify == Notify::RESULT
          ? std::move(stepCredit) : reserveRead(edge);
        if (shared) {
          shared->subscribers.push_back(std::move(root->subscribers.front()));
          lock.unlock();
          if (issued) {
            firstReadStarted = shared->first->started;
            shared->first->attach(issued);
          }
          return {std::move(result), std::move(firstReadStarted),
                  [readiness](std::function<void()> observer) {
                    readiness->result.subscribe(std::move(observer));
                  }, shared->neededByStep, std::move(notifyFirstRead)};
        }
        if (!deferArm) {
          root->timing = detail::nativePhaseStarted();
          root->timing.threadCpuNs = -1; // Submission and completion run on different threads.
          root->operation.emplace(edge.segmentManifest
            ? startManifestRead(edge, root->authority, root->progressDeadline, root->batchCancelled,
                                [membersReady = root->membersReady] { membersReady->complete(); })
            : startInlineRoot(edge, root->authority));
        }
        queue->pendingRoots.insert(root);
        pending = std::move(root);
      }
      if (deferArm)
        queue->dispatch(pending);
      else
        queue->watch(pending, false);
    }
    else {
      std::lock_guard<std::mutex> lock(queue->mutex);
      if (queue->stopped) {
        throw std::runtime_error("dependency prefetch worker queue is stopped");
      }
      if (!queue->postCompatibility([fetch = std::move(fetch), succeed, fail,
                                     credit = notify == Notify::RESULT
                                       ? std::move(stepCredit) : reserveRead(edge)]() mutable {
            try {
              auto bundle = fetch().value();
              bundle.readCredit = std::move(credit);
              succeed(std::move(bundle));
            }
            catch (...) {
              credit.reset();
              fail(std::current_exception());
            }
          })) {
        throw std::runtime_error("dependency prefetch worker queue is full or stopped");
      }
    }
  }
  catch (...) {
    const auto failure = std::current_exception();
    bool owned;
    {
      std::lock_guard<std::mutex> lock(queue->mutex);
      owned = !pending || queue->pendingRoots.erase(pending) != 0;
    }
    if (pending && owned) pending->fail(failure);
    else if (owned) fail(failure);
  }
  if (!readiness)
    return {std::move(result), {}, {}, {}, {}};
  return {std::move(result), std::move(firstReadStarted),
          [readiness] (std::function<void()> observer) {
            readiness->result.subscribe(std::move(observer));
          }, std::move(neededByStep), std::move(notifyFirstRead)};
}

bool
NdnsfCollaborationDependencyIo::supportsPromptPrefetchCancellation(
  const DependencyEdge& edge) const noexcept
{
  // Speculation requires a request-owned pool. A last future from the
  // compatibility std::async path can block when the compute worker releases it.
  return edge.useNdnsfDataV1 && m_prefetchQueue != nullptr;
}

void
NdnsfCollaborationDependencyIo::cancelPendingPrefetches() noexcept
{
  m_pendingPrefetchCancelled->store(true, std::memory_order_release);
  {
    std::lock_guard<std::mutex> lock(m_decodedSizingMutex);
    m_decodedSizing.reset();
  }
  // Existing exact-fetch cancellation polling owns the Face handles.
}

void
NdnsfCollaborationDependencyIo::drainPendingPrefetches() noexcept
{
  if (!m_prefetchQueue) return;
  std::set<std::shared_ptr<PendingRoot>> pending;
  {
    std::lock_guard<std::mutex> lock(m_prefetchQueue->mutex);
    m_prefetchQueue->stopped = true;
    for (auto it = m_prefetchQueue->pendingRoots.begin();
         it != m_prefetchQueue->pendingRoots.end();) {
      if ((*it)->running) {
        ++it;
      }
      else {
        pending.insert(m_prefetchQueue->pendingRoots.extract(it++));
      }
    }
  }
  for (const auto& root : pending) {
    root->fail(std::make_exception_ptr(std::runtime_error("dependency prefetch was cancelled")));
    if (root->operation) root->operation->cancel();
  }
  if (m_prefetchQueue->blocking) m_prefetchQueue->blocking->shutdown();
  if (m_prefetchQueue->ownsReady) m_prefetchQueue->ready->shutdown();
  std::unique_lock<std::mutex> lock(m_prefetchQueue->mutex);
  m_prefetchQueue->drained.wait(lock, [&] { return m_prefetchQueue->activeReadyTasks == 0; });
}

void
NdnsfCollaborationDependencyIo::publishOutput(const std::string& sessionId,
                                              const DependencyEdge& edge,
                                              const TensorBundle& bundle)
{
  publishOutputImpl(sessionId, edge, bundle, false);
}

void
NdnsfCollaborationDependencyIo::publishSerialExpertOutput(
  const std::string& sessionId, const DependencyEdge& edge, const TensorBundle& bundle)
{
  if (!edge.useNdnsfDataV1 || m_exactPacketDiskBudget || edge.consumerRoles.size() != 1 ||
      (edge.operationKind != "EXPERT_DISPATCH" && edge.operationKind != "EXPERT_RETURN"))
    throw std::invalid_argument("expected an in-memory single-consumer expert output");
  publishOutputImpl(sessionId, edge, bundle, true);
}

void
NdnsfCollaborationDependencyIo::publishOutputImpl(
  const std::string& sessionId, const DependencyEdge& edge, const TensorBundle& bundle,
  bool serialExpert)
{
  const bool memberOnly = m_memberOnly || edge.memberOnlyDataPlane;
  NativeWorkScope publicationWork(m_workStatistics, "tensor-output-publication",
                                 NativeWorkKind::LOCAL, publicationInferenceEpochForEdge(edge));
  // This is a network boundary: whatever the local hops did, the bytes that leave must be the
  // original wire form. A value produced locally is materialized here, exactly once, into its
  // own immutable buffer -- and the local owner stays alive for any other reader that still
  // holds it. Publishing happens before packing so the immutability rule holds: what is quoted
  // and signed below never aliases memory another step may still be writing.
  const bool publishTiming = std::getenv("NDNSF_DI_PUBLISH_TIMING") != nullptr;
  const auto stamp = [publishTiming] {
    return publishTiming ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
  };
  const auto publishStarted = stamp();
  std::optional<TensorBundle> materialized;
  if (bundle.localTensors)
    materialized.emplace(materializeTensorBundleWire(bundle, m_workStatistics));
  const auto materializeDone = stamp();
  if (publishTiming) {
    std::cout << "NDNSF_DI_PUBLISH_ENTER role=" << edge.producerRole
              << " segment_manifest=" << (edge.segmentManifest ? 1 : 0)
              << " materialize_ms="
              << std::chrono::duration<double, std::milli>(materializeDone - publishStarted).count()
              << std::endl;
  }
  const TensorBundle& bundleForWire = materialized ? *materialized : bundle;
  if (bundleForWire.localTensors) {
    throw std::logic_error("tensor publication still carries a local value");
  }
  if (m_workStatistics && m_workStatistics->epochProfilingEnabled()) {
    NativeWorkScope layoutWork(m_workStatistics, "profile-tensor-layout", NativeWorkKind::LOCAL);
    try {
      if (isEncodedTensorBundle(bundleForWire.payload)) {
        const auto views = decodeTensorBundleViews(bundleForWire.payload);
        auto members = NativeJson::array();
        for (std::size_t i = 0; i < std::min<std::size_t>(views.size(), 32); ++i) {
          const auto& tensor = views[i];
          members.push_back({{"name", tensor.name},
            {"type", static_cast<std::uint32_t>(tensor.elementType)},
            {"shape", tensor.shape}, {"bytes", tensor.payload.size()},
            {"lineageMetadata", tensor.name == generationEpochLineageTensorName()}});
        }
        if (views.size() > 32)
          m_workStatistics->addCount("profile.tensorLayoutTruncated", 1);
        logRuntimeEvidence("NDNSF_DI_TENSOR_LAYOUT " + nativeCanonicalJson(NativeJson{
          {"requestId", edge.requestId}, {"role", edge.producerRole},
          {"inferenceEpoch", inferenceEpochForEdge(edge)},
          {"producerInferenceEpoch", publicationInferenceEpochForEdge(edge)},
          {"operation", edge.operationKind}, {"dataName", edge.plannedDataName},
          {"bundleBytes", bundleForWire.payload.size()}, {"tensorCount", views.size()},
          {"members", std::move(members)}}));
      }
    }
    catch (...) {
      m_workStatistics->addCount("profile.tensorLayoutUnavailable", 1);
    }
  }
  if (edge.useNdnsfDataV1 && !edge.declaredByV3)
    throw std::invalid_argument("C04 tensor endpoint is required for network publication");
  if (m_protectedRuntime) {
    m_protectedRuntime->authorizeDataflow(
      ProtectedDataflowDirection::Publish, edge.endpointDigest,
      edge.producerRole, edge.consumerRole, nowEpochMs(), edge.round, m_workStatistics);
  }
  if (edge.useNdnsfDataV1) {
    if (!m_groupCoordinator || !m_groupCoordinator->hasCapability()) {
      throw std::runtime_error(
        "NDNSF_DATA_V1 dependency requires an active group capability");
    }
    const auto& capability = m_groupCoordinator->capability();
    const auto operation = operationForEdge(
      *m_groupCoordinator, edge.collectiveOperationIndex, m_workStatistics);
    if (operation.kind != edge.operationKind)
      throw std::invalid_argument("tensor operation differs from the signed capability");
    const auto producer = findProducerForEdge(*m_groupCoordinator, edge);
    if (!producer)
      throw std::invalid_argument("tensor Producer is not the local Provider");
    const std::string producerRank(producer->rank);
    const auto referenceStarted = stamp();
    const auto validatedNames = validateTensorReference(edge, producer->member, producer->name,
                                                         capability, operation, m_workStatistics,
                                                         m_dispatchMacKey != nullptr);
    const auto referenceDone = stamp();
    if (producer->name != m_ctx.localProvider())
      throw std::invalid_argument("tensor Producer is not the local Provider");
    if (!m_groupCoordinator->beginOperation(nowEpochMs())) {
      throw std::runtime_error(
        "NDNSF_DATA_V1 group cannot begin publication operation");
    }
    if (edge.declaredByV3 && bundleForWire.payload.size() > NATIVE_EXACT_MEMORY_BYTES)
      throw std::length_error("tensor publication exceeds original cache capacity");
    if (bundleForWire.payload.size() > operation.maxBytes ||
        bundleForWire.payload.size() > capability.maxInflightBytes) {
      throw std::length_error("tensor publication exceeds signed raw byte budget");
    }
    NativeWorkScope packWork(m_workStatistics, "tensor-transport-pack", NativeWorkKind::LOCAL);
    const auto packed = edge.segmentManifest ? std::nullopt :
      tryPackTensorBundleForTransport(bundleForWire.payload);
    packWork.finish();
    const auto& packedPayload = packed ? *packed : bundleForWire.payload;
    const auto unpackedBytes = packed ? bundleForWire.payload.size() : 0;
    NativeWorkScope chunksWork(m_workStatistics, "tensor-segment-build", NativeWorkKind::LOCAL);
    const bool packedExpert = m_dispatchMacKey && edge.memberOnlyDataPlane;
    const auto chunkSize = edge.memberOnlyDataPlane
      ? exactMemberGeometry(edge, packedPayload.size(), packedExpert).segmentPayloadBytes
      : std::max<std::size_t>(1, m_maxSegmentSize);
    if (edge.memberOnlyDataPlane && !packedExpert && chunkSize != m_maxSegmentSize)
      throw std::invalid_argument("local segment size differs from sealed endpoint");
    // Borrow bounded read-only views from the immutable materialized bundle or
    // packed payload. The payload outlives this synchronous seal-and-encode
    // call, so publication never copies the plaintext chunks.
    if (packedPayload.empty()) {
      throw std::invalid_argument("NDNSF_DATA_V1 cannot publish an empty tensor bundle");
    }
    const auto chunkCount = 1 + (packedPayload.size() - 1) / chunkSize;
    std::vector<ndn::span<const std::uint8_t>> chunks;
    chunks.reserve(chunkCount);
    for (std::size_t offset = 0; offset < packedPayload.size(); offset += chunkSize) {
      const auto count = std::min(chunkSize, packedPayload.size() - offset);
      chunks.emplace_back(packedPayload.data() + offset, count);
    }
    chunksWork.finish();
    const auto chunksDone = stamp();
    if (memberOnly && ((edge.expectedSegments != 0 && edge.expectedSegments != chunks.size()) ||
                       (edge.expectedBytes != 0 && edge.expectedBytes != packedPayload.size()))) {
      throw std::invalid_argument("member-only tensor size differs from the planned geometry");
    }
    if (edge.segmentManifest && !(memberOnly && edge.expectedSegments > 0)) {
      const auto& geometry = *edge.segmentManifest;
      const bool sourceCountValid = geometry.discoverSourceSegments
        ? chunks.size() >= 2 && chunks.size() <= geometry.sourceSegments
        : chunks.size() == geometry.sourceSegments;
      if (edge.inlineFirstSegment || chunkSize != geometry.segmentPayloadBytes ||
          !sourceCountValid || geometry.sourceSegments > operation.maxSegments ||
          geometry.sourceSegments > edge.maxSegments ||
          geometry.sourceSegments >
            ndn_service_framework::SegmentManifestVerifier::MAX_SOURCE_PACKETS) {
        throw std::invalid_argument(
          "tensor publication differs from its signed manifest geometry");
      }
    }
    if (edge.declaredByV3) {
      if (edge.manifestDataName.empty() || edge.maxSegments == 0 ||
          chunks.size() > edge.maxSegments || edge.endpointDigest.empty() ||
          edge.planDigest.empty() || edge.manifestContractDigest.empty() ||
          edge.securityProfile != "NDNSF_DATA_V1" ||
          edge.noProgressDeadlineMs == 0 || edge.hardDeadlineMs == 0) {
        throw std::invalid_argument(
          "V3 mayPublish tensor endpoint is incomplete");
      }
      NativeWorkScope fingerprintWork(m_workStatistics, "tensor-publication-fingerprint",
                                      NativeWorkKind::LOCAL);
      const std::string& requesterCanonical = m_requesterCanonicalUri;
      // Exact members have no manifest digest. Serial streams serve retries
      // from retained Data, so they never compare a second local payload.
      const auto payloadDigest = serialExpert && memberOnly ? std::string{} :
                                 sha256TensorBytes(bundleForWire.payload);
      const auto publishKey = memberKey(edge);
      if (memberOnly && !publishKey)
        throw std::invalid_argument("member-only publication requires an admitted edge key");
      std::string fingerprint;
      if (!serialExpert) {
        fingerprint.reserve(1024);
        const auto appendField = [&fingerprint](std::string_view value) {
          fingerprint.append(std::to_string(value.size()));
          fingerprint.push_back(':');
          fingerprint.append(value.data(), value.size());
          fingerprint.push_back(';');
        };
        const auto appendUint = [&fingerprint](std::uint64_t value) {
          fingerprint.append(std::to_string(value));
          fingerprint.push_back(';');
        };
        const auto appendVec = [&fingerprint, &appendField](const std::vector<std::string>& values) {
          fingerprint.append(std::to_string(values.size()));
          fingerprint.push_back('[');
          for (const auto& item : values) appendField(item);
          fingerprint.push_back(']');
        };
        appendField(edge.endpointDigest);
        appendField(edge.executionObjectDigest);
        appendField(capability.capabilityDigest);
        appendField(capability.epochKeyId);
        appendField(requesterCanonical);
        // The cache key below binds the exact object Name. Its MANIFEST child
        // is fixed by validateTensorReference(), so the fingerprint binds only
        // the remaining publication parameters and payload.
        appendField(edge.transportScope.empty() ? edge.scope : edge.transportScope);
        appendUint(chunkSize);
        appendUint(static_cast<std::uint64_t>(m_freshnessMs));
        appendUint(edge.inlineFirstSegment ? 1U : 0U);
        appendUint(memberOnly ? 1U : 0U);
        appendUint(m_dispatchMacKey != nullptr);
        appendField(publishKey ? sha256TensorBytes(*publishKey) : std::string{});
        appendUint(edge.collectiveOperationIndex);
        appendField(edge.collectiveSourceLayoutDigest);
        appendField(edge.collectiveTargetLayoutDigest);
        appendField(edge.tensorDigest);
        appendUint(edge.maxSegments);
        appendField(edge.requestId);
        appendUint(edge.attemptEpoch);
        appendField(edge.planDigest);
        appendField(edge.manifestContractDigest);
        appendField(edge.securityProfile);
        appendField(edge.operationKind);
        appendUint(edge.round);
        appendUint(edge.namingOperationStride);
        appendUint(edge.microbatch);
        appendField(edge.producerRole);
        appendField(producerRank);
        if (edge.consumerRoles.empty()) {
          fingerprint.append("1[");
          appendField(edge.consumerRole);
          fingerprint.push_back(']');
        }
        else {
          appendVec(edge.consumerRoles);
        }
        appendVec(edge.tensors);
        appendVec(edge.bundleTensorNames);
        appendUint(edge.noProgressDeadlineMs);
        appendUint(edge.hardDeadlineMs);
        appendField(bundle.name);
        appendField(payloadDigest);
        appendUint(unpackedBytes);
        appendUint(bundle.expectedBytes);
        appendUint(bundle.expectedSegments);
      }
      fingerprintWork.finish();
      // checkNamingNameSize() already encoded the validated Name. Its value
      // contains every component, without the outer header that Name comparison ignores.
      const auto& objectWire = validatedNames.plannedName.wireEncode();
      std::string objectKey(reinterpret_cast<const char*>(objectWire.value()),
                            objectWire.value_size());
      std::unique_lock<std::mutex> originalLock(m_tensorPublicationMutex, std::defer_lock);
      NativeWorkScope cacheLockWork(m_workStatistics, "tensor-publication-lock", NativeWorkKind::WAIT);
      originalLock.lock();
      cacheLockWork.finish();
      if (m_retiredThrough && edge.collectiveOperationIndex <= *m_retiredThrough)
        throw std::logic_error("cannot republish a retired tensor operation");
      // Keep both entry points exclusive while a single-use output is live.
      // In particular, a failed duplicate must not re-seal or replace it.
      if (!m_tensorPublications.empty() &&
          (serialExpert || m_tensorPublications.begin()->second.fingerprint.empty())) {
        // A simultaneous exchange only confirms consumption of the previous
        // round. Preserve its original wire until the next input is admitted.
        const auto& last = m_tensorPublications.begin()->second;
        if (!m_gather || !serialExpert || !edge.memberOnlyDataPlane ||
            m_tensorPublications.size() != 1 || !last.serial || !last.serial->exactMembers ||
            !last.fingerprint.empty() || edge.collectiveOperationIndex < 2 ||
            last.serial->operationIndex != edge.collectiveOperationIndex - 2)
          throw std::logic_error("unacknowledged serial expert output");
      }
      auto cached = m_tensorPublications.find(objectKey);
      if (cached != m_tensorPublications.end()) {
        if (cached->second.fingerprint != fingerprint)
          throw std::invalid_argument("immutable tensor publication conflict");
        if (cached->second.retainedMetrics) {
          if (!m_ctx.hasRetainedExactData(ndn::Name(cached->second.retainedMetrics->actualDataName)))
            throw std::runtime_error("failed to reopen signed tensor originals");
          attachTransferObservation(edge, bundle, "send", *cached->second.retainedMetrics,
                                    m_collectTransferObservations);
          if (!m_groupCoordinator->recordProgress(nowEpochMs()))
            throw std::runtime_error("tensor retry group deadline or cancellation");
          return;
        }
        if (cached->second.manifest || !cached->second.originals.empty()) {
          CollaborationTransferMetrics retryMetrics;
          configureAuthentication(edge, retryMetrics, publishKey);
          const auto& keyScope = edge.transportScope.empty() ? edge.scope : edge.transportScope;
          const auto replayed = cached->second.manifest
            ? m_ctx.replayManifestAuthenticatedExactData(
                keyScope, *cached->second.manifest, &retryMetrics)
            : m_ctx.replayOwnedExactData(keyScope, cached->second.originals, &retryMetrics);
          if (!replayed)
            throw std::runtime_error("failed to replay signed tensor originals");
          attachTransferObservation(edge, bundle, "send", retryMetrics,
                                    m_collectTransferObservations);
          observeNetworkTransfer(m_workStatistics, publicationInferenceEpochForEdge(edge),
            NativeNetworkTransferKind::REPUBLICATION, retryMetrics, bundle.transferObservation.get());
          if (!m_groupCoordinator->recordProgress(nowEpochMs()))
            throw std::runtime_error("tensor retry group deadline or cancellation");
          return;
        }
      }
      else {
        if (m_tensorPublications.size() >= NATIVE_EXACT_OBJECTS)
          throw std::length_error("tensor original cache entry capacity");
        if (m_exactPacketDiskBudget == 0 && m_tensorPublicationBytes >= NATIVE_EXACT_MEMORY_BYTES)
          throw std::length_error("tensor original cache byte capacity");
        // Only a validated local publication can be acknowledged. Keep its
        // retirement facts with the originals, so the caller never supplies
        // a second, potentially different Producer, Name or protection mode.
        CachedTensorPublication publication;
        publication.fingerprint = std::move(fingerprint);
        if (!m_exactPacketDiskBudget && edge.consumerRoles.size() == 1 &&
            (m_memberOnly || operation.kind == "EXPERT_DISPATCH" ||
             operation.kind == "EXPERT_RETURN")) {
          publication.serial = SerialOutput{operation.operationIndex, edge.memberOnlyDataPlane, {}};
          if (edge.segmentManifest && !memberOnly)
            publication.serial->manifestScope = edge.transportScope.empty() ? edge.scope :
                                                edge.transportScope;
        }
        cached = m_tensorPublications.emplace(std::move(objectKey), std::move(publication)).first;
      }
      auto& cachedPublication = cached->second;
      const auto batchWireBudget = m_exactPacketDiskBudget == 0
        ? NATIVE_EXACT_MEMORY_BYTES - m_tensorPublicationBytes : NATIVE_EXACT_MEMORY_BYTES;
      const auto accountOriginals = [&] {
        if (m_exactPacketDiskBudget == 0 && cachedPublication.wireBytes == 0 &&
            !cachedPublication.originals.empty()) {
          for (const auto& packet : cachedPublication.originals)
            cachedPublication.wireBytes += packet->wireEncode().size();
          m_tensorPublicationBytes += cachedPublication.wireBytes;
        }
      };
      const auto reservation = ndn::make_scope_exit([&] {
        if (!cachedPublication.manifest && cachedPublication.originals.empty() &&
            !cachedPublication.retainedMetrics) {
          m_tensorPublications.erase(cached);
        }
        else accountOriginals();
      });
      const auto reserved = stamp();
      std::vector<ndn::Name> exactSegmentNames;
      exactSegmentNames.reserve(chunks.size());
      for (std::size_t index = 0; index < chunks.size(); ++index) {
        exactSegmentNames.push_back(
          exactTensorSegmentName(edge, index, validatedNames.plannedName));
      }
      const auto createdAtMs = nowEpochMs();
      const auto sealStarted = stamp();
      auto encodedSegments = m_groupCoordinator->sealAndEncodeSegmentsCompact(
        operation,
        producerRank,
        edge.collectiveSourceLayoutDigest,
        edge.collectiveTargetLayoutDigest,
        edge.tensorDigest,
        chunks,
        createdAtMs,
        exactSegmentNames,
        m_workStatistics,
        memberOnly, m_dispatchMacKey != nullptr);

      const auto manifestStarted = stamp();
      std::vector<std::uint8_t> manifestWire;
      std::uint64_t cryptoSegmentBytes = 0;
      if (m_workStatistics && m_workStatistics->epochProfilingEnabled()) {
        for (const auto& segment : encodedSegments)
          cryptoSegmentBytes += segment.size();
      }
      std::chrono::steady_clock::time_point manifestBuilt, manifestSigned, manifestEncoded;
      if (!memberOnly) {
        NativeWorkScope manifestWork(m_workStatistics, "tensor-object-manifest-build",
                                     NativeWorkKind::LOCAL);
        TensorObjectManifestV1 manifest;
        manifest.capabilityDigest = canonicalSha256(capability.capabilityDigest);
        manifest.epochKeyId = capability.epochKeyId;
        manifest.requester = requesterCanonical;
        manifest.requestId = edge.requestId;
        manifest.attemptId = std::to_string(edge.attemptEpoch);
        manifest.planDigest = edge.planDigest;
        manifest.groupId = capability.groupId;
        manifest.epoch = std::to_string(capability.epoch);
        manifest.operationIndex = edge.collectiveOperationIndex;
        manifest.round = edge.round;
        manifest.operationKind = edge.operationKind;
        manifest.producerRole = edge.producerRole;
        manifest.producerRank = producer->member.rank;
        manifest.consumerRoles = edge.consumerRoles.empty() ?
          std::vector<std::string>{edge.consumerRole} : edge.consumerRoles;
        manifest.microbatch = edge.microbatch;
        manifest.sourceLayoutDigest = edge.collectiveSourceLayoutDigest;
        manifest.targetLayoutDigest = edge.collectiveTargetLayoutDigest;
        manifest.tensorId = edge.tensors.empty() ? edge.scope : edge.tensors.front();
        manifest.tensorDigest = edge.tensorDigest;
        manifest.contentDigest = packed ? sha256TensorBytes(packedPayload) : payloadDigest;
        manifest.totalBytes = packedPayload.size();
        manifest.unpackedBytes = unpackedBytes;
        manifest.segmentSize = 0;
        manifest.segmentCount = encodedSegments.size();
        for (std::size_t index = 0; index < encodedSegments.size(); ++index) {
          manifest.segmentSize = std::max<std::uint64_t>(
            manifest.segmentSize, chunks[index].size());
          const auto& segment = encodedSegments[index];
          manifest.orderedSegmentDigests.push_back(sha256TensorBytes(segment));
        }
        manifest.createdAtMs = createdAtMs;
        manifest.noProgressMs = edge.noProgressDeadlineMs;
        manifest.hardDeadlineMs = edge.hardDeadlineMs;
        manifest.endpointDigest = edge.endpointDigest;
        manifest.manifestContractDigest = edge.manifestContractDigest;
        manifestBuilt = stamp();
        const auto signingBytes = manifest.signingBytes();
        manifest.producerSignature = m_groupCoordinator->signTensorObjectManifest(signingBytes);
        manifestSigned = stamp();
        manifest.objectManifestDigest = sha256TensorBytes(signingBytes);
        manifestWire = encodeTensorObjectManifestContextCompact(manifest);
        manifestEncoded = stamp();
        manifestWork.finish();
      }
      const auto manifestWorkFinished = stamp();
      if (!memberOnly && m_workStatistics) {
        m_workStatistics->addCount("tensor.objectManifestBytes", manifestWire.size());
        m_workStatistics->addCount("tensor.objectManifestCalls", 1);
      }

      // The protected batch is ready for Core signing. Keep the same hard
      // deadline and reject an expired group before exposing any exact Data.
      if (!m_groupCoordinator->recordProgress(nowEpochMs())) {
        throw std::runtime_error("NDNSF_DATA_V1 group deadline or cancellation before publication");
      }
      const auto progressDone = stamp();
      CollaborationTransferMetrics transportMetrics;
      transportMetrics.localWorkObserver = detail::makeCollaborationWorkObserver(
        m_workStatistics, publicationInferenceEpochForEdge(edge));
      configureAuthentication(edge, transportMetrics, publishKey);
      const auto saltDone = stamp();
      std::chrono::steady_clock::time_point coreBegin, coreEnd;
      bool published = false;
      // Phase 2: the plan carries the geometry, so no root/manifest object is
      // published. The fetch side must be switched to the member-only read.
      if (edge.segmentManifest && !memberOnly) {
        const auto& geometry = *edge.segmentManifest;
        const auto sealedMax = geometry.sourceSegments;
        const auto actualSources = static_cast<std::uint32_t>(encodedSegments.size());
        std::vector<ndn::ConstBufferPtr> contents;
        contents.reserve(actualSources);
        for (auto& segment : encodedSegments) {
          auto content = std::make_shared<ndn::Buffer>();
          content->swap(segment);
          contents.push_back(std::move(content));
        }
        const auto limit = std::min<std::uint64_t>(capability.maxInflightBytes, batchWireBudget);
        const auto corePublishStarted = stamp();
        cachedPublication.manifest = m_ctx.publishManifestAuthenticatedExactData(
          edge.transportScope.empty() ? edge.scope : edge.transportScope,
          tensorManifestScope(edge, m_ctx.localProvider(), validatedNames.plannedName),
          {sealedMax, limit, actualSources}, contents,
          manifestWire, m_freshnessMs, &transportMetrics, m_exactPacketDiskBudget,
          m_prefetchManifestMembers && !geometry.discoverSourceSegments &&
            tensorReadWindow(edge, limit, false) > actualSources);
        if (!cachedPublication.manifest) {
          throw std::runtime_error("failed to publish manifest-authenticated tensor object");
        }
        if (publishTiming) {
          const auto ms = [] (auto from, auto to) {
            return std::chrono::duration<double, std::milli>(to - from).count();
          };
          std::cout << "NDNSF_DI_PUBLISH_SPLIT_MS materialize="
                    << ms(publishStarted, materializeDone)
                    << " seal_encode=" << ms(sealStarted, corePublishStarted)
                    << " seal_call=" << ms(sealStarted, manifestStarted)
                    << " manifest_build=" << ms(manifestStarted, manifestBuilt)
                    << " manifest_sign=" << ms(manifestBuilt, manifestSigned)
                    << " manifest_encode=" << ms(manifestSigned, manifestEncoded)
                    << " manifest_work=" << ms(manifestEncoded, manifestWorkFinished)
                    << " progress=" << ms(manifestWorkFinished, progressDone)
                    << " salt=" << ms(progressDone, saltDone)
                    << " contents=" << ms(saltDone, corePublishStarted)
                    << " core_publish="
                    << ms(corePublishStarted, stamp())
                    << std::endl;
        }
        if (m_exactPacketDiskBudget == 0) {
          cachedPublication.wireBytes = transportMetrics.wireBytes.value();
          m_tensorPublicationBytes += cachedPublication.wireBytes;
        }
        published = true;
      }
      else if (edge.inlineFirstSegment) {
        try {
          auto inlineWire = encodeTensorManifestWithFirstSegment(
            manifestWire, encodedSegments.front(), ndn::MAX_NDN_PACKET_SIZE);
          std::vector<std::pair<ndn::Name, ndn::Buffer>> inlinePublications;
          inlinePublications.reserve(encodedSegments.size());
          inlinePublications.emplace_back(validatedNames.manifestName, ndn::Buffer());
          inlinePublications.back().second.swap(inlineWire);
          for (std::size_t index = 1; index < encodedSegments.size(); ++index) {
            inlinePublications.emplace_back(
              exactSegmentNames[index],
              ndn::Buffer(encodedSegments[index].begin(), encodedSegments[index].end()));
          }
          // Core signs and bounds the complete batch before inserting any Data.
          // An oversized envelope therefore leaves no conflicting publication.
          published = m_ctx.publishOwnedExactData(
            edge.transportScope.empty() ? edge.scope : edge.transportScope,
            inlinePublications, m_freshnessMs, &transportMetrics,
            cachedPublication.originals, batchWireBudget, m_exactPacketDiskBudget);
        }
        catch (const std::invalid_argument&) {
          accountOriginals();
          if (!cachedPublication.originals.empty()) throw;
          // Only a pre-publication framing failure permits plain fallback.
        }
        catch (...) { accountOriginals(); throw; }
      }
      try {
        if (!published) {
          std::vector<std::pair<ndn::Name, ndn::Buffer>> publications;
          publications.reserve(encodedSegments.size() + !memberOnly);
          if (!memberOnly) {
            publications.emplace_back(validatedNames.manifestName,
                                      ndn::Buffer(manifestWire.begin(), manifestWire.end()));
          }
          // This is the final publication attempt and no inline retry can reuse
          // these segments, so transfer each encoded payload instead of copying
          // it. manifestWire stays owned because its size is still a diagnostic.
          for (std::size_t index = 0; index < encodedSegments.size(); ++index) {
            publications.emplace_back(std::move(exactSegmentNames[index]), ndn::Buffer());
            publications.back().second.swap(encodedSegments[index]);
          }
          if (std::getenv("NDNSF_MEMBER_ONLY_DIAG") != nullptr) {
            std::cout << "NDNSF_MEMBER_ONLY_PUBLISH role=" << edge.producerRole
                      << " objects=" << publications.size()
                      << " first=" << publications.front().first.toUri()
                      << std::endl;
          }
          coreBegin = stamp();
          const auto coreStarted = detail::nativePhaseStarted();
          if (!m_ctx.publishOwnedExactData(
                edge.transportScope.empty() ? edge.scope : edge.transportScope,
                publications, m_freshnessMs, &transportMetrics,
                cachedPublication.originals, batchWireBudget, m_exactPacketDiskBudget,
                memberOnly ? tensorReadWindow(edge, capability.maxInflightBytes, true) : 0)) {
            throw std::runtime_error("failed to publish exact signed NDNSF_DATA_V1 tensor object");
          }
          coreEnd = stamp();
          if (memberOnly)
            detail::logNativeWorkPhase(edge.requestId, "tensor_members_core_publish", coreStarted,
                                       edge.producerRole);
        }
      }
      catch (...) { accountOriginals(); throw; }
      accountOriginals();
      const auto publishedPacketCount = cachedPublication.originals.size();
      if (m_exactPacketDiskBudget != 0) {
        cachedPublication.retainedMetrics = transportMetrics;
        cachedPublication.retainedMetrics->localWorkObserver = {};
        cachedPublication.originals.clear();
        cachedPublication.manifest.reset();
      }
      if (m_workStatistics && m_workStatistics->epochProfilingEnabled()) {
        NativeWorkScope profileWork(m_workStatistics, "profile-tensor-envelope",
                                    NativeWorkKind::LOCAL);
        try {
          logRuntimeEvidence("NDNSF_DI_TENSOR_ENVELOPE " + nativeCanonicalJson(NativeJson{
            {"requestId", edge.requestId}, {"role", edge.producerRole},
            {"inferenceEpoch", inferenceEpochForEdge(edge)},
            {"producerInferenceEpoch", publicationInferenceEpochForEdge(edge)},
            {"operation", edge.operationKind}, {"dataName", edge.plannedDataName},
            {"bundleBytes", bundleForWire.payload.size()}, {"cryptoSegmentBytes", cryptoSegmentBytes},
            {"manifestBytes", manifestWire.size()}, {"segments", encodedSegments.size()},
            {"publishedDataPackets", edge.segmentManifest && !memberOnly ? 1 + encodedSegments.size() +
              ndn_service_framework::SegmentManifestVerifier::pageCountFor(
                static_cast<std::uint32_t>(encodedSegments.size())) :
              publishedPacketCount},
            {"segmentManifest", edge.segmentManifest.has_value()},
            {"certificateSignatures", transportMetrics.manifestCertificateSignatures},
            {"inlineFirstSegment", !edge.segmentManifest &&
              publishedPacketCount == encodedSegments.size()}}));
        }
        catch (...) {
          m_workStatistics->addCount("profile.tensorEnvelopeUnavailable", 1);
        }
      }
      attachTransferObservation(edge, bundle, "send", transportMetrics,
                                m_collectTransferObservations);
      if (edge.segmentManifest && m_workStatistics) {
        m_workStatistics->addCount("tensor.manifest.certificateSignatures",
                                   transportMetrics.manifestCertificateSignatures);
      }
      observeNetworkTransfer(m_workStatistics, publicationInferenceEpochForEdge(edge),
        NativeNetworkTransferKind::PUBLICATION, transportMetrics, bundle.transferObservation.get());
      if (!m_groupCoordinator->recordProgress(nowEpochMs())) {
        throw std::runtime_error(
          "NDNSF_DATA_V1 group deadline or cancellation after publication");
      }
      logDependencyObject(sessionId, edge, "publish-exact-ndn",
                          bundleForWire.payload.size(), "ok", packedPayload.size());
      if (publishTiming && memberOnly) {
        const auto finished = stamp();
        try {
          const auto us = [](auto point) {
            return std::chrono::duration_cast<std::chrono::microseconds>(
              point.time_since_epoch()).count();
          };
          std::ostringstream record;
          record << "NDNSF_DI_MEMBER_PUBLISH_US requestId=" << edge.requestId
                 << " role=" << edge.producerRole << " op=" << edge.collectiveOperationIndex
                 << " begin=" << us(publishStarted) << " reference=" << us(referenceStarted)
                 << " checked=" << us(referenceDone) << " chunks=" << us(chunksDone)
                 << " reserved=" << us(reserved) << " seal=" << us(sealStarted)
                 << " encoded=" << us(manifestStarted) << " core=" << us(coreBegin)
                 << " published=" << us(coreEnd) << " finish=" << us(finished);
          logRuntimeEvidence(record.str());
        }
        catch (...) {
          // Tracing cannot change the result of a successful publication.
        }
      }
      return;
    }
    throw std::invalid_argument("C04 tensor endpoint is required for network publication");
  }
  const ndn::Buffer payload(bundleForWire.payload.data(), bundleForWire.payload.size());
  logDependencyObject(sessionId, edge, "publish", bundleForWire.payload.size(), "ok");
  if (edge.plannedDataName.empty()) {
    CollaborationTransferMetrics transportMetrics;
    const auto publishedName = m_ctx.publishLarge(
      edge.transportScope.empty() ? edge.scope : edge.transportScope,
      edge.topicPrefix.empty() ? ndn::Name("/output") : ndn::Name(edge.topicPrefix),
      payload,
      m_maxSegmentSize,
      m_freshnessMs,
      &transportMetrics);
    if (publishedName.empty()) {
      throw std::runtime_error("failed to publish collaboration large output");
    }
    transportMetrics.actualDataName = publishedName.toUri();
    attachTransferObservation(edge, bundle, "send", transportMetrics,
                              m_collectTransferObservations);
    observeNetworkTransfer(m_workStatistics, publicationInferenceEpochForEdge(edge),
      NativeNetworkTransferKind::PUBLICATION, transportMetrics, bundle.transferObservation.get());
    return;
  }
  CollaborationTransferMetrics transportMetrics;
  const auto publishedName = m_ctx.publishLargeNamed(
    edge.transportScope.empty() ? edge.scope : edge.transportScope,
    ndn::Name(edge.plannedDataName),
    payload,
    m_maxSegmentSize,
    m_freshnessMs,
    &transportMetrics);
  if (publishedName.empty()) {
    throw std::runtime_error("failed to publish named collaboration large output");
  }
  transportMetrics.actualDataName = publishedName.toUri();
  attachTransferObservation(edge, bundle, "send", transportMetrics,
                            m_collectTransferObservations);
  observeNetworkTransfer(m_workStatistics, publicationInferenceEpochForEdge(edge),
    NativeNetworkTransferKind::PUBLICATION, transportMetrics, bundle.transferObservation.get());
}

} // namespace ndnsf::di
