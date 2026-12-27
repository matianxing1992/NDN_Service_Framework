#ifndef NDNSF_DISTRIBUTED_INFERENCE_NATIVE_EPOCH_COORDINATOR_HPP
#define NDNSF_DISTRIBUTED_INFERENCE_NATIVE_EPOCH_COORDINATOR_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderRuntime.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace ndnsf::di {

// Recompute the existing Provider state commitment from a complete transcript.
// The original prefill boundary is required because this is a chained digest,
// distinct from the conversation checkpoint's canonical token-list digest.
std::string nativeGenerationStatePrefixDigest(const std::vector<std::int64_t>& tokens,
  std::size_t initialPromptTokenCount, const std::string& tokenizerDigest);

// Bind observed positions to the frozen position policy and logical prefix.
std::string
nativeGenerationStatePositionDigest(const std::string& positionPolicyDigest,
                                    const std::string& prefixDigest,
                                    std::uint32_t prefixTokenCount);

enum class NativeEpochStopReason
{
  Cancelled,
  Deadline,
};

using NativeCommittedEpochObserver = std::function<void(
  const RoleSpec&, const ProviderRoleResult&, std::optional<std::int64_t>)>;

/**
 * Request-scoped coordinator for a pipeline whose terminal role produces one
 * token per inference epoch.  It deliberately uses NativeModelRunner::run()
 * once per role/epoch.  The existing runStreamed() adapter remains the
 * one-Provider compatibility path and is never used here.
 */
struct NativeEpochCoordinatorConfig
{
  NativeEpochCoordinatorConfig(NativeProviderRuntime& runtime,
                               NativeExecutionPlan plan,
                               NativeProviderAssignment assignment,
                               std::shared_ptr<DependencyIo> io)
    : runtime(runtime)
    , plan(std::move(plan))
    , assignment(std::move(assignment))
    , io(std::move(io))
  {
  }

  NativeProviderRuntime& runtime;
  NativeExecutionPlan plan;
  NativeProviderAssignment assignment;
  std::shared_ptr<DependencyIo> io;
  std::shared_ptr<class NativeWorkStatistics> workStatistics;
  bool collectWorkerDiagnostics = true;
  std::string sessionId;
  std::string requestId;
  std::uint64_t attemptEpoch = 1;
  std::optional<std::chrono::steady_clock::time_point> executionDeadline;
  // Request-scoped stream incarnation. This is distinct from the retry
  // attempt and remains constant across all token epochs in one stream.
  std::uint64_t streamEpoch = 1;
  // Digest of the authenticated PlacementPlanCoreV3/accepted projection that
  // authorized this generation. It is not inferred from model bytes.
  std::string lineagePlanDigest;
  std::string localProvider;
  std::string role;
  std::map<std::string, TensorBundle> initialInputs;
  // DATA_DRIVEN_V2 prepares the runner only after authenticated Selection.
  // Prepare lazily on the first worker execution, then retain that runner
  // for this invocation's sequential token/finalize epochs. A new invocation
  // prepares independently; no metadata-only startup runner is substituted.
  ProviderRoleWorker::NativeRunnerPreparation prepareRunner;
  std::shared_ptr<const AutomaticOnnxRequestBinding> automaticBinding;
  // V3 Selection supplies exact endpoint-authorized role edges. Generation
  // epochs must reuse those edges instead of reconstructing legacy edges from
  // the plan, while retaining the plan-owned TOKEN_FEEDBACK control edge.
  std::function<RoleSpec(std::size_t)> roleSpecFactory;
  // Production handler already has the accepted role spec. Supplying this
  // value lets preparation start before the first expensive epoch projection;
  // absent means derive it from roleSpecFactory for compatibility callers.
  std::optional<bool> terminalRole;
  std::string finalResponseScope = "final-response";
  std::size_t maxEpochs = 0;
  std::string tokenInputName = "input_ids";
  std::vector<std::string> stateInputNames;
  std::vector<std::string> stateOutputNames;
  // Immutable adapter/runner/authority fields. The coordinator derives the
  // exact per-epoch prefix/count/cache fields from admitted inputs and the
  // committed predecessor; it never accepts them from an application payload.
  std::optional<DecodeStateIdentityV1> stateIdentityTemplate;
  // Optional fresh-request continuation.  The binding identifies the exact
  // retained Provider-local state from the parent conversation epoch; it is
  // never reused as the new request's decode identity.
  std::optional<ConversationStateBinding> conversationStateBinding;
  // Provider-owned READY pin, consumed once by epoch zero; never a wire field.
  std::optional<ConversationStateUseLeaseV1> firstEpochConversationUse;
  std::uint64_t conversationStateLookupNowMs = 0;
  // Adapter-certified policy seed used to derive the exact runtime position
  // digest for each accepted logical token prefix.
  std::string positionPolicyDigest;
  std::set<std::int64_t> eosTokenIds;
  std::string samplingDigest;
  // Authenticated terminal-role sampling parameters.  They are copied from
  // the V3 Selection contract; a Provider may not silently substitute local
  // defaults for a sealed request.
  std::string samplingMode = "Greedy";
  double samplingTemperature = 0.0;
  std::size_t samplingTopK = 1;
  double samplingTopP = 1.0;
  double samplingRepetitionPenalty = 1.0;
  std::uint64_t samplingSeed = 1'750'001;
  // Nonzero opts into a bounded Provider-local preselected greedy token from
  // this exact terminal result instead of the transported logits row. Zero is
  // the default and leaves the existing sampler, PP and checkpoint-only paths
  // unchanged. Only a future trusted authenticated whole-role handler may set
  // this from the admitted terminal contract; it is never inferred from request
  // data, and the token never enters a dependency or wire payload.
  std::size_t localGreedyVocabulary = 0;
  std::vector<std::string> stopStrings;
  // The standalone adapter owns tokenizer implementation.  Native Core only
  // receives a bounded decoder callback and never embeds Transformers/PyTorch.
  std::function<std::string(const std::vector<std::int64_t>&)> textDecoder;
  // Stable streaming decode may withhold an incomplete replacement suffix;
  // `final=true` must be byte-identical to the full decoder result.
  std::function<std::string(const std::vector<std::int64_t>&, bool)> stableTextDecoder;
  bool requireTextOutput = false;
  // Conversation-enabled turns may need one bounded state-only pass through
  // non-terminal roles after the terminal role has emitted its final token.
  // The pass carries the final token lineage, publishes no event, and is
  // never enabled for ordinary streamed invocations.
  bool checkpointFinalize = false;
  std::size_t maxCheckpointFinalizeTokens = 32;
  // Attempt 2 recomputes these committed tokens from the original prompt,
  // verifies them exactly, and suppresses duplicate application events.
  std::vector<std::int64_t> committedPrefixTokenIds;
  // Production lifecycle check supplied by the selected collaboration.  It is
  // evaluated before every new epoch and again at publication/commit
  // boundaries so cancellation or the absolute request deadline cannot admit
  // another token or state successor.
  std::function<std::optional<NativeEpochStopReason>()> stopCheck;
  // Include the sealed invocation identity in the sole generation response.
  bool finalOnly = false;
  // Same request authority used by prepared roles, propagated through queued
  // execution and state staging; no generation-specific authorization owner.
  std::function<void()> executionGuard;
  // Ordinary request cancellation shares this lock with deferred state commits.
  // Empty preserves the existing independently owned coordinator path.
  std::shared_ptr<std::mutex> executionCommitMutex;
  RoleExecutionContext::StreamEventSink eventSink;
  std::function<void(const RoleSpec&, const ProviderRoleResult&)> resultObserver;
  // Observes ordinary token epochs after publication and state commit. The
  // terminal role supplies the exact token used for the event and feedback.
  NativeCommittedEpochObserver committedEpochObserver;
  // Nonzero selects bounded, private GGUF observation files for this provider.
  std::uint64_t ggufBlockCaptureBytes = 0;
};

struct NativeEpochCoordinatorResult
{
  struct RuntimeMetricsObservation
  {
    std::string role;
    std::uint64_t inferenceEpoch = 0;
    NativeRuntimeMetrics metrics;
    // Every sealed step's own backend call for this epoch, when the role ran a template. C9 asks
    // for each entry rather than the last one, and `metrics.lastBackendExecution` holds exactly one:
    // the last head or MLP call, which cannot stand for a 57-step token.
    std::vector<StepBackendTiming> stepBackendTimings;
    // One record per dependency this epoch's unit published, including the partials it sent before
    // the template finished. The final pass skips an already-sent scope, so without these the
    // ledger would claim nothing was sent.
    std::vector<OutputPublishTiming> outputTimings;
  };

  struct CacheObservation
  {
    std::uint64_t inferenceEpoch = 0;
    // Sum of non-state tensor elements actually admitted to this role/epoch.
    // Token inputs therefore count tokens; activation inputs count activation
    // elements. Provider-local decode-state tensors are deliberately excluded.
    std::size_t actualNewInputExtent = 0;
    std::size_t representedPrefixTokenCount = 0;
    std::size_t prefixWorkAvoided = 0;
    bool decodeStateHit = false;
    bool conversationStateHit = false;
  };

  std::optional<std::vector<std::uint8_t>> finalPayload;
  std::size_t epochsExecuted = 0;
  std::size_t eventsPublished = 0;
  std::size_t prefixTokensRecomputed = 0;
  bool stoppedByUpstream = false;
  // Exact role projection whose candidate decode state was last committed.
  // Callers may promote only this finalized identity into conversation state;
  // reconstructing a role after the coordinator returns can select the wrong
  // inference epoch or prefix identity.
  std::optional<RoleSpec> finalizedRole;
  std::vector<CacheObservation> cacheObservations;
  std::vector<RuntimeMetricsObservation> runtimeMetrics;
  // The final successful native call's existing observation, never a warmup
  // or a claim reconstructed from the assigned device. Owned once per request.
  // A non-terminal role that stops on its upstream's terminal marker performs
  // no execution in that drain epoch, so it retains the last completed role
  // execution it made; `stoppedByUpstream` remains the reason for the stop and
  // the evidence is never promoted to a commit.
  std::optional<ExecutionEvidence> finalExecutionEvidence;
};

/** Owns the coordinator state between role submissions and their settlement. */
class NativeEpochCoordinator
{
public:
  explicit NativeEpochCoordinator(NativeEpochCoordinatorConfig config);
  /** An abandoned operation drains its active role. Destroy it off Face and
   *  off the Provider role worker. */
  ~NativeEpochCoordinator();

  /** Run until completion or an outstanding role. The caller serializes calls.
   *  onRoleReady only schedules the next call. It can run inline or after
   *  abandonment, so it needs its own lifetime or a weak continuation.
   *  Input preparation and publication still run on the caller. A failure
   *  retires this operation before propagating the error. */
  bool advance(std::function<void()> onRoleReady = {});
  using ReadyFactory = std::function<std::function<void()>()>;
  /** Suspend for notified input results as well as submitted roles.
   * If a read fails while preparation is active, cancel preparation and
   * propagate the original failure after its completion notification. */
  bool advanceWithWorkReady(const ReadyFactory& makeReady);
  /** Use a retained invocation to settle outstanding work after an abandoned turn. */
  bool advanceWithOwnedWork(const ReadyFactory& makeReady);
  /** Cancel the outstanding owned turn. If it is still running, notify after it settles. */
  bool retireOwnedWork(std::function<void()> onSettled);
  NativeEpochCoordinatorResult takeResult();

private:
  bool advanceImpl(const ReadyFactory& makeReady, bool suspendForInputs, bool preserveOnError);
  friend NativeEpochCoordinatorResult runNativeEpochCoordinator(NativeEpochCoordinatorConfig);
  class Impl;
  std::unique_ptr<Impl> m_impl;
};

NativeEpochCoordinatorResult
runNativeEpochCoordinator(NativeEpochCoordinatorConfig config);

bool
nativeRoleHasOnlyInternalFeedbackOutputs(const RoleSpec& role);

} // namespace ndnsf::di

#endif // NDNSF_DISTRIBUTED_INFERENCE_NATIVE_EPOCH_COORDINATOR_HPP
