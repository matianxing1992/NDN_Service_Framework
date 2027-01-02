#pragma once
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestEnvelope.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeAuthenticatedGrantClient.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestCatalog.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeV3Placement.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeJointSplitPlacementCoordinator.hpp"
#include "ndn-service-framework/ServiceUser.hpp"
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace ndn {
namespace security {
class KeyChain;
}
} // namespace ndn

namespace ndnsf::di {

class NativeFeasibleSampler;

struct NativeConversationTurn;
struct NativeKvOwnerKeyOperations;
class NativeConversationCoordinator;
class LlamaChatCacheKey;
struct NativeRecipientKeyMaterialV1;
struct NativeTrainingRequestBinding;

namespace detail {
struct ConflictAdmissionConfig;

/** Bind the advertised CUDA backend and a single matching memory observation. */
bool
bindJointCudaDevice(NativeJointProviderProfile& profile, const NativeObservedProviderOfferV3& offer,
                    const std::string& backend);

/** Merge compatible partial edges after the Planner has admitted all participating offers. */
void
coalesceSharedTensorPartials(NativeExecutionPlan& plan);

} // namespace detail

/** Operator-owned request runtime policy. Cryptographic/key owners are concrete
 * native clients; caller strategies cannot replace admission or grant checks. */
struct NativeRequestRuntime
{
  NativeRequestContract contract;
  // Explicit operator policy; compatibility deployments keep raw options.
  std::string optionsTransport = "INLINE";
  std::string requesterIdentity;
  std::string protectionEpoch;
  std::string inputLayoutDigest;
  NativeSecurityPolicySnapshot security;
  NativeCandidateBudget budget;
  bool requireResourceEvidence = false;
  /** Out-of-line V4 offer objects fetched for the current ACK closure, keyed
   * by the ACK reference digest. Never authorization material by itself. */
  std::map<std::string, std::string> placementOfferObjects;
  std::shared_ptr<const NativePlacementCalibration> placementCalibration;
  NativePlacementAdvisorMode advisor = NativePlacementAdvisorMode::Off;
  std::shared_ptr<NativePlacementAdviceState> advice;
  std::shared_ptr<NativeFeasibleSampler> sampling;
  enum class ProbeRefresh { Off, Periodic, ShortPeriod, PairedShort };
  ProbeRefresh probeRefresh = ProbeRefresh::Off;
  std::shared_ptr<const NativeAuthenticatedGrantClient> grants;
  std::shared_ptr<const detail::ConflictAdmissionConfig> conflictAdmission;
  std::shared_ptr<const LlamaChatCacheKey> chatCacheHints;
  std::function<std::optional<std::string>(
    const std::vector<NativeAdmittedOfferV3>&, const NativeSelectionRoleV3&,
    const NativeRequestControl&)> queryChatCacheHint;
  std::shared_ptr<const NativeCanonicalPreparationCatalog> catalog;
  std::shared_ptr<const NativePreparedPlanningCache> planningCache;
  /** Multi-turn workload hint; amortizes preparation cost only, never queue wait. */
  std::uint64_t expectedTurns = 1;
  /** True when the catalog opted into adaptive split/placement. Legacy paths
   * leave this false and never invoke the dynamic materializer. */
  bool adaptiveSplitter = false;
  /** Catalog-injected model-agnostic materializer for coordinator layouts. */
  DynamicLayoutMaterializer dynamicLayoutMaterializer;
  /** Catalog-owned whole-model layer resource profile used by the joint
   * coordinator. totalLayers == 0 means no adaptive profile was declared. */
  NativeJointLayerResourceProfile jointLayerProfile;
  std::shared_ptr<const NativeKvOwnerKeyOperations> kvOwnerKeys;
  std::weak_ptr<NativeConversationCoordinator> conversationOwner;
  NativeStateTensorMapping stateMapping;
  std::uint64_t noProgressMs = 5000;
  std::size_t maxSegments = 4096;
  std::string segmentManifestDependencyId;
  // Shared by this runtime's request operations; never an authorization lease.
  std::shared_ptr<NativeFixedRoleAssignmentCache> fixedRoleAssignments =
    std::make_shared<NativeFixedRoleAssignmentCache>();
  std::function<NativeFixedRoleSourceV1(
    const NativeSelectionProjectionV3&, const NativeFixedRoleAssignmentV1&,
    const NativeRequestControl&)> fixedRoleSourcePublisher;
  std::function<ndn_service_framework::LargeDataPublishResult(
    const NativeArtifactBinding&, const NativeSelectionProjectionV3&,
    const NativeFixedRoleAssignmentV1&, const NativeRecipientKeyMaterialV1&,
    const std::string&, std::uint64_t, const NativeRequestControl&)> modelObjectKeyPublisher;
  // Known before placement, even for a single role without tensor edges.
  bool requiresStoredModelRecipient = false;
  bool requiresStoredModelParts = false;
  // Adapter-owned synchronous binding; captures only immutable source facts.
  // The borrowed control and prepared payload must not escape the call.
  std::function<NativeAutomaticShapeSeed(
    const NativePreparedInput&,
    const std::optional<NativeGenerationExecutionContractV1>&,
    const NativeRequestControl&)> automaticShapeSeedFactory;
  /** Trusted publication receipt for residency only. Prepared roles retain package identity. */
  std::string residencyManifestDigest;
  std::shared_ptr<const NativeStoredModelAcquisition> storedAcquisition;
  /** Operator-owned training request binding. When set, the bound request must
   * carry exactly this binding and be planned by the training replica strategy. */
  std::shared_ptr<const NativeTrainingRequestBinding> training;
  /** Requester ECDSA sealer for a manifest-authenticated training capability.
   * Required by a training request; ordinary inference ignores both fields. */
  std::string trainingSealerCertificateName;
  ndn::security::KeyChain* trainingSealerKeyChain = nullptr;

  /** Ask for residency of the last successful cut without changing the sealed catalog. */
  void includePreviousLayout(const NativePreparedPlanningCandidate& previous);

  const NativePreparedPlanningCache& residencyCandidates() const
  {
    return previousLayoutInventory ? *previousLayoutInventory : *planningCache;
  }

  std::shared_ptr<const NativePreparedPlanningCache> previousLayoutInventory;
};

std::shared_ptr<const ndn_service_framework::ParticipantSelectionPolicy>
nativeFrozenParticipantSelection(
  std::vector<ndn_service_framework::SelectedParticipant> selected);

/** Parse an operator-owned runtime policy and bind it to an already checked
 * catalog and native grant owner. JSON carries policy only; catalog/source
 * and key material remain owned by their native loaders. */
NativeRequestRuntime nativeRequestRuntimeFromJson(
  const std::string& configurationJson,
  const NativeRequestCatalog& catalog,
  std::shared_ptr<const NativeAuthenticatedGrantClient> grants);

struct NativeConversationRecoveryExpectationV1
{
  NativeSelectionProjectionV3 projection;
  std::string admittedBootEpoch;
};

struct NativePlannedRequest
{
  NativeSealedPlan sealed;
  /** Layout identity for a subsequent residency query, never an assignment. */
  std::shared_ptr<const NativePreparedPlanningCandidate> adaptiveLayout;
  ndn_service_framework::CollaborationPlan corePlan;
  std::string terminalProvider;
  std::map<std::string, std::string> executionLeaseBootByProvider;
  // Only verified acquisition paths for selected cold roles. Never a lease participant.
  struct RepoRefresh
  {
    std::string observer;
    std::string source;
    std::string sourceBoot;
  };
  std::vector<RepoRefresh> repoRefresh;
  std::map<std::string, std::uint32_t> onnxCpuThreadsByProvider;
  std::optional<NativeGrantLease> grantLease;
  /** Set on the first pass to suspend planning before artifact publication. */
  std::optional<NativePlacementProbeIntentV1> placementProbeIntent;
  /** Owned admission result for a cache read; never supplied by the strategy. */
  std::shared_ptr<const NativeOfferBindingContext> placementProbeCacheContext;
  // Sampling only. A follow-up can measure the chosen dependencies, never replan.
  struct FollowUp
  {
    NativePlacementProbeIntentV1 intent;
    NativeJson evidence;
  };
  std::optional<FollowUp> followUp;
  std::chrono::steady_clock::time_point placementDeadline{};
  // Keep source serving pins alive through this operation and replacements.
  std::vector<std::shared_ptr<const NativeFixedRoleSourceV1>> fixedRoleSources;
  // A committed request keeps its assignment for every token, even if a later
  // request replaces the reusable cache entry.
  std::vector<std::shared_ptr<const NativeFixedRoleAssignmentV1>> fixedAssignments;
  // Original branch's immutable selected-role expectations for READY admission.
  std::map<std::string, NativeConversationRecoveryExpectationV1> recoveryExpectations;
  std::shared_ptr<const NativeJson> recoveryParent;
  std::vector<ndn_service_framework::LargeDataPublishResult> modelObjectKeyTables;
};

/** The exact first-pass intent plus responses received before the attempt deadline. */
struct NativePlacementProbeRoundV1
{
  NativePlacementProbeIntentV1 intent;
  std::map<std::string, std::string> intentNonceByObserver;
  std::map<std::string, NativeJson> responseByObserver;
  std::chrono::steady_clock::time_point placementDeadline{};
  std::shared_ptr<const NativePlacementProbeRoundV1> previousRound;
  /** Counts tensor rounds only. A preceding acquisition sample has index zero. */
  std::uint32_t roundCount = 1;
  /** Source epochs from independent authenticated grants, never observer assertions. */
  std::map<std::string, std::string> repoBootByObserver;
};

/** Request bounded path samples only for admitted, acquirable cache misses. */
NativePlacementProbeIntentV1
nativeRepoProbeIntentV1(const NativeOfferBindingContext& context);

/** Select only fully admitted observers with estimator-confirmed unstable trains.
 * A caller may remeasure each selected observer once using a fresh scope;
 * invalid, missing, expired and other unknown samples do not qualify. */
NativePlacementProbeIntentV1 selectNativePlacementProbeRemeasurementV1(
  const NativeOfferBindingContext& context,
  const NativePlacementProbeRoundV1& round,
  std::uint64_t nowMs);

struct NativePlacementObservationSnapshotV4
{
  NativeJson value;
  std::string digest;
  std::uint64_t capturedAtMs = 0;
  std::uint64_t expiresAtMs = 0;
};

/** C4: append one dynamically materialized candidate to the frozen V4
 * snapshot's `prepared_role_graph` without touching `candidate_artifacts`,
 * `candidate_artifact_set_digest`, `provider_offers` or
 * `eligible_link_observations`. The caller's `context.preparedPlanningTemplate`
 * is cleared so the snapshot digest is recomputed from the extended graph, and
 * `snapshot.digest` is refreshed. The caller updates
 * `context.placementObservationSnapshotDigest` from the returned digest. */
void extendObservationSnapshotPreparedRoleGraph(
  NativePlacementObservationSnapshotV4& snapshot,
  NativeOfferBindingContext& context,
  const NativeSplitCandidate& candidate,
  const std::vector<NativeSelectionRoleV3>& roles,
  const NativeGraphSnapshot* modelGraph = nullptr,
  const NativeJson* requestTransferProfile = nullptr,
  const NativeEncodedRequest* initialRequest = nullptr,
  const std::string& tokenInputName = {});

/** Complete source-bound bundle payload estimate for one exact initial input.
 * Missing/foreign members, static dimension conflicts and overflow stay unknown.
 * This is planning metadata, never an execution or encrypted-wire byte limit. */
std::optional<std::uint64_t> estimateNativeRequestTransferBytesV1(
  const NativeJson& profile, const std::string& sourceDigest,
  const std::string& inputDigest, const NativeDependencySpec& dependency,
  const std::vector<NativeSelectionRoleV3>& roles);

/** Resolve an operator-owned source shape template from this request's inline
 * tensor input. Returns unknown on any missing binding or invalid geometry.
 * The caller must restrict use to initial context; no payload authority changes. */
std::optional<NativeJson> bindNativeRequestTransferProfileV1(
  const NativeJson& profile, const std::string& sourceDigest,
  const NativeEncodedRequest& request);

/** Context-aware variant. turn must be issued by the conversation owner after
 * authenticating its parent checkpoint; no new checkpoint authentication is
 * delegated to an advisory geometry estimator. */
std::optional<NativeJson> bindNativeRequestTransferProfileV1(
  const NativeJson& profile, const std::string& sourceDigest,
  const NativeEncodedRequest& request, const NativeConversationTurn* turn,
  const std::shared_ptr<NativeWorkStatistics>& workStatistics = {});

/** Same source-bound estimate including the actual tensor-bundle framing.
 * Does not predict a producer's chunk policy or unresolved dimensions. */
std::optional<std::uint64_t> estimateNativeRequestTransferEncodedBytesV1(
  const NativeJson& profile, const std::string& sourceDigest,
  const std::string& inputDigest, const NativeDependencySpec& dependency,
  const std::vector<NativeSelectionRoleV3>& roles);

/** Merge one bounded targeted round without mutating the ACK-frozen source snapshot. */
NativePlacementObservationSnapshotV4 mergeNativePlacementProbeRoundV1(
  const NativePlacementObservationSnapshotV4& snapshot,
  const NativePlacementProbeRoundV1& round,
  const NativeOfferBindingContext& context,
  std::uint64_t nowMs);

/** True only for a complete cache reply admitted by the normal targeted-row
 * validator against current ACK boots. Original TTL/quality stay authoritative.
 * The caller must first authenticate the response signer as this observer. */
bool isCompleteNativePlacementProbeCacheResponseV1(
  const NativeOfferBindingContext& context,
  const NativePlacementProbeObserverV1& observer,
  const std::string& nonce, const NativeJson& response,
  std::uint64_t nowMs);

/** One feasible candidate's comparable cost, as recorded by its proposal.
 *
 * Spec 236 D3 keeps the splitter's enumeration order as the tie-break and as
 * the fallback when no candidate carries a complete estimate: a missing score
 * is unknown, never a zero-cost win. */
struct NativeCandidateCostObservation
{
  std::optional<double> scoreMs;
  bool complete = false;
};

/** Comparable cost of one candidate, read from its recorded placement decision.
 *
 * Only a SCORED decision with a numeric `score_ms` is comparable; anything
 * else stays unknown so the caller never treats a missing estimate as free. */
NativeCandidateCostObservation
nativeCandidateCostFromDecision(const NativeJson& decision);

/** Index of the candidate a plan must seal, or nullopt when none is feasible.
 *
 * Complete estimates compare by `scoreMs`; equal scores keep the splitter
 * order. When no candidate is complete the first feasible one wins, which is
 * the historical behaviour and the documented degraded path. */
std::optional<std::size_t>
chooseNativePlanningCandidate(const std::vector<NativeCandidateCostObservation>& candidates);

/** Freeze one exact, authenticated V4 roster and only those link rows whose
 * endpoint boots and observer topology still match the signed provider offers. */
NativePlacementObservationSnapshotV4 buildNativePlacementObservationSnapshotV4(
  const NativeOfferBindingContext& context,
  const std::string& ackClosedDigest,
  const std::vector<NativeAdmittedOfferV4>& offers,
  const std::vector<NativeJson>& requesterProviderSamples,
  const NativePreparedPlanningCache& planningCache,
  std::size_t maxCandidates,
  std::uint64_t nowMs,
  const NativeGraphSnapshot* modelGraph = nullptr,
  const NativeJson* requestTransferProfile = nullptr,
  const NativeEncodedRequest* initialRequest = nullptr,
  const std::string& tokenInputName = {});

/** Select the optional V4 observation profile atomically from one complete
 * authenticated ACK roster. Any missing, duplicate, stale, or invalid offer
 * returns nullopt so the caller retains the V3 path. */
std::optional<NativePlacementObservationSnapshotV4>
trySelectNativePlacementObservationSnapshotV4(
  const NativeOfferBindingContext& context,
  const ndn_service_framework::CollaborationAckClosure& closure,
  const NativeOfferAdmission& admission,
  const NativePreparedPlanningCache& planningCache,
  std::size_t maxCandidates,
  std::uint64_t nowMs,
  const NativeGraphSnapshot* modelGraph = nullptr,
  std::string* unavailableReason = nullptr,
  const NativeJson* requestTransferProfile = nullptr);

/** Worker-only ACK-closed planning using cooperative strategies. No plan is committed
 * here; the operation owner rechecks cancellation and deadline before posting it. */
NativePlannedRequest planNativeRequestCooperative(
  const NativeRequestRuntime& runtime, const NativeRequestOptions& options,
  const NativeInspectedModel& model, const NativeEncodedRequest& encoded,
  const CooperativeModelSplitStrategy& splitter,
  const CooperativePlacementStrategy& placement,
  const NativeRequestPreparation& preparation, const NativeOfferAdmission& admission,
  const ndn_service_framework::CollaborationAckClosure& closure,
  const NativeRequestControl& control, std::uint64_t wireDeadlineMs,
  std::shared_ptr<const std::atomic<bool>> cancelled,
  const NativeConversationTurn* conversationTurn = nullptr,
  const NativePlacementProbeRoundV1* placementProbeRound = nullptr);

/** Request-owned data reuse overloads; original entry points retain fresh decode. */
std::optional<NativePlacementObservationSnapshotV4>
trySelectNativePlacementObservationSnapshotV4(
  const NativeOfferBindingContext& context,
  const ndn_service_framework::CollaborationAckClosure& closure,
  const NativeOfferAdmission& admission,
  const NativePreparedPlanningCache& planningCache,
  std::size_t maxCandidates, std::uint64_t nowMs,
  const NativeGraphSnapshot* modelGraph, std::string* unavailableReason,
  const NativeJson* requestTransferProfile, NativeOfferDecodeCache* decodeCache,
  const NativeEncodedRequest* initialRequest = nullptr,
  const std::string& tokenInputName = {});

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
  NativeOfferDecodeCache* decodeCache);

} // namespace ndnsf::di
