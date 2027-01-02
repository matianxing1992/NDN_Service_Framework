#ifndef NDNSF_DISTRIBUTED_INFERENCE_NATIVE_PROVIDER_HANDLER_HPP
#define NDNSF_DISTRIBUTED_INFERENCE_NATIVE_PROVIDER_HANDLER_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderSession.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NdnsfCollaborationDependencyIo.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeEpochCoordinator.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeStandaloneTokenizer.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ProtectedRuntime.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-kv-handoff.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-provider-session.hpp"

#include "ndn-service-framework/ServiceProvider.hpp"
#include "ndn-service-framework/ExecutionLease.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace ndnsf::di {

class NativeProtectedKvPublicationV1;
class NativeSharedModelSource;
struct NativeDurableStorageOwner;
struct NativeProtectedKvCheckpointReferenceV1;
struct NativeProtectedKvCheckpointLimitsV1;

/**
 * Request-local monotonicity gate for authenticated conversation controls.
 * The provider receives the complete request-scoped history on each poll, so
 * validate the active role/turn binding before advancing its replay state.
 */
class NativeProviderControlSequenceGuard
{
public:
  enum class Decision
  {
    Accepted,
    Duplicate,
    Reordered,
    Unbound,
  };

  Decision
  observeBound(std::uint64_t sequence, bool bindingMatches)
  {
    return bindingMatches ? observe(sequence) : Decision::Unbound;
  }

  Decision
  observe(std::uint64_t sequence)
  {
    if (m_processed.count(sequence) != 0) {
      ++m_duplicateCount;
      return Decision::Duplicate;
    }
    if (m_hasHighest && sequence <= m_highest) {
      ++m_reorderedCount;
      return Decision::Reordered;
    }
    m_processed.insert(sequence);
    m_highest = sequence;
    m_hasHighest = true;
    return Decision::Accepted;
  }

  std::size_t
  duplicateCount() const noexcept
  {
    return m_duplicateCount;
  }

  std::size_t
  reorderedCount() const noexcept
  {
    return m_reorderedCount;
  }

private:
  std::set<std::uint64_t> m_processed;
  std::uint64_t m_highest = 0;
  bool m_hasHighest = false;
  std::size_t m_duplicateCount = 0;
  std::size_t m_reorderedCount = 0;
};

/** Request-local observations; the completion API has returned before delivery. */
struct NativeRequestStatistics
{
  std::string requestId;
  std::string planDigest;
  std::string provider;
  std::string providerBootId;
  std::string role;
  std::string failureReason;
  std::string admittedModelDigest;
  std::string admittedArtifactDigest;
  std::uint64_t attemptEpoch = 0;
  std::int64_t startedSteadyNs = 0;
  std::int64_t finishedSteadyNs = 0;
  std::int64_t startedProcessCpuNs = -1;
  std::int64_t finishedProcessCpuNs = -1;
  bool completionAdmitted = false;
  bool stoppedByUpstream = false;
  bool hasEpochStatistics = false;
  std::size_t epochsExecuted = 0;
  std::size_t eventsPublished = 0;
  std::size_t prefixTokensRecomputed = 0;
  std::vector<NativeEpochCoordinatorResult::RuntimeMetricsObservation> runtimeMetrics;
  std::vector<NativeEpochCoordinatorResult::CacheObservation> cacheObservations;
  std::optional<ExecutionEvidence> finalExecutionEvidence;
  std::vector<std::string> sealedComputeEntries;
  std::shared_ptr<class NativeWorkStatistics> workStatistics;
};

/** Render metadata only, preserving missing clocks and per-call identities. */
std::string
nativeRequestStatisticsToJson(const NativeRequestStatistics& statistics);

struct NativeProviderHandlerConfig
{
  using ProviderGroupCoordinatorFactory = std::function<
    std::shared_ptr<ProviderGroupCoordinator>(
      ndn_service_framework::ServiceProvider::CollaborationContext&,
      const std::map<std::string, std::string>&,
      const std::shared_ptr<NativeWorkStatistics>&)>;
  using RunnerPreparationFactory = std::function<NativeModelRunnerSpec(
    ndn_service_framework::ServiceProvider::CollaborationContext&,
    const NativeSelectionProjectionV3&,
    const std::shared_ptr<ProtectedRuntime>&)>;
  using RunnerReuseLookup = std::function<std::shared_ptr<NativeModelRunner>(
    const NativeSelectionProjectionV3&,
    const std::shared_ptr<ProtectedRuntime>&)>;
  using RunnerReusePublisher = std::function<void(
    const NativeSelectionProjectionV3&,
    const std::shared_ptr<ProtectedRuntime>&,
    const std::shared_ptr<NativeModelRunner>&)>;
  using BoundRunnerReusePublisher = std::function<void(
    const std::shared_ptr<NativeModelRunner>&)>;
  using RunnerReusePublisherFactory = std::function<BoundRunnerReusePublisher(
    const NativeSelectionProjectionV3&,
    const std::shared_ptr<ProtectedRuntime>&)>;
  using ProtectedRuntimeFactory = std::function<std::shared_ptr<ProtectedRuntime>(
    ndn_service_framework::ServiceProvider::CollaborationContext&,
    const NativeSelectionProjectionV3&,
    const std::shared_ptr<ProviderGroupCoordinator>&,
    const std::shared_ptr<NativeWorkStatistics>&)>;
  // Optional exact-name grant transport.  An empty callback keeps the
  // production NDN transport; deployment/test adapters may provide the same
  // bounded, cancellation-aware fetch without replacing the runtime factory.
  using ProtectedGrantFetcher = std::function<std::string(
    const std::string&, int, const std::function<bool()>&)>;
  using EpochCoordinatorCompletionObserver = std::function<void(
    const std::string&, const NativeEpochCoordinatorResult&)>;
  using NativeFailureObserver = std::function<void(
    const std::string&, const std::string&)>;
  using GenerationTextDecoderFactory = std::function<
    std::function<std::string(const std::vector<std::int64_t>&)>(
      const std::string& tokenizerDigest)>;
  using GenerationDecodersFactory = std::function<
    NativeGenerationTextDecoders(const std::string& tokenizerDigest)>;
  /** Provider-local owner of one admitted training role. It builds the bound
   *  training session runner; the handler keeps its own binding checks and
   *  installs the progress sink afterwards. */
  using TrainingSessionPreparationFactory = std::function<
    std::shared_ptr<NativeModelRunner>(NativeTrainingRoleAdmission)>;

  // Only explicitly configured native deployments may omit raw options.
  bool allowSelectionGenerationOptions = false;
  NativeExecutionPlan plan;
  NativeProviderAssignment assignment;
  std::shared_ptr<NativeModelRunnerFactory> runnerFactory;
  std::vector<NativeModelRunnerSpec> runnerSpecs;
  NativeReductionObserver observeReduction;
  // Normal V3 path: invoked on a bounded Provider worker after Selection to
  // fetch/assemble/validate one exact role, then return its local ORT spec.
  RunnerPreparationFactory runnerPreparationFactory;
  std::shared_ptr<NativeSharedModelSource> sharedModelSource;
  // Optional Provider-process live-runner reuse.  The lookup is performed
  // only after the current Selection/protected guard is admitted; publication
  // happens after a successful inference, so a failed request cannot publish
  // a runner carrying partial request state.
  RunnerReuseLookup runnerReuseLookup;
  RunnerReusePublisher runnerReusePublisher;
  // An epoch invocation prepares immutable publication metadata once. The
  // returned request-owned callback must still check current residency authority.
  RunnerReusePublisherFactory runnerReusePublisherFactory;
  // Provider-owned gate for protected resident sessions.  The handler never
  // stores request content keys in this owner; it only receives a per-request
  // Use token through the prepared runner spec.
  std::shared_ptr<ProtectedResidentAuthority> protectedResidentAuthority;
  // Explicit rollback-only compatibility for old preassembled V3 fixtures.
  bool allowPreassembledV3Compatibility = false;
  // Set by the host for a service registered without a startup role list.
  bool selectionProvisionedRoles = false;
  std::string finalResponseScope = "final-response";
  // Required host identity. NativeInferenceProvider::serve rejects an empty
  // or non-matching name before installing a target; every served target on a
  // host therefore uses the same ServiceProvider identity and boot epoch.
  std::string localProviderName;
  std::string providerBootId;
  // Immutable service-owned Repo/credential/workspace policy for KV recovery.
  std::shared_ptr<const NativeProviderHandoffConfig> handoff;
  std::string planDigest;
  // T011's Y-N-I mutation is injected at the native Provider boundary.  It
  // is empty for every ordinary deployment and cannot alter the authenticated
  // Selection projection or the production role assignment.
  std::string spec180YnMutation;
  // Sealed NDNSF-DI execution contract. The default is per-role,
  // dependency-driven execution; V1 is rollback-only and must be paired with
  // both legacy activation switches plus an exact assignment field.
  std::string executionPolicy = "DATA_DRIVEN_V2";
  // Request-scoped streamed pipeline mode.  Each local role executes once per
  // prefill/decode epoch through NativeModelRunner::run(); the terminal role
  // owns token events and the final response.  Disabled for legacy/unary
  // handlers unless the plan explicitly contains TOKEN_FEEDBACK edges.
  bool enableNativeEpochCoordinator = false;
  std::size_t maxGenerationEpochs = 0;
  std::string generationTokenInputName = "input_ids";
  std::vector<std::string> generationStateInputNames;
  std::vector<std::string> generationStateOutputNames;
  std::set<std::int64_t> generationEosTokenIds;
  std::string generationSamplingDigest;
  std::string generationSamplingMode = "Greedy";
  double generationSamplingTemperature = 0.0;
  std::size_t generationSamplingTopK = 1;
  double generationSamplingTopP = 1.0;
  double generationSamplingRepetitionPenalty = 1.0;
  std::uint64_t generationSamplingSeed = 1'750'001;
  std::vector<std::string> generationStopStrings;
  // Provider-local standalone tokenizer callback.  It is intentionally
  // injected by the adapter/deployment layer; Core never imports a model
  // framework or exposes tokenizer paths on the wire.
  std::function<std::string(const std::vector<std::int64_t>&)>
    generationTextDecoder;
  GenerationTextDecoderFactory generationTextDecoderFactory;
  GenerationDecodersFactory generationDecodersFactory;
  bool requireGenerationTextOutput = false;
  std::vector<std::int64_t> generationCommittedPrefixTokenIds;
  // User-generated request scope shared only with the selected Provider roles
  // and retained by the requester. Provider conversation Ready/receipt records
  // use this scope so the outer Data is Provider-signed and the payload remains
  // requester-encrypted without introducing a new NDNSF Core message type.
  std::string conversationStateKeyScope = "ndnsf-di-conversation-state-v1";
  bool requireExecutionAttemptBinding = false;
  // Timeout for authenticated inter-Provider dependency reads only. It is
  // independent from fetchTimeoutMs, which bounds readiness and control ACKs.
  int dependencyFetchTimeoutMs = 30000;
  int fetchTimeoutMs = 30000;
  // Match the maintained Python provider path. Exact V3 Data names carry
  // request/plan/role/tensor bindings, so the signed wire packet needs room
  // beyond the plaintext segment payload.
  std::size_t maxSegmentSize = 7000;
  bool segmentManifestEnabled = true;
  ndn::KeyType tensorSignatureKeyType = ndn::KeyType::NONE;
  bool tensorOnDemand = false;
  std::uint32_t onnxCpuThreads = 1;
  int freshnessMs = 60000;
  // Optional per-request reservation for exact signed original packet files.
  std::uint64_t exactPacketDiskBudget = 0;
  // Optional request-scoped cross-Provider data-plane coordinator.  When
  // absent, dependencies retain the ordinary COLLAB-LARGE path.
  std::shared_ptr<ProviderGroupCoordinator> groupCoordinator;
  // Preferred production seam: decode and validate the capability carried by
  // this Selection assignment, unwrap only the local Provider's epoch key,
  // and return a coordinator owned by this request.  A process-wide
  // groupCoordinator remains only for focused fixtures/backward compatibility.
  ProviderGroupCoordinatorFactory groupCoordinatorFactory;
  // The production factory may be overlapped with protected-grant acquisition.
  // The handler joins the request-local coordinator before binding validation;
  // this only removes independent preparation latency from the critical path.
  // Keep disabled for factories whose callback uses mutable CollaborationContext
  // state beyond its immutable identity/assignment getters.
  bool overlapGroupCoordinatorFactory = false;
  // Required for protected V3 roles. The factory fetches and verifies the
  // Selection-referenced KeyGrant, unwraps it inside the Provider boundary,
  // installs exact dataflow/capability bindings, and returns GrantVerified.
  ProtectedRuntimeFactory protectedRuntimeFactory;
  ProtectedGrantFetcher protectedGrantFetcher;
  std::size_t workerCount = 1;
  std::size_t workerQueueCapacity = 1024;
  // Enable only for a host that drains the registration before shutting down
  // the Provider handler executor and Face.
  bool deferGenerationOnHandlerWorker = false;
  // The host supplies a serial handler that can service the role queue.
  bool useApplicationRoleExecutor = false;
  bool compileTpOnnx = false;
  // Finite per-host KV retention policy; authenticated turn deadlines may
  // shorten it. Valid range: 1..3600000 ms. No per-turn sliding extension.
  std::uint64_t conversationRetentionMs = 300'000;
  // The registration's handlers may outlive the native host during drain.
  std::shared_ptr<ndn_service_framework::ProviderExecutionLeaseTable> executionLeaseTable;
  uint64_t executionLeaseCleanupIntervalMs = 1000;
  std::string executionLeaseTargetService;
  uint64_t executionLeaseHardDeadlineMs = 120000;
  // R0 rollback-only compatibility: Core validates the signed
  // ExecutionActivateMessage before invoking the legacy path. R1 execution
  // uses local readiness plus authenticated direct-predecessor evidence and
  // never treats this message as authority.
  bool requireExecutionActivation = false;
  // Explicit rollback-only compatibility switch. New configurations never
  // enable the former peer readiness barrier; Core owns READY aggregation.
  bool allowLegacyPeerReadinessBarrier = false;
  std::shared_ptr<KvStateStore> kvStateStore;
  std::string kvOutputScope = "kv-state";
  std::uint64_t kvSecurityEpoch = 0;
  std::shared_ptr<std::function<void(std::chrono::milliseconds)>>
    stageServiceTimeObserver;
  std::shared_ptr<std::function<void(const ExecutionEvidence&)>>
    executionEvidenceObserver;
  // Optional observability seams. They do not participate in execution or
  // error handling; tests and operators may use them to require every local
  // epoch coordinator to terminate cleanly instead of accepting a final-role
  // Response while an upstream role fails asynchronously.
  std::shared_ptr<EpochCoordinatorCompletionObserver>
    epochCoordinatorCompletionObserver;
  // Provider-local training owner. Absent means this Provider serves no
  // training role and advertises no training capability.
  std::optional<NativeTrainingProviderConfig> training;
  TrainingSessionPreparationFactory trainingSessionPreparationFactory;
  std::shared_ptr<NativeFailureObserver> nativeFailureObserver;
  NativeCommittedEpochObserver ggufCommittedEpochObserver;
  // Nonzero selects bounded, private GGUF observation files for this provider.
  std::uint64_t ggufBlockCaptureBytes = 0;
  // Synchronous observation after handler completion/failure cleanup, including
  // conversation promotion waits. The reference is borrowed until return.
  // Exceptions are ignored; observers must not own the runtime or authorize work.
  std::shared_ptr<std::function<void(const NativeRequestStatistics&)>>
    requestStatisticsObserver;
};

struct NativeProviderTimeoutBudget
{
  int dependencyFetchMs = 30000;
  int readinessMs = 30000;
  int conversationControlMs = 30000;
};

NativeProviderTimeoutBudget
nativeProviderTimeoutBudget(const NativeProviderHandlerConfig& config);

struct NativeProviderExecutionBindingResult
{
  bool status = false;
  std::string reason;
  ExecutionAttemptKey attempt;
};

void
validateNativeProviderExecutionPolicy(
  const NativeProviderHandlerConfig& config);

NativeProviderExecutionBindingResult
validateNativeProviderExecutionBinding(
  const std::map<std::string, std::string>& fields,
  const std::string& expectedProviderBootId,
  const std::string& expectedPlanDigest,
  ExecutionAttemptAuthority& authority);

/** Compare inline TOKEN_FINAL options with the authenticated role projection. */
bool
matchesFinalGeneration(const std::string& wire, const NativeSelectionProjectionV3& projection);

std::optional<std::string>
validateNativeProviderRuntimeReadiness(
  const ExecutionEvidence& evidence,
  const std::string& expectedRole,
  const std::string& expectedBackend,
  const std::string& expectedDevice,
  const std::string& expectedArtifactDigest);

std::optional<std::string>
validateNativePreparedRunnerSpec(
  const NativeSelectionProjectionV3& projection,
  const NativeModelRunnerSpec& spec);

std::optional<std::string>
validateProtectedRuntimeBinding(
  const NativeSelectionProjectionV3& projection,
  const ProtectedRuntime& runtime,
  const std::shared_ptr<ProviderGroupCoordinator>& groupCoordinator,
  const std::string& expectedProviderBootId,
  const std::string& expectedFencingToken,
  const std::shared_ptr<NativeWorkStatistics>& statistics = {});

struct NativeProviderExecutionControlResult
{
  bool recognized = false;
  bool status = false;
  std::string reason;
  ExecutionAttemptKey attempt;
};

NativeProviderExecutionControlResult
applyNativeProviderExecutionControl(
  const std::map<std::string, std::string>& fields,
  ExecutionAttemptAuthority& authority);

/** Whether this role is the one that answers the requester.
 *
 * A pipeline terminal has no output edges, so the historical test was
 * `outputs.empty()`. A tensor-parallel egress unit keeps its partial edges -- C6
 * requires that -- and still answers, so the question has to be asked about the
 * terminal slot instead: a role whose template produces a value nothing consumes is
 * the role that reports it.
 */
bool
nativeProviderRoleAnswersRequester(const RoleSpec& roleSpec);

std::optional<std::vector<uint8_t>>
nativeProviderFinalResponsePayload(const RoleSpec& roleSpec,
                                   const ProviderRoleResult& result,
                                   const std::string& finalResponseScope);

/**
 * Return whether the current request may execute the complete plan inside
 * this Provider.  The current role may be an intermediate role with outputs;
 * that does not disable the same-Provider full-plan path.
 */
bool
nativeProviderShouldExecuteLocalPlan(
  const NativeExecutionPlan& plan,
  const NativeProviderAssignment& assignment,
  const RoleSpec& currentRole,
  const std::string& localProvider);

std::map<std::string, std::string>
parseNativeProviderAssignmentFields(const ndn::Buffer& payload,
                                    const std::string& selectedRole = "",
                                    const NativeSelectionProjectionV3* validatedProjection = nullptr);

bool
nativeRequestContractDigestMatches(const std::string& expectedDigest,
                                   const ndn::Buffer& requestPayload);

inline std::string
nativeProviderFieldValue(const std::map<std::string, std::string>& fields,
                         std::initializer_list<const char*> names)
{
  for (const auto* name : names) {
    auto it = fields.find(name);
    if (it != fields.end()) {
      return it->second;
    }
  }
  return "";
}

inline bool
nativeProviderDigestEquals(const std::string& left, const std::string& right)
{
  return left.size() == right.size() &&
         std::equal(left.begin(), left.end(), right.begin(),
                    [] (unsigned char lhs, unsigned char rhs) {
                      return std::tolower(lhs) == std::tolower(rhs);
                    });
}

inline std::optional<std::string>
validateNativeProviderAssignmentPayload(
  const std::vector<NativeModelRunnerSpec>& runnerSpecs,
  const std::string& role,
  const ndn::Buffer& assignmentPayload,
  const NativeSelectionProjectionV3* validatedProjection = nullptr)
{
  const auto fields = parseNativeProviderAssignmentFields(assignmentPayload, role, validatedProjection);
  const auto assignedRole = nativeProviderFieldValue(
    fields,
    {"role", "roleId", "diRole"});
  if (!assignedRole.empty() && assignedRole != role) {
    return "DI_BINDING_ROLE_MISMATCH";
  }
  const auto fragmentDigest = nativeProviderFieldValue(
    fields,
    {"fragmentDigest", "modelFragmentDigest", "diFragmentDigest"});
  if (fragmentDigest.empty()) {
    return std::nullopt;
  }
  auto specIt = std::find_if(runnerSpecs.begin(),
                             runnerSpecs.end(),
                             [&role] (const NativeModelRunnerSpec& spec) {
                               return spec.role == role;
                             });
  if (specIt == runnerSpecs.end()) {
    return "DI_BINDING_RUNNER_MISSING";
  }
  const auto expectedDigest = nativeProviderFieldValue(
    specIt->metadata,
    {"fragmentDigest", "fragment_digest", "sha256", "digest"});
  if (!expectedDigest.empty() &&
      !nativeProviderDigestEquals(expectedDigest, fragmentDigest)) {
    return "DI_BINDING_FRAGMENT_MISMATCH";
  }
  return std::nullopt;
}

ndn_service_framework::ServiceProvider::CollaborationHandler
makeNativeProviderCollaborationHandler(NativeProviderHandlerConfig config);

struct NativeProviderCollaborationRuntime
{
  ndn_service_framework::ServiceProvider::CollaborationHandler handler;
  // The original worker-only publication seam uses this host's Producer.
  // Private packet/codec implementation types do not enter installed SDK includes.
  std::function<NativeProtectedKvPublicationV1(
    const ndn::Name&, const ndn::Name&, const ndn::Name&,
    const std::filesystem::path&, const NativeProtectedKvCheckpointReferenceV1&,
    const NativeDurableStorageOwner&, const NativeProtectedKvCheckpointLimitsV1&,
    const std::function<void()>&)> publishProtectedKvCheckpoint;
  std::function<ProviderRoleWorkerSnapshot()> capacitySnapshot;
  std::function<ProviderDecodeStateSnapshot()> decodeStateSnapshot;
  std::function<ConversationStateSnapshot()> conversationStateSnapshot;
  // Trusted save owner; this closure retains the actual Handler Runtime.
  std::function<NativePortableKvSnapshotV1(const ConversationStateReferenceV1&,
    const NativePortableKvLimitsV1&, std::uint64_t)> exportCommittedConversationState;
  // Event owners use these same-Runtime operations to fence admissions,
  // atomically pin the affected committed set and export rows without
  // reacquiring snapshot ownership.
  std::function<std::optional<ConversationStateStore::SaveFence>(
    const std::string&, const std::string&, const std::string&)>
      beginConversationSaveFence;
  std::function<std::optional<ConversationStateStore::SaveFence>(
    const std::string&, const std::string&, std::uint64_t)> beginServiceWithdrawalSaveFence;
  std::function<std::optional<ConversationStateStore::SaveFence>(
    const std::string&, std::uint64_t)>
    beginProviderWithdrawalSaveFence;
  std::function<std::optional<ConversationStateStore::SaveFence>(
    const ConversationStateStore::SaveFence&, const std::string&,
    const std::string&, std::uint64_t)>
    borrowServiceWithdrawalSaveFence;
  std::function<bool(const ConversationStateStore::SaveFence&,
    const std::string&, const std::string&, std::uint64_t)>
    matchesServiceWithdrawalSaveFence;
  std::function<std::optional<ConversationStateStore::SaveFence>(
    const ConversationStateStore::SaveFence&, const std::string&,
    const std::string&, const std::string&, const std::string&,
    std::uint64_t)>
    borrowConversationWithdrawalSaveFence;
  std::function<bool(const ConversationStateStore::SaveFence&)>
    isSaveFenceQuiescent;
  std::function<ConversationStateStore::SaveBatchResult(
    const ConversationStateStore::SaveFence&,
    ConversationSaveBatchLimitsV1, std::uint64_t)>
      tryAcquireCommittedSaveBatch;
  std::function<NativePortableKvSnapshotV1(
    const ConversationStateStore::SaveBatch&, std::size_t,
    const NativePortableKvLimitsV1&, std::uint64_t)>
      exportCommittedSaveBatchRow;
  std::vector<ExecutionEvidence> executionEvidence;

};

NativeProviderCollaborationRuntime
makeNativeProviderCollaborationRuntime(NativeProviderHandlerConfig config);

} // namespace ndnsf::di

#endif // NDNSF_DISTRIBUTED_INFERENCE_NATIVE_PROVIDER_HANDLER_HPP
