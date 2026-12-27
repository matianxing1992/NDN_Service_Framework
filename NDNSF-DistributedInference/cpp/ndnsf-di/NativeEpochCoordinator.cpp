#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeEpochCoordinator.hpp"
#include "request-work-statistics.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/automatic-onnx-admission.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/RuntimeTiming.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativePhaseTiming.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-generation-feedback.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/work-ready-notification.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <limits>
#include <numeric>
#include <set>
#include <sstream>
#include <stdexcept>
#include <cstdlib>
#include <future>

#ifdef __linux__
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace ndnsf::di {
namespace {

constexpr const char* EPOCH_TERMINAL_TENSOR = "__ndnsf_epoch_terminal";


TensorElementType
automaticTensorType(const AutomaticOnnxRequestBinding& binding, const std::string& name)
{
  const auto& tensors = binding.source().tensors;
  const auto found = std::find_if(tensors.begin(), tensors.end(),
    [&] (const auto& tensor) { return tensor.name == name; });
  if (found == tensors.end() || !found->wireElementType)
    throw std::invalid_argument("AUTOMATIC_GENERATION_TENSOR_TYPE");
  return *found->wireElementType;
}

void
validateAutomaticGenerationConfig(const NativeEpochCoordinatorConfig& config)
{
  if (!config.automaticBinding) return;
  const auto& binding = *config.automaticBinding;
  const auto& profile = binding.generation();
  if (config.checkpointFinalize || config.conversationStateBinding)
    throw std::invalid_argument("AUTOMATIC_CONVERSATION_UNSUPPORTED");
  if (config.maxEpochs != binding.envelope().maxNewTokens ||
      config.tokenInputName != profile.tokenInput.substr(6) ||
      config.stateInputNames.size() != profile.states.size() ||
      config.stateOutputNames.size() != profile.states.size())
    throw std::invalid_argument("AUTOMATIC_GENERATION_CONFIG_BINDING");
  std::map<std::string, std::string> pairs;
  for (std::size_t index = 0; index < config.stateInputNames.size(); ++index) {
    if (!pairs.emplace(config.stateInputNames[index], config.stateOutputNames[index]).second)
      throw std::invalid_argument("AUTOMATIC_GENERATION_CONFIG_BINDING");
  }
  for (const auto& state : profile.states) {
    const auto found = pairs.find(state.input.substr(6));
    if (found == pairs.end() || found->second != state.output.substr(6))
      throw std::invalid_argument("AUTOMATIC_GENERATION_CONFIG_BINDING");
  }
}

void
logFeedbackBoundary(const NativeEpochCoordinatorConfig& config, std::size_t epoch,
                    const DependencyEdge& edge, const char* boundary) noexcept
{
  const auto timing = detail::nativePhaseStarted();
  if (!timing.enabled) {
    return;
  }
  try {
    std::ostringstream record;
    record << "NDNSF_DI_FEEDBACK_BOUNDARY requestId=" << config.requestId
           << " attempt=" << config.attemptEpoch << " role=" << config.role
           << " epoch=" << epoch << " boundary=" << boundary
           << " planned_name=" << edge.plannedDataName
           << " manifest_name=" << edge.manifestDataName
           << " steady_ns=" << std::chrono::duration_cast<std::chrono::nanoseconds>(
                timing.wall.time_since_epoch()).count();
#ifdef __linux__
    record << " tid=" << ::syscall(SYS_gettid);
#endif
    logRuntimeEvidence(record.str());
  }
  catch (...) {
    // Timing evidence must not change token admission or publication outcomes.
  }
}

class DecodeStateReleaseGuard
{
public:
  DecodeStateReleaseGuard(NativeProviderRuntime& runtime,
                          std::string sessionId,
                          std::string role)
    : m_runtime(runtime)
    , m_sessionId(std::move(sessionId))
    , m_role(std::move(role))
  {
  }

  void retain() noexcept { m_retain = true; }

  ~DecodeStateReleaseGuard()
  {
    if (m_retain) {
      return;
    }
    try {
      m_runtime.releaseDecodeState(m_sessionId, m_role);
    }
    catch (...) {
      // Cleanup evidence must never replace the coordinator's terminal result.
    }
  }

private:
  NativeProviderRuntime& m_runtime;
  std::string m_sessionId;
  std::string m_role;
  bool m_retain = false;
};

void
throwIfStopped(const std::function<std::optional<NativeEpochStopReason>()>& stopCheck,
               const std::function<void()>& executionGuard)
{
  if (executionGuard) executionGuard();
  if (!stopCheck) {
    return;
  }
  const auto reason = stopCheck();
  if (!reason) {
    return;
  }
  switch (*reason) {
    case NativeEpochStopReason::Cancelled:
      throw std::runtime_error("ATTEMPT_CANCELLED");
    case NativeEpochStopReason::Deadline:
      throw std::runtime_error("REQUEST_DEADLINE");
  }
  throw std::runtime_error("native epoch coordinator stop reason is invalid");
}

void
throwIfStopped(const NativeEpochCoordinatorConfig& config)
{
  throwIfStopped(config.stopCheck, config.executionGuard);
}

void
commitEpochDecodeState(const NativeEpochCoordinatorConfig& config, const RoleSpec& role)
{
  if (!role.deferStateCommit) return;
  std::unique_lock<std::mutex> commitLock;
  if (config.executionCommitMutex)
    commitLock = std::unique_lock<std::mutex>(*config.executionCommitMutex);
  throwIfStopped(config);
  if (!config.runtime.commitDecodeStateTransition(config.sessionId, role))
    throw std::runtime_error("PROVIDER_DECODE_STATE_COMMIT_FAILED");
}

void
observeCommittedEpoch(const NativeEpochCoordinatorConfig& config, const RoleSpec& role,
                      const ProviderRoleResult& result, std::optional<std::int64_t> token = {})
{
  if (!config.committedEpochObserver)
    return;
  try {
    config.committedEpochObserver(role, result, token);
  }
  catch (...) {
    // Diagnostic work cannot roll back state or feedback already committed.
  }
}

void
traceEpoch(const std::string& phase, const std::string& role, std::size_t epoch)
{
  const auto* enabled = std::getenv("NDNSF_DI_RUNTIME_TIMING");
  if (enabled != nullptr && *enabled != '\0' && *enabled != '0') {
    std::ostringstream record;
    record << "NDNSF_DI_EPOCH_COORDINATOR phase=" << phase
           << " role=" << role << " epoch=" << epoch;
    logRuntimeTrace(record.str());
  }
}

std::optional<std::string>
feedbackScopeFor(const RoleSpec& role)
{
  for (const auto& edge : role.outputs) {
    if (edge.operationKind == "TOKEN_FEEDBACK") {
      return edge.scope;
    }
  }
  return std::nullopt;
}

RoleSpec
roleSpecForEpoch(const NativeEpochCoordinatorConfig& config, std::size_t sequence)
{
  NativeWorkScope work(config.workStatistics, "epoch-role-bind", NativeWorkKind::LOCAL);
  auto role = config.roleSpecFactory
    ? config.roleSpecFactory(sequence)
    : roleSpecFor(config.plan, config.role, config.sessionId,
                  config.assignment, config.localProvider, sequence);
  if (config.automaticBinding) {
    if (role.automaticBinding && role.automaticBinding != config.automaticBinding)
      throw std::invalid_argument("AUTOMATIC_REQUEST_BINDING_OWNER_MISMATCH");
    role.automaticBinding = config.automaticBinding;
  }
  role.workStatistics = config.workStatistics;
  role.collectWorkerDiagnostics = config.collectWorkerDiagnostics;
  if (config.executionDeadline) {
    role.executionDeadline = role.executionDeadline
      ? std::min(*role.executionDeadline, *config.executionDeadline) : *config.executionDeadline;
  }
  const auto bindFeedback = [&](DependencyEdge& edge) {
    if (edge.operationKind != "TOKEN_FEEDBACK") return;
    // Plan-owned feedback is appended to the sealed projection. Bind its
    // missing identity to the accepted request, including next-epoch outputs;
    // never rewrite protected pipeline edges or mask a conflicting digest.
    if (!config.lineagePlanDigest.empty()) {
      if (!edge.planDigest.empty() && edge.planDigest != config.lineagePlanDigest)
        throw std::runtime_error("GENERATION_FEEDBACK_PLAN_DIGEST_MISMATCH");
      edge.planDigest = config.lineagePlanDigest;
    }
    edge.requestId = config.requestId.empty() ? config.sessionId : config.requestId;
    edge.attemptEpoch = config.attemptEpoch;
  };
  for (auto& edge : role.inputs) bindFeedback(edge);
  for (auto& edge : role.outputs) bindFeedback(edge);
  return role;
}

RoleSpec
executableRoleForEpoch(const NativeEpochCoordinatorConfig& config,
                       std::size_t epoch)
{
  auto executable = roleSpecForEpoch(config, epoch);
  executable.requestId = config.requestId.empty() ? config.sessionId : config.requestId;
  executable.attemptEpoch = config.attemptEpoch;
  for (auto& edge : executable.inputs) {
    edge.requestId = executable.requestId;
    edge.attemptEpoch = executable.attemptEpoch;
  }
  for (auto& edge : executable.outputs) {
    edge.requestId = executable.requestId;
    edge.attemptEpoch = executable.attemptEpoch;
  }
  for (auto* slices : {&executable.prefillInputs, &executable.prefillOutputs}) {
    for (auto& edge : *slices) {
      edge.requestId = executable.requestId;
      edge.attemptEpoch = executable.attemptEpoch;
    }
  }

  executable.inferenceEpoch = epoch;
  if (config.stateIdentityTemplate) {
    executable.providerBootId = config.stateIdentityTemplate->providerBootId;
  }
  executable.stateInputNames = config.stateInputNames;
  executable.stateOutputNames = config.stateOutputNames;
  executable.deferStateCommit = !config.stateInputNames.empty();
  executable.streamingStateExecution = !config.stateInputNames.empty();
  executable.captureBackendTensors = static_cast<bool>(config.committedEpochObserver);
  executable.ggufBlockCaptureBytes = config.ggufBlockCaptureBytes;
  if (epoch == 0 && config.conversationStateBinding) {
    executable.conversationStateBinding = config.conversationStateBinding;
    executable.conversationStateLookupNowMs =
      config.conversationStateLookupNowMs;
  }
  if (epoch == 0) {
    executable.inputs.erase(
      std::remove_if(executable.inputs.begin(), executable.inputs.end(),
                     [] (const auto& edge) {
                       return edge.operationKind == "TOKEN_FEEDBACK";
                     }),
      executable.inputs.end());
  }
  else {
    // APPLICATION_INPUT is the authenticated request-backed prefill.  The
    // historical Qwen wrapper consumes it once, then switches to the
    // requester-owned TOKEN_FEEDBACK input while KV state carries the
    // prefix.  Re-fetching it on a decode epoch incorrectly presents a
    // request ingress edge as Provider dataflow (producerRole is empty),
    // which ProtectedRuntime must reject because it is intentionally absent
    // from the inter-Provider endpoint binding.
    executable.inputs.erase(
      std::remove_if(executable.inputs.begin(), executable.inputs.end(),
                     [] (const auto& edge) {
                       return edge.operationKind == "APPLICATION_INPUT";
                     }),
      executable.inputs.end());
  }
  return executable;
}

GenerationEpochLineageV1
lineageForEdge(GenerationEpochLineageV1 lineage, const DependencyEdge& edge);

bool
hasTerminalMarker(const TensorBundle& bundle,
                  const std::string& markerName,
                  bool required,
                  const std::shared_ptr<NativeWorkStatistics>& workStatistics)
{
  if (!isEncodedTensorBundle(bundle.payload)) {
    if (!required) {
      return false;
    }
    throw std::invalid_argument("terminal control is not an encoded tensor bundle");
  }
  const auto tensors = decodeTensorBundle(bundle.payload, workStatistics);
  try {
    const auto& marker = findTensor(tensors, markerName);
    if (marker.elementType != TensorElementType::Bool || marker.payload.size() != 1) {
      throw std::invalid_argument("terminal control marker has invalid type");
    }
    return marker.payload.front() != 0;
  }
  catch (const std::out_of_range&) {
    if (!required) {
      return false;
    }
    throw std::invalid_argument("terminal control is missing its marker");
  }
}

bool
isTerminalFeedback(
  const TensorBundle& bundle,
  const std::shared_ptr<NativeWorkStatistics>& workStatistics)
{
  return hasTerminalMarker(bundle, NATIVE_TOKEN_FEEDBACK_TERMINAL, true, workStatistics);
}

bool
isTerminalActivation(const TensorBundle& bundle)
{
  return hasTerminalMarker(bundle, EPOCH_TERMINAL_TENSOR, false, {});
}

TensorBundle
makeTokenFeedback(std::int64_t token, bool terminal,
                  const NativeEpochCoordinatorConfig& config)
{
  auto type = TensorElementType::Int64;
  std::string name = config.tokenInputName;
  if (config.automaticBinding) {
    const auto& binding = *config.automaticBinding;
    const auto& profile = binding.generation();
    type = automaticTensorType(binding, profile.tokenInput);
    name = profile.tokenInput.substr(6);
    if (token < 0 || static_cast<std::uint64_t>(token) >= profile.vocabularySize)
      throw std::invalid_argument("AUTOMATIC_GENERATION_TOKEN_RANGE");
  }
  std::vector<std::uint8_t> tokenBytes;
  if (type == TensorElementType::Int32) {
    if (token < 0 || token > std::numeric_limits<std::int32_t>::max())
      throw std::overflow_error("automatic token feedback exceeds Int32");
    const auto narrowed = static_cast<std::int32_t>(token);
    tokenBytes.resize(sizeof(narrowed));
    std::memcpy(tokenBytes.data(), &narrowed, sizeof(narrowed));
  }
  else if (type == TensorElementType::Int64) {
    tokenBytes.resize(sizeof(token));
    std::memcpy(tokenBytes.data(), &token, sizeof(token));
  }
  else {
    throw std::invalid_argument("AUTOMATIC_GENERATION_INTEGER_INPUT");
  }
  return makeEncodedTensorBundle("token-feedback", {
    NamedTensor{std::move(name), type, {1, 1}, std::move(tokenBytes)},
    NamedTensor{NATIVE_TOKEN_FEEDBACK_TERMINAL, TensorElementType::Bool, {1},
                {static_cast<std::uint8_t>(terminal ? 1 : 0)}},
  });
}

TensorBundle
makeTerminalActivation()
{
  return makeEncodedTensorBundle(
    "epoch-terminal",
    {NamedTensor{EPOCH_TERMINAL_TENSOR, TensorElementType::Bool, {1}, {1}}});
}

std::int64_t
transferTimeNs(std::chrono::steady_clock::time_point value) noexcept
{
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
    value.time_since_epoch()).count();
}

std::int64_t
transferNowNs(const NativeEpochCoordinatorConfig& config) noexcept
{
  return config.workStatistics ? transferTimeNs(std::chrono::steady_clock::now()) : 0;
}

void
observeCoordinatorTransfer(const NativeEpochCoordinatorConfig& config,
                           const RoleSpec& role, const TensorBundle& bundle,
                           NativeTransferPoint point, std::int64_t startedNs,
                           std::int64_t finishedNs, std::int64_t outputReadyNs = 0) noexcept
{
  if (!config.workStatistics) {
    return;
  }
  if (bundle.transferObservation) {
    config.workStatistics->observeTransfer(*bundle.transferObservation,
      role.inferenceEpoch, startedNs, finishedNs, 0, point, outputReadyNs);
  }
  else {
    config.workStatistics->addCount(point == NativeTransferPoint::COORDINATOR_FETCH ?
      "transfer.missingCoordinatorFetchReceipts" : "transfer.missingPublicationReceipts", 1);
  }
}

void
publishTerminalActivation(const NativeEpochCoordinatorConfig& config,
                          const RoleSpec& role,
                          const std::optional<GenerationEpochLineageV1>& lineage =
                            std::nullopt)
{
  for (const auto& edge : role.outputs) {
    if (edge.operationKind == "ACTIVATION" || edge.operationKind == "PIPELINE") {
      auto marker = makeTerminalActivation();
      if (lineage) {
        marker = attachGenerationEpochLineage(
          marker, lineageForEdge(*lineage, edge));
      }
      const auto started = transferNowNs(config);
      config.io->publishOutput(config.sessionId, edge, marker);
      observeCoordinatorTransfer(config, role, marker, NativeTransferPoint::OUTPUT_PUBLICATION,
                                 started, transferNowNs(config), started);
    }
  }
}

bool
observeLocalDependencyInput(const DependencyEdge& edge, TensorBundle& bundle)
{
  if (!bundle.localDelivery) return true;
  // The final drain marker carries no position when checkpoint finalization is disabled.
  // Its delivery was counted by local IO, and it never enters model execution.
  if (edge.operationKind == "TOKEN_FEEDBACK" && isTerminalFeedback(bundle, {}) &&
      !extractGenerationEpochLineage(bundle))
    return false;
  completeStageTransferObservation(edge, bundle, "receive");
  return true;
}

/** Leave per-step contributions to the worker, but admit generation lineage first.
 * Waiting for peer partials here would prevent either TP unit from starting. Boundary
 * activations and feedback carry the epoch identity required before state can be admitted.
 */
bool
workerFetchesPerStep(const RoleSpec& role, const DependencyEdge& edge)
{
  const bool carriesLineage = edge.operationKind == "ACTIVATION" ||
    edge.operationKind == "PIPELINE" || edge.operationKind == "TOKEN_FEEDBACK";
  return role.steps && !role.steps->empty() && !edge.consumerStepId.empty() && !carriesLineage;
}

template<typename Future>
void
waitForCancellableDependency(const NativeEpochCoordinatorConfig& config,
                             const RoleSpec& role, Future& future)
{
  using Clock = std::chrono::steady_clock;
  const auto deadline = std::min(config.executionDeadline.value_or(Clock::time_point::max()),
                                 role.executionDeadline.value_or(Clock::time_point::max()));
  while (true) {
    throwIfStopped(config);
    const auto now = Clock::now();
    if (now >= deadline) {
      throw std::runtime_error("REQUEST_DEADLINE");
    }
    const auto status = future.wait_until(std::min(deadline, now + std::chrono::milliseconds(10)));
    if (status == std::future_status::deferred) {
      throw std::runtime_error("a cancellable dependency wait cannot defer its producer");
    }
    if (status == std::future_status::ready) {
      throwIfStopped(config);
      if (Clock::now() >= deadline) {
        throw std::runtime_error("REQUEST_DEADLINE");
      }
      return;
    }
  }
}

std::map<std::string, TensorBundle>
fetchInputs(const NativeEpochCoordinatorConfig& config,
            const RoleSpec& role,
            std::map<std::string, TensorBundle> inputs)
{
  const auto cancellation = std::dynamic_pointer_cast<PromptCancellableDependencyIo>(config.io);
  for (const auto& edge : role.inputs) {
    if (inputs.find(edge.scope) != inputs.end()) {
      continue;
    }
    if (workerFetchesPerStep(role, edge)) {
      // The worker starts this fetch and awaits it per step. Skipping it here is what lets
      // the unit begin computing.
      continue;
    }
    const auto started = transferNowNs(config);
    const auto canCancel = cancellation && cancellation->supportsPromptPrefetchCancellation(edge);
    std::future<TensorBundle> future;
    NativeWorkScope wait(config.workStatistics, "epoch-input-wait", NativeWorkKind::WAIT);
    TensorBundle bundle;
    try {
      future = config.io->prefetchInput(config.sessionId, edge);
      if (canCancel) {
        waitForCancellableDependency(config, role, future);
      }
      bundle = future.get();
    }
    catch (...) {
      if (canCancel) {
        cancellation->cancelPendingPrefetches();
        cancellation->drainPendingPrefetches();
      }
      throw;
    }
    const auto finished = transferNowNs(config);
    wait.finish();
    NativeWorkScope admission(config.workStatistics, "epoch-input-admit", NativeWorkKind::LOCAL);
    validateAdmittedTensorBundleForEdge(edge, bundle);
    const auto observed = config.collectWorkerDiagnostics && observeLocalDependencyInput(edge, bundle);
    admission.finish();
    if (observed)
      observeCoordinatorTransfer(config, role, bundle, NativeTransferPoint::COORDINATOR_FETCH,
                                 started, finished);
    inputs.emplace(edge.scope, std::move(bundle));
  }
  return inputs;
}

struct PendingInputPrefetch
{
  struct Fetch
  {
    DependencyEdge edge;
    std::future<TensorBundle> result;
    std::int64_t startedNs = 0;
    PromptCancellableDependencyIo::PrefetchOperation::ReadyRegistration notify;
  };
  struct FirstRead
  {
    std::shared_future<void> started;
    PromptCancellableDependencyIo::PrefetchOperation::ReadyRegistration notify;
  };
  // Both owners outlive `pending` futures during destruction.
  std::shared_ptr<DependencyIo> io;
  std::shared_ptr<PromptCancellableDependencyIo> cancellation;
  bool cancelOnAbandon = false;
  std::exception_ptr deferredStartFailure;
  RoleSpec role;
  std::map<std::string, TensorBundle> inputs;
  std::vector<Fetch> pending;
  std::vector<FirstRead> firstReads;
  std::size_t nextInput = 0;
  bool awaitingInput = false;

  PendingInputPrefetch(std::shared_ptr<DependencyIo> owner,
                       RoleSpec nextRole,
                       std::map<std::string, TensorBundle> readyInputs)
    : io(std::move(owner))
    , cancellation(std::dynamic_pointer_cast<PromptCancellableDependencyIo>(io))
    , role(std::move(nextRole))
    , inputs(std::move(readyInputs))
  {
  }

  PendingInputPrefetch(const PendingInputPrefetch&) = delete;
  PendingInputPrefetch& operator=(const PendingInputPrefetch&) = delete;

  ~PendingInputPrefetch()
  {
    if (cancelOnAbandon && cancellation) {
      // Keep IO and its capability alive until reusable workers have exited.
      // Async implementations retain their existing future-destructor drain.
      cancellation->cancelPendingPrefetches();
      cancellation->drainPendingPrefetches();
    }
  }
};

void
beginInputPrefetch(const NativeEpochCoordinatorConfig& config,
                   PendingInputPrefetch& result)
{
  // Start promptly-cancellable exact fetches before synchronous token-event
  // publication. If the request then fails, cancellation runs before future
  // destruction. Successful futures are consumed once.
  result.pending.reserve(result.role.inputs.size());
  result.firstReads.reserve(result.role.inputs.size());
  for (const auto& edge : result.role.inputs) {
    if (result.inputs.find(edge.scope) != result.inputs.end()) {
      continue;
    }
    if (workerFetchesPerStep(result.role, edge)) {
      // The worker starts this fetch itself. Starting one here would create a future this
      // caller must drain, which is the gate being removed.
      continue;
    }
    if (!result.cancellation ||
        !result.cancellation->supportsPromptPrefetchCancellation(edge)) {
      continue;
    }
    // Allocate/copy the edge slot before starting async work. If setup throws,
    // no unowned future can block its destructor ahead of the cancel hook.
    result.pending.push_back({edge, {}, 0, {}});
    result.cancelOnAbandon = true;
    result.pending.back().startedNs = transferNowNs(config);
    auto operation = result.cancellation->prefetchInputWithFirstReadBarrier(
      config.sessionId, edge);
    result.pending.back().result = std::move(operation.result);
    result.pending.back().notify = std::move(operation.notifyWhenReady);
    if (!result.pending.back().result.valid()) {
      throw std::runtime_error(
        "prompt prefetch returned an invalid result future");
    }
    if (!operation.firstReadStarted.valid()) {
      throw std::runtime_error(
        "prompt prefetch did not provide a first-read-start barrier");
    }
    result.firstReads.push_back({std::move(operation.firstReadStarted),
                                 std::move(operation.notifyWhenFirstReadSettles)});
  }
}

void
waitForFirstReadStart(const NativeEpochCoordinatorConfig& config,
                      const PendingInputPrefetch& pending)
{
  const auto& reads = pending.firstReads;
  if (reads.size() < 2) {
    for (const auto& read : reads) {
      waitForCancellableDependency(config, pending.role, read.started);
      read.started.get();
    }
    return;
  }

  struct Wakeup
  {
    std::mutex mutex;
    std::condition_variable changed;
    std::size_t notifications = 0;
  };
  struct Group
  {
    const std::vector<PendingInputPrefetch::FirstRead>& reads;
    std::shared_ptr<Wakeup> wakeup;
    std::exception_ptr failure;

    std::future_status
    wait_until(std::chrono::steady_clock::time_point deadline)
    {
      std::unique_lock lock(wakeup->mutex);
      do {
        const auto observed = wakeup->notifications;
        lock.unlock();
        bool allReady = true;
        for (const auto& read : reads) {
          const auto status = read.started.wait_for(std::chrono::seconds(0));
          if (status == std::future_status::deferred) {
            return status;
          }
          if (status != std::future_status::ready) {
            allReady = false;
            continue;
          }
          try {
            read.started.get();
          }
          catch (...) {
            failure = std::current_exception();
            return std::future_status::ready;
          }
        }
        if (allReady) {
          return std::future_status::ready;
        }
        lock.lock();
        if (!wakeup->changed.wait_until(lock, deadline, [&] {
              return wakeup->notifications != observed;
            })) {
          return std::future_status::timeout;
        }
      } while (std::chrono::steady_clock::now() < deadline);
      return std::future_status::timeout;
    }
  };

  Group group{reads, std::make_shared<Wakeup>(), {}};
  for (const auto& read : reads) {
    if (!read.notify) {
      continue; // The cancellation/deadline tick also covers legacy readers.
    }
    read.notify([weak = std::weak_ptr<Wakeup>(group.wakeup)] {
      if (const auto wakeup = weak.lock()) {
        {
          std::lock_guard lock(wakeup->mutex);
          ++wakeup->notifications;
        }
        wakeup->changed.notify_one();
      }
    });
  }
  waitForCancellableDependency(config, pending.role, group);
  if (group.failure) {
    std::rethrow_exception(group.failure);
  }
}

std::future<TensorBundle>
failedPrefetchFuture(std::exception_ptr error)
{
  std::promise<TensorBundle> promise;
  auto future = promise.get_future();
  promise.set_exception(std::move(error));
  return future;
}

void
startRemainingInputPrefetch(const NativeEpochCoordinatorConfig& config,
                            PendingInputPrefetch& pending,
                            bool deferStartFailure)
{
  for (const auto& edge : pending.role.inputs) {
    if (pending.inputs.find(edge.scope) != pending.inputs.end() ||
        std::any_of(pending.pending.begin(), pending.pending.end(),
                    [&edge] (const auto& item) {
                      return item.edge.scope == edge.scope;
                    })) {
      continue;
    }
    if (workerFetchesPerStep(pending.role, edge)) {
      continue;
    }
    try {
      pending.pending.push_back({edge, {}, 0, {}});
    }
    catch (...) {
      if (!deferStartFailure) {
        throw;
      }
      // Edge-slot allocation is part of starting this compatibility read.
      // Preserve an already-admitted event's feedback/state commit.
      pending.deferredStartFailure = std::current_exception();
      return;
    }
    pending.cancelOnAbandon = pending.cancelOnAbandon ||
      (pending.cancellation &&
       pending.cancellation->supportsPromptPrefetchCancellation(edge));
    try {
      pending.pending.back().startedNs = transferNowNs(config);
      auto future = config.io->prefetchInput(config.sessionId, edge);
      if (!future.valid()) {
        throw std::runtime_error(
          "dependency prefetch returned an invalid future");
      }
      pending.pending.back().result = std::move(future);
    }
    catch (...) {
      if (!deferStartFailure) {
        throw;
      }
      const auto error = std::current_exception();
      // Event admission is already committed at this point. Preserve that
      // event's feedback/state commit and surface the startup failure only
      // when the next role consumes this edge.
      try {
        pending.pending.back().result = failedPrefetchFuture(error);
      }
      catch (...) {
        pending.deferredStartFailure = error;
        return;
      }
    }
  }
}

bool
completeInputPrefetch(const NativeEpochCoordinatorConfig& config,
                      PendingInputPrefetch& pending,
                      const NativeEpochCoordinator::ReadyFactory* makeReady)
{
  if (pending.deferredStartFailure) {
    std::rethrow_exception(pending.deferredStartFailure);
  }
  for (; pending.nextInput < pending.pending.size(); ++pending.nextInput) {
    auto& item = pending.pending[pending.nextInput];
    const bool canSuspend = pending.awaitingInput || (makeReady && *makeReady && item.notify);
    if (canSuspend &&
        item.result.wait_for(std::chrono::seconds::zero()) == std::future_status::timeout) {
      if (!pending.awaitingInput) {
        auto notify = std::move(item.notify);
        auto resume = (*makeReady)();
        pending.awaitingInput = true;
        if (config.workStatistics) config.workStatistics->addCount("epoch-input-suspensions", 1);
        notify(std::move(resume));
      }
      return false;
    }
    pending.awaitingInput = false;
    NativeWorkScope wait(config.workStatistics, "epoch-input-wait", NativeWorkKind::WAIT);
    if (pending.cancellation &&
        pending.cancellation->supportsPromptPrefetchCancellation(item.edge)) {
      waitForCancellableDependency(config, pending.role, item.result);
    }
    auto bundle = item.result.get();
    const auto finished = transferNowNs(config);
    wait.finish();
    NativeWorkScope admission(config.workStatistics, "epoch-input-admit", NativeWorkKind::LOCAL);
    validateAdmittedTensorBundleForEdge(item.edge, bundle);
    const auto observed = config.collectWorkerDiagnostics &&
                          observeLocalDependencyInput(item.edge, bundle);
    admission.finish();
    // get() observes consumption; an already-ready future may have finished earlier.
    if (observed)
      observeCoordinatorTransfer(config, pending.role, bundle,
                                 NativeTransferPoint::COORDINATOR_FETCH,
                                 item.startedNs, finished);
    pending.inputs.emplace(item.edge.scope, std::move(bundle));
  }
  pending.cancelOnAbandon = false;
  return true;
}

std::string
digestText(const std::string& value)
{
  return sha256TensorBytes(
    std::vector<std::uint8_t>(value.begin(), value.end()));
}

std::vector<std::int64_t>
tokenIdsFromInputs(const NativeEpochCoordinatorConfig& config,
                   const std::map<std::string, TensorBundle>& inputs)
{
  NativeWorkScope work(config.workStatistics, "epoch-token-input-scan",
                       NativeWorkKind::LOCAL);
  std::optional<std::vector<std::int64_t>> result;
  for (const auto& item : inputs) {
    if (!isEncodedTensorBundle(item.second.payload)) {
      continue;
    }
    const auto tensors = decodeTensorBundle(item.second.payload, config.workStatistics);
    const auto found = std::find_if(tensors.begin(), tensors.end(), [&] (const auto& tensor) {
      return tensor.name == config.tokenInputName;
    });
    if (found == tensors.end()) {
      continue;
    }
    auto type = TensorElementType::Int64;
    if (config.automaticBinding) {
      const auto& binding = *config.automaticBinding;
      const auto& profile = binding.generation();
      type = automaticTensorType(binding, profile.tokenInput);
      if (found->shape.size() != 2 || found->shape.at(profile.tokenBatchAxis) != 1 ||
          found->shape.at(profile.tokenSequenceAxis) <= 0)
        throw std::invalid_argument("AUTOMATIC_GENERATION_TOKEN_SHAPE");
    }
    const auto width = type == TensorElementType::Int32 ? sizeof(std::int32_t) :
                       type == TensorElementType::Int64 ? sizeof(std::int64_t) : 0;
    if (result || width == 0 || found->elementType != type ||
        found->shape.empty() || found->payload.empty() || found->payload.size() % width != 0) {
      throw std::invalid_argument(config.automaticBinding
        ? "AUTOMATIC_GENERATION_INTEGER_INPUT"
        : "native epoch coordinator requires one canonical Int64 token input");
    }
    std::vector<std::int64_t> tokens(found->payload.size() / width);
    if (type == TensorElementType::Int64) {
      std::memcpy(tokens.data(), found->payload.data(), found->payload.size());
    }
    else {
      for (std::size_t index = 0; index < tokens.size(); ++index) {
        std::int32_t value;
        std::memcpy(&value, found->payload.data() + index * width, width);
        tokens[index] = value;
      }
    }
    for (const auto token : tokens) {
      if (token < 0)
        throw std::invalid_argument("native epoch coordinator token ID is negative");
      if (config.automaticBinding && static_cast<std::uint64_t>(token) >=
          config.automaticBinding->generation().vocabularySize)
        throw std::invalid_argument("AUTOMATIC_GENERATION_TOKEN_RANGE");
    }
    result = std::move(tokens);
  }
  if (!result) {
    throw std::invalid_argument(
      "native epoch coordinator is missing its canonical token input");
  }
  return *result;
}

std::size_t
actualNewInputExtent(
  const std::map<std::string, TensorBundle>& inputs,
  const std::vector<std::string>& stateInputNames,
  const std::string& preferredInputName,
  const std::shared_ptr<NativeWorkStatistics>& workStatistics)
{
  NativeWorkScope work(workStatistics, "epoch-input-extent-scan",
                       NativeWorkKind::LOCAL);
  std::size_t nonStateExtent = 0;
  std::size_t preferredExtent = 0;
  bool foundPreferred = false;
  for (const auto& item : inputs) {
    // Views borrow from the input bundle, whose owner remains alive for this whole scan.
    for (const auto& tensor : decodeTensorBundleViews(item.second, workStatistics)) {
      if (tensor.name == generationEpochLineageTensorName()) continue;
      if (std::find(stateInputNames.begin(), stateInputNames.end(), tensor.name) !=
          stateInputNames.end()) {
        continue;
      }
      std::size_t elements = 1;
      if (tensor.shape.empty()) {
        elements = tensor.payload.empty() ? 0 : 1;
      }
      else {
        for (const auto dimension : tensor.shape) {
          if (dimension <= 0 ||
              elements > std::numeric_limits<std::size_t>::max() /
                static_cast<std::size_t>(dimension)) {
            throw std::invalid_argument(
              "native epoch cache observation tensor extent is invalid");
          }
          elements *= static_cast<std::size_t>(dimension);
        }
      }
      if (nonStateExtent > std::numeric_limits<std::size_t>::max() - elements) {
        throw std::overflow_error(
          "native epoch cache observation extent overflow");
      }
      nonStateExtent += elements;
      if (tensor.name == preferredInputName) {
        if (preferredExtent >
            std::numeric_limits<std::size_t>::max() - elements) {
          throw std::overflow_error(
            "native epoch cache observation preferred extent overflow");
        }
        preferredExtent += elements;
        foundPreferred = true;
      }
    }
  }
  const auto extent = foundPreferred ? preferredExtent : nonStateExtent;
  if (extent == 0) {
    throw std::invalid_argument(
      "native epoch cache observation has no non-state input extent");
  }
  return extent;
}

std::string
initialPrefixDigest(const DecodeStateIdentityV1& identity,
                    const std::vector<std::int64_t>& tokens)
{
  std::ostringstream value;
  value << "NDNSF-DI-PREFIX-V1/PROMPT\n" << identity.tokenizerDigest
        << "\n" << tokens.size();
  for (const auto token : tokens) {
    value << "\n" << token;
  }
  return digestText(value.str());
}

std::string
appendedPrefixDigest(const GenerationEpochLineageV1& predecessor,
                     std::int64_t token)
{
  std::ostringstream value;
  value << "NDNSF-DI-PREFIX-V1/APPEND\n"
        << predecessor.logicalPrefixDigest << "\n"
        << predecessor.logicalPrefixTokenCount + 1 << "\n" << token;
  return digestText(value.str());
}

GenerationEpochLineageV1
initialGenerationLineage(const NativeEpochCoordinatorConfig& config,
                         const std::map<std::string, TensorBundle>& inputs)
{
  if (!config.stateIdentityTemplate) {
    throw std::invalid_argument(
      "native epoch coordinator is missing its trusted generation identity template");
  }
  const auto tokens = tokenIdsFromInputs(config, inputs);
  if (tokens.size() > std::numeric_limits<std::uint32_t>::max()) {
    throw std::overflow_error("generation prefix token count overflow");
  }
  GenerationEpochLineageV1 lineage;
  lineage.requestId = config.requestId.empty() ? config.sessionId : config.requestId;
  lineage.attemptEpoch = config.attemptEpoch;
  lineage.planDigest = config.lineagePlanDigest;
  lineage.generationId = config.stateIdentityTemplate->generationId;
  lineage.streamEpoch = config.streamEpoch;
  lineage.inferenceEpoch = 0;
  lineage.transitionKind = GenerationEpochLineageV1::PREFILL;
  if (config.conversationStateBinding) {
    // APPEND_DELTA inputs contain only the new turn suffix.  The restored
    // Provider state already represents the parent prefix, so the lineage
    // must extend that authenticated prefix instead of hashing the suffix as
    // a new prompt.  This keeps request-local epoch zero distinct from the
    // conversation context epoch while still proving the exact logical
    // parent+suffix prefix.
    const auto& parent = config.conversationStateBinding->identity;
    if (tokens.size() > std::numeric_limits<std::uint32_t>::max() ||
        parent.prefixTokenCount > std::numeric_limits<std::uint32_t>::max() -
          static_cast<std::uint32_t>(tokens.size())) {
      throw std::overflow_error("conversation prefix token count overflow");
    }
    lineage.logicalPrefixTokenCount = parent.prefixTokenCount;
    lineage.logicalPrefixDigest = parent.prefixDigest;
    for (const auto token : tokens) {
      lineage.logicalPrefixDigest = appendedPrefixDigest(lineage, token);
      ++lineage.logicalPrefixTokenCount;
    }
  }
  else {
    lineage.logicalPrefixTokenCount = static_cast<std::uint32_t>(tokens.size());
    lineage.logicalPrefixDigest = initialPrefixDigest(
      *config.stateIdentityTemplate, tokens);
  }
  lineage.positionDigest = nativeGenerationStatePositionDigest(
    config.positionPolicyDigest, lineage.logicalPrefixDigest,
    lineage.logicalPrefixTokenCount);
  return lineage;
}

GenerationEpochLineageV1
nextGenerationLineage(const NativeEpochCoordinatorConfig& config,
                      const GenerationEpochLineageV1& predecessor,
                      std::int64_t token)
{
  if (!config.stateIdentityTemplate || token < 0 ||
      predecessor.logicalPrefixTokenCount ==
        std::numeric_limits<std::uint32_t>::max()) {
    throw std::invalid_argument("generation lineage cannot advance");
  }
  auto lineage = predecessor;
  ++lineage.inferenceEpoch;
  lineage.transitionKind = GenerationEpochLineageV1::DECODE;
  ++lineage.logicalPrefixTokenCount;
  lineage.logicalPrefixDigest = appendedPrefixDigest(predecessor, token);
  lineage.positionDigest = nativeGenerationStatePositionDigest(
    config.positionPolicyDigest, lineage.logicalPrefixDigest,
    lineage.logicalPrefixTokenCount);
  lineage.producerRole.clear();
  lineage.consumerRole.clear();
  lineage.operationIndex = 0;
  return lineage;
}

GenerationEpochLineageV1
lineageForEdge(GenerationEpochLineageV1 lineage, const DependencyEdge& edge)
{
  if (edge.producerRole.empty()) {
    throw std::invalid_argument(
      "GenerationEpochLineageV1 invalid producerRole: operation=" +
      edge.operationKind + " scope=" + edge.scope +
      " producer=" + edge.producerRole + " consumer=" +
      edge.consumerRole + " operationIndex=" +
      std::to_string(edge.collectiveOperationIndex));
  }
  lineage.producerRole = edge.producerRole;
  lineage.consumerRole = edge.consumerRole;
  lineage.operationIndex = edge.collectiveOperationIndex;
  lineage.validate();
  return lineage;
}

std::optional<GenerationEpochLineageV1>
extractAndVerifyInputLineage(RoleSpec& role,
                             std::map<std::string, TensorBundle>& inputs)
{
  std::optional<GenerationEpochLineageV1> accepted;
  for (auto& edge : role.inputs) {
    // The native Qwen planner names an ordinary stage handoff PIPELINE.  It
    // carries the same authenticated generation lineage that the historical
    // Python hidden-state payload carried explicitly; excluding it makes a
    // non-ingress stage incorrectly fall back to a local input_ids lookup.
    if (edge.operationKind != "ACTIVATION" &&
        edge.operationKind != "PIPELINE" &&
        edge.operationKind != "TOKEN_FEEDBACK") {
      continue;
    }
    const auto found = inputs.find(edge.scope);
    if (found == inputs.end()) {
      throw std::runtime_error("generation dependency input was not fetched");
    }
    const auto lineage = extractGenerationEpochLineage(found->second);
    if (!lineage || lineage->requestId != role.requestId ||
        lineage->attemptEpoch != role.attemptEpoch ||
        lineage->inferenceEpoch != role.inferenceEpoch ||
        lineage->producerRole != edge.producerRole ||
        lineage->consumerRole != edge.consumerRole ||
        lineage->operationIndex != edge.collectiveOperationIndex) {
      throw std::runtime_error("GENERATION_EPOCH_LINEAGE_MISMATCH");
    }
    if (accepted && !accepted->sameGenerationState(*lineage)) {
      throw std::runtime_error("GENERATION_EPOCH_LINEAGE_CONFLICT");
    }
    accepted = *lineage;
    accepted->producerRole.clear();
    accepted->consumerRole.clear();
    accepted->operationIndex = 0;
    if (role.collectWorkerDiagnostics &&
        (!found->second.localDelivery || !found->second.transferObservation)) {
      completeStageTransferObservation(edge, found->second, "receive");
    }
    // A per-step input is checked again when its exact slot is consumed by the worker.
    // Keep that stamp until then; ordinary whole-role/model inputs must not expose it.
    if (!role.steps || role.steps->empty() || edge.consumerStepId.empty()) {
      auto modelInput = stripGenerationEpochLineage(found->second);
      // This is still the admitted input of the same edge, without the runtime stamp.
      modelInput.localDelivery = found->second.localDelivery;
      modelInput.readCredit = found->second.readCredit;
      // The wire bytes were admitted before lineage validation. The worker
      // now checks this epoch's model-facing copy against its stripped size.
      if (edge.memberOnlyDataPlane) edge.expectedBytes = modelInput.expectedBytes;
      found->second = std::move(modelInput);
    }
  }
  return accepted;
}

DecodeStateIdentityV1
decodeStateIdentityForEpoch(
  const NativeEpochCoordinatorConfig& config,
  const GenerationEpochLineageV1& lineage,
  const std::optional<DecodeStateIdentityV1>& predecessor,
  std::size_t epoch)
{
  if (!config.stateIdentityTemplate) {
    throw std::invalid_argument(
      "stateful native epoch coordinator is missing exact identity template");
  }
  auto identity = *config.stateIdentityTemplate;
  identity.roleName = config.role;
  identity.requestId = config.requestId.empty()
    ? config.sessionId : config.requestId;
  identity.attemptEpoch = config.attemptEpoch;
  if (lineage.inferenceEpoch != epoch ||
      (predecessor &&
       (predecessor->stateInferenceEpoch + 1 != epoch ||
        predecessor->prefixTokenCount + 1 != lineage.logicalPrefixTokenCount)) ||
      (!predecessor && epoch != 0)) {
    throw std::runtime_error("GENERATION_DECODE_STATE_LINEAGE_MISMATCH");
  }
  identity.prefixDigest = lineage.logicalPrefixDigest;
  identity.prefixTokenCount = lineage.logicalPrefixTokenCount;
  identity.positionDigest = lineage.positionDigest;
  identity.cacheEpoch = config.stateIdentityTemplate->cacheEpoch;
  identity.stateInferenceEpoch = epoch;
  identity.predecessorInferenceEpoch = epoch == 0
    ? std::optional<std::uint64_t>{}
    : std::optional<std::uint64_t>{epoch - 1};
  identity.validate();
  return identity;
}

struct LogitsSlice
{
  TensorElementType elementType;
  ndn::span<const std::uint8_t> payload;
  std::size_t vocabulary;
  std::size_t offset;
  std::size_t stride;
};

LogitsSlice
lastLogitsView(const std::map<std::string, TensorBundle>& outputs,
               const NativeEpochCoordinatorConfig& config,
               const std::shared_ptr<NativeWorkStatistics>& workStatistics)
{
  // A resident Provider returns a small encoded decode-state bundle alongside
  // the activation bundle.  Do not select the first encoded scope by map
  // order: the state scope sorts before ordinary response scopes and does not
  // contain logits.  The logits tensor is the stable content contract here.
  // The selected views borrow from `outputs`, which the caller keeps alive for the duration of
  // this function, so the returned view stays valid without copying the unused prefill rows.
  const auto* profile = config.automaticBinding ? &config.automaticBinding->generation() : nullptr;
  const auto name = profile ? profile->logitsOutput.substr(6) : std::string("logits");
  std::optional<NamedTensorView> logits;
  for (const auto& item : outputs) {
    // A local value is read through the same entry as an encoded one: the sampler does not care
    // which hop produced the logits, and a local producer would otherwise look like "no
    // logits" -- an empty payload misread as absent output, which C10 names explicitly.
    const bool readable = item.second.localTensors ||
      isEncodedTensorBundle(item.second.payload);
    if (!readable) continue;
    std::vector<NamedTensorView> tensors;
    try {
      tensors = decodeTensorBundleViews(item.second, workStatistics);
    }
    catch (const std::invalid_argument&) {
      // A non-bundle scope in the same result is not an error here; it simply has no logits.
      continue;
    }
    const auto found = std::find_if(tensors.begin(), tensors.end(),
      [&] (const auto& tensor) { return tensor.name == name; });
    if (found == tensors.end()) continue;
    if (logits) throw std::invalid_argument("AUTOMATIC_GENERATION_LOGITS_AMBIGUOUS");
    // Copy metadata; payload bytes stay owned by outputs throughout sampling.
    logits = *found;
    if (!profile) break;
  }
  if (!logits) throw std::runtime_error("native epoch coordinator received no logits value");
  if ((logits->elementType != TensorElementType::Float32 &&
       logits->elementType != TensorElementType::Float16 &&
       !(profile && logits->elementType == TensorElementType::BFLOAT16)) ||
      logits->shape.empty() || logits->payload.empty())
    throw std::invalid_argument("native epoch coordinator logits are invalid");
  const auto width = tensorElementByteSize(logits->elementType);
  if (!profile) {
    const auto vocabulary = static_cast<std::size_t>(logits->shape.back());
    if (vocabulary == 0 || vocabulary > logits->payload.size() / width ||
        logits->payload.size() % (vocabulary * width) != 0)
      throw std::invalid_argument("native epoch coordinator logits vocabulary is invalid");
    return {logits->elementType, logits->payload, vocabulary,
            logits->payload.size() - vocabulary * width, width};
  }
  if (logits->elementType != automaticTensorType(*config.automaticBinding, profile->logitsOutput) ||
      logits->shape.size() != 3 || logits->shape.at(profile->logitsBatchAxis) != 1 ||
      logits->shape.at(profile->logitsSequenceAxis) <= 0 ||
      logits->shape.at(profile->logitsVocabularyAxis) <= 0 ||
      static_cast<std::uint64_t>(logits->shape.at(profile->logitsVocabularyAxis)) !=
        profile->vocabularySize)
    throw std::invalid_argument("AUTOMATIC_GENERATION_LOGITS_SHAPE");
  validateNamedTensorView(*logits);
  std::array<std::size_t, 3> strides{};
  std::size_t denseBytes = width;
  for (std::size_t axis = 3; axis-- > 0;) {
    const auto extent = static_cast<std::uint64_t>(logits->shape[axis]);
    if (extent == 0 || extent > logits->payload.size() / denseBytes)
      throw std::invalid_argument("AUTOMATIC_GENERATION_LOGITS_SHAPE");
    strides[axis] = denseBytes;
    denseBytes *= static_cast<std::size_t>(extent);
  }
  if (denseBytes != logits->payload.size())
    throw std::invalid_argument("AUTOMATIC_GENERATION_LOGITS_SHAPE");
  const auto vocabulary = static_cast<std::size_t>(profile->vocabularySize);
  const auto offset = static_cast<std::size_t>(
    logits->shape.at(profile->logitsSequenceAxis) - 1) * strides[profile->logitsSequenceAxis];
  const auto stride = strides[profile->logitsVocabularyAxis];
  if (offset > logits->payload.size() - width ||
      vocabulary - 1 > (logits->payload.size() - width - offset) / stride)
    throw std::invalid_argument("AUTOMATIC_GENERATION_LOGITS_SHAPE");
  return {logits->elementType, logits->payload, vocabulary, offset, stride};
}

float
readLogit(const LogitsSlice& logits, std::size_t index)
{
  if (index >= logits.vocabulary) throw std::out_of_range("logits slice index");
  const auto* bytes = logits.payload.data() + logits.offset + index * logits.stride;
  float value;
  if (logits.elementType == TensorElementType::Float32) {
    std::memcpy(&value, bytes, sizeof(value));
  }
  else if (logits.elementType == TensorElementType::BFLOAT16) {
    std::uint16_t raw;
    std::memcpy(&raw, bytes, sizeof(raw));
    const auto bits = static_cast<std::uint32_t>(raw) << 16;
    std::memcpy(&value, &bits, sizeof(value));
  }
  else if (logits.elementType == TensorElementType::Float16) {
    std::uint16_t bits;
    std::memcpy(&bits, bytes, sizeof(bits));
    const auto exponent = (bits >> 10) & 0x1f;
    const auto fraction = bits & 0x3ff;
    if (exponent == 0x1f)
      throw std::invalid_argument("native epoch coordinator logits are non-finite");
    const float magnitude = exponent == 0
      ? std::ldexp(static_cast<float>(fraction), -24)
      : std::ldexp(static_cast<float>(1024 + fraction), static_cast<int>(exponent) - 25);
    value = (bits & 0x8000) ? -magnitude : magnitude;
  }
  else {
    throw std::invalid_argument("native epoch coordinator logits are invalid");
  }
  if (!std::isfinite(value))
    throw std::invalid_argument("native epoch coordinator logits are non-finite");
  return value;
}

std::uint64_t
splitmix64(std::uint64_t value)
{
  value += 0x9e3779b97f4a7c15ULL;
  value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
  value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;
  return value ^ (value >> 31);
}

double
deterministicUnit(std::uint64_t seed, std::uint64_t step)
{
  const auto bits = splitmix64(seed + step);
  return static_cast<double>(bits >> 11) /
         static_cast<double>(1ULL << 53);
}

std::int64_t
sampleToken(const std::map<std::string, TensorBundle>& outputs,
            const NativeEpochCoordinatorConfig& config,
            const std::vector<std::int64_t>& generated,
            std::size_t step)
{
  const auto inputLogits = lastLogitsView(outputs, config, config.workStatistics);
  const auto vocabulary = inputLogits.vocabulary;
  if (config.samplingTopK == 0 || config.samplingTopK > vocabulary ||
      !std::isfinite(config.samplingTopP) || config.samplingTopP <= 0.0 || config.samplingTopP > 1.0 ||
      !std::isfinite(config.samplingRepetitionPenalty) || config.samplingRepetitionPenalty < 0.1 ||
      config.samplingRepetitionPenalty > 2.0 || !std::isfinite(config.samplingTemperature) ||
      (config.samplingMode == "Greedy" ? config.samplingTemperature != 0.0 :
        config.samplingMode != "SeededTopKTopP" || config.samplingTemperature <= 0.0 ||
        config.samplingTemperature > 5.0)) {
    throw std::invalid_argument("invalid native sampling contract");
  }
  if (config.samplingMode == "Greedy" && config.samplingRepetitionPenalty == 1.0) {
    std::size_t best = 0;
    auto maximum = readLogit(inputLogits, 0);
    for (std::size_t index = 1; index < vocabulary; ++index) {
      const auto value = readLogit(inputLogits, index);
      // Keep first-index ties and check every value, including after a winner.
      if (value > maximum) {
        maximum = value;
        best = index;
      }
    }
    return static_cast<std::int64_t>(best);
  }
  // Preserve the exact transported float32 values, then apply the reference
  // sampler's double-precision arithmetic without rounding penalties to float.
  std::vector<double> logits(vocabulary);
  for (std::size_t index = 0; index < vocabulary; ++index) {
    logits[index] = readLogit(inputLogits, index);
  }
  std::set<std::int64_t> penalized;
  for (const auto token : generated) {
    if (token < 0 || static_cast<std::size_t>(token) >= logits.size()) {
      continue;
    }
    if (!penalized.insert(token).second) {
      continue;
    }
    if (config.samplingRepetitionPenalty != 1.0) {
      auto& value = logits[static_cast<std::size_t>(token)];
      value = value >= 0.0
        ? value / config.samplingRepetitionPenalty
        : value * config.samplingRepetitionPenalty;
    }
  }
  if (config.samplingMode == "Greedy") {
    return static_cast<std::int64_t>(std::distance(
      logits.begin(), std::max_element(logits.begin(), logits.end())));
  }
  const auto count = config.samplingTopK;
  std::vector<std::size_t> candidates(logits.size());
  std::iota(candidates.begin(), candidates.end(), 0);
  std::stable_sort(candidates.begin(), candidates.end(), [&logits] (auto left, auto right) {
    return logits[left] > logits[right];
  });
  candidates.resize(count);
  double maximum = -std::numeric_limits<double>::infinity();
  for (const auto index : candidates) {
    maximum = std::max(maximum,
      static_cast<double>(logits[index]) / config.samplingTemperature);
  }
  std::vector<double> weights;
  weights.reserve(candidates.size());
  double total = 0.0;
  for (const auto index : candidates) {
    const auto weight = std::exp(
      static_cast<double>(logits[index]) / config.samplingTemperature - maximum);
    if (!std::isfinite(weight)) {
      throw std::invalid_argument("native sampling distribution is non-finite");
    }
    weights.push_back(weight);
    total += weight;
  }
  if (!std::isfinite(total) || total <= 0.0) {
    throw std::invalid_argument("native sampling distribution is empty");
  }
  std::size_t retained = candidates.size();
  double cumulative = 0.0;
  for (std::size_t index = 0; index < weights.size(); ++index) {
    cumulative += weights[index] / total;
    if (cumulative >= config.samplingTopP) {
      retained = index + 1;
      break;
    }
  }
  double retainedTotal = 0.0;
  for (std::size_t index = 0; index < retained; ++index) {
    retainedTotal += weights[index];
  }
  if (!std::isfinite(retainedTotal) || retainedTotal <= 0.0) {
    throw std::invalid_argument("native sampling retained distribution is empty");
  }
  const auto draw = deterministicUnit(config.samplingSeed, step) * retainedTotal;
  double prefix = 0.0;
  for (std::size_t index = 0; index < retained; ++index) {
    prefix += weights[index];
    if (draw < prefix || index + 1 == retained) {
      return static_cast<std::int64_t>(candidates[index]);
    }
  }
  throw std::logic_error("native sampler failed to select a token");
}

std::int64_t
sampleLocalGreedyToken(const ProviderRoleResult& roleResult,
                       const RoleSpec& executable,
                       const NativeEpochCoordinatorConfig& config)
{
  // Consume a token only from the runner that actually produced this result.
  if (!roleResult.runner)
    throw std::runtime_error("LOCAL_GREEDY_RUNNER_REQUIRED");
  if (roleResult.exactForwardCacheHit)
    throw std::runtime_error("LOCAL_GREEDY_CACHE_HIT_UNSUPPORTED");
  if (!executable.generationLineage)
    throw std::runtime_error("LOCAL_GREEDY_LINEAGE_REQUIRED");
  const auto token = roleResult.runner->localGreedyToken(
    config.sessionId, *executable.generationLineage);
  if (!token)
    throw std::runtime_error("LOCAL_GREEDY_TOKEN_MISSING");
  if (*token < 0 ||
      static_cast<std::uint64_t>(*token) >= config.localGreedyVocabulary) {
    throw std::runtime_error("LOCAL_GREEDY_TOKEN_INVALID");
  }
  return *token;
}

std::string
jsonEscape(const std::string& value)
{
  std::ostringstream output;
  output << '"';
  for (const auto ch : value) {
    switch (ch) {
      case '"': output << "\\\""; break;
      case '\\': output << "\\\\"; break;
      case '\n': output << "\\n"; break;
      case '\r': output << "\\r"; break;
      case '\t': output << "\\t"; break;
      default: output << ch; break;
    }
  }
  output << '"';
  return output.str();
}

bool
hasStopSuffix(const std::string& text,
              const std::vector<std::string>& stopStrings)
{
  return std::any_of(stopStrings.begin(), stopStrings.end(), [&text] (const auto& stop) {
    return !stop.empty() && text.size() >= stop.size() &&
           text.compare(text.size() - stop.size(), stop.size(), stop) == 0;
  });
}

std::string
makeTokenEvent(std::int64_t token,
               std::size_t epoch,
               const std::vector<std::int64_t>& generated,
               const std::string& finishHint,
               const std::string& samplingDigest,
               const std::string& textDelta)
{
  std::ostringstream prefix;
  for (std::size_t i = 0; i < generated.size(); ++i) {
    if (i != 0) prefix << ',';
    prefix << generated[i];
  }
  std::ostringstream event;
  event << "{\"schema\":\"GenerationTokenEventV1\","
        << "\"tokenId\":" << token
        << ",\"tokenEpoch\":" << epoch
        << ",\"cumulativeTokenCount\":" << epoch
        << ",\"textDelta\":" << jsonEscape(textDelta) << ","
        << "\"finishHint\":" << jsonEscape(finishHint) << ","
        << "\"samplingDigest\":" << jsonEscape(samplingDigest) << ","
        << "\"acceptedPrefixDigest\":" << jsonEscape(digestText(prefix.str()))
        << "}";
  return event.str();
}

std::vector<std::uint8_t>
makeFinalPayload(const std::vector<std::int64_t>& generated,
                 const std::string& finishHint,
                 const std::string& textValue,
                 const NativeEpochCoordinatorConfig& config)
{
  const auto finishReason = finishHint == "EOS" ? "eos" :
    finishHint == "STOP_SEQUENCE" ? "stop_sequence" :
    finishHint == "MAX_TOKENS" ? "max_tokens" : "failed";
  std::ostringstream text;
  text << "{\"schema\":\"NDNSF-DI-FINAL-V1\",\"finishHint\":"
       << jsonEscape(finishHint) << ",\"finishReason\":"
       << jsonEscape(finishReason) << ",\"text\":" << jsonEscape(textValue)
       << ",\"tokenIds\":[";
  for (std::size_t i = 0; i < generated.size(); ++i) {
    if (i != 0) text << ',';
    text << generated[i];
  }
  text << ']';
  if (config.finalOnly) {
    text << ",\"requestId\":" << jsonEscape(config.requestId)
         << ",\"generationId\":" << jsonEscape(config.stateIdentityTemplate->generationId)
         << ",\"generatedTokens\":" << generated.size();
  }
  text << '}';
  const auto value = text.str();
  return std::vector<std::uint8_t>(value.begin(), value.end());
}

} // namespace

std::string
nativeGenerationStatePositionDigest(const std::string& positionPolicyDigest,
                                    const std::string& prefixDigest,
                                    std::uint32_t prefixTokenCount)
{
  std::ostringstream value;
  value << "NDNSF-DI-POSITION-V1\n" << positionPolicyDigest << "\n"
        << prefixDigest << "\n" << prefixTokenCount;
  return digestText(value.str());
}

std::string nativeGenerationStatePrefixDigest(const std::vector<std::int64_t>& tokens,
  std::size_t initialPromptTokenCount, const std::string& tokenizerDigest)
{
  if (initialPromptTokenCount > tokens.size() || tokens.size() > std::numeric_limits<std::uint32_t>::max() ||
      tokenizerDigest.size() != 71 || tokenizerDigest.compare(0, 7, "sha256:") != 0 ||
      tokenizerDigest.find_first_not_of("0123456789abcdef", 7) != std::string::npos ||
      std::any_of(tokens.begin(), tokens.end(), [](auto id) { return id < 0; }))
    throw std::invalid_argument("native generation transcript commitment input invalid");
  DecodeStateIdentityV1 identity;
  identity.tokenizerDigest = tokenizerDigest;
  GenerationEpochLineageV1 lineage;
  lineage.logicalPrefixTokenCount = static_cast<std::uint32_t>(initialPromptTokenCount);
  lineage.logicalPrefixDigest = initialPrefixDigest(identity,
    std::vector<std::int64_t>(tokens.begin(), tokens.begin() + initialPromptTokenCount));
  for (auto position = initialPromptTokenCount; position < tokens.size(); ++position) {
    lineage.logicalPrefixDigest = appendedPrefixDigest(lineage, tokens[position]);
    ++lineage.logicalPrefixTokenCount;
  }
  return lineage.logicalPrefixDigest;
}

bool
nativeRoleHasOnlyInternalFeedbackOutputs(const RoleSpec& role)
{
  return !role.outputs.empty() && std::all_of(
    role.outputs.begin(), role.outputs.end(), [] (const auto& edge) {
      return edge.operationKind == "TOKEN_FEEDBACK";
    });
}

class NativeEpochCoordinator::Impl
{
public:
  explicit Impl(NativeEpochCoordinatorConfig value)
    : config(std::move(value))
  {
    if (!config.io || config.sessionId.empty() || config.localProvider.empty() ||
        config.role.empty() || config.maxEpochs == 0 || config.streamEpoch == 0 ||
        config.lineagePlanDigest.empty() || config.positionPolicyDigest.empty() ||
        !config.stateIdentityTemplate) {
      throw std::invalid_argument("native epoch coordinator configuration is incomplete");
    }
    if ((!config.stopStrings.empty() || config.requireTextOutput) &&
        !config.textDecoder) {
      throw std::invalid_argument("NATIVE_TEXT_DECODER_REQUIRED");
    }
    if (config.textDecoder && !config.stableTextDecoder) {
      throw std::invalid_argument("NATIVE_STABLE_TEXT_DECODER_REQUIRED");
    }
    if (config.attemptEpoch < 1 || config.attemptEpoch > 2 ||
        (config.attemptEpoch == 1 && !config.committedPrefixTokenIds.empty()) ||
        config.committedPrefixTokenIds.size() >= config.maxEpochs ||
        std::any_of(config.committedPrefixTokenIds.begin(),
                    config.committedPrefixTokenIds.end(),
                    [&] (std::int64_t token) {
                      return token < 0 || config.eosTokenIds.count(token) != 0;
                    })) {
      throw std::invalid_argument(
        "native epoch coordinator recovery prefix is invalid");
    }
    if (config.conversationStateBinding) {
      config.conversationStateBinding->validate();
      if (config.conversationStateLookupNowMs == 0 ||
          config.stateInputNames.empty() ||
          config.conversationStateBinding->identity.roleName != config.role ||
          !config.stateIdentityTemplate ||
          !nativeConversationStateAllowsContinuation(
            *config.conversationStateBinding, *config.stateIdentityTemplate)) {
        throw std::invalid_argument(
          "native conversation continuation requires a fresh stateful request");
      }
    }
    if (config.firstEpochConversationUse &&
        (!config.conversationStateBinding || config.prepareRunner)) {
      throw std::invalid_argument("READY use requires a resolved conversation without preparation");
    }
    if (config.maxCheckpointFinalizeTokens == 0 ||
        config.maxCheckpointFinalizeTokens > 32) {
      throw std::invalid_argument(
        "native checkpoint finalization bound is out of range");
    }
    if (config.terminalRole) {
      terminalRole = *config.terminalRole;
    }
    else {
      terminalRole = feedbackScopeFor(
        roleSpecForEpoch(config, 0)).has_value();
    }
    if (config.finalOnly && (!config.stateIdentityTemplate || config.requestId.empty() ||
        config.stateIdentityTemplate->generationId.empty() || config.eventSink))
      throw std::invalid_argument("final generation requires a sealed identity and no event sink");
    if (!terminalRole && config.eventSink) {
      throw std::invalid_argument("only the terminal role may publish token events");
    }
    if (config.localGreedyVocabulary != 0) {
      // Reject an unsupported compact-sampling request before any computation.
      if (!terminalRole) {
        throw std::invalid_argument(
          "local greedy token requires terminal role ownership");
      }
      if (config.samplingMode != "Greedy" ||
          config.samplingTemperature != 0.0 ||
          config.samplingRepetitionPenalty != 1.0 ||
          config.samplingTopK == 0 ||
          config.samplingTopK > config.localGreedyVocabulary ||
          !std::isfinite(config.samplingTopP) ||
          config.samplingTopP <= 0.0 || config.samplingTopP > 1.0) {
        throw std::invalid_argument(
          "invalid local greedy sampling contract");
      }
    }
    stateRelease.emplace(config.runtime, config.sessionId, config.role);
    generated.reserve(config.maxEpochs);
    sharedPreparation = config.prepareRunner && !config.conversationStateBinding;
    if (sharedPreparation) {
      // Selection/grant/runtime validation is complete before this point. Queue
      // exactly one preparation on the bounded Provider worker while epoch-zero
      // dependency fetches wait. Every epoch consumes the same shared future;
      // no second assembly or session is created by callback copies.
      throwIfStopped(config);
      const auto preparationGuard =
        [&cancelled = preparation.cancelled, stopCheck = config.stopCheck,
         executionGuard = config.executionGuard] {
          if (cancelled.load(std::memory_order_acquire)) {
            throw std::runtime_error("ATTEMPT_CANCELLED");
          }
          throwIfStopped(stopCheck, executionGuard);
        };
      auto ready = std::make_shared<detail::WorkReadyNotification>();
      auto preparedRunner = std::make_shared<std::shared_future<NativePreparedRunner>>();
      ProviderRoleWorker::NativeRunnerPreparation readResult = [preparedRunner] {
        return preparedRunner->get();
      };
      preparation.ready = ready;
      preparation.result = config.runtime.prepareRunnerAsync(
        std::move(config.prepareRunner), preparationGuard,
        [ready = std::move(ready)] { ready->complete(); }).share();
      *preparedRunner = preparation.result;
      config.prepareRunner = std::move(readResult);
    }
  }

  ~Impl()
  {
    if (!roleFuture.valid()) return;
    cancelWork();
    auto* io = dynamic_cast<PromptCancellableDependencyIo*>(config.io.get());
    // An outstanding slot still borrows the runtime and its IO. The owner
    // must destroy an active operation where it is safe to drain that role.
    roleFuture.wait();
    if (io) io->drainPendingPrefetches();
  }

  bool
  advance(const NativeEpochCoordinator::ReadyFactory& makeReady, bool suspendForInputs)
  {
    if (deferredFailure) {
      if (preparation.result.wait_for(std::chrono::seconds::zero()) != std::future_status::ready) {
        return false;
      }
      std::rethrow_exception(deferredFailure);
    }
    if (roleFuture.valid()) {
      if (roleFuture.wait_for(std::chrono::seconds::zero()) != std::future_status::ready) {
        return false;
      }
      NativeWorkScope control(config.workStatistics, "epoch-control", NativeWorkKind::UNCLASSIFIED,
                              epoch);
      completeEpoch(roleFuture.get());
      ++epoch;
    }
    if (!finished) {
      // Upstream roles have one bounded drain iteration after the last token.
      if (epoch > config.maxEpochs) {
        throw std::runtime_error("native epoch coordinator exhausted without terminal response");
      }
      NativeWorkScope control(config.workStatistics, "epoch-control", NativeWorkKind::UNCLASSIFIED,
                              epoch);
      submitEpoch(makeReady, suspendForInputs);
    }
    return finished;
  }

  bool
  deferFailureUntilPreparationSettles(const NativeEpochCoordinator::ReadyFactory& makeReady,
                                      std::exception_ptr failure)
  {
    if (!makeReady || !preparation.result.valid() ||
        preparation.result.wait_for(std::chrono::seconds::zero()) == std::future_status::ready ||
        (nextInputPrefetch && nextInputPrefetch->awaitingInput)) {
      return false;
    }
    cancelWork();
    deferredFailure = std::move(failure);
    if (!awaitingPreparation) {
      subscribeToPreparation(makeReady());
    }
    return true;
  }

  bool
  retireOwnedWork(std::function<void()> onSettled)
  {
    cancelWork();
    // The owned async entry only submits a role after preparation settles.
    if (roleFuture.valid() &&
        roleFuture.wait_for(std::chrono::seconds::zero()) != std::future_status::ready) {
      if (auto ready = roleReady.lock()) {
        ready->retire(std::move(onSettled));
        return true;
      }
    }
    if (preparation.result.valid() &&
        preparation.result.wait_for(std::chrono::seconds::zero()) != std::future_status::ready) {
      if (auto ready = preparation.ready.lock()) {
        ready->retire(std::move(onSettled));
        return true;
      }
    }
    return false;
  }

  void
  waitForRole()
  {
    NativeWorkScope roleWait(inFlight->role.workStatistics, "role-runtime-worker-wait",
                             NativeWorkKind::WAIT);
    roleFuture.wait();
  }

  bool isFinished() const noexcept { return finished; }

  NativeEpochCoordinatorResult result;

private:
  struct SharedPreparation
  {
    std::atomic_bool cancelled{false};
    std::shared_future<NativePreparedRunner> result;
    std::weak_ptr<detail::WorkReadyNotification> ready;

    ~SharedPreparation()
    {
      if (!result.valid()) return;
      cancelled.store(true, std::memory_order_release);
      // Preparation can still borrow the Core invocation after an input fails.
      result.wait();
    }
  };

  void
  cancelWork() noexcept
  {
    cancellationRequested.store(true, std::memory_order_release);
    preparation.cancelled.store(true, std::memory_order_release);
    if (auto* io = dynamic_cast<PromptCancellableDependencyIo*>(config.io.get())) {
      io->cancelPendingPrefetches();
    }
  }

  void
  subscribeToPreparation(std::function<void()> resume)
  {
    if (auto ready = preparation.ready.lock()) ready->subscribe(std::move(resume));
    else resume();
  }

  struct PreparedEpoch
  {
    RoleSpec role;
    GenerationEpochLineageV1 lineage;
    NativeEpochCoordinatorResult::CacheObservation cache;
    bool checkpointFinalization;
  };

  void
  submitEpoch(const NativeEpochCoordinator::ReadyFactory& makeReady, bool suspendForInputs)
  {
    throwIfStopped(config);
    if (!awaitingPreparation && (!nextInputPrefetch || !nextInputPrefetch->awaitingInput)) {
      traceEpoch("epoch_start", config.role, epoch);
    }
    if (epoch == 0 && suspendForInputs && makeReady && !nextInputPrefetch) {
      // Keep the first role and its admitted inputs while preparation or a read settles.
      nextInputPrefetch.emplace(config.io, executableRoleForEpoch(config, epoch),
                                config.initialInputs);
      auto& pending = *nextInputPrefetch;
      const bool canPrefetch = std::all_of(pending.role.inputs.begin(), pending.role.inputs.end(),
        [&pending] (const auto& edge) {
          return pending.inputs.count(edge.scope) != 0 || workerFetchesPerStep(pending.role, edge) ||
            (pending.cancellation && pending.cancellation->supportsPromptPrefetchCancellation(edge));
        });
      if (canPrefetch) {
        beginInputPrefetch(config, pending);
      }
      else {
        pending.inputs = fetchInputs(config, pending.role, std::move(pending.inputs));
      }
    }
    RoleSpec executable;
    std::map<std::string, TensorBundle> inputs;
    if (nextInputPrefetch) {
      if (!completeInputPrefetch(config, *nextInputPrefetch,
                                 suspendForInputs ? &makeReady : nullptr)) {
        return;
      }
      if (epoch == 0 && sharedPreparation && suspendForInputs && makeReady &&
          preparation.result.wait_for(std::chrono::seconds::zero()) == std::future_status::timeout) {
        if (!awaitingPreparation) {
          auto resume = makeReady();
          awaitingPreparation = true;
          if (config.workStatistics) {
            config.workStatistics->addCount("epoch-preparation-suspensions", 1);
          }
          subscribeToPreparation(std::move(resume));
        }
        return;
      }
      awaitingPreparation = false;
      executable = std::move(nextInputPrefetch->role);
      inputs = std::move(nextInputPrefetch->inputs);
      nextInputPrefetch.reset();
    }
    else {
      // The first prefill has no predecessor token.  The signed plan still
      // declares the feedback edge for decode epochs, but epoch zero removes it
      // from this role projection before the worker validates its inputs.
      executable = executableRoleForEpoch(config, epoch);
      if (epoch == 0) {
        inputs.insert(config.initialInputs.begin(), config.initialInputs.end());
      }
      inputs = fetchInputs(config, executable, std::move(inputs));
    }
    throwIfStopped(config);
    // Terminal control markers normally describe only the bounded in-band
    // drain. Conversation-enabled turns carry the final token lineage as well;
    // those roles perform one state-only finalization pass before forwarding
    // the marker. A marker without lineage remains the ordinary no-ORT drain.
    bool checkpointFinalization = false;
    std::optional<GenerationEpochLineageV1> terminalLineage;
    for (const auto& edge : executable.inputs) {
      if (edge.operationKind != "ACTIVATION" && edge.operationKind != "PIPELINE") {
        continue;
      }
      const auto found = inputs.find(edge.scope);
      if (found != inputs.end()) {
        const auto lineage = extractGenerationEpochLineage(found->second);
        const bool finalize = lineage && lineage->transitionKind ==
          GenerationEpochLineageV1::CHECKPOINT_FINALIZE;
        if (!finalize && !isTerminalActivation(found->second)) continue;
        terminalLineage = lineage;
        checkpointFinalization = finalize;
        if (!config.checkpointFinalize || !checkpointFinalization) {
          publishTerminalActivation(config, executable);
          result.stoppedByUpstream = true;
          result.finalExecutionEvidence = std::move(lastRoleExecutionEvidence);
          finished = true;
          return;
        }
      }
    }
    if (!executable.inputs.empty()) {
      for (const auto& edge : executable.inputs) {
        if (edge.operationKind == "TOKEN_FEEDBACK") {
          const auto found = inputs.find(edge.scope);
          if (found == inputs.end()) {
            throw std::runtime_error("TOKEN_FEEDBACK input was not fetched");
          }
          if (isTerminalFeedback(found->second, config.workStatistics)) {
            terminalLineage = extractGenerationEpochLineage(found->second);
            checkpointFinalization = terminalLineage.has_value() &&
              terminalLineage->transitionKind ==
                GenerationEpochLineageV1::CHECKPOINT_FINALIZE;
            if (!config.checkpointFinalize || !checkpointFinalization) {
              publishTerminalActivation(config, executable);
              result.stoppedByUpstream = true;
              result.finalExecutionEvidence = std::move(lastRoleExecutionEvidence);
              finished = true;
          return;
            }
          }
        }
      }
    }

    if (epoch == 0 && sharedPreparation) {
      const auto prepared = config.prepareRunner();
      if (!prepared.runner)
        throw std::runtime_error("Provider runner preparation returned no NativeModelRunner");
      if (prepared.automaticBinding) {
        if (config.automaticBinding && config.automaticBinding != prepared.automaticBinding)
          throw std::invalid_argument("AUTOMATIC_REQUEST_BINDING_OWNER_MISMATCH");
        config.automaticBinding = prepared.automaticBinding;
      }
      if (config.automaticBinding) {
        if (executable.automaticBinding && executable.automaticBinding != config.automaticBinding)
          throw std::invalid_argument("AUTOMATIC_REQUEST_BINDING_OWNER_MISMATCH");
        executable.automaticBinding = config.automaticBinding;
      }
    }
    if (executable.automaticBinding && !config.automaticBinding)
      config.automaticBinding = executable.automaticBinding;
    if (epoch == 0) validateAutomaticGenerationConfig(config);

    auto epochLineage = extractAndVerifyInputLineage(executable, inputs);
    if (!epochLineage) {
      if (epoch != 0) {
        throw std::runtime_error("GENERATION_EPOCH_LINEAGE_MISSING");
      }
      epochLineage = initialGenerationLineage(config, inputs);
    }
    if (!config.stateIdentityTemplate ||
        epochLineage->requestId != executable.requestId ||
        epochLineage->attemptEpoch != executable.attemptEpoch ||
        epochLineage->streamEpoch != config.streamEpoch ||
        epochLineage->planDigest != config.lineagePlanDigest ||
        epochLineage->generationId != config.stateIdentityTemplate->generationId ||
        epochLineage->inferenceEpoch != epoch) {
      throw std::runtime_error("GENERATION_EPOCH_LINEAGE_AUTHORITY_MISMATCH");
    }
    executable.generationLineage = *epochLineage;
    NativeEpochCoordinatorResult::CacheObservation cacheObservation;
    cacheObservation.inferenceEpoch = epoch;
    cacheObservation.actualNewInputExtent = actualNewInputExtent(
      inputs, config.stateInputNames, config.tokenInputName, config.workStatistics);
    cacheObservation.representedPrefixTokenCount =
      epochLineage->logicalPrefixTokenCount;
    // A conversation continuation starts request-local epoch zero from an
    // already promoted parent state.  Count that exact parent prefix as
    // avoided work; it is distinct from `decodeStateHit`, which describes a
    // predecessor produced by an earlier epoch of this Request.
    cacheObservation.prefixWorkAvoided = committedStateIdentity
      ? committedStateIdentity->prefixTokenCount
      : (epoch == 0 && config.conversationStateBinding
           ? config.conversationStateBinding->identity.prefixTokenCount
           : 0);
    cacheObservation.decodeStateHit = committedStateIdentity.has_value();
    cacheObservation.conversationStateHit =
      epoch == 0 && config.conversationStateBinding.has_value();
    if (!config.stateInputNames.empty()) {
      executable.predecessorDecodeStateIdentity = committedStateIdentity;
      executable.candidateDecodeStateIdentity = decodeStateIdentityForEpoch(
        config, *epochLineage, committedStateIdentity, epoch);
      if (epoch > 0 && !committedStateIdentity) {
        throw std::runtime_error("PROVIDER_DECODE_STATE_MISSING");
      }
    }
    traceEpoch("inputs_ready", config.role, epoch);

    // The terminal role's feedback is an internal Data edge.  The worker
    // publishes ordinary activation outputs, while the coordinator creates
    // the token feedback bundle from logits after run() returns.
    executable.outputs.erase(
      std::remove_if(executable.outputs.begin(), executable.outputs.end(),
                     [] (const auto& edge) {
                       return edge.operationKind == "TOKEN_FEEDBACK";
                     }),
      executable.outputs.end());
    if (checkpointFinalization) {
      if (!terminalLineage ||
          terminalLineage->transitionKind !=
            GenerationEpochLineageV1::CHECKPOINT_FINALIZE ||
          terminalLineage->inferenceEpoch != epoch ||
          epoch > config.maxCheckpointFinalizeTokens + config.maxEpochs) {
        throw std::runtime_error(
          "CHECKPOINT_FINALIZE lineage exceeds the sealed bound");
      }
      // Keep the real activation outputs needed to advance the next role's
      // state. The worker stages these finalized bundles without publishing;
      // the coordinator publishes only after the local state commit below.
    }
    throwIfStopped(config);
    const auto stopGuard =
      [&cancelled = cancellationRequested, stopCheck = config.stopCheck,
       executionGuard = config.executionGuard] {
        if (cancelled.load(std::memory_order_acquire)) {
          throw std::runtime_error("ATTEMPT_CANCELLED");
        }
        throwIfStopped(stopCheck, executionGuard);
      };
    traceEpoch("role_submit_begin", config.role, epoch);
    auto prepareRunner = config.prepareRunner;
    std::optional<ConversationStateUseLeaseV1> use;
    if (epoch == 0 && config.firstEpochConversationUse) {
      use = std::move(config.firstEpochConversationUse);
      config.firstEpochConversationUse.reset();
      prepareRunner = {};
    }
    inFlight.emplace(PreparedEpoch{std::move(executable), std::move(*epochLineage),
                                  cacheObservation, checkpointFinalization});
    std::function<void()> onRoleReady;
    if (makeReady) {
      auto ready = std::make_shared<detail::WorkReadyNotification>();
      ready->subscribe(makeReady());
      roleReady = ready;
      onRoleReady = [ready = std::move(ready)] { ready->complete(); };
    }
    roleFuture = config.runtime.submitRole(
      config.sessionId, inFlight->role, config.io, std::move(prepareRunner),
      std::move(inputs), {}, stopGuard, std::move(use), std::move(onRoleReady));
  }

  void
  completeEpoch(ProviderRoleResult roleResult)
  {
    auto current = std::move(*inFlight);
    inFlight.reset();
    auto& executable = current.role;
    const auto& epochLineage = current.lineage;
    const auto checkpointFinalization = current.checkpointFinalization;
    auto& cacheObservation = current.cache;
    traceEpoch("role_done", config.role, epoch);
    if (roleResult.executionEvidence && roleResult.executionEvidence->executionCompleted)
      lastRoleExecutionEvidence = roleResult.executionEvidence;
    try {
      throwIfStopped(config);
      if (config.resultObserver && !checkpointFinalization) {
        config.resultObserver(executable, roleResult);
      }
      throwIfStopped(config);
      const auto recordRuntimeMetrics = [&] {
        if (!roleResult.runtimeMetrics) return;
        result.runtimeMetrics.push_back(
          NativeEpochCoordinatorResult::RuntimeMetricsObservation{
            executable.role, epoch, *roleResult.runtimeMetrics,
            roleResult.stepBackendTimings, roleResult.outputTimings});
      };
      // In the checkpoint pass the coordinator publishes deferred outputs after commit.
      if (!checkpointFinalization) {
        recordRuntimeMetrics();
      }
      if (roleResult.additionalPrefillInputExtent >
          std::numeric_limits<std::size_t>::max() - cacheObservation.actualNewInputExtent)
        throw std::overflow_error("native epoch cache observation extent overflow");
      cacheObservation.actualNewInputExtent += roleResult.additionalPrefillInputExtent;
      result.cacheObservations.push_back(cacheObservation);
      ++result.epochsExecuted;

      // The terminal role also owns a Provider state receipt.  Its ordinary
      // final-token epoch computes logits from the preceding state, so the
      // state output still represents the prefix before that final token.
      // Conversation turns publish a CHECKPOINT_FINALIZE feedback marker and
      // consume it in one bounded state-only pass, exactly as upstream roles
      // do, before exposing the finalized identity to the requester.
      if (terminalRole && checkpointFinalization) {
        throwIfStopped(config);
        commitEpochDecodeState(config, executable);
        if (executable.candidateDecodeStateIdentity) {
          committedStateIdentity = executable.candidateDecodeStateIdentity;
          result.finalizedRole = executable;
          stateRelease->retain();
        }
        for (const auto& edge : executable.outputs) {
          throwIfStopped(config);
          const auto output = roleResult.outputsByScope.find(edge.scope);
          if (output == roleResult.outputsByScope.end()) {
            throw std::runtime_error("CHECKPOINT_FINALIZE activation output is missing");
          }
          if (roleResult.earlyPublishedScopes.count(edge.scope) != 0) {
            // The worker sent this partial from its step, so publishing again would put the same
            // name and content on the transport twice -- an idempotent replay at best and an
            // immutable conflict if the bytes moved. The finalize pass publishes only what the
            // worker deferred.
            continue;
          }
          const auto publicationStarted = std::chrono::steady_clock::now();
          config.io->publishOutput(config.sessionId, edge, output->second);
          const auto publicationFinished = std::chrono::steady_clock::now();
          for (auto& timing : roleResult.outputTimings) {
            if (timing.scope == edge.scope && timing.publishDeferred) {
              timing.publishStartedAt = publicationStarted;
              timing.publishDoneAt = publicationFinished;
              timing.publishDeferred = false;
              timing.transferObservation = output->second.transferObservation;
              observeCoordinatorTransfer(config, executable, output->second,
                NativeTransferPoint::OUTPUT_PUBLICATION, transferTimeNs(publicationStarted),
                transferTimeNs(publicationFinished), transferTimeNs(timing.outputReadyAt));
              if (timing.transferObservation) {
                roleResult.transferBudget.add(*timing.transferObservation);
              }
            }
          }
        }
        if (config.resultObserver) {
          config.resultObserver(executable, roleResult);
        }
        recordRuntimeMetrics();
        result.finalExecutionEvidence = std::move(roleResult.executionEvidence);
        finished = true;
        return;
      }

      if (!terminalRole) {
        throwIfStopped(config);
        if (epoch < config.maxEpochs && !checkpointFinalization) {
          // The role has published its output. Start the next exact reads during
          // state bookkeeping. A finalization pass has no next token to prefetch.
          nextInputPrefetch.emplace(
            config.io, executableRoleForEpoch(config, epoch + 1),
            std::map<std::string, TensorBundle>{});
          beginInputPrefetch(config, *nextInputPrefetch);
          startRemainingInputPrefetch(config, *nextInputPrefetch, false);
        }
        commitEpochDecodeState(config, executable);
        if (executable.candidateDecodeStateIdentity) {
          committedStateIdentity = executable.candidateDecodeStateIdentity;
          result.finalizedRole = executable;
        }
        if (checkpointFinalization) {
          for (const auto& edge : executable.outputs) {
            throwIfStopped(config);
            const auto output = roleResult.outputsByScope.find(edge.scope);
            if (output == roleResult.outputsByScope.end())
              throw std::runtime_error("CHECKPOINT_FINALIZE activation output is missing");
            if (roleResult.earlyPublishedScopes.count(edge.scope) != 0) continue;
            const auto publicationStarted = std::chrono::steady_clock::now();
            config.io->publishOutput(config.sessionId, edge, output->second);
            const auto publicationFinished = std::chrono::steady_clock::now();
            for (auto& timing : roleResult.outputTimings) {
              if (timing.scope == edge.scope && timing.publishDeferred) {
                timing.publishStartedAt = publicationStarted;
                timing.publishDoneAt = publicationFinished;
                timing.publishDeferred = false;
                timing.transferObservation = output->second.transferObservation;
                observeCoordinatorTransfer(config, executable, output->second,
                  NativeTransferPoint::OUTPUT_PUBLICATION, transferTimeNs(publicationStarted),
                  transferTimeNs(publicationFinished), transferTimeNs(timing.outputReadyAt));
                if (timing.transferObservation) {
                  roleResult.transferBudget.add(*timing.transferObservation);
                }
              }
            }
          }
          if (config.resultObserver) {
            config.resultObserver(executable, roleResult);
          }
          recordRuntimeMetrics();
          if (executable.candidateDecodeStateIdentity) stateRelease->retain();
          // A committed state-only finalization is successful completion,
          // not an upstream STOP. The ordinary terminal-control branches
          // retain their stoppedByUpstream result.
          result.finalExecutionEvidence = std::move(roleResult.executionEvidence);
          finished = true;
          return;
        }
        observeCommittedEpoch(config, executable, roleResult);
        return;
      }
      const auto samplingTiming = detail::nativePhaseStarted();
      NativeWorkScope sampleWork(config.workStatistics, "epoch-sample", NativeWorkKind::LOCAL);
      const auto token = config.localGreedyVocabulary == 0
        ? sampleToken(roleResult.outputsByScope, config, generated, epoch)
        : sampleLocalGreedyToken(roleResult, executable, config);
      sampleWork.finish();
      detail::logNativeWorkPhase(config.requestId, "epoch_sample_token",
                                samplingTiming, config.role,
                                config.attemptEpoch);
      const auto textTiming = detail::nativePhaseStarted();
      NativeWorkScope textWork(config.workStatistics, "epoch-text", NativeWorkKind::LOCAL);
      const auto candidateTokenIds = [&] {
        auto value = generated;
        value.push_back(token);
        return value;
      }();
      std::string candidateText;
      std::string stableCandidateText;
      std::string textDelta;
      if (config.textDecoder) {
        candidateText = config.textDecoder(candidateTokenIds);
      }
      else if (config.requireTextOutput) {
        throw std::runtime_error("NATIVE_TEXT_DECODER_REQUIRED");
      }
      const bool replayingCommittedPrefix =
        epoch < config.committedPrefixTokenIds.size();
      if (replayingCommittedPrefix &&
          token != config.committedPrefixTokenIds[epoch]) {
        throw std::runtime_error(
          "native epoch coordinator recomputed prefix mismatch");
      }
      const bool eos = config.eosTokenIds.count(token) != 0;
      const bool atMax = epoch + 1 >= config.maxEpochs;
      const bool stopSequence = !eos && hasStopSuffix(
        candidateText, config.stopStrings);
      const bool terminal = eos || stopSequence || atMax;
      finishHint = eos ? "EOS" : stopSequence ? "STOP_SEQUENCE" :
                   atMax ? "MAX_TOKENS" : "NONE";
      if (config.textDecoder) {
        // Flush withheld bytes into the terminal event before any acceptance
        // or state commit. Stop detection above requires the complete decode.
        stableCandidateText = config.stableTextDecoder(
          candidateTokenIds, eos || stopSequence || atMax);
        if ((eos || stopSequence || atMax) && stableCandidateText != candidateText) {
          throw std::runtime_error("NATIVE_FINAL_TEXT_DECODE_MISMATCH");
        }
        if (stableCandidateText.size() < generatedText.size() ||
            stableCandidateText.compare(0, generatedText.size(), generatedText) != 0) {
          throw std::runtime_error("native tokenizer rewrote committed text prefix");
        }
        textDelta = stableCandidateText.substr(generatedText.size());
      }
      textWork.finish();
      detail::logNativeWorkPhase(config.requestId, "epoch_decode_text",
                                textTiming, config.role, config.attemptEpoch);
      if (replayingCommittedPrefix) {
        ++result.prefixTokensRecomputed;
      }
      // Feedback is produced for the next decode epoch.  Use the next
      // sequence projection so its DATA_V1 operation index and exact name are
      // identical to the input edge that the upstream role will fetch on its
      // next epoch.  Publishing the current projection would create a
      // one-epoch operation/name mismatch under a streaming stride.
      const auto feedbackTiming = detail::nativePhaseStarted();
      NativeWorkScope feedbackWork(config.workStatistics, "epoch-feedback-prepare",
                                   NativeWorkKind::UNCLASSIFIED);
      auto nextRole = executableRoleForEpoch(config, epoch + 1);
      // Every feedback edge, not the first one. A sharded stage produces one edge
      // per receiving unit, and publishing only the first would leave the peer
      // without its next-epoch input while the coordinator reported success.
      std::vector<DependencyEdge> feedbackEdges;
      for (const auto& edge : nextRole.outputs)
        if (edge.operationKind == "TOKEN_FEEDBACK") feedbackEdges.push_back(edge);
      if (feedbackEdges.empty()) {
        throw std::runtime_error("terminal role is missing TOKEN_FEEDBACK output");
      }
      std::set<std::string> feedbackScopes;
      for (const auto& edge : feedbackEdges) {
        if (!feedbackScopes.insert(edge.scope).second) {
          throw std::runtime_error("terminal role repeats a TOKEN_FEEDBACK scope");
        }
      }
      detail::NativePhaseTiming prefetchTiming;
      if ((!terminal || config.checkpointFinalize) && epoch < config.maxEpochs) {
        // Register only cancellable reads while independent feedback/event
        // construction runs. Abandonment cancels and drains these reads; no
        // feedback or remote computation advances before event admission.
        throwIfStopped(config);
        prefetchTiming = detail::nativePhaseStarted();
        nextInputPrefetch.emplace(
          config.io, std::move(nextRole), std::map<std::string, TensorBundle>{});
        beginInputPrefetch(config, *nextInputPrefetch);
      }
      const auto& feedbackRole = nextInputPrefetch ? nextInputPrefetch->role : nextRole;
      // One bundle per edge: the lineage binds the edge's own consumer and
      // operation index, so sharing one wrapped bundle between two edges would
      // hand a unit a name and lineage belonging to another rank. The token value
      // is the same; the binding is not.
      const auto baseFeedback = makeTokenFeedback(token, terminal, config);
      std::vector<std::pair<DependencyEdge, TensorBundle>> feedbackBundles;
      feedbackBundles.reserve(feedbackEdges.size());
      for (const auto& edge : feedbackEdges) {
        auto bundle = baseFeedback;
        if (!terminal) {
          bundle = attachGenerationEpochLineage(
            bundle,
            lineageForEdge(
              nextGenerationLineage(config, epochLineage, token), edge));
        }
        else if (config.checkpointFinalize) {
          // Preserve the final-token lineage for the bounded state-only pass
          // through non-terminal roles. Ordinary streams retain the historical
          // marker-only drain semantics.
          auto finalizationLineage = nextGenerationLineage(
            config, epochLineage, token);
          finalizationLineage.transitionKind =
            GenerationEpochLineageV1::CHECKPOINT_FINALIZE;
          bundle = attachGenerationEpochLineage(
            bundle, lineageForEdge(std::move(finalizationLineage), edge));
        }
        feedbackBundles.emplace_back(edge, std::move(bundle));
      }

      const auto feedbackReadyNs = transferNowNs(config);
      std::vector<std::uint8_t> event;
      if (config.eventSink && !replayingCommittedPrefix) {
        const auto eventWire = makeTokenEvent(
          token, epoch + 1, candidateTokenIds, finishHint,
          config.samplingDigest, textDelta);
        event.assign(eventWire.begin(), eventWire.end());
      }
      feedbackWork.finish();
      detail::logNativeWorkPhase(config.requestId, "epoch_prepare_feedback",
                                feedbackTiming, config.role, config.attemptEpoch);
      for (const auto& item : feedbackBundles)
        logFeedbackBoundary(config, epoch, item.first, "ready");
      if (nextInputPrefetch) {
        // Preserve the first-read fence before synchronous event admission.
        // Its interval includes the overlapped construction above.
        throwIfStopped(config);
        NativeWorkScope prefetchWait(config.workStatistics,
          "epoch-prefetch-first-read-wait", NativeWorkKind::WAIT);
        waitForFirstReadStart(config, *nextInputPrefetch);
        prefetchWait.finish();
        detail::logNativeWorkPhase(config.requestId, "epoch_prefetch_first_read",
                                  prefetchTiming, config.role, config.attemptEpoch);
      }
      if (!replayingCommittedPrefix) {
        throwIfStopped(config);
        const auto eventTiming = detail::nativePhaseStarted();
        NativeWorkScope eventWork(config.workStatistics, "epoch-event-admission",
                                  NativeWorkKind::UNCLASSIFIED);
        if (config.eventSink && !config.eventSink(std::move(event))) {
          throw std::runtime_error("native epoch token event admission was rejected");
        }
        detail::logNativeWorkPhase(config.requestId, "epoch_event_admission",
                                  eventTiming, config.role, config.attemptEpoch);
        if (config.eventSink) {
          ++result.eventsPublished;
        }
        throwIfStopped(config);
      }
      generated.push_back(token);
      if (config.textDecoder) {
        generatedText = std::move(stableCandidateText);
      }

      throwIfStopped(config);
      const auto feedbackPublishTiming = detail::nativePhaseStarted();
      NativeWorkScope publishWork(config.workStatistics, "epoch-feedback-publish",
                                  NativeWorkKind::UNCLASSIFIED);
      // Publish every edge. The token event above was admitted once, before this
      // loop, so a multi-unit stage still produces exactly one user-visible token
      // while each unit receives its own bound feedback.
      for (const auto& item : feedbackBundles) {
        logFeedbackBoundary(config, epoch, item.first, "publish_begin");
        const auto feedbackPublicationStarted = transferNowNs(config);
        config.io->publishOutput(config.sessionId, item.first, item.second);
        observeCoordinatorTransfer(config, feedbackRole, item.second,
          NativeTransferPoint::OUTPUT_PUBLICATION, feedbackPublicationStarted,
          transferNowNs(config), feedbackReadyNs);
        logFeedbackBoundary(config, epoch, item.first, "publish_done");
      }
      publishWork.finish();
      detail::logNativeWorkPhase(config.requestId, "epoch_publish_feedback",
                                feedbackPublishTiming, config.role, config.attemptEpoch);
      throwIfStopped(config);
      if (nextInputPrefetch) {
        // Compatibility reads may synchronously wait for this internal
        // TOKEN_FEEDBACK object. Start them after publication and defer startup
        // failures until the next epoch consumes the read.
        startRemainingInputPrefetch(config, *nextInputPrefetch, true);
      }
      const auto stateCommitTiming = detail::nativePhaseStarted();
      NativeWorkScope commitWork(config.workStatistics, "epoch-state-commit",
                                 NativeWorkKind::UNCLASSIFIED);
      commitEpochDecodeState(config, executable);
      detail::logNativeWorkPhase(config.requestId, "epoch_commit_state",
                                stateCommitTiming, config.role, config.attemptEpoch);
      commitWork.finish();
      if (executable.candidateDecodeStateIdentity) {
        committedStateIdentity = executable.candidateDecodeStateIdentity;
        result.finalizedRole = executable;
      }
      observeCommittedEpoch(config, executable, roleResult, token);
      if (terminal) {
        result.finalPayload = makeFinalPayload(generated, finishHint,
                                               config.textDecoder ? candidateText : generatedText,
                                               config);
        if (config.checkpointFinalize) {
          // The final token feedback carries CHECKPOINT_FINALIZE and is
          // consumed by the next bounded loop iteration above.  Do not return
          // before that state-only pass has committed the receipt state.
          return;
        }
        // A terminal rank can also feed an activation-only peer. Feedback only
        // reaches token consumers, so drain its activation edges explicitly.
        publishTerminalActivation(config, feedbackRole);
        result.finalExecutionEvidence = std::move(roleResult.executionEvidence);
        finished = true;
        return;
      }
    }
    catch (...) {
      if (executable.deferStateCommit) {
        config.runtime.rollbackDecodeStateTransition(
          config.sessionId, executable);
      }
      throw;
    }
  }

  NativeEpochCoordinatorConfig config;
  SharedPreparation preparation;
  std::optional<DecodeStateReleaseGuard> stateRelease;
  std::vector<std::int64_t> generated;
  std::string generatedText;
  std::optional<DecodeStateIdentityV1> committedStateIdentity;
  std::optional<PendingInputPrefetch> nextInputPrefetch;
  std::string finishHint = "MAX_TOKENS";
  std::optional<ExecutionEvidence> lastRoleExecutionEvidence;
  std::optional<PreparedEpoch> inFlight;
  std::future<ProviderRoleResult> roleFuture;
  std::weak_ptr<detail::WorkReadyNotification> roleReady;
  std::exception_ptr deferredFailure;
  std::atomic_bool cancellationRequested{false};
  std::size_t epoch = 0;
  bool terminalRole = false;
  bool sharedPreparation = false;
  bool awaitingPreparation = false;
  bool finished = false;
};

NativeEpochCoordinator::NativeEpochCoordinator(NativeEpochCoordinatorConfig config)
  : m_impl(std::make_unique<Impl>(std::move(config)))
{
}

NativeEpochCoordinator::~NativeEpochCoordinator() = default;

bool
NativeEpochCoordinator::advance(std::function<void()> onRoleReady)
{
  if (!onRoleReady) return advanceImpl({}, false, false);
  return advanceImpl([&onRoleReady] { return std::move(onRoleReady); }, false, false);
}

bool
NativeEpochCoordinator::advanceWithWorkReady(const ReadyFactory& makeReady)
{
  return advanceImpl(makeReady, true, false);
}

bool
NativeEpochCoordinator::advanceWithOwnedWork(const ReadyFactory& makeReady)
{
  return advanceImpl(makeReady, true, true);
}

bool
NativeEpochCoordinator::retireOwnedWork(std::function<void()> onSettled)
{
  return m_impl && m_impl->retireOwnedWork(std::move(onSettled));
}

bool
NativeEpochCoordinator::advanceImpl(const ReadyFactory& makeReady, bool suspendForInputs,
                                    bool preserveOnError)
{
  if (!m_impl) throw std::logic_error("native epoch coordinator is no longer active");
  try {
    return m_impl->advance(makeReady, suspendForInputs);
  }
  catch (...) {
    const auto failure = std::current_exception();
    if (suspendForInputs) {
      try {
        if (m_impl->deferFailureUntilPreparationSettles(makeReady, failure)) return false;
      }
      catch (...) {
        // If the owner cannot reserve another turn, drain here and report the original error.
      }
    }
    if (!preserveOnError) m_impl.reset();
    std::rethrow_exception(failure);
  }
}

NativeEpochCoordinatorResult
NativeEpochCoordinator::takeResult()
{
  if (!m_impl || !m_impl->isFinished()) {
    throw std::logic_error("native epoch coordinator has not completed");
  }
  auto completed = std::move(m_impl);
  return std::move(completed->result);
}

NativeEpochCoordinatorResult
runNativeEpochCoordinator(NativeEpochCoordinatorConfig config)
{
  NativeEpochCoordinator coordinator(std::move(config));
  while (!coordinator.advance()) coordinator.m_impl->waitForRole();
  return coordinator.takeResult();
}

} // namespace ndnsf::di
