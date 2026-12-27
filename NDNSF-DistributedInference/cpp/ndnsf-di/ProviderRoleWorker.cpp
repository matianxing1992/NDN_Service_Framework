#include "NDNSF-DistributedInference/cpp/ndnsf-di/ProviderRoleWorker.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/RuntimeTiming.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/DiTimelineTrace.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-training-session.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/pipeline-activation.hpp"
#include "gguf-capture-blocks.hpp"
#include "request-work-statistics.hpp"
#ifdef NDNSF_DI_EXPERIMENT_FAULTS
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeFaultInjection.hpp"
#endif

#include <ndn-cxx/name.hpp>
#include <ndn-cxx/util/scope.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <future>
#include <iomanip>
#include <iterator>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <variant>

namespace ndnsf::di {

std::size_t
RoleSpec::dependencyReadWidth() const
{
  if (!stepScopedDependencyReads && stepPlanVersion != NATIVE_STEP_PLAN_VERSION_V2)
    return inputs.size();

  std::size_t unbound = 0;
  std::size_t widestStep = 0;
  std::map<std::string_view, std::size_t> readsByStep;
  for (const auto& edge : inputs) {
    if (edge.consumerStepId.empty()) {
      ++unbound;
    }
    else {
      widestStep = std::max(widestStep, ++readsByStep[edge.consumerStepId]);
    }
  }
  return unbound + widestStep;
}

namespace {

constexpr auto DEPENDENCY_GUARD_INTERVAL = std::chrono::milliseconds(2);

void
notifyWorkerCompletion(const std::function<void()>& onReady) noexcept
{
  if (!onReady) return;
  try { onReady(); }
  catch (...) { logRuntimeWarn("Provider worker completion notification failed"); }
}

PromptCancellableDependencyIo::PrefetchOperation
startRoleInput(DependencyIo& io, const std::string& sessionId, const DependencyEdge& edge,
               bool stepInput)
{
  if (stepInput) {
    auto* cancellable = dynamic_cast<PromptCancellableDependencyIo*>(&io);
    if (cancellable && cancellable->supportsPromptPrefetchCancellation(edge)) {
      return cancellable->prefetchInputWithCompletion(sessionId, edge);
    }
  }
  return {io.prefetchInput(sessionId, edge), {}};
}

constexpr std::size_t GENERATION_PREFETCH_STEP_LIMIT = 8;
constexpr std::size_t GENERATION_PREFETCH_PER_PRODUCER = 2;

bool
isExactPartial(const DependencyEdge& edge)
{
  return edge.operationKind == "TENSOR_PARTIAL" && edge.useNdnsfDataV1 &&
         edge.declaredByV3 && !edge.manifestDataName.empty();
}

bool
isWindowedPartial(const DependencyEdge& edge)
{
  return !edge.consumerStepId.empty() && isExactPartial(edge);
}

std::string_view
partialLineageConsumer(const DependencyEdge& edge)
{
  if (edge.declaredByV3 && edge.useNdnsfDataV1 && edge.operationKind == "TENSOR_PARTIAL" &&
      edge.consumerRoles.size() > 1) {
    return edge.consumerRoles.front();
  }
  return edge.consumerRole;
}

/** Admit one peer contribution on a generation-bound unit.
 *
 * Every route that delivers a peer contribution uses this: the awaited fetch, a resumed
 * contribution and a caller-supplied one. Checking only the endpoint fields would accept a partial
 * from another round that arrived on the right name, so the whole generation state is compared; the
 * binding is then stripped because the SUM reads float32 members only. Missing metadata on a
 * generation-bound peer is rejected before its values can enter the reduction.
 */
TensorBundle
admitPeerContribution(const RoleSpec& role, const DependencyEdge& edge, TensorBundle bundle)
{
  if (!role.generationLineage) return bundle;
  // One decode serves both admission and stripping; the validator runs before any stripped
  // value is constructed and keeps the existing role/audience/generation error ordering.
  return admitAndStripGenerationEpochLineage(
    std::move(bundle),
    [&role, &edge] (const GenerationEpochLineageV1& lineage) {
      if (edge.declaredByV3 && edge.useNdnsfDataV1 &&
          edge.operationKind == "TENSOR_PARTIAL" && edge.consumerRoles.size() > 1 &&
          (edge.consumerRole != role.role ||
           std::find(edge.consumerRoles.begin(), edge.consumerRoles.end(), role.role) ==
             edge.consumerRoles.end())) {
        throw std::runtime_error("GENERATION_EPOCH_LINEAGE_MISMATCH");
      }
      if (!lineage.sameGenerationState(*role.generationLineage) ||
          lineage.producerRole != edge.producerRole ||
          lineage.consumerRole != partialLineageConsumer(edge) ||
          lineage.operationIndex != edge.collectiveOperationIndex) {
        throw std::runtime_error("GENERATION_EPOCH_LINEAGE_MISMATCH");
      }
    });
}

/** Match already admitted tensor bundles to the sealed reduction ports. */
std::vector<std::vector<NamedTensorView>>
sealedSumContributions(const NativeExecutionStepSpec& step,
                       const std::map<std::string, TensorBundle>& inputs,
                       const std::string& stepPlanVersion,
                       const std::shared_ptr<NativeWorkStatistics>& workStatistics)
{
  if (step.inputSlots.empty() || step.outputSlots.size() != 1)
    throw std::invalid_argument("sealed SUM requires inputs and exactly one output");
  // All declared contributors must be present before arithmetic starts.
  for (const auto& slot : step.inputSlots) {
    if (inputs.find(slot.slotId) == inputs.end()) {
      throw std::runtime_error(
        "sealed SUM step is missing an admitted contribution: " + slot.slotId);
    }
  }
  // Accumulate in the sealed contributor order with views of unmodified partials.
  const auto& outputSlot = step.outputSlots.front().slotId;
  std::vector<std::vector<NamedTensorView>> contributions;
  contributions.reserve(step.inputSlots.size());
  for (const auto& slot : step.inputSlots) {
    const auto input = inputs.find(slot.slotId);
    contributions.push_back(decodeTensorBundleViews(input->second, workStatistics));
  }
  // A source CALL preserves its graph's SSA names. A reduced tensor can
  // have a new output port even when both original partials share a name.
  // Normalize only owned view names after checking that exact sealed contract; never
  // rewrite a published partial or relax the codec's multi-member/name validation.
  const bool portPlan = stepPlanVersion == NATIVE_STEP_PLAN_VERSION_V2;
  const bool distinctPorts = portPlan &&
    std::any_of(step.inputSlots.begin(), step.inputSlots.end(), [&] (const auto& slot) {
      return slot.producerSlotId != step.inputSlots.front().producerSlotId;
    });
  const bool sharedMembers = std::all_of(contributions.begin(), contributions.end(),
    [&] (const auto& values) {
      const auto& first = contributions.front();
      return values.size() == first.size() &&
        std::equal(values.begin(), values.end(), first.begin(),
          [] (const auto& left, const auto& right) { return left.name == right.name; });
    });
  const bool renamedPort = portPlan && contributions.front().size() == 1 &&
    contributions.front().front().name == step.inputSlots.front().producerSlotId &&
    contributions.front().front().name != outputSlot;
  if (renamedPort || (distinctPorts && !sharedMembers)) {
    const auto& output = step.outputSlots.front();
    for (std::size_t index = 0; index < contributions.size(); ++index) {
      const auto& input = step.inputSlots[index];
      auto& values = contributions[index];
      if (input.producerSlotId.empty() || values.size() != 1 ||
          values.front().name != input.producerSlotId ||
          input.dtype != "float32" || input.dtype != output.dtype ||
          input.shape != output.shape || input.layoutDigest != output.layoutDigest ||
          values.front().elementType != TensorElementType::Float32 ||
          values.front().shape.size() != output.shape.size())
        throw std::invalid_argument("sealed single-value SUM operand differs from its port");
      for (std::size_t axis = 0; axis < output.shape.size(); ++axis) {
        const auto* extent = std::get_if<std::int64_t>(&output.shape[axis]);
        if (extent != nullptr && *extent != values.front().shape[axis])
          throw std::invalid_argument("sealed single-value SUM shape differs from its port");
      }
      values.front().name = outputSlot;
    }
  }
  return contributions;
}

/** Encoded bundle size, measured for bytes and estimated for a typed local view. */
std::size_t
stagedWireBytes(const TensorBundle& bundle)
{
  if (bundle.localTensors) {
    return static_cast<std::size_t>(tensorBundleWireSize(*bundle.localTensors));
  }
  return bundle.payload.size();
}

void
appendUint64(std::ostringstream& os, std::uint64_t value)
{
  os.write(reinterpret_cast<const char*>(&value), sizeof(value));
}

void
appendString(std::ostringstream& os, const std::string& value)
{
  appendUint64(os, static_cast<std::uint64_t>(value.size()));
  os.write(value.data(), static_cast<std::streamsize>(value.size()));
}

void
appendBytes(std::ostringstream& os, const std::vector<std::uint8_t>& value)
{
  appendUint64(os, static_cast<std::uint64_t>(value.size()));
  if (!value.empty()) {
    os.write(reinterpret_cast<const char*>(value.data()),
             static_cast<std::streamsize>(value.size()));
  }
}

std::string
fnv1a64Hex(const std::string& value)
{
  std::uint64_t hash = 1469598103934665603ULL;
  for (const auto ch : value) {
    hash ^= static_cast<unsigned char>(ch);
    hash *= 1099511628211ULL;
  }
  std::ostringstream out;
  out << std::hex << std::setw(16) << std::setfill('0') << hash;
  return out.str();
}

std::string
timelineRequestId(const std::string& requestId, const std::string& sessionId)
{
  return requestId.empty() ? "/ndnsf-di/session/" + sessionId : requestId;
}

void
startInputFetchTiming(const RoleSpec& role, const std::string& sessionId, InputFetchTiming& timing)
{
  timing.prefetchStartedAt = std::chrono::steady_clock::now();
  logDiTimelineTrace(
    "di-provider", "dependency_fetch_start", timelineRequestId(role.requestId, sessionId),
    {{"sessionId", sessionId},
     {"role", role.role},
     {"scope", timing.scope},
     {"inferenceEpoch", std::to_string(role.inferenceEpoch)},
     {"providerBootId", role.candidateDecodeStateIdentity ?
                          role.candidateDecodeStateIdentity->providerBootId : "none"},
     {"attemptEpoch", std::to_string(role.attemptEpoch)}});
}

std::string
stagePhaseForEdge(const DependencyEdge& edge)
{
  return canonicalStagePhase(edge.operationKind);
}

void
populateLineageObservation(StageTransferObservation& observation,
                           const GenerationEpochLineageV1& lineage)
{
  observation.lineagePresent = true;
  observation.positionDigest = lineage.positionDigest;
  observation.lineageIdentity = lineage.requestId + "|" +
    lineage.generationId + "|" + std::to_string(lineage.streamEpoch) +
    "|" + std::to_string(lineage.inferenceEpoch) + "|" +
    lineage.transitionKind + "|" + lineage.positionDigest + "|" +
    lineage.producerRole + "|" + lineage.consumerRole + "|" +
    std::to_string(lineage.operationIndex);
}

void
populatePayloadAccounting(StageTransferObservation& observation,
                          const TensorBundle& bundle)
{
  observation.tensorNames.clear();
  if (bundle.localTensors || isEncodedTensorBundle(bundle.payload)) {
    // Count bytes and names from the same validated parse, avoiding another
    // allocation and copy of every activation just for accounting.
    const auto tensors = decodeTensorBundleViews(bundle);
    observation.tensorBytes = 0;
    for (const auto& tensor : tensors) {
      if (tensor.name != generationEpochLineageTensorName()) {
        observation.tensorBytes += tensor.payload.size();
        observation.tensorNames.push_back(tensor.name);
      }
    }
  }
  else {
    observation.tensorBytes = bundle.payload.size();
  }
}

std::shared_ptr<StageTransferObservation>
makeStageTransferObservation(const DependencyEdge& edge,
                             const TensorBundle& bundle,
                             const std::string& direction)
{
  auto observation = std::make_shared<StageTransferObservation>();
  observation->edgeScope = edge.scope;
  observation->plannedDataName = edge.plannedDataName;
  observation->direction = direction;
  observation->phase = stagePhaseForEdge(edge);
  observation->identity = edge.requestId + "|" +
    std::to_string(edge.attemptEpoch) + "|" + edge.scope + "|" +
    edge.plannedDataName + "|" + direction + "|" + edge.operationKind +
    "|" + std::to_string(edge.round) + "|" +
    std::to_string(edge.microbatch);
  if (const auto lineage = extractGenerationEpochLineage(bundle))
    populateLineageObservation(*observation, *lineage);
  if (!observation->lineageIdentity.empty()) {
    observation->identity += "|" + observation->lineageIdentity;
  }
  populatePayloadAccounting(*observation, bundle);
  observation->encodedPayloadBytes = bundle.payload.size();
  // This is the observable bundle handoff copy, not a claim about allocator
  // internals. Unknown transport fields remain unset until Core reports them.
  observation->localCopyBytes = bundle.payload.size();
  observation->localDependency = static_cast<bool>(bundle.localDelivery);
  return observation;
}

void
completeStageTransferObservationImpl(const DependencyEdge& edge,
                                     TensorBundle& bundle,
                                     const std::string& direction)
{
  if (!bundle.transferObservation) {
    bundle.transferObservation = makeStageTransferObservation(edge, bundle, direction);
  }
  else {
    // A retained original may be handed to several readers. Each receiver
    // updates its own observation while the producer still accounts for the send.
    if (!bundle.transferObservation.unique()) {
      bundle.transferObservation =
        std::make_shared<StageTransferObservation>(*bundle.transferObservation);
    }
    auto& observation = *bundle.transferObservation;
    observation.edgeScope = edge.scope;
    observation.plannedDataName = edge.plannedDataName;
    observation.direction = direction;
    observation.phase = stagePhaseForEdge(edge);
    observation.identity = edge.requestId + "|" +
      std::to_string(edge.attemptEpoch) + "|" + edge.scope + "|" +
      edge.plannedDataName + "|" + direction + "|" + edge.operationKind +
      "|" + std::to_string(edge.round) + "|" +
      std::to_string(edge.microbatch);
    // The epoch coordinator removes generation lineage from the model-facing
    // payload after validating it.  In that path the runtime-only observation
    // is the remaining source of the authenticated position; do not erase it
    // merely because the payload has been normalized for the runner.
    if (const auto lineage = extractGenerationEpochLineage(bundle)) {
      populateLineageObservation(observation, *lineage);
    }
    if (!observation.lineageIdentity.empty()) {
      observation.identity += "|" + observation.lineageIdentity;
    }
    populatePayloadAccounting(observation, bundle);
    observation.encodedPayloadBytes = bundle.payload.size();
    if (!observation.localCopyBytes) {
      observation.localCopyBytes = bundle.payload.size();
    }
    observation.localDependency = observation.localDependency ||
      static_cast<bool>(bundle.localDelivery);
  }
  validateStageTransferObservation(*bundle.transferObservation);
}

GenerationEpochLineageV1
peerLineage(GenerationEpochLineageV1 lineage, const DependencyEdge& edge)
{
  lineage.producerRole = edge.producerRole;
  lineage.consumerRole = partialLineageConsumer(edge);
  lineage.operationIndex = edge.collectiveOperationIndex;
  return lineage;
}

/** Select and filter before encoding, so the binding travels in the same allocation. */
TensorBundle
preparePeerOutput(const TensorBundle& source, const RoleSpec& role, const DependencyEdge& edge,
                  const std::string& name, const std::vector<std::string>& selection = {},
                  const std::unordered_set<std::string>* stateNames = nullptr)
{
  const bool typed = source.localTensors || isEncodedTensorBundle(source.payload);
  if (!typed && !selection.empty())
    throw std::invalid_argument("cannot select named tensors from a non-encoded tensor bundle");
  const bool bindWire = !source.localTensors && role.generationLineage;
  TensorBundle result;
  if (typed && (!selection.empty() || !role.stateOutputNames.empty() || bindWire)) {
    auto views = decodeTensorBundleViews(source, role.workStatistics);
    if (!selection.empty()) views = selectTensorViews(views, selection);
    const auto first = std::remove_if(views.begin(), views.end(), [&] (const auto& view) {
      if (stateNames) return stateNames->count(view.name) != 0;
      const auto& names = role.stateOutputNames;
      return std::find(names.begin(), names.end(), view.name) != names.end();
    });
    const bool changed = !selection.empty() || first != views.end();
    views.erase(first, views.end());
    if (views.empty() && changed)
      throw std::logic_error("planned dependency output contains only Provider-local decode state");
    if (bindWire) {
      result = encodeGenerationBoundViews(name, std::move(views),
        peerLineage(*role.generationLineage, edge), role.workStatistics);
      if (!changed) result.expectedSegments = source.expectedSegments;
      return result;
    }
    if (changed) {
      if (!source.localTensors) return makeEncodedTensorBundleViews(name, views);
      auto local = std::make_shared<LocalTensorBundle>();
      local->tensors = std::move(views);
      local->owner = source.localTensors;
      result.expectedBytes = tensorBundleWireSize(*local);
      result.localTensors = std::move(local);
      if (selection.empty()) result.transferObservation = source.transferObservation;
    }
  }
  if (!result.localTensors) result = source;
  result.name = name;
  result.localDelivery.reset();
  if (role.generationLineage)
    return attachGenerationEpochLineage(result, peerLineage(*role.generationLineage, edge));
  return result;
}

TensorBundle
providerDecodeStateFromOutputs(
  const std::map<std::string, TensorBundle>& outputs,
  const RoleSpec& role, const NativeModelRunner& runner, const RoleExecutionContext& ctx)
{
  NativeWorkScope stateWork(role.workStatistics, "role-decode-state-pack",
                            NativeWorkKind::LOCAL);
  return makeNativeProviderDecodeState(&runner, outputs, role.stateInputNames,
                                       role.stateOutputNames, ctx);
}

/** Reject a sealed step template before any input fetch, runner preparation or
 * cached output is touched.
 *
 * The gate has to run first, not beside the execution branch: a step-carrying
 * role must not fetch peer partials or prepare a runner for a computation this
 * Provider cannot perform, and it must never be answered from the whole-role
 * output cache, whose key does not include the step template.
 *
 * The two failures stay distinguishable. An unsupported plan version is a
 * contract error the operator must fix; a supported version that this build
 * cannot execute is an implementation gap.
 */
void
requireConsistentStepTemplate(const RoleSpec& role)
{
  // A pointer is not a complete contract: an empty template, a version without a
  // template, or a degree above one without a template are all inconsistent and
  // must be refused before any work starts.
  const bool hasTemplate = role.steps != nullptr && !role.steps->empty();
  if (role.stepPlanVersion.empty() && !hasTemplate && role.tensorDegree <= 1) return;
  const bool stepPlanV2 = role.stepPlanVersion == NATIVE_STEP_PLAN_VERSION_V2;
  if (!stepPlanV2 && role.stepPlanVersion != NATIVE_STEP_PLAN_VERSION_V1)
    throw std::invalid_argument(
      "Provider role carries an unsupported step plan version");
  if (!hasTemplate)
    throw std::invalid_argument(
      "Provider role declares a step plan without a step template");
  // v2 exists to admit per-stage geometry, so a degree-one unit is legitimate there; v1 was
  // sealed for sharded stages only and keeps its original rule.
  if (!stepPlanV2 && role.tensorDegree < 2)
    throw std::invalid_argument(
      "Provider role step template requires a tensor degree of at least two");
  if (stepPlanV2 && role.tensorDegree < 1)
    throw std::invalid_argument(
      "Provider role v2 step template requires a tensor degree of at least one");
  for (const auto& step : *role.steps) {
    if (step.unitId != role.role)
      throw std::invalid_argument(
        "Provider role step template contains another unit's step");
  }
}

} // namespace

std::size_t
ProviderRoleWorker::generationReadWidth(const RoleSpec& role)
{
  if (!role.steps || role.steps->empty() || role.stepScopedDependencyReads)
    return role.inputs.size();

  std::map<std::string_view, std::size_t> partialsByStep;
  std::size_t widestStep = 0;
  std::size_t independentReads = 0;
  for (const auto& edge : role.inputs) {
    if (isWindowedPartial(edge))
      widestStep = std::max(widestStep, ++partialsByStep[edge.consumerStepId]);
    else
      ++independentReads;
  }
  // Coordinator inputs such as activations and feedback can start outside the step window.
  return std::min(role.inputs.size(),
                  independentReads + GENERATION_PREFETCH_STEP_LIMIT * widestStep);
}

void
completeStageTransferObservation(const DependencyEdge& edge,
                                 TensorBundle& bundle,
                                 const std::string& direction)
{
  completeStageTransferObservationImpl(edge, bundle, direction);
}

void
markLocalDependencyPublication(const DependencyEdge& edge, const TensorBundle& bundle) noexcept
{
  try {
    auto observation = makeStageTransferObservation(edge, bundle, "send");
    observation->localDependency = true;
    bundle.transferObservation = std::move(observation);
  }
  catch (...) {
    // Publication is already committed. Timing must not affect its outcome.
  }
}

ProviderRoleWorker::ProviderRoleWorker(std::size_t workerCount,
                                       std::size_t dependencyWaitWorkers,
                                       std::size_t dependencyWaitQueueCapacity,
                                       std::chrono::milliseconds dependencyWaitTimeout,
                                       std::size_t readyQueueCapacity,
                                       bool useApplicationExecutor)
  : m_useApplicationExecutor(useApplicationExecutor)
  , m_dependencyWaitScheduler(std::make_unique<DependencyWaitScheduler>(
      dependencyWaitWorkers, dependencyWaitQueueCapacity))
  , m_dependencyWaitTimeout(dependencyWaitTimeout)
  , m_dependencyWaitQueueCapacity(dependencyWaitQueueCapacity)
  , m_readyQueueCapacity(readyQueueCapacity)
{
  if (workerCount == 0) {
    workerCount = 1;
  }
  if (m_readyQueueCapacity == 0) {
    throw std::invalid_argument(
      "ProviderRoleWorker ready queue capacity must be positive");
  }
  if (m_useApplicationExecutor) return;
  m_workers.reserve(workerCount);
  for (std::size_t i = 0; i < workerCount; ++i) {
    m_workers.emplace_back([this] { workerLoop(); });
  }
}

ProviderRoleWorker::~ProviderRoleWorker()
{
  {
    std::lock_guard<std::mutex> lock(m_wakeup->mutex);
    m_wakeup->stopping = true;
    m_wakeup->wakeApplication.reset();
  }
  m_wakeup->notify(true);
  m_dependencyWaitScheduler->shutdown();
  for (auto& worker : m_workers) {
    if (worker.joinable()) {
      worker.join();
    }
  }
  if (m_workers.empty()) {
    const auto failure = std::make_exception_ptr(std::runtime_error("ProviderRoleWorker stopped"));
    for (auto& item : m_preparationQueue) {
      item.promise->set_exception(failure);
      notifyWorkerCompletion(item.onReady);
    }
    for (auto& item : m_queue) failPromise(item.promise, failure);
    for (auto& item : m_eventWaits) failPromise(item->item.promise, failure);
    for (auto& entry : m_collectivePending) {
      for (auto& item : entry.second) failPromise(item.promise, failure);
    }
  }
}

void
ProviderRoleWorker::QueueWakeup::notify(bool all)
{
  std::shared_ptr<const std::function<void()>> wake;
  {
    std::lock_guard lock(mutex);
    wake = wakeApplication;
  }
  if (wake) (*wake)();
  if (all) cv.notify_all();
  else cv.notify_one();
}

void
ProviderRoleWorker::attachApplicationExecutor(std::function<void()> wake)
{
  if (!wake) throw std::invalid_argument("Provider role executor requires a wakeup");
  auto signal = std::make_shared<const std::function<void()>>(std::move(wake));
  std::lock_guard lock(m_wakeup->mutex);
  if (!m_useApplicationExecutor || !m_workers.empty() || m_wakeup->wakeApplication ||
      m_wakeup->stopping) {
    throw std::logic_error("Provider application executor is already set or closed");
  }
  m_wakeup->wakeApplication = std::move(signal);
}

void
ProviderRoleWorker::requireDedicatedExecutor()
{
  std::lock_guard lock(m_wakeup->mutex);
  if (m_workers.empty() && !m_wakeup->stopping) {
    // Legacy callers block the application handler while waiting for a role.
    m_workers.emplace_back([this] { workerLoop(); });
    m_wakeup->wakeApplication.reset();
  }
}

std::chrono::steady_clock::time_point
ProviderRoleWorker::runApplicationTurn()
{
  using Clock = std::chrono::steady_clock;
  Clock::time_point deadline;
  std::optional<ReadyTurn> turn;
  {
    std::lock_guard lock(m_wakeup->mutex);
    if (!m_wakeup->wakeApplication || m_wakeup->stopping) return Clock::time_point::max();
    turn = takeReadyTurn(m_applicationPrefersDependency, deadline);
  }
  if (!turn) return deadline;
  m_applicationPrefersDependency = !std::holds_alternative<DependencyReadyTask>(*turn);
  runReadyTurn(*turn);
  return Clock::now();
}

ProviderRoleWorker::DependencyReadySubmitter
ProviderRoleWorker::dependencyReadySubmitter() const
{
  return [weak = std::weak_ptr<QueueWakeup>(m_wakeup), capacity = m_readyQueueCapacity] (
             DependencyReadyTask task) {
    auto wakeup = weak.lock();
    if (!wakeup || !task.run) return false;
    {
      std::lock_guard<std::mutex> lock(wakeup->mutex);
      if (wakeup->stopping || wakeup->readyDependencies.size() >= capacity) return false;
      wakeup->readyDependencies.push_back(std::move(task));
    }
    wakeup->notify();
    return true;
  };
}

std::future<ProviderRoleResult>
ProviderRoleWorker::executeAsync(std::string sessionId,
                                 RoleSpec role,
                                 std::shared_ptr<DependencyIo> io,
                                 RoleRunner runner,
                                 std::map<std::string, TensorBundle> initialInputsByScope,
                                 RoleExecutionContext::StreamEventSink eventSink,
                                 std::function<void()> executionGuard)
{
  return executeAsyncImpl(std::move(sessionId),
                          std::move(role),
                          std::move(io),
                          makeNativeModelRunner(std::move(runner)),
                          {},
                          std::move(initialInputsByScope),
                          std::nullopt,
                          std::move(eventSink),
                          std::move(executionGuard));
}

std::future<ProviderRoleResult>
ProviderRoleWorker::executeAsync(std::string sessionId,
                                 RoleSpec role,
                                 std::shared_ptr<DependencyIo> io,
                                 std::shared_ptr<NativeModelRunner> runner,
                                 std::map<std::string, TensorBundle> initialInputsByScope,
                                 RoleExecutionContext::StreamEventSink eventSink,
                                 std::function<void()> executionGuard)
{
  return executeAsyncImpl(std::move(sessionId),
                          std::move(role),
                          std::move(io),
                          std::move(runner),
                          {},
                          std::move(initialInputsByScope),
                          std::nullopt,
                          std::move(eventSink),
                          std::move(executionGuard));
}

std::future<ProviderRoleResult>
ProviderRoleWorker::executePreparedAsync(
  std::string sessionId,
  RoleSpec role,
  std::shared_ptr<DependencyIo> io,
  NativeRunnerPreparation prepareRunner,
  std::map<std::string, TensorBundle> initialInputsByScope,
  RoleExecutionContext::StreamEventSink eventSink,
  std::function<void()> executionGuard)
{
  return executeAsyncImpl(std::move(sessionId),
                          std::move(role),
                          std::move(io),
                          nullptr,
                          std::move(prepareRunner),
                          std::move(initialInputsByScope),
                          std::nullopt,
                          std::move(eventSink),
                          std::move(executionGuard));
}

std::future<NativePreparedRunner>
ProviderRoleWorker::prepareRunnerAsync(
  NativeRunnerPreparation prepareRunner,
  std::function<void()> executionGuard)
{
  return prepareRunnerAsync(std::move(prepareRunner), std::move(executionGuard), {});
}

std::future<NativePreparedRunner>
ProviderRoleWorker::prepareRunnerAsync(NativeRunnerPreparation prepareRunner,
                                       std::function<void()> executionGuard,
                                       std::function<void()> onReady)
{
  if (!prepareRunner) {
    throw std::invalid_argument(
      "ProviderRoleWorker requires a runner preparation callback");
  }
  auto promise = std::make_shared<
    std::promise<NativePreparedRunner>>();
  auto future = promise->get_future();
  std::exception_ptr rejection;
  {
    std::lock_guard<std::mutex> lock(m_wakeup->mutex);
    if (m_wakeup->stopping) {
      rejection = std::make_exception_ptr(std::logic_error("ProviderRoleWorker is stopping"));
    }
    else if (m_queue.size() + m_preparationQueue.size() >= m_readyQueueCapacity) {
      rejection = std::make_exception_ptr(
        std::runtime_error("ProviderRoleWorker preparation queue is full"));
    }
    else {
      m_preparationQueue.push_back(PreparationItem{
        std::move(prepareRunner), promise, std::move(executionGuard), std::move(onReady)});
    }
  }
  if (rejection) {
    promise->set_exception(std::move(rejection));
    notifyWorkerCompletion(onReady);
  }
  else {
    m_wakeup->notify();
  }
  return future;
}

std::future<ProviderRoleResult>
ProviderRoleWorker::executeAndFinalizeAsync(
  std::string sessionId,
  RoleSpec role,
  std::shared_ptr<DependencyIo> io,
  std::shared_ptr<NativeModelRunner> runner,
  NativeRunnerPreparation prepareRunner,
  std::map<std::string, TensorBundle> initialInputsByScope,
  RoleExecutionContext::StreamEventSink eventSink,
  std::function<void()> executionGuard,
  RoleResultTransform finalize,
  std::function<void()> onReady)
{
  return executeAsyncImpl(std::move(sessionId), std::move(role), std::move(io),
                          std::move(runner), std::move(prepareRunner),
                          std::move(initialInputsByScope), std::nullopt,
                          std::move(eventSink), std::move(executionGuard), std::move(finalize),
                          std::move(onReady));
}

std::future<ProviderRoleResult>
ProviderRoleWorker::executeCollectiveAsync(
  std::string sessionId,
  RoleSpec role,
  std::shared_ptr<DependencyIo> io,
  RoleRunner runner,
  CollectiveExecutionBinding collective,
  std::map<std::string, TensorBundle> initialInputsByScope,
  RoleExecutionContext::StreamEventSink eventSink)
{
  return executeAsyncImpl(std::move(sessionId),
                          std::move(role),
                          std::move(io),
                          makeNativeModelRunner(std::move(runner)),
                          {},
                          std::move(initialInputsByScope),
                          std::move(collective),
                          std::move(eventSink));
}

std::future<ProviderRoleResult>
ProviderRoleWorker::executeCollectiveAsync(
  std::string sessionId,
  RoleSpec role,
  std::shared_ptr<DependencyIo> io,
  std::shared_ptr<NativeModelRunner> runner,
  CollectiveExecutionBinding collective,
  std::map<std::string, TensorBundle> initialInputsByScope,
  RoleExecutionContext::StreamEventSink eventSink)
{
  return executeAsyncImpl(std::move(sessionId),
                          std::move(role),
                          std::move(io),
                          std::move(runner),
                          {},
                          std::move(initialInputsByScope),
                          std::move(collective),
                          std::move(eventSink));
}

std::future<ProviderRoleResult>
ProviderRoleWorker::executeAsyncImpl(
  std::string sessionId,
  RoleSpec role,
  std::shared_ptr<DependencyIo> io,
  std::shared_ptr<NativeModelRunner> runner,
  NativeRunnerPreparation prepareRunner,
  std::map<std::string, TensorBundle> initialInputsByScope,
  std::optional<CollectiveExecutionBinding> collective,
  RoleExecutionContext::StreamEventSink eventSink,
  std::function<void()> executionGuard,
  RoleResultTransform finalize,
  std::function<void()> onReady)
{
  if (role.role.empty()) {
    throw std::invalid_argument("ProviderRoleWorker requires a non-empty role");
  }
  if (!io) {
    throw std::invalid_argument("ProviderRoleWorker requires DependencyIo");
  }
  if (!runner && !prepareRunner) {
    throw std::invalid_argument(
      "ProviderRoleWorker requires NativeModelRunner or preparation callback");
  }
  // Before any fetch, preparation or cache lookup: a step-carrying role must
  // declare a complete template. The step path now exists, so the gate rejects
  // only an inconsistent declaration rather than the whole capability.
  requireConsistentStepTemplate(role);
  if (collective.has_value()) {
    if (!collective->runtime || collective->rank.empty() ||
        collective->inputSequence == 0) {
      throw std::invalid_argument("ProviderRoleWorker requires a valid collective binding");
    }
    const auto group = collective->runtime->snapshot();
    const auto rank = group.ranks.find(collective->rank);
    if (rank == group.ranks.end()) {
      throw std::invalid_argument("ProviderRoleWorker collective rank is unknown");
    }
    if (!rank->second.authenticated || !rank->second.localReady) {
      throw std::logic_error(
        "ProviderRoleWorker collective rank is not authenticated and locally ready");
    }
    if (group.state != CollectiveRuntimeState::Pending &&
        group.state != CollectiveRuntimeState::Running) {
      throw std::logic_error("ProviderRoleWorker collective is already terminal");
    }
  }

  auto promise = std::make_shared<RolePromise>(std::move(finalize), std::move(onReady));
  auto future = promise->getFuture();
  WorkItem item{
    std::move(sessionId),
    std::move(role),
    std::move(io),
    std::move(runner),
    std::move(prepareRunner),
    std::move(initialInputsByScope),
    std::move(eventSink),
    {},
    promise,
    std::chrono::steady_clock::now(),
    // firstQueuedAt: unset until enqueueReady records it, so an aggregate initializer must name it
    // explicitly -- the field sits next to `queuedAt` because that is where it is read.
    std::nullopt,
    std::move(collective),
    std::move(executionGuard),
  };

  std::vector<PendingInput> pendingInputs;
  pendingInputs.reserve(item.role.inputs.size());
  // A training role must not wait at startup on this round's Decision/Advance
  // objects: its session reads only the local shards its sealed role binding
  // authorizes and resumes through its own wait. Nothing is prefetched here, so
  // the unit enters the ready queue immediately.
  if (item.role.training) {
    enqueueReady(std::move(item));
    return future;
  }
  const auto* cancellable = dynamic_cast<const PromptCancellableDependencyIo*>(item.io.get());
  const bool finiteStepProgram = item.role.stepPlanVersion == NATIVE_STEP_PLAN_VERSION_V2 &&
                                 !item.role.generationLineage;
  const bool collectDiagnostics = item.role.collectWorkerDiagnostics;
  try {
    for (const auto& edge : item.role.inputs) {
      InputFetchTiming timing;
      if (collectDiagnostics) {
        timing.producerRole = edge.producerRole;
        timing.scope = edge.scope;
        timing.plannedDataName = edge.plannedDataName;
        timing.plannedSegmentNames = plannedSegmentNamesForEdge(edge);
        timing.expectedSegments = edge.expectedSegments;
        timing.expectedBytes = edge.expectedBytes;
      }
      // A request-scoped epoch coordinator may have fetched and validated an
      // exact dependency before submitting this role.  Do not express a
      // second Interest for that same epoch; retaining the edge in the role
      // preserves the runner's input-edge contract while the pre-satisfied
      // bundle is consumed directly.
      const auto existing = item.initialInputsByScope.find(edge.scope);
      if (existing != item.initialInputsByScope.end()) {
        validateAdmittedTensorBundleForEdge(edge, existing->second);
        if (!collectDiagnostics) continue;
        startInputFetchTiming(item.role, item.sessionId, timing);
        timing.preSatisfied = true;
        timing.fetchCompletedAt = std::chrono::steady_clock::now();
        timing.bytes = stagedWireBytes(existing->second);
        if (!existing->second.localDelivery || !existing->second.transferObservation) {
          completeStageTransferObservation(edge, existing->second, "receive");
        }
        timing.transferObservation = existing->second.transferObservation;
        item.inputTimings.push_back(std::move(timing));
        logDiTimelineTrace(
          "di-provider", "dependency_fetch_pre_satisfied",
          timelineRequestId(item.role.requestId, item.sessionId),
          {{"sessionId", item.sessionId},
           {"role", item.role.role},
           {"scope", edge.scope},
           {"inferenceEpoch", std::to_string(item.role.inferenceEpoch)},
           {"providerBootId", item.role.candidateDecodeStateIdentity ?
                                item.role.candidateDecodeStateIdentity->providerBootId : "none"},
           {"attemptEpoch", std::to_string(item.role.attemptEpoch)}});
        continue;
      }
      // Sealed generation overlaps the next reads with compute inside the step runner.
      // Finite V2 programs start step-bound reads at the consumer.
      const bool prefetchPeer = !finiteStepProgram && !item.role.generationLineage &&
        !item.role.stepScopedDependencyReads && isWindowedPartial(edge) && cancellable &&
        cancellable->supportsPromptPrefetchCancellation(edge);
      if (item.role.steps && !item.role.steps->empty() && !edge.consumerStepId.empty() &&
          !prefetchPeer) {
        item.deferredInputsByScope.emplace(edge.scope);
        if (collectDiagnostics) item.inputTimings.push_back(std::move(timing));
        continue;
      }
      if (collectDiagnostics) startInputFetchTiming(item.role, item.sessionId, timing);
      auto operation = startRoleInput(*item.io, item.sessionId, edge,
                                     item.role.steps && !item.role.steps->empty());
      pendingInputs.push_back(PendingInput{
        edge,
        std::move(operation.result),
        std::move(timing),
        std::move(operation.notifyWhenReady),
        std::move(operation.neededByStep),
      });
    }
  }
  catch (...) {
    failPromise(promise, std::current_exception());
    return future;
  }

  // A step-carrying unit must not wait for every input before it starts. Its peer
  // produces the partials for later steps only after running its earlier ones, so
  // a wait-all gate makes both ranks wait for something neither can produce yet.
  // The prefetches stay in flight and each step awaits only its own slots.
  if (!pendingInputs.empty() && item.role.steps && !item.role.steps->empty()) {
    for (auto& pending : pendingInputs) {
      item.pendingInputsByScope.emplace(pending.edge.scope, PendingStepInput{
        std::move(pending.future), std::move(pending.notifyWhenReady),
        std::move(pending.neededByStep)});
      if (collectDiagnostics) item.inputTimings.push_back(std::move(pending.timing));
    }
    enqueueReady(std::move(item));
    return future;
  }
  if (pendingInputs.empty()) {
    enqueueReady(std::move(item));
  }
  else if (std::all_of(pendingInputs.begin(), pendingInputs.end(),
                       [] (const PendingInput& pending) {
                         return pending.future.wait_for(std::chrono::milliseconds(0)) ==
                                std::future_status::ready;
                       })) {
    try {
      for (auto& pending : pendingInputs) {
        auto bundle = pending.future.get();
        validateAdmittedTensorBundleForEdge(pending.edge, bundle);
#ifdef NDNSF_DI_EXPERIMENT_FAULTS
        NativeFaultInjection::instance().checkpoint(
          NativeFaultPoint::DependencyFetched, item.role.role, item.sessionId);
#endif
        if (collectDiagnostics) {
          pending.timing.fetchCompletedAt = std::chrono::steady_clock::now();
          pending.timing.bytes = stagedWireBytes(bundle);
          completeStageTransferObservation(pending.edge, bundle, "receive");
          pending.timing.transferObservation = bundle.transferObservation;
          item.inputTimings.push_back(std::move(pending.timing));
        }
        item.initialInputsByScope[pending.edge.scope] = std::move(bundle);
        if (!collectDiagnostics) continue;
        logDiTimelineTrace(
          "di-provider", "dependency_fetch_done",
          timelineRequestId(item.role.requestId, item.sessionId),
          {{"sessionId", item.sessionId},
           {"role", item.role.role},
           {"scope", pending.edge.scope},
           {"inferenceEpoch", std::to_string(item.role.inferenceEpoch)},
           {"providerBootId", item.role.candidateDecodeStateIdentity ?
                                item.role.candidateDecodeStateIdentity->providerBootId : "none"},
           {"attemptEpoch", std::to_string(item.role.attemptEpoch)}});
      }
      enqueueReady(std::move(item));
    }
    catch (...) {
      failPromise(promise, std::current_exception());
    }
  }
  else {
    scheduleWhenInputsReady(std::move(item), std::move(pendingInputs));
  }
  return future;
}

/** Register one bounded wait for a step's remote contribution and leave the compute thread.
 *
 * The wait owns the future and the edge; when it completes, the item is re-enqueued and the step
 * loop resumes at the step that needed the value. The fetch is moved out of the item so the
 * resumed unit does not await a future another turn already consumed.
 */
void
ProviderRoleWorker::borrowAndSuspendOnEdge(WorkItem& item, DependencyEdge edge,
                                          PendingStepInput pending)
{
  item.pendingInputsByScope.erase(edge.scope);
  const auto now = std::chrono::steady_clock::now();
  auto state = std::make_shared<SuspendedStepWait>(SuspendedStepWait{
    std::move(item), std::move(edge), std::move(pending.result), now, now,
  });
  item = {};

  if (pending.notifyWhenReady && !state->item.collective) {
    try {
      pending.notifyWhenReady([weak = std::weak_ptr<QueueWakeup>(m_wakeup)] {
        if (auto wakeup = weak.lock()) {
          wakeup->notify();
        }
      });
      {
        std::lock_guard<std::mutex> lock(m_wakeup->mutex);
        if (m_wakeup->stopping || m_eventWaits.size() + m_dependencyWaitScheduler->snapshot().queuedCount
                            >= m_dependencyWaitQueueCapacity) {
          throw std::runtime_error("dependency event wait queue is full or stopped");
        }
        m_eventWaits.push_back(state);
      }
      // Recheck even if the observer ran before the wait was inserted.
      m_wakeup->notify();
    }
    catch (...) {
      failPromise(state->item.promise, std::current_exception());
    }
    return;
  }

  const auto waitId = state->item.sessionId + "|" + state->item.role.role + "|step|" +
                      std::to_string(m_nextDependencyWaitId.fetch_add(1));
  const auto submitted = submitDependencyWait(
    waitId,
    stepInputDeadline(state->item),
    [state] (const DependencyWaitControl& control) {
      NativeWorkScope waitScope(state->item.role.workStatistics,
                                "role-step-dependency-wait", NativeWorkKind::WAIT);
      while (true) {
        if (control.isCancelled()) return DependencyWaitStatus::Cancelled;
        if (control.deadlineExpired()) return DependencyWaitStatus::DeadlineExpired;
        if (state->item.executionGuard) state->item.executionGuard();
        if (state->pending.wait_for(DEPENDENCY_GUARD_INTERVAL) == std::future_status::ready) {
          if (control.isCancelled()) return DependencyWaitStatus::Cancelled;
          if (control.deadlineExpired()) return DependencyWaitStatus::DeadlineExpired;
          return DependencyWaitStatus::Completed;
        }
      }
    },
    [this, state] (const DependencyWaitResult& result) mutable {
      if (admitStepWait(*state, result.status, result.reason)) {
        const auto promise = state->item.promise;
        try { enqueueReady(std::move(state->item)); }
        catch (...) { failPromise(promise, std::current_exception()); }
      }
    });
  if (submitted != DependencyWaitSubmitResult::Accepted) {
    failPromise(state->item.promise,
                std::make_exception_ptr(std::runtime_error(
                  std::string("dependency wait admission failed: ") +
                  toString(submitted))));
  }
}

bool
ProviderRoleWorker::admitStepWait(SuspendedStepWait& wait, DependencyWaitStatus status,
                                  std::string_view reason)
{
  const auto promise = wait.item.promise;
  try {
    if (status != DependencyWaitStatus::Completed) {
      std::ostringstream record;
      record << "NDNSF_DI_PROVIDER_WAIT_TERMINAL"
             << " session=" << wait.item.sessionId
             << " role=" << wait.item.role.role
             << " status=" << toString(status)
             << " reason=" << (reason.empty() ? toString(status) : reason)
             << " scope=" << wait.edge.scope;
      logRuntimeWarn(record.str());
      throw std::runtime_error(
        std::string("dependency wait failed: ") + toString(status) + " for " + wait.edge.scope);
    }
    checkStepInputCurrent(wait.item, wait.edge);
    auto bundle = admitFetchedStepInput(wait.item, wait.edge, wait.pending.get());
    if (!wait.item.stepRemoteInputs.emplace(wait.edge.scope, std::move(bundle)).second) {
      throw std::runtime_error("sealed step fetched the same input twice: " + wait.edge.scope);
    }
    return true;
  }
  catch (...) {
    failPromise(promise, std::current_exception());
    return false;
  }
}

DependencyWaitSubmitResult
ProviderRoleWorker::submitDependencyWait(std::string waitId,
                                          std::chrono::steady_clock::time_point deadline,
                                          DependencyWaitScheduler::WaitTask task,
                                          DependencyWaitScheduler::Completion completion)
{
  std::lock_guard<std::mutex> lock(m_wakeup->mutex);
  if (m_wakeup->stopping) return DependencyWaitSubmitResult::ShuttingDown;
  if (!m_eventWaits.empty() &&
      m_eventWaits.size() + m_dependencyWaitScheduler->snapshot().queuedCount
         >= m_dependencyWaitQueueCapacity) {
    return DependencyWaitSubmitResult::QueueFull;
  }
  return m_dependencyWaitScheduler->submit(
    std::move(waitId), deadline, std::move(task), std::move(completion));
}

std::chrono::steady_clock::time_point
ProviderRoleWorker::stepInputDeadline(const WorkItem& item) const
{
  return item.role.executionDeadline.value_or(
    item.firstQueuedAt.value_or(item.queuedAt) + m_dependencyWaitTimeout);
}

void
ProviderRoleWorker::checkStepInputCurrent(const WorkItem& item, const DependencyEdge& edge) const
{
  if (std::chrono::steady_clock::now() >= stepInputDeadline(item)) {
    throw std::runtime_error("dependency wait failed: DEADLINE_EXPIRED for " + edge.scope);
  }
  if (item.executionGuard) item.executionGuard();
}

TensorBundle
ProviderRoleWorker::admitFetchedStepInput(WorkItem& item, const DependencyEdge& edge,
                                         TensorBundle bundle)
{
  validateAdmittedTensorBundleForEdge(edge, bundle);
  if (!item.role.collectWorkerDiagnostics)
    return admitPeerContribution(item.role, edge, std::move(bundle));
  completeStageTransferObservation(edge, bundle, "receive");
  const auto observation = bundle.transferObservation;
  observation->localCopyBytes = 0; // The step's exclusive future moved the payload.
  const auto bytes = stagedWireBytes(bundle);
  bundle = admitPeerContribution(item.role, edge, std::move(bundle));

  InputFetchTiming* timing = nullptr;
  if (item.sealedStepIndex) {
    const auto idx = item.sealedStepIndex->inputTimingIndexByScope.find(edge.scope);
    if (idx != item.sealedStepIndex->inputTimingIndexByScope.end() &&
        idx->second < item.inputTimings.size()) {
      timing = &item.inputTimings[idx->second];
    }
  }
  if (timing == nullptr) {
    auto found = std::find_if(item.inputTimings.begin(), item.inputTimings.end(),
      [&edge] (const InputFetchTiming& entry) { return entry.scope == edge.scope; });
    if (found != item.inputTimings.end()) timing = &(*found);
  }
  if (timing == nullptr || timing->preSatisfied) {
    throw std::logic_error("sealed step fetch has no matching input timing: " + edge.scope);
  }
  timing->fetchCompletedAt = std::chrono::steady_clock::now();
  timing->bytes = bytes;
  timing->transferObservation = observation;
  return bundle;
}


void
ProviderRoleWorker::scheduleWhenInputsReady(WorkItem item,
                                            std::vector<PendingInput> pendingInputs)
{
  struct WaitState
  {
    WorkItem item;
    std::vector<PendingInput> pendingInputs;
  };
  auto state = std::make_shared<WaitState>(WaitState{
    std::move(item), std::move(pendingInputs),
  });
  const auto waitId = state->item.sessionId + "|" + state->item.role.role + "|" +
                      std::to_string(m_nextDependencyWaitId.fetch_add(1));
  const auto deadline = state->item.role.executionDeadline.value_or(
    std::chrono::steady_clock::now() + m_dependencyWaitTimeout);
  const auto submitted = submitDependencyWait(
    waitId,
    deadline,
    [state] (const DependencyWaitControl& control) {
      NativeWorkScope admissionWork(state->item.role.workStatistics,
                                    "role-dependency-admission",
                                    NativeWorkKind::LOCAL);
      try {
        for (auto& pending : state->pendingInputs) {
          {
            NativeWorkScope inputWait(state->item.role.workStatistics,
                                      "role-dependency-fetch-wait",
                                      NativeWorkKind::WAIT);
            while (pending.future.wait_for(std::chrono::milliseconds(2)) !=
                   std::future_status::ready) {
              if (control.isCancelled()) {
                return DependencyWaitStatus::Cancelled;
              }
              if (control.deadlineExpired()) {
                return DependencyWaitStatus::DeadlineExpired;
              }
              if (state->item.executionGuard) state->item.executionGuard();
            }
          }
          if (state->item.executionGuard) state->item.executionGuard();
          auto bundle = pending.future.get();
          validateAdmittedTensorBundleForEdge(pending.edge, bundle);
#ifdef NDNSF_DI_EXPERIMENT_FAULTS
          NativeFaultInjection::instance().checkpoint(
            NativeFaultPoint::DependencyFetched,
            state->item.role.role, state->item.sessionId);
#endif
          if (state->item.role.collectWorkerDiagnostics) {
            pending.timing.fetchCompletedAt = std::chrono::steady_clock::now();
            pending.timing.bytes = stagedWireBytes(bundle);
            completeStageTransferObservation(pending.edge, bundle, "receive");
            pending.timing.transferObservation = bundle.transferObservation;
            state->item.inputTimings.push_back(std::move(pending.timing));
          }
          state->item.initialInputsByScope[pending.edge.scope] = std::move(bundle);
          if (!state->item.role.collectWorkerDiagnostics) continue;
          logDiTimelineTrace(
            "di-provider", "dependency_fetch_done",
            timelineRequestId(state->item.role.requestId,
                              state->item.sessionId),
            {{"sessionId", state->item.sessionId},
             {"role", state->item.role.role},
             {"scope", pending.edge.scope},
             {"inferenceEpoch", std::to_string(state->item.role.inferenceEpoch)},
             {"providerBootId", state->item.role.candidateDecodeStateIdentity ?
                                  state->item.role.candidateDecodeStateIdentity->providerBootId : "none"},
             {"attemptEpoch", std::to_string(
                state->item.role.attemptEpoch)}});
        }
        return DependencyWaitStatus::Completed;
      }
      catch (...) {
        throw;
      }
    },
    [this, state] (const DependencyWaitResult& result) mutable {
      if (result.status == DependencyWaitStatus::Completed) {
        enqueueReady(std::move(state->item));
        return;
      }
      const auto reason = result.reason.empty() ? toString(result.status) : result.reason;
      std::ostringstream record;
      record << "NDNSF_DI_PROVIDER_WAIT_TERMINAL"
             << " session=" << state->item.sessionId
             << " role=" << state->item.role.role
             << " status=" << toString(result.status)
             << " reason=" << reason;
      logRuntimeWarn(record.str());
      failPromise(state->item.promise,
                  std::make_exception_ptr(std::runtime_error(
                    "dependency wait failed: " + reason)));
  });
  if (submitted != DependencyWaitSubmitResult::Accepted) {
    std::ostringstream record;
    record << "NDNSF_DI_PROVIDER_WAIT_ADMISSION"
           << " session=" << state->item.sessionId
           << " role=" << state->item.role.role
           << " status=" << toString(submitted);
    logRuntimeWarn(record.str());
    failPromise(state->item.promise,
                std::make_exception_ptr(std::runtime_error(
                  std::string("dependency wait admission failed: ") +
                  toString(submitted))));
  }
}

void
ProviderRoleWorker::enqueueReady(WorkItem item)
{
  if (item.collective.has_value()) {
    enqueueCollectiveReady(std::move(item));
    return;
  }
  item.queuedAt = std::chrono::steady_clock::now();
  if (!item.firstQueuedAt) item.firstQueuedAt = item.queuedAt;
  logDiTimelineTrace(
    "di-provider", "role_queue_enter",
    timelineRequestId(item.role.requestId, item.sessionId),
    {{"sessionId", item.sessionId},
     {"role", item.role.role},
     {"attemptEpoch", std::to_string(item.role.attemptEpoch)}});
  std::exception_ptr rejected;
  {
    std::lock_guard<std::mutex> lock(m_wakeup->mutex);
    if (m_wakeup->stopping) {
      rejected = std::make_exception_ptr(std::logic_error("ProviderRoleWorker is stopping"));
    }
    else if (m_queue.size() >= m_readyQueueCapacity) {
      rejected = std::make_exception_ptr(std::runtime_error("ProviderRoleWorker ready queue is full"));
    }
    else {
      m_queue.push_back(std::move(item));
    }
  }
  if (rejected) {
    failPromise(item.promise, rejected);
    return;
  }
  if (const auto* timing = std::getenv("NDNSF_DI_RUNTIME_TIMING");
      timing != nullptr && *timing != '\0' && *timing != '0') {
    logRuntimeTrace("NDNSF_DI_WORKER event=enqueue_ready");
  }
  m_wakeup->notify();
}

std::uint64_t
ProviderRoleWorker::collectiveNowMs()
{
  static const auto origin = std::chrono::steady_clock::now();
  return static_cast<std::uint64_t>(
    std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - origin).count());
}

void
ProviderRoleWorker::enqueueCollectiveReady(WorkItem item)
{
  auto& binding = *item.collective;
  const auto runtime = binding.runtime;
  const auto nowMs = collectiveNowMs();
  {
    std::lock_guard<std::mutex> collectiveLock(m_collectiveMutex);
    if (!runtime->markInputReady(binding.rank,
                                 runtime->groupEpoch(),
                                 binding.inputSequence,
                                 nowMs)) {
      failPromise(item.promise,
                  std::make_exception_ptr(std::runtime_error(
                    "collective input readiness rejected: " +
                    runtime->snapshot().lastError)));
      return;
    }

    item.queuedAt = std::chrono::steady_clock::now();
    logDiTimelineTrace(
      "di-provider", "collective_input_ready",
      timelineRequestId(item.role.requestId, item.sessionId),
      {{"sessionId", item.sessionId},
       {"role", item.role.role},
       {"rank", binding.rank},
       {"attemptEpoch", std::to_string(item.role.attemptEpoch)}});

    std::vector<WorkItem> ready;
    {
      std::lock_guard<std::mutex> lock(m_wakeup->mutex);
      if (m_wakeup->stopping) {
        failPromise(item.promise,
                    std::make_exception_ptr(std::logic_error(
                      "ProviderRoleWorker is stopping")));
        return;
      }
      auto& pending = m_collectivePending[runtime.get()];
      pending.push_back(std::move(item));

      if (runtime->state() == CollectiveRuntimeState::Pending) {
        if (!runtime->start(nowMs)) {
          const auto state = runtime->snapshot();
          if (state.lastError != "start:group-not-ready") {
            for (auto& pendingItem : pending) {
              failPromise(pendingItem.promise,
                          std::make_exception_ptr(std::runtime_error(
                            "collective start rejected: " + state.lastError)));
            }
            m_collectivePending.erase(runtime.get());
          }
          return;
        }
      }

      if (runtime->state() == CollectiveRuntimeState::Running) {
        ready = std::move(pending);
        m_collectivePending.erase(runtime.get());
        for (auto& readyItem : ready) {
          logDiTimelineTrace(
            "di-provider", "collective_role_release",
            timelineRequestId(readyItem.role.requestId, readyItem.sessionId),
            {{"sessionId", readyItem.sessionId},
             {"role", readyItem.role.role},
             {"rank", readyItem.collective->rank},
             {"attemptEpoch", std::to_string(readyItem.role.attemptEpoch)}});
          m_queue.push_back(std::move(readyItem));
        }
      }
    }
    if (!ready.empty()) {
      m_wakeup->notify(true);
    }
  }
}

ProviderRoleWorkerSnapshot
ProviderRoleWorker::snapshot() const
{
  std::lock_guard<std::mutex> lock(m_wakeup->mutex);
  ProviderRoleWorkerSnapshot snapshot;
  snapshot.workerCount = m_workers.empty() && m_useApplicationExecutor ? 1 : m_workers.size();
  // Preserve the public meaning of readyQueueDepth: preparation work is
  // bounded by the same capacity but is not a role admitted to execution.
  snapshot.readyQueueDepth = m_queue.size();
  snapshot.preparationQueueDepth = m_preparationQueue.size();
  snapshot.readyQueueCapacity = m_readyQueueCapacity;
  const auto waitSnapshot = m_dependencyWaitScheduler->snapshot();
  snapshot.waitingForInputCount =
    m_eventWaits.size() + waitSnapshot.queuedCount + waitSnapshot.activeCount;
  snapshot.dependencyWaitWorkerCount = waitSnapshot.workerCount;
  snapshot.dependencyWaitQueueCapacity = waitSnapshot.queueCapacity;
  snapshot.dependencyWaitQueuedCount = m_eventWaits.size() + waitSnapshot.queuedCount;
  snapshot.dependencyWaitActiveCount = waitSnapshot.activeCount;
  snapshot.dependencyWaitCompleted = waitSnapshot.completed;
  snapshot.dependencyWaitCancelled = waitSnapshot.cancelled;
  snapshot.dependencyWaitDeadlineExpired = waitSnapshot.deadlineExpired;
  snapshot.dependencyWaitFailed = waitSnapshot.failed;
  snapshot.dependencyWaitRejected = waitSnapshot.rejected;
  snapshot.activeWorkerCount = m_activeWorkers;
  snapshot.stopping = m_wakeup->stopping;
  return snapshot;
}

ProviderRoleWorker::RolePromise::RolePromise(RoleResultTransform finalize,
                                             std::function<void()> onReady)
  : m_finalize(std::move(finalize))
  , m_onReady(std::move(onReady))
{
}

std::future<ProviderRoleResult>
ProviderRoleWorker::RolePromise::getFuture()
{
  return m_promise.get_future();
}

void
ProviderRoleWorker::RolePromise::settle(RoleOutcome outcome)
{
  if (m_settled.exchange(true, std::memory_order_relaxed)) return;
  try {
    if (auto finalize = std::move(m_finalize)) {
      m_promise.set_value(finalize(std::move(outcome)));
    }
    else if (auto* failure = std::get_if<std::exception_ptr>(&outcome)) {
      m_promise.set_exception(*failure);
    }
    else {
      m_promise.set_value(std::get<ProviderRoleResult>(std::move(outcome)));
    }
  }
  catch (...) {
    m_promise.set_exception(std::current_exception());
  }
  auto notify = std::move(m_onReady);
  notifyWorkerCompletion(notify);
}

void
ProviderRoleWorker::failPromise(const std::shared_ptr<RolePromise>& promise,
                                std::exception_ptr failure)
{
  promise->settle(failure);
}

std::string
ProviderRoleWorker::exactForwardCacheKeyFor(
  const WorkItem& item,
  const NativeModelRunner* runner,
  const std::map<std::string, TensorBundle>& inputsByScope)
{
  std::ostringstream os;
  appendString(os, "ndnsf-di-provider-local-exact-forward-cache-v1");
  if (runner == nullptr) {
    throw std::invalid_argument(
      "ProviderRoleWorker exact-forward cache requires a runner");
  }
  appendUint64(os, runner->cacheIdentity());
  appendString(os, item.role.role);
  appendUint64(os, static_cast<std::uint64_t>(item.role.inputs.size()));
  for (const auto& edge : item.role.inputs) {
    appendString(os, edge.scope);
    appendString(os, edge.producerRole);
    appendString(os, edge.consumerRole);
    appendString(os, edge.plannedDataName);
    appendUint64(os, static_cast<std::uint64_t>(edge.expectedSegments));
    appendUint64(os, static_cast<std::uint64_t>(edge.expectedBytes));
    appendUint64(os, static_cast<std::uint64_t>(edge.tensors.size()));
    for (const auto& tensor : edge.tensors) {
      appendString(os, tensor);
    }
    appendUint64(os, static_cast<std::uint64_t>(edge.bundleTensorNames.size()));
    for (const auto& tensor : edge.bundleTensorNames) {
      appendString(os, tensor);
    }
  }
  appendUint64(os, static_cast<std::uint64_t>(item.role.outputs.size()));
  for (const auto& edge : item.role.outputs) {
    appendString(os, edge.scope);
    appendString(os, edge.producerRole);
    appendString(os, edge.consumerRole);
    appendUint64(os, static_cast<std::uint64_t>(edge.tensors.size()));
    for (const auto& tensor : edge.tensors) {
      appendString(os, tensor);
    }
    appendUint64(os, static_cast<std::uint64_t>(edge.bundleTensorNames.size()));
    for (const auto& tensor : edge.bundleTensorNames) {
      appendString(os, tensor);
    }
  }
  appendUint64(os, static_cast<std::uint64_t>(inputsByScope.size()));
  for (const auto& input : inputsByScope) {
    appendString(os, input.first);
    appendString(os, input.second.name);
    appendUint64(os, static_cast<std::uint64_t>(input.second.expectedSegments));
    appendUint64(os, static_cast<std::uint64_t>(input.second.expectedBytes));
    appendBytes(os, input.second.payload);
  }
  return fnv1a64Hex(os.str());
}

std::map<std::string, TensorBundle>
ProviderRoleWorker::getCachedOutputs(const std::string& key)
{
  std::lock_guard<std::mutex> lock(m_exactForwardCacheMutex);
  const auto found = m_exactForwardCache.find(key);
  if (found == m_exactForwardCache.end()) {
    return {};
  }
  return found->second;
}

void
ProviderRoleWorker::putCachedOutputs(std::string key,
                                     std::map<std::string, TensorBundle> outputs)
{
  if (m_exactForwardCacheMaxEntries == 0) {
    return;
  }
  std::lock_guard<std::mutex> lock(m_exactForwardCacheMutex);
  if (m_exactForwardCache.find(key) == m_exactForwardCache.end()) {
    m_exactForwardCacheOrder.push_back(key);
  }
  m_exactForwardCache[std::move(key)] = std::move(outputs);
  while (m_exactForwardCacheOrder.size() > m_exactForwardCacheMaxEntries) {
    const auto evictKey = m_exactForwardCacheOrder.front();
    m_exactForwardCacheOrder.erase(m_exactForwardCacheOrder.begin());
    m_exactForwardCache.erase(evictKey);
  }
}

void
ProviderRoleWorker::workerLoop()
{
  using Clock = std::chrono::steady_clock;
  bool preferDependency = true;
  while (true) {
    std::optional<ReadyTurn> turn;
    {
      std::unique_lock<std::mutex> lock(m_wakeup->mutex);
      while (!turn) {
        Clock::time_point deadline;
        turn = takeReadyTurn(preferDependency, deadline);
        if (turn) break;
        if (m_wakeup->stopping) return;
        if (deadline == Clock::time_point::max()) {
          m_wakeup->cv.wait(lock);
        }
        else {
          m_wakeup->cv.wait_until(lock, deadline);
        }
      }
    }
    preferDependency = !std::holds_alternative<DependencyReadyTask>(*turn);
    runReadyTurn(*turn);
  }
}

std::optional<ProviderRoleWorker::ReadyTurn>
ProviderRoleWorker::takeReadyTurn(bool preferDependency,
                                  std::chrono::steady_clock::time_point& deadline)
{
  using Clock = std::chrono::steady_clock;
  deadline = Clock::time_point::max();
  const auto now = Clock::now();
  std::shared_ptr<SuspendedStepWait> guardCheck;
  for (auto it = m_eventWaits.begin(); it != m_eventWaits.end(); ++it) {
    auto& waiting = **it;
    if (waiting.checkingGuard) continue;
    const auto inputDeadline = stepInputDeadline(waiting.item);
    auto status = DependencyWaitStatus::Completed;
    if (m_wakeup->stopping) status = DependencyWaitStatus::Cancelled;
    else if (now >= inputDeadline) status = DependencyWaitStatus::DeadlineExpired;
    if (status != DependencyWaitStatus::Completed ||
        waiting.pending.wait_for(Clock::duration::zero()) == std::future_status::ready) {
      auto selected = std::move(*it);
      m_eventWaits.erase(it);
      ++m_activeWorkers;
      return StepInputCompletion{std::move(selected), status};
    }
    deadline = std::min(deadline, inputDeadline);
    if (waiting.item.executionGuard) {
      if (!guardCheck && now >= waiting.nextGuardCheck) guardCheck = *it;
      deadline = std::min(deadline, waiting.nextGuardCheck);
    }
  }
  if (guardCheck) {
    guardCheck->checkingGuard = true;
    return guardCheck;
  }
  if (!m_wakeup->readyDependencies.empty() &&
      (preferDependency || (m_preparationQueue.empty() && m_queue.empty()))) {
    auto& queue = m_wakeup->readyDependencies;
    auto next = queue.begin();
    if (m_wakeup->mayBypassReadyDependency) {
      const auto needed = std::find_if(queue.begin(), queue.end(), [] (const auto& task) {
        return task.neededByStep && task.neededByStep->load(std::memory_order_relaxed);
      });
      if (needed != queue.end()) next = needed;
    }
    // Every bypass reserves the next selection for the oldest task across workers.
    m_wakeup->mayBypassReadyDependency = next == queue.begin();
    auto selected = std::move(*next);
    queue.erase(next);
    return selected;
  }
  if (!m_preparationQueue.empty()) {
    auto selected = std::move(m_preparationQueue.front());
    m_preparationQueue.pop_front();
    return selected;
  }
  if (!m_queue.empty()) {
    auto selected = std::move(m_queue.front());
    m_queue.pop_front();
    ++m_activeWorkers;
    return selected;
  }
  return std::nullopt;
}

void
ProviderRoleWorker::runReadyTurn(ReadyTurn& turn)
{
  using Clock = std::chrono::steady_clock;
  if (auto* dependency = std::get_if<DependencyReadyTask>(&turn)) {
    try {
      dependency->run();
    }
    catch (...) {
      logRuntimeWarn("Provider dependency completion task failed");
    }
    return;
  }
  if (auto* guard = std::get_if<std::shared_ptr<SuspendedStepWait>>(&turn)) {
    auto& waiting = **guard;
    // Some invocation guards observe cancellation before the transport does.
    // Run that check on the application worker without holding the queue lock.
    std::exception_ptr failure;
    try { waiting.item.executionGuard(); }
    catch (...) { failure = std::current_exception(); }
    {
      std::lock_guard<std::mutex> lock(m_wakeup->mutex);
      waiting.checkingGuard = false;
      waiting.nextGuardCheck = Clock::now() + DEPENDENCY_GUARD_INTERVAL;
      if (failure) {
        auto it = std::find(m_eventWaits.begin(), m_eventWaits.end(), *guard);
        m_eventWaits.erase(it);
      }
    }
    if (failure) failPromise(waiting.item.promise, failure);
    m_wakeup->notify();
    return;
  }
  if (auto* preparation = std::get_if<PreparationItem>(&turn)) {
    executePreparation(*preparation);
    return;
  }
  if (auto* completed = std::get_if<StepInputCompletion>(&turn)) {
    auto& waiting = *completed->wait;
    if (const auto& stats = waiting.item.role.workStatistics) {
      const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
        Clock::now() - waiting.suspendedAt).count();
      stats->addCount("roleStepDependency.eventSuspensions", 1);
      stats->addCount("roleStepDependency.eventSuspendedNs", elapsed);
    }
    if (admitStepWait(waiting, completed->status)) {
      // Resume an already admitted role without competing for ready queue admission.
      waiting.item.queuedAt = Clock::now();
      execute(waiting.item);
    }
  }
  else {
    execute(std::get<WorkItem>(turn));
  }
  std::lock_guard<std::mutex> lock(m_wakeup->mutex);
  if (m_activeWorkers > 0) {
    --m_activeWorkers;
  }
}

void
ProviderRoleWorker::executePreparation(const PreparationItem& item)
{
  try {
    if (item.executionGuard) {
      item.executionGuard();
    }
    auto prepared = item.prepareRunner();
    if (!prepared.runner) {
      throw std::runtime_error(
        "Provider runner preparation returned no NativeModelRunner");
    }
    if (item.executionGuard) {
      item.executionGuard();
    }
    item.promise->set_value(std::move(prepared));
  }
  catch (...) {
    try {
      item.promise->set_exception(std::current_exception());
    }
    catch (const std::future_error&) {
    }
  }
  notifyWorkerCompletion(item.onReady);
}

void
ProviderRoleWorker::execute(WorkItem& item)
{
  if (item.role.training) {
    // Dispatch a training role before the token epoch loop, KV and streaming
    // generation, and before runSealedSteps: the session owns its own steps,
    // its own authorized shard reads and its own terminal result.
    NativeWorkScope trainingWork(item.role.workStatistics, "role-training",
                                 NativeWorkKind::UNCLASSIFIED, item.role.inferenceEpoch);
    const auto promise = item.promise;
    std::shared_ptr<NativeTrainingSession> session;
    try {
      // A training role publishes only the sealed training edges of its own
      // plan; an ordinary role output edge is still refused.
      const std::vector<NativeTrainingPlanEdgeV1> emptyEdges;
      const auto& sealedEdges = item.role.training ? item.role.training->edges : emptyEdges;
      const auto isSealedEdge = [&sealedEdges, &item] (const DependencyEdge& edge, bool output) {
        return std::any_of(sealedEdges.begin(), sealedEdges.end(),
          [&edge, &item, output] (const NativeTrainingPlanEdgeV1& sealed) {
            if (sealed.operationKind != edge.operationKind ||
                sealed.writers.front() != edge.producerRole) {
              return false;
            }
            if (output) return edge.producerRole == item.role.role;
            return edge.consumerRole == item.role.role &&
                   std::find(sealed.readers.begin(), sealed.readers.end(), item.role.role) !=
                     sealed.readers.end();
          });
      };
      for (const auto& edge : item.role.outputs) {
        if (!isSealedEdge(edge, true)) {
          throw std::runtime_error(
            "training role must not declare an ordinary output edge");
        }
      }
      // Training roles never capture backend tensors and never dump samples;
      // counters and timings stay on.
      item.role.captureBackendTensors = false;
      if (item.executionGuard) item.executionGuard();
      auto runner = item.runner;
      if (!runner) {
        auto prepared = item.prepareRunner();
        runner = std::move(prepared.runner);
        item.runner = runner;
      }
      if (!runner) {
        throw std::runtime_error(
          "training role preparation returned no NativeModelRunner");
      }
      const auto admitted = nativeTrainingSessionOf(runner);
      if (!admitted) {
        throw std::runtime_error(
          "DI_TRAINING_ADAPTER_MISMATCH: a training role requires a training session runner");
      }
      session = admitted;
      if (session->role() != item.role.role) {
        throw std::runtime_error("training session role differs from the admitted role");
      }
      // The session honors cancellation and an expired attempt through the same
      // fence the ordinary role path uses, before it reads any sample.
      if (!session->started()) {
        session->setExecutionGuard(item.executionGuard);
        session->setWorkStatistics(item.role.workStatistics);
        if (item.role.training && item.role.training->spec.replicas > 1) {
          // A multi-replica role carries its sealed edges on the existing
          // protected dependency path. Only the sealed training edges travel;
          // the session never reads another projected input.
          NativeTrainingTransport transport;
          transport.io = item.io;
          transport.sessionId = item.sessionId;
          for (const auto& edge : item.role.inputs) {
            if (isSealedEdge(edge, false)) transport.inputs.push_back(edge);
          }
          transport.outputs = item.role.outputs;
          session->attachTransport(std::move(transport));
        }
      }
      const bool collectDiagnostics = item.role.collectWorkerDiagnostics;
      const auto workerStartedAt = collectDiagnostics ? std::chrono::steady_clock::now() :
        std::chrono::steady_clock::time_point{};
      while (true) {
        auto advance = session->advance();
        if (advance.state == NativeTrainingAdvance::LocalExecution) continue;
        if (advance.state == NativeTrainingAdvance::Terminal) {
          ProviderRoleResult result;
          result.runner = runner;
          result.transferBudget.snapshotIdentity = item.sessionId + "|" +
            item.role.requestId + "|" + std::to_string(item.role.inferenceEpoch) +
            "|" + std::to_string(item.role.attemptEpoch);
          if (collectDiagnostics) {
            result.timing.role = item.role.role;
            result.timing.queuedAt = item.queuedAt;
            result.timing.workerStartedAt = workerStartedAt;
            result.timing.startedAt = workerStartedAt;
            result.timing.finishedAt = std::chrono::steady_clock::now();
          }
          // The canonical training result travels through the existing terminal
          // response path. No loss and no gradient ever becomes a role output.
          TensorBundle terminal;
          terminal.name = NATIVE_TRAINING_RESULT_SCOPE;
          terminal.payload = session->terminalResult();
          terminal.expectedBytes = terminal.payload.size();
          result.outputsByScope.emplace(NATIVE_TRAINING_RESULT_SCOPE, std::move(terminal));
          // The finalizer and the waiting caller may use the returned runner
          // immediately. Drain the session before either can observe completion.
          session->release();
          if (!session->releaseFailure().empty())
            throw std::runtime_error("training release failed: " + session->releaseFailure());
          promise->settle(std::move(result));
          return;
        }
        // Wait: park this unit on the bounded dependency wait scheduler and
        // return the thread. The completion re-enqueues it through the ready
        // queue, so the Face only delivers events and never submits and blocks
        // on this pool.
        struct TrainingWaitState
        {
          WorkItem item;
          NativeTrainingAdvanceResult advance;
          std::shared_ptr<NativeTrainingSession> session;
        };
        auto state = std::make_shared<TrainingWaitState>(
          TrainingWaitState{std::move(item), std::move(advance), session});
        item = {};
        const auto waitId = state->item.sessionId + "|" + state->item.role.role +
          "|training|" + std::to_string(m_nextDependencyWaitId.fetch_add(1));
        const auto submitted = submitDependencyWait(
          waitId,
          stepInputDeadline(state->item),
          [state] (const DependencyWaitControl& control) {
            const auto& stats = state->item.role.workStatistics;
            NativeWorkScope waitScope(stats, "role-training-wait", NativeWorkKind::WAIT);
            // A nested phase would subtract the wait from the existing exclusive total.
            const auto started = std::chrono::steady_clock::now();
            const auto countWait = ndn::make_scope_exit([&] {
              if (!stats) return;
              const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - started).count();
              waitScope.finish();
              // Only fixed training kinds reach this point. Avoid throwing on key allocation.
              char key[96];
              const auto* kind = state->advance.waitKind.c_str();
              std::snprintf(key, sizeof(key), "training-wait-%s-calls", kind);
              stats->addCount(key, 1);
              std::snprintf(key, sizeof(key), "training-wait-%s-ns", kind);
              stats->addCount(key, elapsed);
            });
            while (true) {
              if (control.isCancelled()) return DependencyWaitStatus::Cancelled;
              if (control.deadlineExpired()) return DependencyWaitStatus::DeadlineExpired;
              if (state->item.executionGuard) state->item.executionGuard();
              if (state->advance.resume.wait_for(DEPENDENCY_GUARD_INTERVAL) ==
                  std::future_status::ready) {
                return DependencyWaitStatus::Completed;
              }
            }
          },
          [this, state] (const DependencyWaitResult& waitResult) mutable {
            if (waitResult.status != DependencyWaitStatus::Completed) {
              // A failed wait releases every retained object before it settles
              // the failure, exactly as the catch path and the terminal path do.
              if (state->session) {
                try { state->session->release(); }
                catch (...) { }
              }
              failPromise(state->item.promise, std::make_exception_ptr(std::runtime_error(
                std::string("training wait failed: ") + toString(waitResult.status))));
              return;
            }
            const auto resumed = state->item.promise;
            try { enqueueReady(std::move(state->item)); }
            catch (...) {
              if (state->session) {
                try { state->session->release(); }
                catch (...) { }
              }
              failPromise(resumed, std::current_exception());
            }
          });
        if (submitted != DependencyWaitSubmitResult::Accepted) {
          if (state->session) {
            try { state->session->release(); }
            catch (...) { }
          }
          failPromise(state->item.promise, std::make_exception_ptr(std::runtime_error(
            std::string("training wait admission failed: ") + toString(submitted))));
        }
        return;
      }
    }
    catch (...) {
      // A rejected, cancelled or expired training role leaves no retained
      // object behind and never settles a result.
      if (session) {
        try { session->release(); }
        catch (...) { }
      }
      failPromise(promise, std::current_exception());
      return;
    }
  }

  std::atomic<bool> watchdogDone{false};
  std::thread watchdog;
  if (item.collective.has_value()) {
    const auto runtime = item.collective->runtime;
    const auto workStatistics = item.role.workStatistics;
    const auto tickMs = std::max<std::uint64_t>(
      1, runtime->snapshot().schedulerTickMs);
    watchdog = std::thread([this, runtime, tickMs, workStatistics,
                            &watchdogDone] {
      NativeWorkScope watchdogWork(workStatistics,
                                   "role-collective-watchdog",
                                   NativeWorkKind::LOCAL);
      while (!watchdogDone.load(std::memory_order_acquire)) {
        {
          NativeWorkScope tickWait(workStatistics,
                                   "role-collective-watchdog-tick",
                                   NativeWorkKind::WAIT);
          std::this_thread::sleep_for(std::chrono::milliseconds(tickMs));
        }
        if (watchdogDone.load(std::memory_order_acquire)) {
          break;
        }
        {
          NativeWorkScope lockWait(workStatistics,
                                   "role-collective-watchdog-lock",
                                   NativeWorkKind::WAIT);
          std::lock_guard<std::mutex> collectiveLock(m_collectiveMutex);
          lockWait.finish();
          NativeWorkScope pollWork(workStatistics,
                                   "role-collective-watchdog-poll",
                                   NativeWorkKind::UNCLASSIFIED);
          runtime->poll(collectiveNowMs());
        }
      }
    });
  }
  try {
    // `item` is local to this execution, so recording which scopes were published
    // early cannot leak into a retry of the same role.
    auto result = runReadyRole(item);
    watchdogDone.store(true, std::memory_order_release);
    if (watchdog.joinable()) {
      NativeWorkScope watchdogJoin(item.role.workStatistics,
                                   "role-collective-watchdog-join",
                                   NativeWorkKind::WAIT);
      watchdog.join();
      watchdogJoin.finish();
    }
    if (!result) {
      // The unit suspended to wait for a peer; its completion owns the promise now, and the
      // wait completion re-enqueues it.
      return;
    }
    item.promise->settle(std::move(*result));
  }
  catch (...) {
    watchdogDone.store(true, std::memory_order_release);
    if (watchdog.joinable()) {
      NativeWorkScope watchdogJoin(item.role.workStatistics,
                                   "role-collective-watchdog-join",
                                   NativeWorkKind::WAIT);
      watchdog.join();
      watchdogJoin.finish();
    }
    if (item.collective.has_value()) {
      const auto& binding = *item.collective;
      std::lock_guard<std::mutex> collectiveLock(m_collectiveMutex);
      binding.runtime->fail(
        "NDNSF_COLLECTIVE_RANK_FAILURE:" + binding.rank,
        collectiveNowMs());
    }
    failPromise(item.promise, std::current_exception());
  }
}

void
ProviderRoleWorker::publishPeerOutput(
  WorkItem& item, const DependencyEdge& edge, TensorBundle& stripped,
  std::chrono::steady_clock::time_point outputReadyAt, bool runtimeTimingEnabled)
{
  const auto* stateOutputNameSet = item.sealedStepIndex
    ? &item.sealedStepIndex->stateOutputNameSet : nullptr;
  const bool collectDiagnostics = item.role.collectWorkerDiagnostics;
  // A published dependency cannot name or contain Provider-local state.
  if (!item.role.stateOutputNames.empty()) {
    for (const auto& tensor : edge.tensors) {
      const auto& stateNames = item.role.stateOutputNames;
      if (stateOutputNameSet ? stateOutputNameSet->count(tensor) != 0 :
          std::find(stateNames.begin(), stateNames.end(), tensor) != stateNames.end()) {
        throw std::logic_error(
          "planned dependency explicitly names Provider-local decode state");
      }
    }
  }
  validateTensorBundleForEdge(edge, stripped, false);
#ifdef NDNSF_DI_EXPERIMENT_FAULTS
  NativeFaultInjection::instance().checkpoint(
    NativeFaultPoint::BeforePublish, item.role.role, item.sessionId);
#endif
  // Publish before updating diagnostic observation metadata so the peer
  // receives the NDN packet on the wire as early as possible.
  if (item.executionGuard) item.executionGuard();
  const auto partialPublishStartedAt = collectDiagnostics ? std::chrono::steady_clock::now() :
    std::chrono::steady_clock::time_point{};
  item.io->publishOutput(item.sessionId, edge, stripped);
  item.publishedScopes.insert(edge.scope);
  if (collectDiagnostics) {
    const auto partialPublishDoneAt = std::chrono::steady_clock::now();
    completeStageTransferObservation(edge, stripped, "send");
    OutputPublishTiming partialTiming;
    partialTiming.producerRole = edge.producerRole;
    partialTiming.scope = edge.scope;
    partialTiming.plannedDataName = edge.plannedDataName;
    partialTiming.plannedSegmentNames = plannedSegmentNamesForEdge(edge);
    partialTiming.expectedSegments = edge.expectedSegments;
    partialTiming.expectedBytes = edge.expectedBytes;
    // Typed local values are counted at their encoded wire size.
    partialTiming.bytes = stagedWireBytes(stripped);
    partialTiming.transferObservation = stripped.transferObservation;
    partialTiming.outputReadyAt = outputReadyAt;
    partialTiming.publishStartedAt = partialPublishStartedAt;
    partialTiming.publishDoneAt = partialPublishDoneAt;
    item.outputTimings.push_back(std::move(partialTiming));
  }
  if (runtimeTimingEnabled) {
    logRuntimeTrace("NDNSF_DI_WORKER event=step_partial_published role=" +
                    item.role.role + " scope=" + edge.scope);
  }
}

std::optional<std::map<std::string, TensorBundle>>
ProviderRoleWorker::runPrefillChunks(WorkItem& item, RoleExecutionContext& ctx)
{
  const bool receives = !item.role.prefillInputs.empty();
  const auto& later = receives ? item.role.prefillInputs : item.role.prefillOutputs;
  const auto& normal = receives ? item.role.inputs : item.role.outputs;
  const auto first = std::find_if(normal.begin(), normal.end(), [] (const auto& edge) {
    return edge.prefillChunk.has_value();
  });
  if (first == normal.end() || !ctx.generationLineage || ctx.inferenceEpoch != 0 ||
      first->prefillTokenCount != ctx.generationInputTokenCount ||
      (!item.role.prefillInputs.empty() && !item.role.prefillOutputs.empty())) {
    throw std::logic_error("invalid admitted pipeline prefill schedule");
  }
  auto initial = std::move(ctx.inputsByScope);
  ctx.inputsByScope.clear();
  ctx.inputEdgesByScope.clear();
  NamedTensorView tokens;
  if (!receives) {
    if (initial.size() != 1)
      throw std::logic_error("pipeline prefill requires one application input bundle");
    const auto views = decodeTensorBundleViews(initial.begin()->second, ctx.workStatistics);
    if (views.size() != 1 || views.front().name != "input_ids" ||
        views.front().elementType != TensorElementType::Int64 ||
        views.front().shape != std::vector<std::int64_t>{1, ctx.generationInputTokenCount} ||
        views.front().payload.size() != ctx.generationInputTokenCount * sizeof(std::int64_t))
      throw std::invalid_argument("pipeline prefill input does not match its admitted token count");
    tokens = views.front();
  }

  std::map<std::string, TensorBundle> outputs;
  const bool trace = std::getenv("NDNSF_DI_RUNTIME_TIMING") != nullptr;
  while (item.nextPrefillChunk <= later.size()) {
    const auto ordinal = item.nextPrefillChunk;
    const auto& edge = ordinal == 0 ? *first : later[ordinal - 1];
    checkStepInputCurrent(item, edge);
    if (!edge.prefillChunk || edge.prefillTokenCount != first->prefillTokenCount)
      throw std::logic_error("pipeline prefill slice is missing admitted geometry");
    ctx.prefillChunk = edge.prefillChunk;
    ctx.inputsByScope.clear();
    ctx.inputEdgesByScope.clear();
    if (receives) {
      TensorBundle input;
      if (ordinal == 0) {
        input = std::move(initial.at(edge.scope));
      }
      else {
        const auto arrived = item.stepRemoteInputs.find(edge.scope);
        if (arrived == item.stepRemoteInputs.end()) {
          throw std::logic_error("pipeline prefill resumed without its admitted peer slice");
        }
        input = std::move(arrived->second);
        item.stepRemoteInputs.erase(arrived);
      }
      ctx.inputsByScope.emplace(edge.scope, std::move(input));
      ctx.inputEdgesByScope.emplace(edge.scope, edge);
    }
    else {
      auto slice = tokens;
      slice.shape.back() = edge.prefillChunk->count;
      slice.payload = tokens.payload.subspan(edge.prefillChunk->position * sizeof(std::int64_t),
                                            edge.prefillChunk->count * sizeof(std::int64_t));
      const auto& scope = initial.begin()->first;
      ctx.inputsByScope.emplace(scope, makeEncodedTensorBundleViews(scope, {std::move(slice)}));
    }

    const auto* next = receives && ordinal < later.size() ? &later[ordinal] : nullptr;
    PendingStepInput pending;
    if (next) {
      if (item.role.collectWorkerDiagnostics) {
        InputFetchTiming timing;
        timing.scope = next->scope;
        timing.producerRole = next->producerRole;
        timing.plannedDataName = next->plannedDataName;
        timing.plannedSegmentNames = plannedSegmentNamesForEdge(*next);
        timing.expectedSegments = next->expectedSegments;
        timing.expectedBytes = next->expectedBytes;
        startInputFetchTiming(item.role, item.sessionId, timing);
        item.inputTimings.push_back(std::move(timing));
      }
      try {
        auto read = startRoleInput(*item.io, item.sessionId, *next, true);
        pending = {std::move(read.result), std::move(read.notifyWhenReady),
                   std::move(read.neededByStep)};
      }
      catch (const PromptCancellableDependencyIo::ReadCreditExhausted&) {
        // Consume this slice before competing for the same Producer's credit.
      }
    }

    outputs = item.runner->run(ctx);
    checkStepInputCurrent(item, edge);
    if (receives && ordinal != 0) {
      for (const auto& tensor : decodeTensorBundleViews(ctx.inputsByScope.at(edge.scope),
                                                        ctx.workStatistics)) {
        const auto extent = tensor.payload.size() / tensorElementByteSize(tensor.elementType);
        if (extent > std::numeric_limits<std::size_t>::max() - item.additionalPrefillInputExtent)
          throw std::overflow_error("pipeline prefill input extent overflow");
        item.additionalPrefillInputExtent += extent;
      }
    }
    else if (!receives) {
      auto bundle = outputForEdge(outputs, edge, item.role);
      publishPeerOutput(item, edge, bundle, std::chrono::steady_clock::now(), trace);
      outputs.clear();
    }
    ++item.nextPrefillChunk;
    if (next) {
      ctx.inputsByScope.clear();
      if (!pending.result.valid()) {
        auto read = startRoleInput(*item.io, item.sessionId, *next, true);
        pending = {std::move(read.result), std::move(read.notifyWhenReady),
                   std::move(read.neededByStep)};
      }
      if (pending.neededByStep) pending.neededByStep->store(true, std::memory_order_relaxed);
      if (pending.result.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
        borrowAndSuspendOnEdge(item, *next, std::move(pending));
        return std::nullopt;
      }
      checkStepInputCurrent(item, *next);
      auto input = admitFetchedStepInput(item, *next, pending.result.get());
      item.stepRemoteInputs.emplace(next->scope, std::move(input));
    }
  }
  return outputs;
}

void
ProviderRoleWorker::runSealedInterval(WorkItem& item, const NativeStepInterval& interval,
                                     const RoleExecutionContext& ctx,
                                     const std::map<std::string, TensorBundle>& firstInputs,
                                     const std::function<void(std::size_t, const DependencyEdge&)>&
                                       prefetchNext,
                                     bool runtimeTimingEnabled)
{
  if (!item.role.independentStepCompletions)
    throw std::invalid_argument("sealed interval requires an independent dependency executor");
  if (!item.role.generationLineage || ctx.automaticBinding)
    throw std::invalid_argument("sealed interval requires generation-bound tensor dependencies");
  auto* cancellable = dynamic_cast<PromptCancellableDependencyIo*>(item.io.get());
  if (!cancellable)
    throw std::invalid_argument("sealed interval requires cancellable exact dependency reads");

  const auto& steps = *item.role.steps;
  const auto first = steps.begin() + static_cast<std::ptrdiff_t>(item.resumeStepIndex);
  const auto& index = *item.sealedStepIndex;
  const auto slotKey = [] (const std::string& step, const std::string& slot) {
    return step + "\n" + slot;
  };
  const auto asSingle = [] (const TensorBundle& bundle) {
    auto views = decodeTensorBundleViews(bundle);
    if (views.size() != 1)
      throw std::invalid_argument("sealed interval expected a single physical tensor");
    return std::move(views.front());
  };
  const auto localValue = [] (NamedTensorView view, std::shared_ptr<const void> owner) {
    TensorBundle bundle;
    bundle.name = view.name;
    auto local = std::make_shared<LocalTensorBundle>();
    local->owner = std::move(owner);
    local->tensors.push_back(std::move(view));
    bundle.expectedBytes = tensorBundleWireSize(*local);
    bundle.localTensors = std::move(local);
    return bundle;
  };

  auto bound = ctx;
  bound.inputsByScope.clear();
  bound.inputEdgesByScope.clear();
  bound.stepInputsBySlot.clear();
  bound.activeStep.reset();
  bound.roleSteps = item.role.steps;
  bound.preferLocalTensorOutputs = true;
  std::map<std::string, std::string> sourceByGraphPort;
  for (const auto& [binding, name] : interval.inputs) {
    const auto step = std::find_if(first, steps.end(),
      [&] (const auto& entry) { return entry.stepId == binding.first; });
    if (step == steps.end())
      throw std::invalid_argument("sealed interval input names a step outside the interval");
    const auto slot = std::find_if(step->inputSlots.begin(), step->inputSlots.end(),
      [&] (const auto& entry) { return entry.slotId == binding.second; });
    if (slot == step->inputSlots.end())
      throw std::invalid_argument("sealed interval input names an unknown slot");
    const auto producer = slotKey(slot->producerStepId, slot->producerSlotId);
    if (const auto saved = sourceByGraphPort.find(name); saved != sourceByGraphPort.end()) {
      if (slot->producerStepId.empty() || saved->second != producer)
        throw std::invalid_argument("sealed interval port has incompatible sources");
      continue;
    }
    const TensorBundle* input = nullptr;
    if (step == first) {
      const auto found = firstInputs.find(binding.second);
      if (found != firstInputs.end()) input = &found->second;
    }
    else if (slot->source == "LOCAL_STEP") {
      const auto found = item.producedSteps.find(producer);
      if (found != item.producedSteps.end()) input = &found->second;
    }
    if (input == nullptr)
      throw std::invalid_argument("sealed interval input has no admitted value: " + name);
    auto tensor = asSingle(*input);
    tensor.name = name;
    bound.inputsByScope.emplace(name, makeEncodedTensorBundleViews(name, {tensor}));
    sourceByGraphPort.emplace(name, producer);
  }

  std::vector<const NativeExecutionStepSpec*> sumSteps;
  for (auto step = first; step != steps.end(); ++step) {
    if (step->unitId != item.role.role)
      throw std::invalid_argument("sealed interval mixes unit identities");
    if (step->operation == "SUM") {
      if (index.inputsByStep.count(step->stepId) == 0)
        throw std::invalid_argument("sealed interval SUM lacks remote dependencies");
      sumSteps.push_back(&*step);
    }
    else if (step->operation != "CALL_SUBGRAPH" ||
             (step != first && index.inputsByStep.count(step->stepId) != 0)) {
      throw std::invalid_argument("sealed interval contains an external CALL dependency");
    }
  }
  if (sumSteps.empty())
    throw std::invalid_argument("sealed interval has no SUM");
  const auto& statistics = item.role.workStatistics;
  const auto recordPeerAdmission = [&](const DependencyEdge& edge) {
    if (!statistics || !item.role.collectWorkerDiagnostics) return;
    const auto& timing = item.inputTimings.at(index.inputTimingIndexByScope.at(edge.scope));
    if (!timing.transferObservation) return;
    const auto toNs = [] (std::chrono::steady_clock::time_point time) {
      return std::chrono::duration_cast<std::chrono::nanoseconds>(time.time_since_epoch()).count();
    };
    statistics->observeTransfer(*timing.transferObservation, item.role.inferenceEpoch,
      toNs(timing.prefetchStartedAt), toNs(timing.fetchCompletedAt),
      toNs(std::chrono::steady_clock::now()), NativeTransferPoint::WORKER_INPUT);
  };
  std::vector<const DependencyEdge*> prefetchAfterPublication;
  std::size_t nextSum = 0;
  bound.exchangeTensor = [&](const std::string& stepId, const NamedTensorView& partial,
                             ndn::span<std::uint8_t> output) {
    NativeWorkScope exchangeWork(statistics, "onnx-exchange-callback",
                                 NativeWorkKind::LOCAL, item.role.inferenceEpoch);
    if (nextSum >= sumSteps.size() || sumSteps[nextSum]->stepId != stepId)
      throw std::invalid_argument("ONNX exchange does not match the next sealed SUM");
    const auto& sum = *sumSteps[nextSum];
    const auto local = std::find_if(sum.inputSlots.begin(), sum.inputSlots.end(),
      [] (const auto& slot) { return slot.source == "LOCAL_STEP"; });
    if (local == sum.inputSlots.end() ||
        std::count_if(sum.inputSlots.begin(), sum.inputSlots.end(),
          [] (const auto& slot) { return slot.source == "LOCAL_STEP"; }) != 1)
      throw std::invalid_argument("sealed interval SUM requires a unique local partial");
    const auto& remote = index.inputsByStep.at(stepId);
    const auto sends = index.outputsByStep.find(local->producerStepId);
    if (sends == index.outputsByStep.end())
      throw std::invalid_argument("sealed interval SUM has no local publication endpoint");
    const DependencyEdge* publication = nullptr;
    for (const auto i : sends->second) {
      const auto& edge = item.role.outputs[i];
      if (edge.producerSlotId != local->producerSlotId) continue;
      // A sealed one-to-many publication binds the consumer set. Only each
      // reader's projection names its own SUM step and slot.
      const bool shared = edge.consumerRoles.size() > 1 && edge.consumerStepId.empty() &&
                          edge.consumerSlotId.empty();
      if (publication != nullptr || !isExactPartial(edge) || edge.tensors.size() != 1 ||
          (!shared && edge.consumerStepId.empty()))
        throw std::invalid_argument("sealed interval partial has an unsupported publication");
      publication = &edge;
    }
    if (publication == nullptr || publication->producerProvider.empty())
      throw std::invalid_argument("sealed interval partial has no admitted Producer");
    const auto localKey = slotKey(local->producerStepId, local->producerSlotId);
    if (item.publishedScopes.count(publication->scope) != 0 ||
        item.producedSteps.count(localKey) != 0)
      throw std::invalid_argument("sealed interval repeated a local partial");

    std::map<std::string, TensorBundle> contributions;
    for (const auto i : remote) {
      const auto& edge = item.role.inputs[i];
      if (!isWindowedPartial(edge) || !cancellable->supportsPromptPrefetchCancellation(edge) ||
          edge.producerProvider.empty() || edge.producerProvider == publication->producerProvider)
        throw std::invalid_argument("sealed interval peers require independent exact Data reads");
      checkStepInputCurrent(item, edge);
      if (const auto initial = ctx.inputsByScope.find(edge.scope);
          initial != ctx.inputsByScope.end()) {
        validateAdmittedTensorBundleForEdge(edge, initial->second);
        auto value = admitPeerContribution(item.role, edge, initial->second);
        if (!contributions.emplace(edge.consumerSlotId, std::move(value)).second)
          throw std::invalid_argument("sealed interval SUM repeats a remote slot");
        continue;
      }
      if (item.deferredInputsByScope.erase(edge.scope) != 0) {
        if (item.role.collectWorkerDiagnostics) {
          auto& timing = item.inputTimings.at(index.inputTimingIndexByScope.at(edge.scope));
          startInputFetchTiming(item.role, item.sessionId, timing);
        }
        auto read = startRoleInput(*item.io, item.sessionId, edge, true);
        const auto inserted = item.pendingInputsByScope.emplace(edge.scope,
          PendingStepInput{std::move(read.result), std::move(read.notifyWhenReady),
                           std::move(read.neededByStep)}).second;
        if (!inserted)
          throw std::logic_error("sealed interval starts a duplicate partial read");
      }
      auto& pending = item.pendingInputsByScope.at(edge.scope);
      if (pending.neededByStep) pending.neededByStep->store(true, std::memory_order_relaxed);
    }

    NativeWorkScope publishWork(statistics, "onnx-exchange-local-publication", NativeWorkKind::LOCAL);
    // ORT lends the input only during this callback. Encode directly from that
    // view, then retain the same allocation for the SUM and the step result.
    const auto readyAt = std::chrono::steady_clock::now();
    if (index.stateOutputNameSet.count(partial.name) != 0)
      throw std::logic_error("planned dependency output contains only Provider-local decode state");
    auto wire = encodeGenerationBoundViews(partial.name, {partial},
      peerLineage(*item.role.generationLineage, *publication), statistics);
    publishPeerOutput(item, *publication, wire, readyAt, runtimeTimingEnabled);
    auto bundle = stripGenerationEpochLineageZeroCopy(std::move(wire));
    if (statistics)
      statistics->addCount("onnx.exchange.partialReusedBytes", partial.payload.size());
    item.producedSteps.emplace(localKey, bundle);
    if (!contributions.emplace(local->slotId, std::move(bundle)).second)
      throw std::invalid_argument("sealed interval SUM repeats the local slot");
    publishWork.finish();

    // With the first two exchanges already prefetched, issue the next read
    // after publishing this partial so setup can overlap the peer's transfer.
    // The current exchange still starts a missing read before publishing.
    if (!prefetchAfterPublication.empty()) {
      NativeWorkScope prefetchWork(statistics, "onnx-exchange-next-prefetch", NativeWorkKind::LOCAL);
      const auto afterSum = static_cast<std::size_t>(&sum - steps.data()) + 1;
      for (const auto* edge : prefetchAfterPublication) {
        prefetchNext(afterSum, *edge);
      }
      prefetchAfterPublication.clear();
    }

    for (const auto i : remote) {
      const auto& edge = item.role.inputs[i];
      if (ctx.inputsByScope.count(edge.scope) != 0) continue;
      auto pending = item.pendingInputsByScope.find(edge.scope);
      const auto maxWait = stepInputDeadline(item);
      NativeWorkScope waitWork(statistics, "onnx-exchange-peer-wait", NativeWorkKind::WAIT);
      for (;;) {
        checkStepInputCurrent(item, edge);
        const auto wakeAt = std::min(maxWait, std::chrono::steady_clock::now() +
                                               DEPENDENCY_GUARD_INTERVAL);
        if (pending->second.result.wait_until(wakeAt) == std::future_status::ready)
          break;
      }
      waitWork.finish();
      NativeWorkScope admissionWork(statistics, "onnx-exchange-peer-admission", NativeWorkKind::LOCAL);
      checkStepInputCurrent(item, edge);
      auto value = admitFetchedStepInput(item, edge, pending->second.result.get());
      item.pendingInputsByScope.erase(pending);
      if (!contributions.emplace(edge.consumerSlotId, std::move(value)).second)
        throw std::invalid_argument("sealed interval SUM repeats a remote slot");
      recordPeerAdmission(edge);
      prefetchAfterPublication.push_back(&edge);
    }
    auto views = sealedSumContributions(sum, contributions, item.role.stepPlanVersion, statistics);
    const auto& first = views.front();
    if (first.size() != 1 || first.front().elementType != partial.elementType ||
        first.front().shape != partial.shape || first.front().payload.size() != output.size())
      throw std::invalid_argument("sealed reduction output differs from the ONNX binding");
    if (item.role.observeReduction) {
      auto reduced = sumTensorBundleViews(sum.outputSlots.front().slotId, views, statistics);
      if (item.executionGuard) item.executionGuard();
      item.role.observeReduction(ctx, reduced);
      const auto tensor = asSingle(reduced);
      std::copy(tensor.payload.begin(), tensor.payload.end(), output.begin());
    }
    else {
      sumSingleTensorBundleViewsInto(views, output, statistics);
    }
    ++nextSum;
  };

  if (item.executionGuard) item.executionGuard();
  auto outputs = item.runner->run(bound);
  if (item.executionGuard) item.executionGuard();
  if (nextSum != sumSteps.size())
    throw std::runtime_error("ONNX interval omitted a declared SUM");

  NativeWorkScope outputWork(statistics, "onnx-interval-output", NativeWorkKind::LOCAL,
                               item.role.inferenceEpoch);
  std::map<std::string, TensorBundle> tensors;
  for (auto& output : outputs) {
    // Sampler and state consumers accept typed values. Keep the original
    // child result alive so exposing an individual output only copies metadata.
    const auto owner = std::make_shared<const TensorBundle>(std::move(output.second));
    for (auto& tensor : decodeTensorBundleViews(*owner, statistics)) {
      const auto name = tensor.name;
      if (statistics) statistics->addCount("onnx.interval.outputReusedBytes", tensor.payload.size());
      if (!tensors.emplace(name, localValue(std::move(tensor), owner)).second)
        throw std::runtime_error("ONNX interval repeated an output: " + name);
    }
  }
  for (const auto& [slot, name] : interval.outputs) {
    item.producedSteps.emplace(slotKey(slot.first, slot.second), tensors.at(name));
  }
  for (const auto& name : item.role.stateOutputNames) {
    if (const auto value = tensors.find(name); value != tensors.end())
      item.stepStateScopes.emplace(name, value->second);
  }
  if (item.role.collectWorkerDiagnostics) {
    if (auto run = item.runner->lastBackendExecution(); run && run->matches(bound)) {
      StepBackendTiming timing{interval.firstStep, {}, "CALL_INTERVAL", std::move(*run), {}};
      for (auto step = first; step != steps.end(); ++step) {
        if (step->operation == "CALL_SUBGRAPH")
          timing.coveredEntries.push_back(step->artifactEntry);
      }
      item.stepBackendTimings.push_back(std::move(timing));
    }
  }
  item.resumeStepIndex = steps.size();
}

std::optional<ProviderRoleResult>
ProviderRoleWorker::runSealedSteps(const RoleExecutionContext& ctx, WorkItem& item)
{
  if (!item.role.steps || item.role.steps->empty()) {
    throw std::invalid_argument("runSealedSteps requires a sealed step template");
  }
  if (!item.runner) {
    throw std::invalid_argument("runSealedSteps requires a prepared runner");
  }
  // One token, one unit, one template. Ordering follows the template, which the
  // plan validated as a DAG, so a single pass in template order reaches a
  // fixpoint: every producer is visited before its consumers.
  //
  // Progress lives on the item, not in locals: a unit that has to wait for a peer leaves the
  // compute thread and resumes elsewhere, and it must continue from the step it stopped at.
  auto& produced = item.producedSteps;
  auto& stateScopes = item.stepStateScopes;
  ProviderRoleResult result;
  result.runner = item.runner;

  const auto& steps = *item.role.steps;
  const auto requestEdge = item.role.stepPlanVersion == NATIVE_STEP_PLAN_VERSION_V2 &&
                           !item.role.generationLineage
    ? std::find_if(item.role.inputs.begin(), item.role.inputs.end(), [] (const auto& edge) {
        return edge.operationKind == "APPLICATION_INPUT";
      })
    : item.role.inputs.end();
  const auto& responseScope = item.role.publishedStepResponseScope;
  const bool releaseAfterPublish = responseScope &&
    item.role.stepPlanVersion == NATIVE_STEP_PLAN_VERSION_V2 &&
    !item.role.generationLineage && !item.role.streamingStateExecution &&
    !item.role.candidateDecodeStateIdentity && item.role.stateOutputNames.empty();
  const auto keepPublishedOutput = [&](const DependencyEdge& edge) {
    return !releaseAfterPublish ||
      !edge.declaredByV3 || !edge.useNdnsfDataV1 || edge.scope == *responseScope ||
      (edge.operationKind != "TENSOR_PARTIAL" &&
       !detail::isPipelineActivationTransfer(edge.operationKind));
  };
  // Exact publication owns the wire originals. Keep the adapter allocation
  // until its last local read, or until the caller takes its result.
  constexpr std::size_t kKeepToEnd = std::numeric_limits<std::size_t>::max();
  if (!item.sealedStepIndex) {
    NativeWorkScope indexWork(item.role.workStatistics, "role-step-template-prepare",
                              NativeWorkKind::LOCAL);
    auto& stepIndex = item.sealedStepIndex.emplace();
    for (std::size_t index = 0; index < steps.size(); ++index) {
      for (const auto& slot : steps[index].inputSlots) {
        if (slot.producerStepId.empty()) continue;
        stepIndex.lastUseOf[slot.producerStepId + "\n" + slot.producerSlotId] = index;
      }
    }
    for (std::size_t index = 0; index < item.role.inputs.size(); ++index) {
      const auto& edge = item.role.inputs[index];
      if (!edge.consumerStepId.empty()) {
        stepIndex.inputsByStep[edge.consumerStepId].push_back(index);
      }
    }
    for (std::size_t index = 0; index < item.role.outputs.size(); ++index) {
      const auto& edge = item.role.outputs[index];
      if (edge.producerStepId.empty()) continue;
      const auto key = edge.producerStepId + "\n" + edge.producerSlotId;
      stepIndex.outputsByStep[edge.producerStepId].push_back(index);
      stepIndex.edgeKeys.insert(key);
      if (keepPublishedOutput(edge)) stepIndex.lastUseOf[key] = kKeepToEnd;
    }
    // Publish a ready authenticated root before sibling traffic on the shared Face.
    for (auto& entry : stepIndex.outputsByStep) {
      auto& indices = entry.second;
      std::stable_partition(indices.begin(), indices.end(), [&](std::size_t index) {
        return item.role.outputs[index].segmentManifest.has_value();
      });
    }
    stepIndex.inputTimingIndexByScope.reserve(item.inputTimings.size());
    for (std::size_t index = 0; index < item.inputTimings.size(); ++index) {
      stepIndex.inputTimingIndexByScope.emplace(item.inputTimings[index].scope, index);
    }
    stepIndex.stateOutputNameSet.reserve(item.role.stateOutputNames.size());
    for (const auto& name : item.role.stateOutputNames) {
      stepIndex.stateOutputNameSet.insert(name);
    }
  }
  const auto& [lastUseOf, edgeKeys, inputsByStep, outputsByStep, inputTimingIndexByScope,
               stateOutputNameSet] = *item.sealedStepIndex;
  const bool collectDiagnostics = item.role.collectWorkerDiagnostics;
  const bool runtimeTimingEnabled = std::getenv("NDNSF_DI_RUNTIME_TIMING") != nullptr;
  const std::vector<std::size_t> noEdges;
  // Reuse the cached step execution context on WorkItem when available so
  // resumes never deep-copy ctx (including inputsByScope and metadata maps).
  std::optional<RoleExecutionContext> localStepContext;
  RoleExecutionContext* stepContextPtr = nullptr;
  if (item.boundStepContext) {
    stepContextPtr = &(*item.boundStepContext);
  }
  else {
    localStepContext.emplace(ctx);
    localStepContext->roleSteps = item.role.steps;
    if (item.role.generationLineage)
      localStepContext->streamEventSink = {};
    stepContextPtr = &(*localStepContext);
  }
  RoleExecutionContext& stepContext = *stepContextPtr;
  const auto* cancellable = !item.role.stepScopedDependencyReads && item.role.generationLineage
    ? dynamic_cast<const PromptCancellableDependencyIo*>(item.io.get()) : nullptr;
  const auto startDeferred = [&](const auto& edge, bool neededByStep = false) {
    if (item.deferredInputsByScope.count(edge.scope)) {
      if (collectDiagnostics) {
        const auto timingIdx = inputTimingIndexByScope.find(edge.scope);
        if (timingIdx == inputTimingIndexByScope.end() ||
            timingIdx->second >= item.inputTimings.size())
          throw std::logic_error("sealed step remote input has no timing record: " + edge.scope);
        startInputFetchTiming(item.role, item.sessionId, item.inputTimings[timingIdx->second]);
      }
      PromptCancellableDependencyIo::PrefetchOperation operation;
      try {
        operation = startRoleInput(*item.io, item.sessionId, edge, true);
      }
      catch (const PromptCancellableDependencyIo::ReadCreditExhausted&) {
        if (neededByStep) throw;
        return false;
      }
      item.deferredInputsByScope.erase(edge.scope);
      const auto inserted = item.pendingInputsByScope.emplace(edge.scope, PendingStepInput{
        std::move(operation.result), std::move(operation.notifyWhenReady),
        std::move(operation.neededByStep)});
      if (!inserted.second)
        throw std::runtime_error("sealed step remote input started twice: " + edge.scope);
    }
    if (neededByStep) {
      const auto pending = item.pendingInputsByScope.find(edge.scope);
      if (pending != item.pendingInputsByScope.end() && pending->second.neededByStep) {
        pending->second.neededByStep->store(true, std::memory_order_relaxed);
      }
    }
    return true;
  };
  const auto prefetchPartial = [&](auto first, std::size_t stepLimit,
                                   const DependencyEdge* admitted = nullptr) {
    if (!cancellable) return;
    std::map<std::string_view, std::size_t> bootstrapReads;
    std::size_t admittedReads = 0;
    std::size_t partialSteps = 0;
    for (auto next = first; next != steps.end() && partialSteps < stepLimit; ++next) {
      const auto nextInputs = inputsByStep.find(next->stepId);
      if (nextInputs == inputsByStep.end()) continue;
      bool hasPartial = false;
      for (const auto index : nextInputs->second) {
        const auto& edge = item.role.inputs[index];
        if (!isWindowedPartial(edge) || !cancellable->supportsPromptPrefetchCancellation(edge))
          continue;
        hasPartial = true;
        if (edge.producerProvider.empty() ||
            (admitted && edge.producerProvider != admitted->producerProvider) ||
            ctx.inputsByScope.count(edge.scope) != 0) {
          continue;
        }
        auto& reads = admitted ? admittedReads : bootstrapReads[edge.producerProvider];
        if (reads == GENERATION_PREFETCH_PER_PRODUCER) {
          if (admitted) return;
          continue;
        }
        // A started read holds its slot until the step admits its contribution.
        ++reads;
        if (item.deferredInputsByScope.count(edge.scope) == 0) continue;
        if (!startDeferred(edge)) {
          // Preserve the Producer's read order even if a later input is smaller.
          if (admitted) return;
          reads = GENERATION_PREFETCH_PER_PRODUCER;
          continue;
        }
        if (item.role.workStatistics) {
          item.role.workStatistics->addCount(admitted ? "tensor.prefetch.afterAdmission"
                                                     : "tensor.prefetch.bootstrap", 1);
        }
        if (admitted) return;
      }
      if (hasPartial) ++partialSteps;
    }
  };
  std::vector<const DependencyEdge*> deferredPrefetchEdges;
  const auto flushDeferredPrefetches = [&](auto fromStep) {
    if (deferredPrefetchEdges.empty()) return;
    for (const auto* admittedEdge : deferredPrefetchEdges) {
      prefetchPartial(fromStep, GENERATION_PREFETCH_STEP_LIMIT - 1, admittedEdge);
    }
    deferredPrefetchEdges.clear();
  };
  const auto releaseStepInputs = [&](const NativeExecutionStepSpec& step, std::size_t stepIndex) {
    item.stepCollectedInputs.erase(step.stepId);
    for (const auto& slot : step.inputSlots) {
      if (slot.source != "LOCAL_STEP") continue;
      const auto key = slot.producerStepId + "\n" + slot.producerSlotId;
      const auto last = lastUseOf.find(key);
      if (last != lastUseOf.end() && last->second == stepIndex) produced.erase(key);
    }
  };
  for (auto stepIt = steps.begin() + static_cast<std::ptrdiff_t>(item.resumeStepIndex);
       stepIt != steps.end(); ++stepIt) {
    const auto& step = *stepIt;
    item.resumeStepIndex = static_cast<std::size_t>(std::distance(steps.begin(), stepIt));
    if (step.unitId != item.role.role) {
      throw std::invalid_argument(
        "sealed step belongs to another unit than the executing role");
    }
    const auto inputsForStep = inputsByStep.find(step.stepId);
    const auto& inputEdges = inputsForStep == inputsByStep.end() ? noEdges : inputsForStep->second;

    // Resolve this step's inputs from the values already produced in this unit.
    // Every remote slot arrives here through the admitted role inputs, which the
    // worker has already validated; matching is by the sealed producer step and
    // slot, never by tensor name.
    //
    // The map outlives one suspension. A step with two remote contributions suspends on the
    // first missing one and resumes on another thread, so anything collected before that
    // suspension has to live on the item: a local map would die with the frame and the earlier
    // contribution would be neither admitted nor pending, which is reported as "never started".
    // Only one step's inputs are ever stored, and they are erased when the step completes.
    const auto [collected, firstVisit] = item.stepCollectedInputs.try_emplace(step.stepId);
    auto& inputs = collected->second;
    if (firstVisit) {
      for (const auto& slot : step.inputSlots) {
        if (slot.producerStepId.empty() || slot.source == "REMOTE_STEP") continue;
        const auto key = slot.producerStepId + "\n" + slot.producerSlotId;
        const auto found = produced.find(key);
        if (found == produced.end())
          throw std::runtime_error("sealed step input was never produced: " + slot.slotId);
        inputs.emplace(slot.slotId, found->second);
      }
      // The coordinator may already have delivered a lineage carrier for this CALL.
      // Admit it once, before any step-scoped read can release the compute lane.
      for (const auto index : inputEdges) {
        const auto& edge = item.role.inputs[index];
        const auto preSatisfied = ctx.inputsByScope.find(edge.scope);
        if (preSatisfied == ctx.inputsByScope.end()) continue;
        if (!inputs.emplace(edge.consumerSlotId,
                            admitPeerContribution(item.role, edge, preSatisfied->second)).second)
          throw std::runtime_error(
            "sealed step has duplicate contributions for one slot: " + edge.consumerSlotId);
      }
    }
    // Remote partials are awaited per step, not up front: a step runs as soon as
    // its own slots are present, which is what lets the peer produce later
    // partials. Awaiting the whole role's inputs first is the deadlock this path
    // exists to remove.
    if (step.operation == "SUM") {
      if (item.role.workStatistics && item.role.workStatistics->epochProfilingEnabled() &&
          item.lastSampledSumStep != item.resumeStepIndex) {
        item.lastSampledSumStep = item.resumeStepIndex;
        const auto arrivedNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch()).count();
        for (const auto index : inputEdges) {
          const auto& edge = item.role.inputs[index];
          const auto pending = item.pendingInputsByScope.find(edge.scope);
          const char* state = "not-started";
          if (ctx.inputsByScope.count(edge.scope) != 0) {
            state = "pre-satisfied";
            item.role.workStatistics->addCount("sumArrival.preSatisfied", 1);
          }
          else if (pending != item.pendingInputsByScope.end() && pending->second.result.valid()) {
            const auto ready = pending->second.result.wait_for(std::chrono::seconds(0)) ==
              std::future_status::ready;
            state = ready ? "future-ready" : "pending";
            item.role.workStatistics->addCount(
              ready ? "sumArrival.futureReady" : "sumArrival.pending", 1);
          }
          else {
            item.role.workStatistics->addCount("sumArrival.notStarted", 1);
          }
          // Future readiness includes exceptional completion. The admission
          // receipt identifies which sampled edges later supplied valid data.
          try {
            logRuntimeTrace("NDNSF_DI_SUM_ARRIVAL steady_ns=" + std::to_string(arrivedNs) +
              " data_name=" + edge.plannedDataName + " scope=" + edge.scope +
              " role=" + edge.consumerRole + " step=" + step.stepId +
              " slot=" + edge.consumerSlotId + " state=" + state);
          }
          catch (...) {
            item.role.workStatistics->addCount("sumArrival.traceUnavailable", 1);
          }
        }
      }
    }
    const bool firstStep = stepIt == steps.begin();
    if (step.operation == "SUM" || item.role.stepScopedDependencyReads ||
        (firstStep && cancellable)) {
      // Start this step's reads together before waiting for any result.
      // The fetch owner still bounds concurrency and validates each slot.
      for (const auto index : inputEdges) {
        const auto& edge = item.role.inputs[index];
        if (ctx.inputsByScope.count(edge.scope) == 0 &&
            item.stepRemoteInputs.count(edge.scope) == 0) {
          startDeferred(edge, true);
        }
      }
    }
    if (firstStep) {
      prefetchPartial(std::next(stepIt), GENERATION_PREFETCH_STEP_LIMIT - 1);
    }
    for (const auto index : inputEdges) {
      const auto& edge = item.role.inputs[index];
      if (ctx.inputsByScope.count(edge.scope) != 0)
        continue;

      TensorBundle bundle;
      const auto resumed = item.stepRemoteInputs.find(edge.scope);
      if (resumed != item.stepRemoteInputs.end()) {
        // The wait callback already admitted this value and stripped its lineage.
        bundle = std::move(resumed->second);
        item.stepRemoteInputs.erase(resumed);
      }
      else {
        startDeferred(edge, true);
        const auto pending = item.pendingInputsByScope.find(edge.scope);
        if (pending == item.pendingInputsByScope.end()) {
          // A contribution collected by an earlier turn is still in this step's inputs.
          if (inputs.count(edge.consumerSlotId) != 0) continue;
          throw std::runtime_error(
            "sealed step remote input was never started: " + edge.scope);
        }
        if (pending->second.result.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
          // On a shared single-thread executor (application executor or 1-worker mode),
          // ready peer completion tasks live in m_wakeup->readyDependencies and can only
          // make progress on this thread. Drain up to a small bounded batch inline first
          // so we avoid both a self-blocking sleep and an unnecessary suspend/resume.
          if (m_useApplicationExecutor || m_workers.size() <= 1) {
            constexpr std::size_t kMaxInlineDependencyDrains = 4;
            for (std::size_t drained = 0;
                 drained < kMaxInlineDependencyDrains &&
                 pending->second.result.wait_for(std::chrono::seconds(0)) !=
                   std::future_status::ready;
                 ++drained) {
              std::optional<DependencyReadyTask> readyTask;
              {
                std::lock_guard<std::mutex> lock(m_wakeup->mutex);
                if (m_wakeup->stopping || m_wakeup->readyDependencies.empty()) break;
                auto& queue = m_wakeup->readyDependencies;
                auto next = queue.begin();
                if (m_wakeup->mayBypassReadyDependency) {
                  const auto needed = std::find_if(queue.begin(), queue.end(),
                    [] (const auto& candidate) {
                      return candidate.neededByStep &&
                        candidate.neededByStep->load(std::memory_order_relaxed);
                    });
                  if (needed != queue.end()) next = needed;
                }
                m_wakeup->mayBypassReadyDependency = next == queue.begin();
                readyTask = std::move(*next);
                queue.erase(next);
              }
              try {
                readyTask->run();
              }
              catch (...) {
                logRuntimeWarn("Provider dependency completion task failed");
              }
            }
          }
          if (pending->second.result.wait_for(std::chrono::seconds(0)) !=
              std::future_status::ready) {
            // Only perform a bounded sleep-wait when separate threads can resolve the
            // future; sleeping on a shared single-thread executor stalls the very thread
            // that must run incoming dependency completions.
            const bool canBurstWait = !m_useApplicationExecutor && m_workers.size() > 1;
            constexpr auto burstWait = std::chrono::microseconds(250);
            if (!canBurstWait ||
                pending->second.result.wait_for(burstWait) != std::future_status::ready) {
              flushDeferredPrefetches(std::next(stepIt));
              // Keep the compute lane available to the unit that can produce this input.
              borrowAndSuspendOnEdge(item, edge, std::move(pending->second));
              return std::nullopt;
            }
          }
        }
        checkStepInputCurrent(item, edge);
        bundle = admitFetchedStepInput(item, edge, pending->second.result.get());
        item.pendingInputsByScope.erase(pending);
      }
      checkStepInputCurrent(item, edge);
      if (!inputs.emplace(edge.consumerSlotId, std::move(bundle)).second) {
        throw std::runtime_error(
          "sealed step has duplicate contributions for one slot: " + edge.consumerSlotId);
      }
      if (cancellable && isWindowedPartial(edge) &&
          cancellable->supportsPromptPrefetchCancellation(edge)) {
        // Defer starting the next-layer speculative prefetch until after the
        // following CALL_SUBGRAPH publishes its partial, overlapping fetch
        // setup with network transit instead of delaying ortRunBegin/publish.
        deferredPrefetchEdges.push_back(&edge);
      }
      const auto timingIdx = inputTimingIndexByScope.find(edge.scope);
      if (item.role.workStatistics && timingIdx != inputTimingIndexByScope.end() &&
          timingIdx->second < item.inputTimings.size() &&
          item.inputTimings[timingIdx->second].transferObservation) {
        const auto& timing = item.inputTimings[timingIdx->second];
        const auto toNs = [] (std::chrono::steady_clock::time_point time) {
          return std::chrono::duration_cast<std::chrono::nanoseconds>(
            time.time_since_epoch()).count();
        };
        item.role.workStatistics->observeTransfer(*timing.transferObservation,
          item.role.inferenceEpoch, toNs(timing.prefetchStartedAt),
          toNs(timing.fetchCompletedAt), toNs(std::chrono::steady_clock::now()),
          NativeTransferPoint::WORKER_INPUT);
      }
    }
    // Finite V2 network plans bind epoch inputs to a certified application
    // endpoint. A similarly named peer value cannot supply a missing port there.
    for (const auto& slot : step.inputSlots) {
      if (slot.source != "EPOCH_INPUT") continue;
      const auto bindInput = [&] (const TensorBundle& bundle) {
        if (!isEncodedTensorBundle(bundle.payload)) {
          return bundle.name == slot.slotId && inputs.emplace(slot.slotId, bundle).second;
        }
        auto tensors = decodeTensorBundle(bundle.payload, ctx.workStatistics);
        try {
          auto tensor = findTensor(std::move(tensors), slot.slotId);
          return inputs.emplace(slot.slotId,
            makeEncodedTensorBundle(slot.slotId, {std::move(tensor)})).second;
        }
        catch (const std::out_of_range&) {
          return false;
        }
      };
      if (requestEdge != item.role.inputs.end()) {
        const auto requestInput = ctx.inputsByScope.find(requestEdge->scope);
        if (requestInput == ctx.inputsByScope.end() || !bindInput(requestInput->second)) {
          throw std::runtime_error("DI_INPUT_APPLICATION_PORT_MISSING: " + slot.slotId);
        }
        continue;
      }
      if (const auto direct = ctx.inputsByScope.find(slot.slotId);
          direct != ctx.inputsByScope.end()) {
        inputs.emplace(slot.slotId, direct->second);
        continue;
      }
      for (const auto& admitted : ctx.inputsByScope) {
        if (bindInput(admitted.second)) break;
      }
    }
    if (step.operation == "SUM") {
      const auto views = sealedSumContributions(step, inputs, item.role.stepPlanVersion,
                                               item.role.workStatistics);
      auto output = sumTensorBundleViews(step.outputSlots.front().slotId, views,
                                        item.role.workStatistics);
      if (item.role.observeReduction) {
        if (item.executionGuard) item.executionGuard();
        item.role.observeReduction(ctx, output);
      }
      produced.emplace(step.stepId + "\n" + step.outputSlots.front().slotId, std::move(output));
      releaseStepInputs(step, item.resumeStepIndex);
      continue;
    }

    if (step.operation != "CALL_SUBGRAPH") {
      throw std::invalid_argument("sealed step has an unsupported operation");
    }

    if (const auto* interval = item.runner->stepInterval();
        interval != nullptr && interval->firstStep == step.stepId) {
      flushDeferredPrefetches(std::next(stepIt));
      runSealedInterval(item, *interval, ctx, inputs,
        [&](std::size_t next, const DependencyEdge& edge) {
          prefetchPartial(steps.begin() + static_cast<std::ptrdiff_t>(next),
                          GENERATION_PREFETCH_STEP_LIMIT - 1, &edge);
        }, runtimeTimingEnabled);
      break;
    }

    // One runner call for exactly this step. The context names the step and its
    // slot values, so the adapter resolves its entry from the sealed table rather
    // than deciding anything about ordering.
    stepContext.activeStep =
      std::shared_ptr<const NativeExecutionStepSpec>(item.role.steps, &step);
    stepContext.stepInputsBySlot = std::move(inputs);
    if (item.executionGuard) item.executionGuard();
    const auto outputs = item.runner->run(stepContext);
    stepContext.stepInputsBySlot.clear();
    const auto stepOutputReadyAt = collectDiagnostics ? std::chrono::steady_clock::now() :
      std::chrono::steady_clock::time_point{};
    // Carry this step's own backend call forward. Reading the runner's latest snapshot at the end
    // of the unit only ever yields the last entry's timing, so a 28-layer unit reported one layer's
    // ORT as its cost; the consumer needs each step.
    if (auto lastExecution = collectDiagnostics ? item.runner->lastBackendExecution() :
        std::nullopt; lastExecution && lastExecution->matches(stepContext)) {
      StepBackendTiming recorded;
      recorded.stepId = step.stepId;
      recorded.entryId = step.artifactEntry;
      recorded.operation = step.operation;
      recorded.execution = std::move(*lastExecution);
      item.stepBackendTimings.push_back(std::move(recorded));
    }
    if (item.executionGuard) item.executionGuard();

    // A step's output is keyed by its own declared slot, so the next step can
    // bind it without knowing the adapter's internal naming.
    for (const auto& slot : step.outputSlots) {
      const auto found = outputs.find(slot.slotId);
      if (found == outputs.end()) {
        // Name the step and everything the adapter did return. Without them the message
        // points at a slot id with no way to tell which entry lost the binding.
        std::string returned;
        for (const auto& item : outputs) {
          if (!returned.empty()) returned += ',';
          returned += item.first;
        }
        throw std::runtime_error(
          "sealed step did not produce its declared output: " + slot.slotId +
          " step=" + step.stepId + " returned={" + returned + "}");
      }
      produced.emplace(step.stepId + "\n" + slot.slotId, found->second);
    }
    releaseStepInputs(step, item.resumeStepIndex);
    // Keep the decode-state successors the adapter returned. They are not step slots
    // -- the runtime packs state from the result by tensor name -- so dropping them
    // here would make every epoch report a missing state output even though the
    // adapter produced it. Only declared state names are kept, so an adapter cannot
    // smuggle an undeclared scope into the result.
    if (!stateOutputNameSet.empty()) {
      for (const auto& entry : outputs) {
        if (stateOutputNameSet.count(entry.first) != 0) {
          stateScopes.emplace(entry.first, entry.second);
        }
      }
    }

    // Publish this step's remote partial now, not after the unit finishes. A peer
    // waiting for this contribution would otherwise wait for work that itself
    // waits on the peer. The scope is recorded so the final pass does not publish
    // the same object twice.
    const auto stepEdges = outputsByStep.find(step.stepId);
    const auto& outputEdges = stepEdges != outputsByStep.end() ? stepEdges->second : noEdges;
    for (const auto edgeIndex : outputEdges) {
      const auto& edge = item.role.outputs[edgeIndex];
      const auto key = step.stepId + "\n" + edge.producerSlotId;
      const auto value = produced.find(key);
      if (value == produced.end()) {
        throw std::runtime_error(
          "sealed step output edge has no produced value: " + edge.scope);
      }
      auto bound = preparePeerOutput(value->second, item.role, edge, value->second.name, {},
                                     &stateOutputNameSet);
      publishPeerOutput(item, edge, bound, stepOutputReadyAt, runtimeTimingEnabled);
    }
    // Issue any deferred next-layer prefetches now that our partial is on the wire.
    flushDeferredPrefetches(std::next(stepIt));
    // Every peer edge from this CALL has committed by this point. A slot
    // without a future local read or a requested result can now be released.
    for (const auto& slot : step.outputSlots) {
      const auto key = step.stepId + "\n" + slot.slotId;
      if (edgeKeys.count(key) != 0 && lastUseOf.count(key) == 0) produced.erase(key);
    }
  }
  flushDeferredPrefetches(steps.end());

  // Unpublished edges still need a value for the final publication pass.
  for (const auto& edge : item.role.outputs) {
    if (item.publishedScopes.count(edge.scope) != 0 && !keepPublishedOutput(edge)) continue;
    const auto key = edge.producerStepId + "\n" + edge.producerSlotId;
    const auto found = produced.find(key);
    if (found == produced.end()) {
      throw std::runtime_error(
        "sealed unit did not produce a declared output edge: " + edge.scope);
    }
    result.outputsByScope.emplace(edge.scope, found->second);
  }

  // Decode-state successors travel under their own names, before the terminal-value
  // exposure, so the runtime finds them by tensor name.
  for (auto& item : stateScopes)
    result.outputsByScope.emplace(item.first, std::move(item.second));

  // Surface terminal step values that no edge carries. A sharded unit's head
  // produces logits that no peer consumes -- the sampler reads them -- and relying
  // on an output edge would require inventing a consumer that does not exist. Only
  // values with no consumer inside this unit are surfaced, so intermediate
  // activations stay out of the result.
  for (const auto& step : steps) {
    for (const auto& slot : step.outputSlots) {
      const auto key = step.stepId + "\n" + slot.slotId;
      if (lastUseOf.count(key) != 0) continue;
      if (edgeKeys.count(key) != 0) continue;
      const auto found = produced.find(key);
      if (found == produced.end()) continue;
      // Keyed by slot id so a reader finds it by the name the template declared.
      result.outputsByScope.emplace(slot.slotId, found->second);
    }
  }
  return result;
}

std::optional<ProviderRoleResult>
ProviderRoleWorker::runReadyRole(WorkItem& item)
{
  NativeWorkScope roleWork(item.role.workStatistics, "role-worker",
                          NativeWorkKind::UNCLASSIFIED, item.role.inferenceEpoch);
  if (item.executionGuard) item.executionGuard();
  if (const auto* timing = std::getenv("NDNSF_DI_RUNTIME_TIMING");
      timing != nullptr && *timing != '\0' && *timing != '0') {
    logRuntimeTrace("NDNSF_DI_WORKER event=run_ready role=" + item.role.role);
  }
  if (item.collective.has_value()) {
    const auto& binding = *item.collective;
    std::lock_guard<std::mutex> collectiveLock(m_collectiveMutex);
    const auto state = binding.runtime->snapshot();
    if (state.state != CollectiveRuntimeState::Running) {
      throw std::runtime_error(
        "collective role released outside RUNNING state: " + state.lastError);
    }
  }
  const bool collectDiagnostics = item.role.collectWorkerDiagnostics;
  const auto workerStartedAt = collectDiagnostics ? std::chrono::steady_clock::now() :
    std::chrono::steady_clock::time_point{};
  const auto requestId = timelineRequestId(item.role.requestId, item.sessionId);
  logDiTimelineTrace(
    "di-provider", "role_queue_exit", requestId,
    {{"sessionId", item.sessionId},
     {"role", item.role.role},
     {"attemptEpoch", std::to_string(item.role.attemptEpoch)}});
  const auto& inputsByScope = item.initialInputsByScope;

  auto runner = item.runner;
  auto automaticBinding = item.role.automaticBinding;
  if (!runner) {
    logDiTimelineTrace(
      "di-provider", "role_preparation_start", requestId,
      {{"sessionId", item.sessionId},
       {"role", item.role.role},
       {"inferenceEpoch", std::to_string(item.role.inferenceEpoch)},
       {"providerBootId", item.role.candidateDecodeStateIdentity ?
                            item.role.candidateDecodeStateIdentity->providerBootId : "none"},
       {"attemptEpoch", std::to_string(item.role.attemptEpoch)}});
    auto prepared = item.prepareRunner();
    runner = std::move(prepared.runner);
    if (automaticBinding && prepared.automaticBinding &&
        automaticBinding != prepared.automaticBinding)
      throw std::runtime_error("AUTOMATIC_REQUEST_BINDING_OWNER_MISMATCH");
    if (prepared.automaticBinding)
      automaticBinding = std::move(prepared.automaticBinding);
    if (!runner) {
      throw std::runtime_error(
        "Provider role preparation returned no NativeModelRunner");
    }
    // Record the prepared runner on the item as well. Every later consumer reads
    // `item.runner` -- the sealed-step path among them -- so leaving the prepared
    // value only in this local would make a lazily prepared step-carrying role fail
    // with "requires a prepared runner" even though preparation succeeded.
    item.runner = runner;
    logDiTimelineTrace(
      "di-provider", "role_preparation_done", requestId,
      {{"sessionId", item.sessionId},
       {"role", item.role.role},
       {"inferenceEpoch", std::to_string(item.role.inferenceEpoch)},
       {"providerBootId", item.role.candidateDecodeStateIdentity ?
                            item.role.candidateDecodeStateIdentity->providerBootId : "none"},
       {"attemptEpoch", std::to_string(item.role.attemptEpoch)}});
  }

  if (item.executionGuard) item.executionGuard();
  ProviderRoleResult result;
  result.runner = runner;
  result.transferBudget.snapshotIdentity = item.sessionId + "|" +
    item.role.requestId + "|" + std::to_string(item.role.inferenceEpoch) +
    "|" + std::to_string(item.role.attemptEpoch);
  result.runnerSupportsOpaqueStateHandles = runner->supportsOpaqueStateHandles();
  if (collectDiagnostics) {
    result.timing.role = item.role.role;
    result.timing.queuedAt = item.queuedAt;
    result.timing.workerStartedAt = workerStartedAt;
    result.timing.startedAt = std::chrono::steady_clock::now();
  }
  const bool firstTurn = !item.inputsBound;
  item.inputsBound = true;
  const bool sealedTemplate = item.role.steps && !item.role.steps->empty();
  const bool chunkedPrefill = !item.role.prefillInputs.empty() || !item.role.prefillOutputs.empty();
  const bool reuseBoundStepContext =
    !firstTurn && sealedTemplate && item.boundStepContext.has_value();

  RoleExecutionContext localCtx;
  RoleExecutionContext* activeCtx = nullptr;
  bool hasStreamSideEffect = static_cast<bool>(item.eventSink);
  bool canReuseOutputs = false;

  if (reuseBoundStepContext) {
    activeCtx = &(*item.boundStepContext);
    result.automaticBinding = activeCtx->automaticBinding;
    if (item.exactForwardKey) {
      result.exactForwardCacheKey = *item.exactForwardKey;
    }
    if (item.executionGuard) {
      NativeWorkScope guardWork(item.role.workStatistics, "role-input-authorization",
                                NativeWorkKind::UNCLASSIFIED);
      item.executionGuard();
    }
  }
  else {
    NativeWorkScope inputWork(item.role.workStatistics, "role-input-bind", NativeWorkKind::LOCAL);
    RoleExecutionContext& ctx = localCtx;
    if (item.role.captureBackendTensors && item.role.ggufBlockCaptureBytes) {
      result.backendBlocks = std::make_shared<GgufBlockWriter>(item.role.ggufBlockCaptureBytes);
      ctx.observeBackendTensor = [blocks = result.backendBlocks] (const NamedTensorView& tensor) {
        if (tensor.elementType != TensorElementType::Float32 &&
            tensor.elementType != TensorElementType::Int32) {
          throw std::invalid_argument("invalid GGUF observation type");
        }
        const auto* type = tensor.elementType == TensorElementType::Int32 ? "int32" : "float32";
        blocks->appendBytes(tensor.name, type, tensor.shape,
                            tensor.payload.data(), tensor.payload.size());
      };
    }
    else if (item.role.captureBackendTensors) {
      ctx.observeBackendTensor = [&, remaining = std::size_t{32U * 1024U * 1024U}]
        (const NamedTensorView& tensor) mutable {
        if (result.backendTensors.size() == 256 || tensor.payload.empty() ||
            tensor.payload.size() > remaining) {
          throw std::runtime_error("native backend diagnostics exceed the epoch budget");
        }
        result.backendTensors.push_back({tensor.name, tensor.elementType, tensor.shape,
                                        {tensor.payload.begin(), tensor.payload.end()}});
        remaining -= tensor.payload.size();
      };
    }
    ctx.automaticBinding = std::move(automaticBinding);
    result.automaticBinding = ctx.automaticBinding;
    ctx.executionGuard = item.executionGuard;
    ctx.workStatistics = item.role.workStatistics;
    ctx.sessionId = item.sessionId;
    ctx.role = item.role.role;
    ctx.requestId = item.role.requestId;
    ctx.providerBootId = item.role.candidateDecodeStateIdentity ?
      item.role.candidateDecodeStateIdentity->providerBootId : item.role.providerBootId;
    if (ctx.providerBootId.empty()) ctx.providerBootId = "none";
    ctx.attemptEpoch = item.role.attemptEpoch;
    ctx.inferenceEpoch = item.role.inferenceEpoch;
    ctx.streamingStateExecution = item.role.streamingStateExecution;
    ctx.generationLineage = item.role.generationLineage;
    if (item.role.candidateDecodeStateIdentity) {
      const auto current =
        item.role.candidateDecodeStateIdentity->prefixTokenCount;
      std::uint32_t previous = 0;
      if (item.role.predecessorDecodeStateIdentity) {
        previous = item.role.predecessorDecodeStateIdentity->prefixTokenCount;
      }
      else if (item.role.conversationStateBinding) {
        previous =
          item.role.conversationStateBinding->identity.prefixTokenCount;
      }
      if (current <= previous) {
        throw std::logic_error(
          "Provider generation input token count is not a strict prefix extension");
      }
      ctx.generationInputTokenCount = current - previous;
    }
    if (!chunkedPrefill) ctx.inputsByScope = inputsByScope;
    ctx.streamEventSink = item.eventSink;
    if (item.eventSink && item.executionGuard) {
      ctx.streamEventSink = [sink = item.eventSink, guard = item.executionGuard] (const auto& payload) {
        guard();
        return sink(payload);
      };
    }
    // A step-carrying unit admits each remote input when the step that needs it
    // runs, so requiring every declared input here would reintroduce the wait-all
    // gate this path exists to remove. Each awaited bundle is validated at that
    // point instead, so an unvalidated input still cannot reach a step.
    const bool stepsAwaitTheirOwnInputs = sealedTemplate;
    for (const auto& edge : item.role.inputs) {
      const auto input = inputsByScope.find(edge.scope);
      if (input == inputsByScope.end()) {
        if (stepsAwaitTheirOwnInputs ||
            (chunkedPrefill && item.nextPrefillChunk != 0 && edge.prefillChunk))
          continue;
        throw std::runtime_error(
          "Provider role is missing a declared input: " + edge.scope);
      }
      validateAdmittedTensorBundleForEdge(edge, input->second);
      ctx.inputEdgesByScope.emplace(edge.scope, edge);
    }
    if (std::getenv("NDNSF_DI_RUNTIME_TIMING") != nullptr) {
      NativeWorkScope traceWork(item.role.workStatistics, "role-input-trace",
                                NativeWorkKind::UNCLASSIFIED);
      logRuntimeTrace("NDNSF_DI_WORKER event=inputs_validated role=" + item.role.role);
    }

    // Automatic admission is request-owned and must run even for equal bytes.
    // Reuse the immutable model/session, not an unchecked prior execution.
    if (!ctx.automaticBinding) {
      if (!item.exactForwardKey) {
        NativeWorkScope keyWork(item.role.workStatistics, "role-exact-forward-cache-key",
                                NativeWorkKind::LOCAL);
        item.exactForwardKey = exactForwardCacheKeyFor(item, runner.get(), inputsByScope);
      }
      result.exactForwardCacheKey = *item.exactForwardKey;
    }
    if (std::getenv("NDNSF_DI_RUNTIME_TIMING") != nullptr) {
      NativeWorkScope traceWork(item.role.workStatistics, "role-input-trace",
                                NativeWorkKind::UNCLASSIFIED);
      logRuntimeTrace("NDNSF_DI_WORKER event=cache_key role=" + item.role.role);
    }
    // A streamed terminal runner has an externally visible side effect: it
    // submits token/event payloads through the sink. Reusing only its Tensor
    // outputs would suppress those events on a retry and could turn a complete
    // transcript into the legacy single-final-event fallback. Keep this cache
    // limited to pure dependency-producing executions.
    if (item.executionGuard) {
      NativeWorkScope guardWork(item.role.workStatistics, "role-input-authorization",
                                NativeWorkKind::UNCLASSIFIED);
      item.executionGuard();
    }
    canReuseOutputs = !ctx.automaticBinding && !hasStreamSideEffect &&
      !item.role.streamingStateExecution && !item.role.generationLineage && !sealedTemplate;
    if (chunkedPrefill) ctx.inputsByScope = std::move(item.initialInputsByScope);
    if (sealedTemplate && !item.role.captureBackendTensors) {
      ctx.roleSteps = item.role.steps;
      if (item.role.generationLineage)
        ctx.streamEventSink = {};
      item.boundStepContext.emplace(std::move(ctx));
      activeCtx = &(*item.boundStepContext);
    }
    else {
      activeCtx = &localCtx;
    }
    inputWork.finish();
  }
  RoleExecutionContext& ctx = *activeCtx;
  if (firstTurn && item.role.workStatistics) {
    const auto admitted = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
    for (const auto& timing : item.inputTimings) {
      if (!timing.transferObservation ||
          (sealedTemplate && !timing.preSatisfied))
        continue;
      // A coordinator-supplied bundle has already completed its fetch.
      // These worker timestamps describe consumption, not that earlier I/O.
      item.role.workStatistics->observeTransfer(*timing.transferObservation,
        item.role.inferenceEpoch,
        timing.preSatisfied ? 0 : std::chrono::duration_cast<std::chrono::nanoseconds>(
          timing.prefetchStartedAt.time_since_epoch()).count(),
        timing.preSatisfied ? 0 : std::chrono::duration_cast<std::chrono::nanoseconds>(
          timing.fetchCompletedAt.time_since_epoch()).count(), admitted,
        NativeTransferPoint::WORKER_INPUT);
    }
  }
  if (canReuseOutputs) {
    result.outputsByScope = getCachedOutputs(result.exactForwardCacheKey);
  }
  result.exactForwardCacheHit = !result.outputsByScope.empty();
  if (!result.exactForwardCacheHit) {
#ifdef NDNSF_DI_EXPERIMENT_FAULTS
    NativeFaultInjection::instance().checkpoint(
      NativeFaultPoint::BeforeCompute, item.role.role, item.sessionId);
#endif
    logDiTimelineTrace(
      "di-provider", "role_compute_start", requestId,
      {{"sessionId", item.sessionId},
       {"role", item.role.role},
       {"inferenceEpoch", std::to_string(item.role.inferenceEpoch)},
       {"providerBootId", item.role.candidateDecodeStateIdentity ?
                            item.role.candidateDecodeStateIdentity->providerBootId : "none"},
       {"attemptEpoch", std::to_string(item.role.attemptEpoch)}});
    // The epoch coordinator owns the authenticated generation loop.  Its
    // lineage-bearing work items represent exactly one epoch, so invoking a
    // runner's full streamed loop here would generate the whole transcript
    // once per epoch and duplicate token events.  Direct streamed requests
    // (which have no coordinator lineage) retain the incremental runner path.
    const bool coordinatorOwnsStreaming = item.role.generationLineage.has_value();
    NativeWorkScope adapterWork(item.role.workStatistics, "role-adapter",
                               NativeWorkKind::UNCLASSIFIED);
    // A sealed tensor-parallel unit runs its template instead of making one
    // whole-role call. The template is validated and its steps belong to this
    // role, so the runner is invoked once per step rather than once per unit.
    const bool sealedSteps = item.role.steps && !item.role.steps->empty();
    if (sealedSteps) {
      auto stepped = runSealedSteps(ctx, item);
      if (!stepped) return std::nullopt;
      result.outputsByScope = std::move(stepped->outputsByScope);
      // The early partials were published inside the template runner, so their timing records are
      // there rather than here. Dropping them made the ledger claim a step partial was never sent
      // even though the transport had carried it -- my first version of this change recorded them
      // into a result object that was then discarded.
      // Both ledgers accumulate on the WorkItem, not on the returned result. The template runner
      // builds a fresh local result on every resumed invocation, so a record kept there survives
      // only if that invocation happens to be the last one -- which is why an earlier version of
      // this change reported zero early partials.
      result.outputTimings = std::move(item.outputTimings);
      result.stepBackendTimings = std::move(item.stepBackendTimings);
      if (std::getenv("NDNSF_DI_RUNTIME_TIMING") != nullptr) {
        logRuntimeTrace("NDNSF_DI_WORKER event=runner_steps role=" + item.role.role);
      }
    }
    else if (chunkedPrefill) {
      auto chunked = runPrefillChunks(item, ctx);
      if (!chunked) return std::nullopt;
      result.outputsByScope = std::move(*chunked);
      result.outputTimings = std::move(item.outputTimings);
      result.additionalPrefillInputExtent = item.additionalPrefillInputExtent;
    }
    else if (hasStreamSideEffect && !coordinatorOwnsStreaming) {
      if (std::getenv("NDNSF_DI_RUNTIME_TIMING") != nullptr) {
        logRuntimeTrace("NDNSF_DI_WORKER event=runner_streamed role=" + item.role.role);
      }
      if (item.executionGuard) item.executionGuard();
      const auto streamedOutputs = runner->runStreamed(ctx);
      if (item.executionGuard) item.executionGuard();
      result.outputsByScope = streamedOutputs.has_value()
        ? *streamedOutputs : runner->run(ctx);
    }
    else {
      if (std::getenv("NDNSF_DI_RUNTIME_TIMING") != nullptr) {
        logRuntimeTrace("NDNSF_DI_WORKER event=runner_run role=" + item.role.role);
      }
      if (item.executionGuard) item.executionGuard();
      result.outputsByScope = runner->run(ctx);
    }
    if (std::getenv("NDNSF_DI_RUNTIME_TIMING") != nullptr) {
      logRuntimeTrace("NDNSF_DI_WORKER event=runner_done role=" + item.role.role);
    }
    logDiTimelineTrace(
      "di-provider", "role_compute_done", requestId,
      {{"sessionId", item.sessionId},
       {"role", item.role.role},
       {"inferenceEpoch", std::to_string(item.role.inferenceEpoch)},
       {"providerBootId", item.role.candidateDecodeStateIdentity ?
                            item.role.candidateDecodeStateIdentity->providerBootId : "none"},
       {"attemptEpoch", std::to_string(item.role.attemptEpoch)}});
    if (item.executionGuard) item.executionGuard();
    if (canReuseOutputs) {
      putCachedOutputs(result.exactForwardCacheKey, result.outputsByScope);
    }
  }
  if (item.executionGuard) item.executionGuard();
  result.executionEvidence = runner->executionEvidenceSnapshot();
  if (result.executionEvidence) {
    if (item.role.generationLineage) {
      result.executionEvidence->planDigest = item.role.generationLineage->planDigest;
    }
    bindExecutionObservation(*result.executionEvidence,
                             item.role.requestId, item.role.attemptEpoch,
                             result.exactForwardCacheHit);
  }
  if (collectDiagnostics) result.runtimeMetrics = runner->runtimeMetricsSnapshot();
  if (result.runtimeMetrics && result.runtimeMetrics->lastBackendExecution &&
      (result.exactForwardCacheHit || !result.runtimeMetrics->lastBackendExecution->matches(ctx))) {
    // Another serialized caller may have advanced a shared runner's snapshot.
    // A cached result did not run the backend either. Never charge either call.
    result.runtimeMetrics->lastBackendExecution.reset();
  }
  if (item.role.streamingStateExecution &&
      !result.runnerSupportsOpaqueStateHandles) {
    // Capture the state successor before the dependency publication loop
    // removes Provider-local tensors from a bundle.  Qwen's assembled output
    // scope is intentionally the same as its pipeline edge scope, so keeping
    // only outputsByScope would overwrite the state-bearing bundle before the
    // outer NativeProviderRuntime can stage its decode-state transaction.
    result.providerDecodeState = providerDecodeStateFromOutputs(
      result.outputsByScope, item.role, *runner, ctx);
  }
  if (item.role.streamingStateExecution &&
      runner->supportsOpaqueStateHandles()) {
    if (const auto handle = runner->stateHandleSnapshot(item.sessionId)) {
      handle->validate();
      if (handle->sessionId != item.sessionId || handle->role != item.role.role) {
        throw std::runtime_error(
          "PROVIDER_OPAQUE_STATE_HANDLE_BINDING_MISMATCH");
      }
      result.stateHandle = *handle;
    }
  }

  const auto outputReadyAt = collectDiagnostics ? std::chrono::steady_clock::now() :
    std::chrono::steady_clock::time_point{};
  NativeWorkScope outputWork(item.role.workStatistics, "role-output-pack", NativeWorkKind::LOCAL);
  std::vector<std::pair<DependencyEdge, TensorBundle>> stagedOutputs;
  stagedOutputs.reserve(item.role.outputs.size());
  std::map<ndn::Name, const DependencyEdge*> legacyPublications;
  for (const auto& edge : item.role.outputs) {
    // Already sent by the step that produced it. Skipping here is what keeps the
    // transport from receiving the same object twice, and it is also why the final
    // pass must not re-validate an edge whose bundle was already accepted.
    if (item.publishedScopes.count(edge.scope) != 0) continue;
    // The unsealed plan expands one dependency into one edge per consumer.
    // A legacy named publication under one collaboration scope is shared by
    // those consumers. Sealed and generation-bound edges have their own
    // recipient and lineage contracts.
    if (!sealedTemplate && !item.role.streamingStateExecution &&
        !item.role.generationLineage && !edge.declaredByV3 && !edge.useNdnsfDataV1 &&
        edge.endpointDigest.empty() && edge.redistributions.empty() &&
        !edge.plannedDataName.empty()) {
      auto [entry, first] = legacyPublications.emplace(ndn::Name(edge.plannedDataName), &edge);
      if (!first) {
        const auto& previous = *entry->second;
        if (edge.scope != previous.scope || edge.transportScope != previous.transportScope ||
            edge.producerRole != previous.producerRole ||
            edge.producerProvider != previous.producerProvider ||
            edge.topicPrefix != previous.topicPrefix || edge.tensors != previous.tensors ||
            edge.bundleTensorNames != previous.bundleTensorNames ||
            edge.expectedSegments != previous.expectedSegments ||
            edge.expectedBytes != previous.expectedBytes ||
            edge.operationKind != previous.operationKind ||
            edge.round != previous.round || edge.microbatch != previous.microbatch) {
          throw std::invalid_argument("conflicting legacy publication for one Data name");
        }
        continue;
      }
    }
    for (const auto& tensor : edge.tensors) {
      if (std::find(item.role.stateOutputNames.begin(),
                    item.role.stateOutputNames.end(), tensor) !=
          item.role.stateOutputNames.end()) {
        throw std::logic_error(
          "planned dependency explicitly names Provider-local decode state");
      }
    }
    for (const auto& tensor : edge.bundleTensorNames) {
      if (std::find(item.role.stateOutputNames.begin(),
                    item.role.stateOutputNames.end(), tensor) !=
          item.role.stateOutputNames.end()) {
        throw std::logic_error(
          "planned dependency bundle explicitly names Provider-local decode state");
      }
    }
    if (item.role.generationLineage) {
      const auto& lineage = *item.role.generationLineage;
      if (lineage.requestId != item.role.requestId ||
          lineage.attemptEpoch != item.role.attemptEpoch ||
          lineage.inferenceEpoch != item.role.inferenceEpoch) {
        throw std::logic_error(
          "role generation lineage does not match the execution epoch");
      }
      if (edge.producerRole.empty() || edge.producerRole != item.role.role) {
        throw std::logic_error(
          "generation lineage output edge producer role is not the executing role: " +
          item.role.role + " operation=" + edge.operationKind +
          " scope=" + edge.scope + " producer=" + edge.producerRole +
          " consumer=" + edge.consumerRole);
      }
    }
    auto bundle = outputForEdge(result.outputsByScope, edge, item.role);
    validateTensorBundleForEdge(edge, bundle, false);
    stagedOutputs.emplace_back(edge, std::move(bundle));
  }
  outputWork.finish();
  std::stable_partition(stagedOutputs.begin(), stagedOutputs.end(), [](const auto& staged) {
    return staged.first.segmentManifest.has_value();
  });
  if (collectDiagnostics) result.outputTimings.reserve(item.role.outputs.size());
  for (auto& staged : stagedOutputs) {
    const auto& edge = staged.first;
#ifdef NDNSF_DI_EXPERIMENT_FAULTS
    NativeFaultInjection::instance().checkpoint(
      NativeFaultPoint::BeforePublish, item.role.role, item.sessionId);
#endif
    NativeWorkScope stageWork(item.role.workStatistics, "role-output-stage", NativeWorkKind::LOCAL);
    auto& bundle = result.outputsByScope[edge.scope];
    bundle = std::move(staged.second);
    if (collectDiagnostics)
      completeStageTransferObservation(edge, bundle, "send");
    // A final-token state-only pass must carry the real activation to the
    // next role, but only after the coordinator commits this role's state.
    // The already validated, lineage-bound bundle is returned for that step.
    if (item.role.generationLineage &&
        item.role.generationLineage->transitionKind ==
          GenerationEpochLineageV1::CHECKPOINT_FINALIZE) {
      if (!collectDiagnostics) continue;
      OutputPublishTiming timing;
      timing.producerRole = edge.producerRole;
      timing.scope = edge.scope;
      timing.plannedDataName = edge.plannedDataName;
      timing.plannedSegmentNames = plannedSegmentNamesForEdge(edge);
      timing.expectedSegments = edge.expectedSegments;
      timing.expectedBytes = edge.expectedBytes;
      timing.bytes = stagedWireBytes(bundle);
      timing.transferObservation = bundle.transferObservation;
      timing.outputReadyAt = outputReadyAt;
      timing.publishDoneAt = outputReadyAt;
      timing.publishDeferred = true;
      result.outputTimings.push_back(std::move(timing));
      continue;
    }
    stageWork.finish();
    if (collectDiagnostics) {
      logDiTimelineTrace(
        "di-provider", "dependency_publish_start", requestId,
        {{"sessionId", item.sessionId},
         {"role", item.role.role},
         {"scope", edge.scope},
         {"inferenceEpoch", std::to_string(item.role.inferenceEpoch)},
         {"providerBootId", item.role.candidateDecodeStateIdentity ?
                              item.role.candidateDecodeStateIdentity->providerBootId : "none"},
         {"attemptEpoch", std::to_string(item.role.attemptEpoch)}});
    }
    if (item.executionGuard) item.executionGuard();
    const auto publishStartedAt = collectDiagnostics ? std::chrono::steady_clock::now() :
      std::chrono::steady_clock::time_point{};
    item.io->publishOutput(item.sessionId, edge, bundle);
    if (!collectDiagnostics) continue;
    const auto publishDoneAt = std::chrono::steady_clock::now();
    logDiTimelineTrace(
      "di-provider", "dependency_publish_done", requestId,
      {{"sessionId", item.sessionId},
       {"role", item.role.role},
       {"scope", edge.scope},
       {"inferenceEpoch", std::to_string(item.role.inferenceEpoch)},
       {"providerBootId", item.role.candidateDecodeStateIdentity ?
                            item.role.candidateDecodeStateIdentity->providerBootId : "none"},
       {"attemptEpoch", std::to_string(item.role.attemptEpoch)}});

    OutputPublishTiming timing;
    timing.producerRole = edge.producerRole;
    timing.scope = edge.scope;
    timing.plannedDataName = edge.plannedDataName;
    timing.plannedSegmentNames = plannedSegmentNamesForEdge(edge);
    timing.expectedSegments = edge.expectedSegments;
    timing.expectedBytes = edge.expectedBytes;
    timing.bytes = stagedWireBytes(bundle);
    timing.transferObservation = bundle.transferObservation;
    timing.outputReadyAt = outputReadyAt;
    timing.publishDoneAt = publishDoneAt;
    timing.publishStartedAt = publishStartedAt;
    result.outputTimings.push_back(std::move(timing));
  }

  if (collectDiagnostics) result.timing.finishedAt = std::chrono::steady_clock::now();
  result.earlyPublishedScopes = std::move(item.publishedScopes);
  if (item.collective.has_value()) {
    const auto& binding = *item.collective;
    std::lock_guard<std::mutex> collectiveLock(m_collectiveMutex);
    if (!binding.runtime->completeRank(binding.rank,
                                       binding.runtime->groupEpoch(),
                                       binding.inputSequence,
                                       collectiveNowMs())) {
      throw std::runtime_error(
        "collective rank completion rejected: " +
        binding.runtime->snapshot().lastError);
    }
    logDiTimelineTrace(
      "di-provider", "collective_rank_complete",
      requestId,
      {{"sessionId", item.sessionId},
       {"role", item.role.role},
       {"rank", binding.rank},
       {"attemptEpoch", std::to_string(item.role.attemptEpoch)}});
  }
  if (item.executionGuard) item.executionGuard();
  // A sealed step can admit a ready dependency during this turn.
  result.inputTimings = std::move(item.inputTimings);
  for (const auto& timing : result.inputTimings) {
    if (timing.transferObservation) {
      result.transferBudget.add(*timing.transferObservation);
    }
  }
  for (const auto& timing : result.outputTimings) {
    if (timing.transferObservation && !timing.publishDeferred) {
      if (item.role.workStatistics) {
        item.role.workStatistics->observeTransfer(*timing.transferObservation,
          item.role.inferenceEpoch,
          std::chrono::duration_cast<std::chrono::nanoseconds>(
            timing.publishStartedAt.time_since_epoch()).count(),
          std::chrono::duration_cast<std::chrono::nanoseconds>(
            timing.publishDoneAt.time_since_epoch()).count(), 0,
          NativeTransferPoint::OUTPUT_PUBLICATION,
          std::chrono::duration_cast<std::chrono::nanoseconds>(
            timing.outputReadyAt.time_since_epoch()).count());
      }
      result.transferBudget.add(*timing.transferObservation);
    }
  }
  return result;
}

TensorBundle
ProviderRoleWorker::outputForEdge(const std::map<std::string, TensorBundle>& outputsByScope,
                                  const DependencyEdge& edge, const RoleSpec& role)
{
  const auto found = outputsByScope.find(edge.scope);
  const auto& bundleNames = edge.bundleTensorNames.empty()
    ? edge.tensors : edge.bundleTensorNames;
  if (found != outputsByScope.end()) {
    if (!bundleNames.empty() &&
        (found->second.localTensors || isEncodedTensorBundle(found->second.payload))) {
      return preparePeerOutput(found->second, role, edge, edge.scope, bundleNames);
    }
    return preparePeerOutput(found->second, role, edge, edge.scope);
  }

  if (bundleNames.empty() && outputsByScope.size() == 1) {
    return preparePeerOutput(outputsByScope.begin()->second, role, edge, edge.scope);
  }

  if (!bundleNames.empty()) {
    if (bundleNames.size() == 1) {
      const auto tensorOutput = outputsByScope.find(bundleNames.front());
      if (tensorOutput != outputsByScope.end()) {
        return preparePeerOutput(tensorOutput->second, role, edge, bundleNames.front());
      }
    }
    for (const auto& item : outputsByScope) {
      if (item.second.localTensors || isEncodedTensorBundle(item.second.payload)) {
        try {
          return preparePeerOutput(item.second, role, edge, edge.scope, bundleNames);
        }
        catch (const std::out_of_range&) {
        }
      }
    }
  }

  throw std::logic_error("runner did not publish output scope: " + edge.scope);
}

} // namespace ndnsf::di
