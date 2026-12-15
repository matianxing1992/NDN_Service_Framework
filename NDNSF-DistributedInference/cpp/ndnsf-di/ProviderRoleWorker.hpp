#ifndef NDNSF_DISTRIBUTED_INFERENCE_PROVIDER_ROLE_WORKER_HPP
#define NDNSF_DISTRIBUTED_INFERENCE_PROVIDER_ROLE_WORKER_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/dataflow-types.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/CollectiveRuntime.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/DependencyWaitScheduler.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeModelRunner.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <atomic>
#include <cstddef>
#include <deque>
#include <exception>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace ndnsf::di {

namespace detail {
class WorkReadyNotification;
}

struct InputFetchTiming
{
  std::string producerRole;
  std::string scope;
  std::string plannedDataName;
  std::vector<std::string> plannedSegmentNames;
  std::size_t expectedSegments = 0;
  std::size_t expectedBytes = 0;
  std::size_t bytes = 0;
  std::shared_ptr<StageTransferObservation> transferObservation;
  std::chrono::steady_clock::time_point prefetchStartedAt;
  std::chrono::steady_clock::time_point fetchCompletedAt;
  // Only the caller-supplied branch lacks the original fetch interval.
  bool preSatisfied = false;
};

/** One sealed step's backend call, kept so a unit's cost is the sum of its entries.
 *
 * C9 requires the per-step identity to reach the existing metrics consumer rather than letting the
 * last entry's timing stand for the whole token. The record is bounded by the template size, which
 * is fixed by the sealed plan.
 */
struct StepBackendTiming
{
  std::string stepId;
  std::string entryId;
  std::string operation;
  NativeBackendExecutionTiming execution;
};

struct OutputPublishTiming
{
  std::string producerRole;
  std::string scope;
  std::string plannedDataName;
  std::vector<std::string> plannedSegmentNames;
  std::size_t expectedSegments = 0;
  std::size_t expectedBytes = 0;
  std::size_t bytes = 0;
  std::shared_ptr<StageTransferObservation> transferObservation;
  bool publishDeferred = false;
  std::chrono::steady_clock::time_point outputReadyAt;
  std::chrono::steady_clock::time_point publishDoneAt;
  std::chrono::steady_clock::time_point publishStartedAt;
};

struct ProviderRoleResult
{
  std::map<std::string, TensorBundle> outputsByScope;
  // Local qualification only. These tensors never enter an output bundle.
  std::vector<NamedTensor> backendTensors;
  // The coordinator skips step outputs already sent before checkpoint finalization.
  std::set<std::string> earlyPublishedScopes;
  // Keep the successfully executed live runner available to the Provider
  // reuse cache.  It is never serialized or exposed to another Provider.
  std::shared_ptr<NativeModelRunner> runner;
  // Effective cold/warm invocation binding; no callback or execution-state ownership.
  std::shared_ptr<const AutomaticOnnxRequestBinding> automaticBinding;
  // The worker resolves a delayed preparation callback only after admission.
  // Preserve the resulting runner capability for state finalization in the
  // outer NativeProviderRuntime; probing before the callback would force an
  // opaque Provider-local state runner through a host tensor round-trip.
  bool runnerSupportsOpaqueStateHandles = false;
  std::optional<ExecutionEvidence> executionEvidence;
  std::optional<NativeRuntimeMetrics> runtimeMetrics;
  std::optional<NativeOpaqueStateHandleV1> stateHandle;
  // CPU/host-state runners publish a state-stripped dependency bundle, but
  // the outer Provider runtime still has to commit the exact state successor.
  // Keep that small state-only bundle separate from outputsByScope so an
  // outputBundleScope equal to a dependency scope cannot erase it.
  std::optional<TensorBundle> providerDecodeState;
  RoleTiming timing;
  std::vector<InputFetchTiming> inputTimings;
  std::vector<OutputPublishTiming> outputTimings;
  // Elements consumed from peer slices after the ordinary epoch-zero input.
  std::size_t additionalPrefillInputExtent = 0;
  // Every sealed step's own backend call. C9 asks for the full set, not the last one, so a consumer
  // can attribute a unit's ORT time per entry instead of reporting one entry as the whole token.
  std::vector<StepBackendTiming> stepBackendTimings;
  StageTransferBudget transferBudget;
  bool exactForwardCacheHit = false;
  std::string exactForwardCacheKey;
};

struct ProviderRoleWorkerSnapshot
{
  // Logical role execution slots, including a slot shared with the application executor.
  std::size_t workerCount = 0;
  std::size_t readyQueueDepth = 0;
  // Roles accepted for preparation (runner preparation) but not yet admitted
  // to execution. Counted separately from readyQueueDepth so the ready depth
  // keeps its public meaning, while callers can still observe admission.
  std::size_t preparationQueueDepth = 0;
  std::size_t readyQueueCapacity = 0;
  std::size_t waitingForInputCount = 0;
  std::size_t activeWorkerCount = 0;
  std::size_t dependencyWaitWorkerCount = 0;
  std::size_t dependencyWaitQueueCapacity = 0;
  std::size_t dependencyWaitQueuedCount = 0;
  std::size_t dependencyWaitActiveCount = 0;
  std::size_t dependencyWaitCompleted = 0;
  std::size_t dependencyWaitCancelled = 0;
  std::size_t dependencyWaitDeadlineExpired = 0;
  std::size_t dependencyWaitFailed = 0;
  std::size_t dependencyWaitRejected = 0;
  bool stopping = false;

  std::size_t pendingWorkCount() const
  {
    return readyQueueDepth + waitingForInputCount + activeWorkerCount;
  }

  std::size_t idleWorkerCount() const
  {
    return workerCount > activeWorkerCount ? workerCount - activeWorkerCount : 0;
  }
};

/**
 * Request-scoped binding for one rank in a Provider-local collective. The
 * caller authenticates the group and marks local readiness; the worker marks
 * direct input readiness after dependency prefetch and releases all ranks
 * together.
 */
struct CollectiveExecutionBinding
{
  std::shared_ptr<CollectiveRuntime> runtime;
  std::string rank;
  std::uint64_t inputSequence = 1;
};

class DependencyIo
{
public:
  virtual ~DependencyIo() = default;

  virtual std::future<TensorBundle>
  prefetchInput(const std::string& sessionId, const DependencyEdge& edge) = 0;

  virtual void
  publishOutput(const std::string& sessionId,
                const DependencyEdge& edge,
                const TensorBundle& bundle) = 0;
};

/**
 * Optional additive capability for request-scoped DependencyIo implementations
 * that can promptly cancel outstanding prefetches. DependencyIo's vtable stays
 * unchanged for existing implementations. Cancellation must be idempotent,
 * nonblocking, and safe from the coordinator thread; futures must be drained
 * before the implementation is destroyed.
 */
class PromptCancellableDependencyIo
{
public:
  virtual ~PromptCancellableDependencyIo() = default;

  virtual bool
  supportsPromptPrefetchCancellation(const DependencyEdge& edge) const noexcept = 0;

  struct PrefetchOperation
  {
    using ReadyRegistration = std::function<void(std::function<void()>)>;

    std::future<TensorBundle> result;
    // Ready only once the first real read is issued or a local waiter/cache
    // path is registered. Task creation or queueing is not sufficient.
    std::shared_future<void> firstReadStarted;
    // Optional one-shot notification after the result is settled, including an error.
    // Registration may notify inline. The observer may only wake its executor.
    ReadyRegistration notifyWhenReady = {};
    // Local scheduling hint for a read that has reached its consumer step.
    std::shared_ptr<std::atomic_bool> neededByStep = {};
    // Optional one-shot notification when firstReadStarted settles. Registration
    // may notify inline. The observer may only wake its executor.
    ReadyRegistration notifyWhenFirstReadSettles = {};
    // Optional readiness of the same settled result observed by notifyWhenReady.
    std::shared_ptr<const detail::WorkReadyNotification> resultReadiness = {};
  };

  virtual PrefetchOperation
  prefetchInputWithFirstReadBarrier(const std::string& sessionId,
                                    const DependencyEdge& edge) = 0;

  /** Start a cancellable read when the caller only awaits the tensor result. */
  virtual PrefetchOperation
  prefetchInputWithCompletion(const std::string& sessionId, const DependencyEdge& edge)
  {
    return prefetchInputWithFirstReadBarrier(sessionId, edge);
  }

  virtual void
  cancelPendingPrefetches() noexcept = 0;

  /** Join reusable prefetch workers from their owner after cancellation.
   *  The owner serializes drain calls and keeps Face/context dependencies alive.
   *  Implementations using async futures retain their existing future drain.
   */
  virtual void
  drainPendingPrefetches() noexcept
  {
  }
};

// Preserve the authenticated transfer lineage before the coordinator removes
// its runtime-only tensor from the model-facing bundle.
void
completeStageTransferObservation(const DependencyEdge& edge,
                                 TensorBundle& bundle,
                                 const std::string& direction);

/** Record the sender side of a committed in-process transfer. */
void
markLocalDependencyPublication(const DependencyEdge& edge, const TensorBundle& bundle) noexcept;

class ProviderRoleWorker
{
public:
  using NativeRunnerPreparation =
    std::function<NativePreparedRunner()>;

  explicit ProviderRoleWorker(
    std::size_t workerCount = std::thread::hardware_concurrency(),
    std::size_t dependencyWaitWorkers = 4,
    std::size_t dependencyWaitQueueCapacity = 1024,
    std::chrono::milliseconds dependencyWaitTimeout = std::chrono::seconds(120),
    std::size_t readyQueueCapacity = 1024,
    bool useApplicationExecutor = false);
  ~ProviderRoleWorker();

  /** Install the application executor wakeup before accepting any work. */
  void attachApplicationExecutor(std::function<void()> wake);

  /** Run at most one turn. Return the earliest time the application executor
   * should check this queue again in the absence of a wakeup. */
  std::chrono::steady_clock::time_point runApplicationTurn();

  void requireDedicatedExecutor();

  /** Bound concurrent generation reads from the admitted role before epoch pruning. */
  static std::size_t
  generationReadWidth(const RoleSpec& role);

  std::future<ProviderRoleResult>
  executeAsync(std::string sessionId,
               RoleSpec role,
               std::shared_ptr<DependencyIo> io,
               RoleRunner runner,
               std::map<std::string, TensorBundle> initialInputsByScope = {},
               RoleExecutionContext::StreamEventSink eventSink = {},
               std::function<void()> executionGuard = {});

  std::future<ProviderRoleResult>
  executeAsync(std::string sessionId,
               RoleSpec role,
               std::shared_ptr<DependencyIo> io,
               std::shared_ptr<NativeModelRunner> runner,
               std::map<std::string, TensorBundle> initialInputsByScope = {},
               RoleExecutionContext::StreamEventSink eventSink = {},
               std::function<void()> executionGuard = {});

  /** Queue the role before fetching/assembling/loading its native runner.
   * The preparation callback runs on the bounded Provider worker only after
   * queue admission and dependency readiness.
   */
  std::future<ProviderRoleResult>
  executePreparedAsync(
    std::string sessionId,
    RoleSpec role,
    std::shared_ptr<DependencyIo> io,
    NativeRunnerPreparation prepareRunner,
    std::map<std::string, TensorBundle> initialInputsByScope = {},
    RoleExecutionContext::StreamEventSink eventSink = {},
    std::function<void()> executionGuard = {});

  using RoleOutcome = std::variant<ProviderRoleResult, std::exception_ptr>;
  using RoleResultTransform = std::function<ProviderRoleResult(RoleOutcome)>;

  /** Finalize a role's outcome before making its result observable.
   *
   * Successful results are finalized on the worker that produced them.
   * Admission and dependency failures finalize on their existing rejection
   * path. The transform must never wait for another role or a network input.
   */
  std::future<ProviderRoleResult>
  executeAndFinalizeAsync(std::string sessionId,
                          RoleSpec role,
                          std::shared_ptr<DependencyIo> io,
                          std::shared_ptr<NativeModelRunner> runner,
                          NativeRunnerPreparation prepareRunner,
                          std::map<std::string, TensorBundle> initialInputsByScope,
                          RoleExecutionContext::StreamEventSink eventSink,
                          std::function<void()> executionGuard,
                          RoleResultTransform finalize,
                          std::function<void()> onReady = {});

  /**
   * Queue post-Selection runner preparation on the bounded Provider worker.
   * The returned future carries the runner and current binding; it does not execute
   * the role.  This lets a coordinator overlap preparation with dependency
   * waiting without creating an unbounded per-request thread.
   */
  std::future<NativePreparedRunner>
  prepareRunnerAsync(NativeRunnerPreparation prepareRunner,
                     std::function<void()> executionGuard = {});

  /** Notify after the preparation future settles, including queue rejection. */
  std::future<NativePreparedRunner>
  prepareRunnerAsync(NativeRunnerPreparation prepareRunner,
                     std::function<void()> executionGuard,
                     std::function<void()> onReady);

  std::future<ProviderRoleResult>
  executeCollectiveAsync(std::string sessionId,
                         RoleSpec role,
                         std::shared_ptr<DependencyIo> io,
    RoleRunner runner,
    CollectiveExecutionBinding collective,
                         std::map<std::string, TensorBundle> initialInputsByScope = {},
                         RoleExecutionContext::StreamEventSink eventSink = {});

  std::future<ProviderRoleResult>
  executeCollectiveAsync(std::string sessionId,
                         RoleSpec role,
                         std::shared_ptr<DependencyIo> io,
    std::shared_ptr<NativeModelRunner> runner,
    CollectiveExecutionBinding collective,
                         std::map<std::string, TensorBundle> initialInputsByScope = {},
                         RoleExecutionContext::StreamEventSink eventSink = {});

  ProviderRoleWorkerSnapshot
  snapshot() const;

  struct DependencyReadyTask
  {
    std::function<void()> run;
    std::shared_ptr<const std::atomic_bool> neededByStep = {};
  };

  using DependencyReadySubmitter = std::function<bool(DependencyReadyTask)>;

  /** Admit application work whose network prerequisite has already settled. */
  DependencyReadySubmitter
  dependencyReadySubmitter() const;

private:
  class RolePromise
  {
  public:
    RolePromise(RoleResultTransform finalize, std::function<void()> onReady);

    std::future<ProviderRoleResult>
    getFuture();

    void
    settle(RoleOutcome outcome);

  private:
    std::promise<ProviderRoleResult> m_promise;
    RoleResultTransform m_finalize;
    std::function<void()> m_onReady;
    std::atomic_bool m_settled{false};
  };

  struct PendingStepInput
  {
    bool isReady();

    std::future<TensorBundle> result;
    PromptCancellableDependencyIo::PrefetchOperation::ReadyRegistration notifyWhenReady;
    std::shared_ptr<std::atomic_bool> neededByStep = {};
    std::shared_ptr<const detail::WorkReadyNotification> resultReadiness = {};
  };

  struct WorkItem
  {
    std::string sessionId;
    RoleSpec role;
    std::shared_ptr<DependencyIo> io;
    std::shared_ptr<NativeModelRunner> runner;
    NativeRunnerPreparation prepareRunner;
    std::map<std::string, TensorBundle> initialInputsByScope;
    RoleExecutionContext::StreamEventSink eventSink;
    std::vector<InputFetchTiming> inputTimings;
    std::shared_ptr<RolePromise> promise;
    std::chrono::steady_clock::time_point queuedAt;
    // The first time this work entered the ready queue, kept across suspensions. `queuedAt` is
    // refreshed on every resume because it anchors queue-wait accounting, but using the refreshed
    // value as a deadline lets each late partial extend the total: a unit suspended ten times would
    // wait ten timeouts. The wait deadline comes from this one instead, so a unit's wait budget is
    // fixed when it is admitted.
    std::optional<std::chrono::steady_clock::time_point> firstQueuedAt;
    std::optional<CollectiveExecutionBinding> collective;
    std::function<void()> executionGuard;
    // For a step-carrying role: the prefetches already started, keyed by scope.
    // They are awaited per step rather than up front, because a unit whose first
    // step needs nothing from its peer must run before the peer's later partial
    // exists. Waiting for all inputs first is what makes two ranks wait on each
    // other forever.
    std::map<std::string, PendingStepInput> pendingInputsByScope;
    // Scopes of step-bound reads that have yet to start. The edges live in role.inputs.
    std::set<std::string> deferredInputsByScope;
    // Scopes whose output edge was already published by their producing step, so
    // the unit's final pass does not publish the same object twice.
    std::set<std::string> publishedScopes;
    struct SealedStepIndex
    {
      std::map<std::string, std::size_t> lastUseOf;
      std::set<std::string> edgeKeys;
      std::map<std::string, std::vector<std::size_t>> inputsByStep;
      std::map<std::string, std::vector<std::size_t>> outputsByStep;
      std::unordered_map<std::string, std::size_t> inputTimingIndexByScope;
      std::unordered_set<std::string> stateOutputNameSet;
    };
    // Built from the admitted role once, then moved with it across waits.
    std::optional<SealedStepIndex> sealedStepIndex;
    // Step-by-step progress, kept here rather than in a local so a unit can leave the compute
    // thread while it waits for a peer and resume on whichever thread picks it up next. A step
    // that blocks in place holds the thread, and two units on one worker then hold each other:
    // the one that got the thread waits for a contribution only the other can publish.
    std::map<std::string, TensorBundle> producedSteps;
    // Derived from the sealed role, initial inputs and stable runner.
    std::optional<std::string> exactForwardKey;
    // One record per sealed step's backend call, bounded by the template. Collected here because
    // the unit's runner snapshot only exposes the last call.
    std::vector<StepBackendTiming> stepBackendTimings;
    // Early partials are published inside the template runner, which returns a fresh local result
    // on every resumed invocation -- so a record kept there survives only if that invocation was the
    // last one. The item accumulates them instead.
    std::vector<OutputPublishTiming> outputTimings;
    std::map<std::string, TensorBundle> stepStateScopes;
    // Remote contributions already fetched, keyed by scope. Populated by the wait that ended
    // this unit's turn.
    std::map<std::string, TensorBundle> stepRemoteInputs;
    // Inputs already collected for the step that is running now, keyed by step id then slot.
    // A step may need several remote contributions and can suspend once per contribution; two
    // locals would lose every contribution gathered before the last suspension, because the
    // frame that held them is gone. Only the current step's entry exists, and it is erased as
    // soon as that step finishes.
    std::map<std::string, std::map<std::string, TensorBundle>> stepCollectedInputs;
    std::size_t resumeStepIndex = 0;
    std::size_t nextPrefillChunk = 0;
    std::size_t additionalPrefillInputExtent = 0;
    std::optional<std::size_t> lastSampledSumStep;
    bool inputsBound = false;
    // Cached immutable RoleExecutionContext for sealed-step resumes (never used when
    // captureBackendTensors captures a local result reference).
    std::optional<RoleExecutionContext> boundStepContext;
  };

  /** One suspended step, waiting for the single contribution it needs. */
  struct SuspendedStepWait
  {
    SuspendedStepWait(WorkItem&& work, DependencyEdge input,
                      std::future<TensorBundle>&& result,
                      std::chrono::steady_clock::time_point now)
      : item(std::move(work))
      , edge(std::move(input))
      , pending(std::move(result))
      , suspendedAt(now)
      , nextGuardCheck(now)
    {
    }

    WorkItem item;
    DependencyEdge edge;
    std::future<TensorBundle> pending;
    std::chrono::steady_clock::time_point suspendedAt;
    std::chrono::steady_clock::time_point nextGuardCheck;
    // The event-based path publishes readiness only after the future settles.
    std::atomic_bool resultReady{false};
    bool checkingGuard = false;
  };

  struct PendingInput
  {
    DependencyEdge edge;
    std::future<TensorBundle> future;
    InputFetchTiming timing;
    PromptCancellableDependencyIo::PrefetchOperation::ReadyRegistration notifyWhenReady;
    std::shared_ptr<std::atomic_bool> neededByStep = {};
    std::shared_ptr<const detail::WorkReadyNotification> resultReadiness = {};
  };

  struct PreparationItem
  {
    NativeRunnerPreparation prepareRunner;
    std::shared_ptr<std::promise<NativePreparedRunner>> promise;
    std::function<void()> executionGuard;
    std::function<void()> onReady;
  };

  struct StepInputCompletion
  {
    std::shared_ptr<SuspendedStepWait> wait;
    DependencyWaitStatus status;
  };

  using ReadyTurn = std::variant<DependencyReadyTask, std::shared_ptr<SuspendedStepWait>,
                                 StepInputCompletion, PreparationItem, WorkItem>;

  std::future<ProviderRoleResult>
  executeAsyncImpl(std::string sessionId,
                   RoleSpec role,
                   std::shared_ptr<DependencyIo> io,
                   std::shared_ptr<NativeModelRunner> runner,
                   NativeRunnerPreparation prepareRunner,
                   std::map<std::string, TensorBundle> initialInputsByScope,
                   std::optional<CollectiveExecutionBinding> collective,
                   RoleExecutionContext::StreamEventSink eventSink,
                   std::function<void()> executionGuard = {},
                   RoleResultTransform finalize = {},
                   std::function<void()> onReady = {});

  void
  workerLoop();

  // The caller holds the queue mutex. A missing turn leaves the next wake time in deadline.
  std::optional<ReadyTurn>
  takeReadyTurn(bool preferDependency, std::chrono::steady_clock::time_point& deadline);

  void
  runReadyTurn(ReadyTurn& turn);

  void
  execute(WorkItem& item);

  void
  executePreparation(const PreparationItem& item);

  void
  borrowAndSuspendOnEdge(WorkItem& item, DependencyEdge edge,
                         PendingStepInput pending);

  bool
  admitStepWait(SuspendedStepWait& wait, DependencyWaitStatus status,
                std::string_view reason = {});

  DependencyWaitSubmitResult
  submitDependencyWait(std::string waitId, std::chrono::steady_clock::time_point deadline,
                       DependencyWaitScheduler::WaitTask task,
                       DependencyWaitScheduler::Completion completion);

  std::chrono::steady_clock::time_point
  stepInputDeadline(const WorkItem& item) const;

  void
  checkStepInputCurrent(const WorkItem& item, const DependencyEdge& edge) const;

  TensorBundle
  admitFetchedStepInput(WorkItem& item, const DependencyEdge& edge, TensorBundle bundle);

  void
  scheduleWhenInputsReady(WorkItem item, std::vector<PendingInput> pendingInputs);

  void
  enqueueReady(WorkItem item);

  void
  enqueueCollectiveReady(WorkItem item);

  static std::uint64_t
  collectiveNowMs();

  static void
  failPromise(const std::shared_ptr<RolePromise>& promise,
              std::exception_ptr failure);

  /** Run the role to completion, or return nothing when it yielded to wait for a peer.
   *
   * A tensor-parallel step may need a contribution that does not exist yet. Rather than hold the
   * compute thread while it waits, the unit registers a bounded wait with the dependency wait
   * scheduler and leaves; the completion re-enqueues it, and the next turn resumes at the step
   * it stopped at.
   */
  std::optional<ProviderRoleResult>
  runReadyRole(WorkItem& item);

  /** Run one unit's sealed step template to completion.
   *
   * Only reached for a role that carries a template, and only after every
   * declared input has been admitted, because the existing wait-all gate stays
   * in charge of transport. What this adds is the step dimension: the runner is
   * called once per CALL_SUBGRAPH step with that step named in the context, and
   * SUM steps are reduced locally. A step's result is not a role result, so
   * nothing is published or returned until the whole template has run.
   *
   * @param ctx   Context already carrying lineage, epoch and the admitted inputs.
   * @param item  The work item that owns the runner, guards and statistics.
   */
  /** Run one unit's sealed template, publishing each remote partial as its step
   * completes. `item` is non-const because it records which scopes were already
   * published, so the final pass does not send the same object twice.
   */
  /** Run the unit's sealed template from its recorded position.
   *
   * @returns The role result when the whole template ran, nothing when the unit suspended to
   *          wait for a peer contribution.
   */
  std::optional<ProviderRoleResult>
  runSealedSteps(RoleExecutionContext& ctx, WorkItem& item);

  void
  runSealedInterval(WorkItem& item, const NativeStepInterval& interval,
                    const RoleExecutionContext& ctx,
                    const std::map<std::string, TensorBundle>& firstInputs,
                    const std::function<void(std::size_t, const DependencyEdge&)>& prefetchNext,
                    bool runtimeTimingEnabled);

  /** Execute ordered slices of one epoch, returning nothing while awaiting a peer slice. */
  std::optional<std::map<std::string, TensorBundle>>
  runPrefillChunks(WorkItem& item, RoleExecutionContext& ctx);

  /** Publish an exact peer dependency through the role's admitted transport. */
  void
  publishPeerOutput(WorkItem& item, const DependencyEdge& edge, const TensorBundle& bundle,
                    std::chrono::steady_clock::time_point outputReadyAt, bool runtimeTimingEnabled);

  std::map<std::string, TensorBundle>
  getCachedOutputs(const std::string& key);

  void
  putCachedOutputs(std::string key, std::map<std::string, TensorBundle> outputs);

  static std::string
  exactForwardCacheKeyFor(const WorkItem& item,
                          const NativeModelRunner* runner,
                          const std::map<std::string, TensorBundle>& inputsByScope);

  static TensorBundle
  outputForEdge(const std::map<std::string, TensorBundle>& outputsByScope,
                const DependencyEdge& edge);

private:
  struct QueueWakeup
  {
    // Called without holding mutex, including by dependency completion callbacks.
    void notify(bool all = false);

    std::mutex mutex;
    std::condition_variable cv;
    std::shared_ptr<const std::function<void()>> wakeApplication;
    std::deque<DependencyReadyTask> readyDependencies;
    bool mayBypassReadyDependency = true;
    bool stopping = false;
  };

  // Completion observers hold only a weak wakeup. Work items belong to this worker.
  const std::shared_ptr<QueueWakeup> m_wakeup = std::make_shared<QueueWakeup>();
  std::deque<WorkItem> m_queue;
  std::deque<PreparationItem> m_preparationQueue;
  std::vector<std::shared_ptr<SuspendedStepWait>> m_eventWaits;
  std::vector<std::thread> m_workers;
  const bool m_useApplicationExecutor;
  bool m_applicationPrefersDependency = true;
  std::unique_ptr<DependencyWaitScheduler> m_dependencyWaitScheduler;
  std::mutex m_exactForwardCacheMutex;
  std::unordered_map<std::string, std::map<std::string, TensorBundle>> m_exactForwardCache;
  std::vector<std::string> m_exactForwardCacheOrder;
  std::size_t m_exactForwardCacheMaxEntries = 128;
  std::chrono::milliseconds m_dependencyWaitTimeout;
  const std::size_t m_dependencyWaitQueueCapacity;
  std::size_t m_readyQueueCapacity = 1024;
  std::atomic<std::uint64_t> m_nextDependencyWaitId{1};
  std::size_t m_activeWorkers = 0;
  std::map<CollectiveRuntime*, std::vector<WorkItem>> m_collectivePending;
  mutable std::mutex m_collectiveMutex;
};

} // namespace ndnsf::di

#endif // NDNSF_DISTRIBUTED_INFERENCE_PROVIDER_ROLE_WORKER_HPP
