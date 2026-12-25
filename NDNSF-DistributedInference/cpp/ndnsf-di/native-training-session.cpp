#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-training-session.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ProviderRoleWorker.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <stdexcept>
#include <utility>

namespace ndnsf::di {

namespace {

void
requireSameDigest(const std::string& actual, const std::string& expected,
                  const char* what)
{
  if (actual != expected)
    throw std::invalid_argument(std::string("training session ") + what +
                                " differs from the sealed plan");
}

bool
isSealedTrainingKind(const std::string& kind)
{
  return kind == "START" || kind == "GRADIENT" || kind == "DELTA" || kind == "CANDIDATE" ||
         kind == "READY" || kind == "DECISION" || kind == "APPLIED" || kind == "ADVANCE" ||
         kind == "COMPLETE";
}

/** One re-armable wake token: the wait the worker parks on becomes ready as
 *  soon as any outstanding object read settles. The observer only fulfills a
 *  promise, so the Face delivers events and never submits to the worker pool. */
} // namespace

std::shared_future<void>
NativeTrainingSession::Wake::arm()
{
  std::lock_guard<std::mutex> lock(mutex);
  if (!future.valid()) {
    promise = std::make_shared<std::promise<void>>();
    future = promise->get_future().share();
  }
  return future;
}

void
NativeTrainingSession::Wake::fire()
{
  std::lock_guard<std::mutex> lock(mutex);
  if (!promise) return;
  try {
    promise->set_value();
  }
  catch (const std::future_error&) {
    // A previous fire already settled this generation; only retire it.
  }
  promise.reset();
  future = std::shared_future<void>();
}

NativeTrainingSession::NativeTrainingSession(Admission admission)
  : m_admission(std::move(admission))
{
  if (!m_admission.plan)
    throw std::invalid_argument("training session requires a sealed plan");
  const auto& plan = *m_admission.plan;
  if (m_admission.role.empty())
    throw std::invalid_argument("training session requires a role name");
  if (m_admission.requestId.empty())
    throw std::invalid_argument("training session requires a canonical request id");
  if (m_admission.attemptEpoch == 0)
    throw std::invalid_argument("training session requires a current attempt");
  if (m_admission.adapterId.empty())
    throw std::invalid_argument("training session requires an adapter identity");
  if (!m_admission.trainingRunner)
    throw std::invalid_argument("training session requires a training graph runner");
  if (!m_admission.shards)
    throw std::invalid_argument("training session requires a local shard source");

  plan.validate();
  plan.spec.validate();
  // The role binding must be exactly the binding this plan seals for this role
  // position: a foreign plan or a tampered binding is rejected here, before any
  // sample is read.
  const auto roles = plan.roles();
  if (m_admission.binding.roleIndex >= roles.size() ||
      roles[static_cast<std::size_t>(m_admission.binding.roleIndex)] != m_admission.role) {
    throw std::invalid_argument("training session role differs from its sealed role position");
  }
  validateNativeTrainingRoleBinding(plan, m_admission.binding, m_admission.role);

  const auto& program = m_admission.program;
  requireSameDigest(program.digest(), plan.programDigest, "program digest");
  requireSameDigest(program.layoutDigest(), plan.layoutDigest, "layout digest");
  requireSameDigest(program.initializerDigest(), plan.initializerDigest, "initializer digest");
  // The sealed plan carries the authoritative frozen-base digest; a program may
  // pin its own value, which stays covered by the program digest above.
  if (program.layout().parameterCount() != plan.geometry.parameterCount ||
      program.layout().sampleCapacity != plan.geometry.sampleCapacity) {
    throw std::invalid_argument("training program geometry differs from the sealed plan");
  }

  // The snapshot option is not open: a plan that needs it must not start a
  // session.
  if (plan.spec.checkpointEvery != 0 || !plan.spec.restoreReference.empty())
    throw std::invalid_argument("training session does not admit the snapshot option");
  if (plan.spec.replicas == 1) {
    // A single-replica plan carries no edge and keeps the local path.
    if (!plan.edges.empty())
      throw std::invalid_argument("single-replica training plan cannot carry network edges");
  }
  else {
    // Multi-replica training drives the sealed synchronous-DP edge classes.
    // The plan already sealed and validated the complete edge graph.
    if (plan.spec.mode != TrainingReplicaMode::SyncDp)
      throw std::invalid_argument(
        "training session admits a multi-replica synchronous DP plan only");
    m_roles = roles;
    m_memberNames = roles;
    std::sort(m_memberNames.begin(), m_memberNames.end());
    m_buckets = makeTrainingBucketLayout(plan.bucketBytes, plan.geometry.parameterCount);
    m_wake = std::make_shared<Wake>();
  }

  m_planDigest = m_admission.binding.planDigest;
  m_totalSteps = plan.totalSteps();
  m_coordinator = m_admission.binding.roleIndex == 0;
}

void
NativeTrainingSession::start()
{
  const auto& plan = *m_admission.plan;
  m_executor = std::make_unique<TrainingLocalExecutor>(m_admission.program,
                                                       m_admission.trainingRunner,
                                                       plan.spec.optimizer);
  // A warm round starts from the sealed initial values: the state is built here
  // from the immutable program and never from a previous request.
  m_state = m_executor->initialState();
  m_store = std::make_unique<TrainingStateStore>(m_planDigest, m_admission.requestId,
                                                 m_admission.attemptEpoch,
                                                 m_admission.program.layout(),
                                                 m_state.parameters);
  m_started = true;
  report("start");
}

NativeTrainingSession::StepShard
NativeTrainingSession::loadStepShard(std::uint64_t stepIndex) const
{
  const auto& spec = m_admission.plan->spec;
  const auto roleIndex = m_admission.binding.roleIndex;
  TrainingShardRange range;
  if (spec.mode == TrainingReplicaMode::SyncDp) {
    if (stepIndex >= spec.steps.size())
      throw std::out_of_range("training step index exceeds the sealed step table");
    const auto& ranges = spec.steps[static_cast<std::size_t>(stepIndex)].ranges;
    const auto found = std::find_if(ranges.begin(), ranges.end(),
      [roleIndex] (const TrainingStepRoleRange& entry) {
        return entry.roleIndex == roleIndex;
      });
    if (found == ranges.end())
      throw std::invalid_argument("training step table has no range for this role");
    range = found->range;
  }
  else {
    const auto found = std::find_if(spec.roles.begin(), spec.roles.end(),
      [roleIndex] (const TrainingRoleAssignment& entry) {
        return entry.roleIndex == roleIndex;
      });
    if (found == spec.roles.end())
      throw std::invalid_argument("training role table has no shard for this role");
    range = found->shard;
  }

  // Read only what the sealed role binding authorizes.
  const NativeTrainingShardIdentityV1 identity{range.id, range.version, range.digest};
  const auto& authorized = m_admission.binding.shards;
  if (std::find(authorized.begin(), authorized.end(), identity) == authorized.end())
    throw std::invalid_argument("training step names a shard this role may not read");

  StepShard step;
  step.range = range;
  step.load = m_admission.shards->load(identity);
  if (step.load.reader) {
    if (step.load.reader->version() != identity.version ||
        step.load.reader->digest() != identity.digest) {
      throw std::invalid_argument("training shard differs from its admitted identity");
    }
    if (range.begin + range.count > step.load.reader->sampleCount())
      throw std::out_of_range("training step range exceeds the admitted shard");
  }
  return step;
}

void
NativeTrainingSession::report(const std::string& phase, const std::string& failureBoundary)
{
  const auto completed = m_coordinator ? m_committedVersion : m_localSteps;
  const auto sequence = ++m_sequence;
  if (!m_admission.progressSink) return;
  const NativeJson details{
    {"schema", NATIVE_TRAINING_PROGRESS_SCHEMA_V1},
    {"request_id", m_admission.requestId},
    {"plan_digest", m_planDigest},
    {"role", m_admission.role},
    {"completed", completed},
    {"total", m_totalSteps},
    {"phase", phase},
    {"local_batch", m_localBatches},
    {"local_valid_samples", m_localValidSamples},
    {"loss_basis", m_coordinator ? "global" : "local"},
    {"latest_snapshot_digest", std::string{}},
    {"failure_boundary", failureBoundary},
    {"sequence", sequence}};
  NativeTrainingProgressReport entry;
  entry.details = nativeCanonicalJson(details);
  entry.phase = phase;
  entry.completed = completed;
  entry.total = m_totalSteps;
  m_admission.progressSink(entry);
}

void
NativeTrainingSession::setExecutionGuard(std::function<void()> guard)
{
  if (m_started || m_released)
    throw std::logic_error("training session fence cannot change after it started");
  m_admission.executionGuard = std::move(guard);
}

void
NativeTrainingSession::setProgressSink(
  std::function<void(const NativeTrainingProgressReport&)> sink)
{
  if (m_started || m_released)
    throw std::logic_error("training session progress sink cannot change after it started");
  m_admission.progressSink = std::move(sink);
}

void
NativeTrainingSession::finish()
{
  const auto& plan = *m_admission.plan;
  const auto& layout = m_admission.program.layout();
  const auto parameters = m_store->committedParameters();
  const auto table = nativeTrainingParameterTableJson(layout, parameters);
  const auto parameterDigest = nativeTrainingParameterDigest(layout, parameters);
  const auto wire = nativeCanonicalJson(NativeJson{
    {"schema", NATIVE_TRAINING_RESULT_SCHEMA_V1},
    {"request_id", m_admission.requestId},
    {"plan_digest", m_planDigest},
    {"program_digest", plan.programDigest},
    {"layout_digest", plan.layoutDigest},
    {"initializer_digest", plan.initializerDigest},
    {"frozen_base_digest", plan.frozenBaseDigest},
    {"final_version", m_committedVersion},
    {"member_count", plan.spec.replicas},
    {"parameters", std::move(table)},
    {"parameter_digest", parameterDigest}});
  if (wire.size() > plan.spec.maxResultBytes)
    throw std::runtime_error("training result exceeds the sealed result bound");
  m_result.assign(wire.begin(), wire.end());
  m_terminal = true;
  // Weights, gradients, cursors and optimizer state do not outlive the last
  // committed version; only the encoded result is retained.
  releaseTrainingState();
  report("complete");
}

void
NativeTrainingSession::releaseTrainingState()
{
  m_executor.reset();
  m_store.reset();
  m_state = TrainingLocalState{};
}

void
NativeTrainingSession::release()
{
  // Stop producing first: an outstanding read is cancelled before any retained
  // object is dropped. The invocation owner drains the transport afterwards.
  if (m_transport) {
    auto* cancellable = dynamic_cast<PromptCancellableDependencyIo*>(m_transport->io.get());
    if (cancellable != nullptr) cancellable->cancelPendingPrefetches();
  }
  clearRound();
  m_transport.reset();
  m_wake.reset();
  releaseTrainingState();
  m_result.clear();
  m_admission.trainingRunner.reset();
  m_admission.shards.reset();
  m_admission.executionGuard = {};
  m_admission.progressSink = {};
  m_admission.program = TrainingProgram{};
  m_released = true;
}

const std::vector<std::uint8_t>&
NativeTrainingSession::terminalResult() const
{
  if (!m_terminal || m_released)
    throw std::logic_error("training session has no terminal result");
  return m_result;
}

void
NativeTrainingSession::requireSealedEdge(const DependencyEdge& edge, const std::string& kind,
                                         const std::string& writer, bool output) const
{
  if (!isSealedTrainingKind(kind) || edge.operationKind != kind)
    throw std::invalid_argument("training transport carries an ordinary role edge");
  if (edge.producerRole != writer ||
      (output ? edge.producerRole != m_admission.role
              : edge.consumerRole != m_admission.role)) {
    throw std::invalid_argument("training transport edge is outside this role's authority");
  }
  if (!edge.useNdnsfDataV1 || edge.securityProfile != "NDNSF_DATA_V1")
    throw std::invalid_argument("training transport edge is not on the protected dependency path");
  if (edge.requestId != m_admission.requestId || edge.attemptEpoch != m_admission.attemptEpoch)
    throw std::invalid_argument("training transport edge belongs to another request or attempt");
  const auto& edges = m_admission.plan->edges;
  const auto found = std::find_if(edges.begin(), edges.end(),
    [&kind, &writer] (const NativeTrainingPlanEdgeV1& sealed) {
      return sealed.operationKind == kind && sealed.writers.front() == writer;
    });
  if (found == edges.end())
    throw std::invalid_argument("training transport edge is not a sealed plan edge");
  if (found->protection != "ecdsa-manifest")
    throw std::invalid_argument("training transport edge lost its sealed protection");
  if (edge.consumerRoles != found->readers)
    throw std::invalid_argument("training transport edge readers differ from the sealed readers");
}

void
NativeTrainingSession::attachTransport(NativeTrainingTransport transport)
{
  if (m_started || m_released)
    throw std::logic_error("training session transport cannot change after it started");
  const auto& plan = *m_admission.plan;
  if (plan.spec.replicas <= 1)
    throw std::logic_error("a single-replica training session carries no dependency edge");
  if (!transport.io || transport.sessionId.empty())
    throw std::invalid_argument("training transport requires its dependency io and session");
  for (const auto& edge : transport.inputs)
    requireSealedEdge(edge, edge.operationKind, edge.producerRole, false);
  for (const auto& edge : transport.outputs)
    requireSealedEdge(edge, edge.operationKind, edge.producerRole, true);
  // Every sealed edge this role writes or reads travels exactly once.
  for (const auto& sealed : plan.edges) {
    const auto writer = sealed.writers.front();
    if (writer == m_admission.role) {
      const auto count = std::count_if(transport.outputs.begin(), transport.outputs.end(),
        [&sealed, &writer] (const DependencyEdge& edge) {
          return edge.operationKind == sealed.operationKind && edge.producerRole == writer;
        });
      if (count != 1)
        throw std::invalid_argument("training transport does not carry a sealed output edge once");
    }
    else if (std::find(sealed.readers.begin(), sealed.readers.end(), m_admission.role) !=
             sealed.readers.end()) {
      const auto count = std::count_if(transport.inputs.begin(), transport.inputs.end(),
        [&sealed, &writer, this] (const DependencyEdge& edge) {
          return edge.operationKind == sealed.operationKind && edge.producerRole == writer &&
                 edge.consumerRole == m_admission.role;
        });
      if (count != 1)
        throw std::invalid_argument("training transport does not carry a sealed input edge once");
    }
  }
  m_transport = std::move(transport);
}

const DependencyEdge&
NativeTrainingSession::sealedInputEdge(const std::string& kind, const std::string& writer) const
{
  const DependencyEdge* found = nullptr;
  for (const auto& edge : m_transport->inputs) {
    if (edge.operationKind != kind || edge.producerRole != writer) continue;
    if (found != nullptr)
      throw std::invalid_argument("training role carries two sealed input edges of one class");
    found = &edge;
  }
  if (found == nullptr)
    throw std::invalid_argument("training role has no sealed input edge for " + kind);
  return *found;
}

const DependencyEdge&
NativeTrainingSession::sealedOutputEdge(const std::string& kind) const
{
  const DependencyEdge* found = nullptr;
  for (const auto& edge : m_transport->outputs) {
    if (edge.operationKind != kind || edge.producerRole != m_admission.role) continue;
    if (found != nullptr)
      throw std::invalid_argument("training role carries two sealed output edges of one class");
    found = &edge;
  }
  if (found == nullptr)
    throw std::invalid_argument("training role has no sealed output edge for " + kind);
  return *found;
}

std::string
NativeTrainingSession::objectKey(const std::string& kind, const std::string& writer,
                                 std::uint64_t bucket)
{
  return kind + "/" + writer + "/" + std::to_string(bucket);
}

TrainingObjectFacts
NativeTrainingSession::baseFacts(const std::string& kind, std::uint64_t bucket) const
{
  TrainingObjectFacts facts;
  facts.kind = kind;
  facts.planDigest = m_planDigest;
  facts.requestId = m_admission.requestId;
  facts.attemptEpoch = m_admission.attemptEpoch;
  facts.parentVersion = m_roundVersion;
  facts.writer = m_admission.role;
  facts.bucket = bucket;
  facts.bucketCount = m_buckets.bucketCount();
  return facts;
}

NativeTrainingSession::ObjectFetch
NativeTrainingSession::startObjectFetch(const DependencyEdge& edge)
{
  ObjectFetch fetch;
  fetch.edge = edge;
  const auto wake = m_wake;
  auto* cancellable = dynamic_cast<PromptCancellableDependencyIo*>(m_transport->io.get());
  std::optional<PromptCancellableDependencyIo::PrefetchOperation> operation;
  if (cancellable != nullptr && cancellable->supportsPromptPrefetchCancellation(edge)) {
    operation = cancellable->prefetchInputWithCompletion(m_transport->sessionId, edge);
  }
  if (operation) {
    fetch.result = std::move(operation->result).share();
  }
  else {
    fetch.result = m_transport->io->prefetchInput(m_transport->sessionId, edge).share();
  }
  if (operation && operation->notifyWhenReady) {
    // The completion notification only fulfills the wake promise: the Face
    // delivers an event and never submits to the worker pool.
    operation->notifyWhenReady([wake] { wake->fire(); });
    return fetch;
  }
  // A transport without a completion notification is observed on its own
  // future, off the worker pool.
  fetch.waiter = std::async(std::launch::async, [result = fetch.result, wake] {
    try { result.get(); }
    catch (...) { }
    wake->fire();
  }).share();
  return fetch;
}

void
NativeTrainingSession::requireRoundFacts(const TrainingObjectFacts& facts,
                                         const std::string& kind,
                                         const std::string& writer) const
{
  if (facts.kind != kind)
    throw std::invalid_argument("training object kind differs from its sealed edge");
  if (facts.planDigest != m_planDigest)
    throw std::invalid_argument("training object belongs to another sealed plan");
  if (facts.requestId != m_admission.requestId)
    throw std::invalid_argument("training object belongs to another request");
  if (facts.attemptEpoch != m_admission.attemptEpoch)
    throw std::invalid_argument("training object belongs to an attempt that is not current");
  if (facts.writer != writer)
    throw std::invalid_argument("training object source differs from its sealed edge");
  if (facts.parentVersion != m_roundVersion)
    throw std::invalid_argument("training object parent version differs from this round");
  if (facts.bucketCount != m_buckets.bucketCount() || facts.bucket >= m_buckets.bucketCount())
    throw std::invalid_argument("training object bucket differs from the sealed bucket table");
}

TrainingObjectAdmission
NativeTrainingSession::admitObject(const ObjectRequest& request, const TensorBundle& bundle)
{
  auto admission = admitTrainingObject(bundle, request.kind);
  const auto& facts = admission.facts;
  requireRoundFacts(facts, request.kind, request.writer);
  if (facts.bucket != request.bucket)
    throw std::invalid_argument("training object bucket differs from its sealed instance");
  if (request.kind != "GRADIENT") return admission;

  const auto offset = m_buckets.offsets[static_cast<std::size_t>(request.bucket)];
  const auto count = m_buckets.counts[static_cast<std::size_t>(request.bucket)];
  if (facts.elementOffset != offset || facts.elementCount != count)
    throw std::invalid_argument("training contribution carries the wrong sealed slice");
  const auto valueName = trainingObjectValueTensorName(bundle.name);
  const NamedTensorView* values = nullptr;
  for (const auto& tensor : admission.tensors) {
    if (tensor.name == valueName) values = &tensor;
  }
  if (values == nullptr ||
      facts.bucketDigest != sha256TensorBytesView(values->payload)) {
    throw std::invalid_argument("training contribution payload differs from its digest");
  }
  // Every bucket of one writer carries the same contribution identity, so the
  // counts of a contribution are added exactly once and a conflicting duplicate
  // is refused before any value enters the sum.
  const auto inserted = m_contributions.emplace(request.writer, facts);
  if (!inserted.second) {
    const auto& first = inserted.first->second;
    if (first.contributionDigest != facts.contributionDigest ||
        first.validSamples != facts.validSamples || first.lossSum != facts.lossSum) {
      throw std::invalid_argument("training contribution conflicts with an admitted bucket");
    }
  }
  return admission;
}

std::optional<NativeTrainingAdvanceResult>
NativeTrainingSession::awaitObjects(const std::vector<ObjectRequest>& requests)
{
  for (const auto& request : requests) {
    if (m_fetches.count(request.key) != 0 || m_admitted.count(request.key) != 0) continue;
    const auto edge = deriveTrainingObjectEdge(sealedInputEdge(request.kind, request.writer),
                                               m_roundVersion, request.bucket);
    m_fetches.emplace(request.key, startObjectFetch(edge));
  }
  // Arm the wake before the readiness check, so a read that settles during the
  // check cannot be missed.
  const auto token = m_wake->arm();
  for (const auto& request : requests) {
    if (m_admitted.count(request.key) != 0) continue;
    const auto entry = m_fetches.find(request.key);
    if (entry == m_fetches.end())
      throw std::logic_error("training object read disappeared");
    if (entry->second.result.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
      return NativeTrainingAdvanceResult{NativeTrainingAdvance::Wait, token};
  }

  bool refetched = false;
  for (const auto& request : requests) {
    if (m_admitted.count(request.key) != 0) continue;
    const auto entry = m_fetches.find(request.key);
    TensorBundle bundle;
    try {
      bundle = entry->second.result.get();
    }
    catch (...) {
      if (!request.refetchable) throw;
      // A lost Advance or final acknowledgement is refetched under the same
      // object name: the round stays open and no success is reported.
      m_fetches.erase(entry);
      const auto edge = deriveTrainingObjectEdge(sealedInputEdge(request.kind, request.writer),
                                                 m_roundVersion, request.bucket);
      m_fetches.emplace(request.key, startObjectFetch(edge));
      refetched = true;
      continue;
    }
    validateAdmittedTensorBundleForEdge(entry->second.edge, bundle);
    auto slot = m_retained.emplace(request.key, std::move(bundle));
    if (!slot.second)
      throw std::logic_error("training object was admitted twice");
    m_admitted.emplace(request.key, admitObject(request, slot.first->second));
    m_fetches.erase(entry);
  }
  if (refetched)
    return NativeTrainingAdvanceResult{NativeTrainingAdvance::Wait, m_wake->arm()};
  return std::nullopt;
}

std::string
NativeTrainingSession::publishObject(const std::string& kind, std::uint64_t bucket,
                                     const TrainingObjectFacts& facts,
                                     const std::vector<float>& values)
{
  const auto edge = deriveTrainingObjectEdge(sealedOutputEdge(kind), m_roundVersion, bucket);
  const auto bundle = encodeTrainingObject(edge.tensors.front(), facts, values);
  m_transport->io->publishOutput(m_transport->sessionId, edge, bundle);
  return nativePlanningDigest(nativeCanonicalJson(encodeTrainingObjectFacts(facts)));
}

void
NativeTrainingSession::publishOwnContribution()
{
  const auto bucketCount = m_buckets.bucketCount();
  std::vector<std::vector<float>> slices;
  std::vector<std::string> bucketDigests;
  slices.reserve(bucketCount);
  bucketDigests.reserve(bucketCount);
  for (std::uint64_t bucket = 0; bucket < bucketCount; ++bucket) {
    const auto index = static_cast<std::size_t>(bucket);
    const auto offset = static_cast<std::size_t>(m_buckets.offsets[index]);
    const auto count = static_cast<std::size_t>(m_buckets.counts[index]);
    if (offset + count > m_localGradient.size())
      throw std::logic_error("training contribution exceeds the local gradient");
    std::vector<float> slice(m_localGradient.begin() + offset,
                             m_localGradient.begin() + offset + count);
    bucketDigests.push_back(trainingValueDigest(slice));
    slices.push_back(std::move(slice));
  }
  // One contribution digest binds the whole contribution, so every bucket object
  // of this writer carries the same identity and its counts are added once.
  m_localContributionDigest = nativePlanningDigest(nativeCanonicalJson(NativeJson{
    {"writer", m_admission.role},
    {"parent_version", m_roundVersion},
    {"valid_samples", m_localRoundSamples},
    {"loss_sum", m_localLossSum},
    {"buckets", bucketDigests}}));

  for (std::uint64_t bucket = 0; bucket < bucketCount; ++bucket) {
    auto facts = baseFacts("GRADIENT", bucket);
    facts.elementOffset = m_buckets.offsets[static_cast<std::size_t>(bucket)];
    facts.elementCount = m_buckets.counts[static_cast<std::size_t>(bucket)];
    facts.contributionDigest = m_localContributionDigest;
    facts.bucketDigest = bucketDigests[static_cast<std::size_t>(bucket)];
    facts.validSamples = m_localRoundSamples;
    facts.lossSum = m_localLossSum;
    const auto edge = deriveTrainingObjectEdge(sealedOutputEdge("GRADIENT"), m_roundVersion,
                                               bucket);
    auto bundle = encodeTrainingObject(edge.tensors.front(), facts,
                                       slices[static_cast<std::size_t>(bucket)]);
    const auto key = objectKey("GRADIENT", m_admission.role, bucket);
    auto slot = m_retained.emplace(key, std::move(bundle));
    if (!slot.second)
      throw std::logic_error("training role published one bucket twice");
    // The own contribution goes through the same layout and numeric admission
    // as a remote one; it never travels back over the network.
    const ObjectRequest request{key, "GRADIENT", m_admission.role, bucket, false};
    m_admitted.emplace(key, admitObject(request, slot.first->second));
    m_transport->io->publishOutput(m_transport->sessionId, edge, slot.first->second);
  }
}

void
NativeTrainingSession::aggregateContributions()
{
  const auto bucketCount = m_buckets.bucketCount();
  // Every sealed role must have contributed exactly one object per bucket; a
  // missing member aborts the round before any denominator is formed.
  for (const auto& role : m_roles) {
    if (m_contributions.count(role) == 0)
      throw std::runtime_error("training round aborted: a member contribution is missing");
    for (std::uint64_t bucket = 0; bucket < bucketCount; ++bucket) {
      if (m_admitted.count(objectKey("GRADIENT", role, bucket)) == 0)
        throw std::runtime_error("training round aborted: a member bucket is missing");
    }
  }

  std::vector<float> total(static_cast<std::size_t>(m_buckets.parameterCount), 0.0f);
  for (std::uint64_t bucket = 0; bucket < bucketCount; ++bucket) {
    const auto index = static_cast<std::size_t>(bucket);
    // Sealed role order decides the summation order for every rank.
    std::vector<TrainingObjectAdmission> ordered;
    ordered.reserve(m_roles.size());
    for (const auto& role : m_roles)
      ordered.push_back(m_admitted.at(objectKey("GRADIENT", role, bucket)));
    const auto& first = m_retained.at(objectKey("GRADIENT", m_roles.front(), bucket));
    const auto contributions = trainingValueContributions(
      ordered, trainingObjectValueTensorName(first.name));
    const auto count = static_cast<std::size_t>(m_buckets.counts[index]);
    std::vector<std::uint8_t> bytes(count * 4);
    sumSingleTensorBundleViewsInto(contributions, ndn::span<std::uint8_t>(bytes.data(),
                                                                          bytes.size()));
    const auto offset = static_cast<std::size_t>(m_buckets.offsets[index]);
    std::memcpy(total.data() + offset, bytes.data(), bytes.size());
  }

  // Each contribution's counts are added exactly once.
  std::uint64_t samples = 0;
  double lossSum = 0.0;
  for (const auto& role : m_roles) {
    const auto& facts = m_contributions.at(role);
    samples += facts.validSamples;
    lossSum += facts.lossSum;
  }
  if (samples == 0)
    throw std::runtime_error("training round has no valid sample");

  // One division by the total valid sample count, after the ordered sum.
  std::vector<float> gradient(total.size());
  for (std::size_t index = 0; index < total.size(); ++index) {
    const auto value = static_cast<double>(total[index]) / static_cast<double>(samples);
    if (!std::isfinite(value))
      throw std::runtime_error("normalized training gradient is non-finite");
    gradient[index] = static_cast<float>(value);
  }
  const auto loss = lossSum / static_cast<double>(samples);
  if (!std::isfinite(loss))
    throw std::runtime_error("normalized training loss is non-finite");

  m_roundSamples = samples;
  m_roundLossSum = loss;
  m_candidate = m_executor->applyUpdate(m_state, gradient);
  m_candidateDigest = nativeTrainingParameterDigest(m_admission.program.layout(),
                                                    m_candidate.parameters);
}

void
NativeTrainingSession::clearRound()
{
  m_fetches.clear();
  m_admitted.clear();
  m_retained.clear();
  m_contributions.clear();
  m_localGradient.clear();
  m_localLossSum = 0.0;
  m_localRoundSamples = 0;
  m_localContributionDigest.clear();
  m_candidate = TrainingLocalState{};
  m_candidateDigest.clear();
  m_roundSamples = 0;
  m_roundLossSum = 0.0;
  m_advanceDigest.clear();
}

NativeTrainingAdvanceResult
NativeTrainingSession::advanceMulti()
{
  if (!m_transport || !m_wake)
    throw std::logic_error("multi-replica training session has no dependency transport");
  const auto& layout = m_admission.program.layout();
  const auto coordinator = m_admission.plan->coordinatorRole();
  const auto memberRequests = [this] (const std::string& kind, bool refetchable) {
    std::vector<ObjectRequest> requests;
    for (const auto& role : m_roles) {
      if (role == m_admission.role) continue;
      requests.push_back(ObjectRequest{objectKey(kind, role, 0), kind, role, 0, refetchable});
    }
    return requests;
  };

  for (;;) {
    switch (m_phase) {
      case RoundPhase::Finished: {
        finish();
        return NativeTrainingAdvanceResult{NativeTrainingAdvance::Terminal, {}};
      }
      case RoundPhase::Start: {
        m_roundVersion = m_committedVersion;
        if (m_roundVersion >= m_totalSteps) {
          m_phase = RoundPhase::Finished;
          break;
        }
        if (m_coordinator) {
          auto facts = baseFacts("START", 0);
          facts.stateDigest = nativeTrainingParameterDigest(layout, m_state.parameters);
          facts.parameterCount = layout.parameterCount();
          facts.members = m_roles;
          publishObject("START", 0, facts, {});
          m_phase = RoundPhase::Compute;
          break;
        }
        // A member reads START before it computes. It never waits at startup on
        // this round's Decision or Advance.
        const ObjectRequest request{objectKey("START", coordinator, 0), "START", coordinator, 0,
                                    false};
        if (const auto wait = awaitObjects({request})) return *wait;
        const auto& facts = m_admitted.at(request.key).facts;
        if (facts.stateDigest != nativeTrainingParameterDigest(layout, m_state.parameters))
          throw std::invalid_argument("training START state differs from the committed version");
        if (facts.members != m_roles)
          throw std::invalid_argument("training START member set differs from the sealed roles");
        if (facts.parameterCount != layout.parameterCount())
          throw std::invalid_argument("training START parameter count differs from the layout");
        m_phase = RoundPhase::Compute;
        break;
      }
      case RoundPhase::Compute: {
        auto step = loadStepShard(m_roundVersion);
        if (!step.load.reader) {
          if (!step.load.pending.valid()) {
            throw std::runtime_error(
              "training shard source returned no reader and no pending load");
          }
          return NativeTrainingAdvanceResult{NativeTrainingAdvance::Wait, step.load.pending};
        }
        if (m_admission.executionGuard) m_admission.executionGuard();
        report("computing");
        const auto& range = step.range;
        const auto stats = m_executor->computeDpRange(m_state, *step.load.reader,
          static_cast<std::size_t>(range.begin), static_cast<std::size_t>(range.count),
          static_cast<std::size_t>(range.batchRows));
        m_localGradient = stats.gradients;
        m_localLossSum = stats.lossSum;
        m_localRoundSamples = stats.validSamples;
        m_localBatches += stats.batches;
        m_localValidSamples += stats.validSamples;
        m_phase = RoundPhase::Publish;
        break;
      }
      case RoundPhase::Publish: {
        // This role publishes its own objects before it waits for any peer.
        publishOwnContribution();
        m_phase = RoundPhase::Collect;
        break;
      }
      case RoundPhase::Collect: {
        std::vector<ObjectRequest> requests;
        for (const auto& role : m_roles) {
          if (role == m_admission.role) continue;
          for (std::uint64_t bucket = 0; bucket < m_buckets.bucketCount(); ++bucket) {
            requests.push_back(ObjectRequest{objectKey("GRADIENT", role, bucket), "GRADIENT",
                                             role, bucket, false});
          }
        }
        if (const auto wait = awaitObjects(requests)) return *wait;
        aggregateContributions();
        report("ready");
        m_phase = RoundPhase::Ready;
        break;
      }
      case RoundPhase::Ready: {
        if (!m_coordinator) {
          auto facts = baseFacts("READY", 0);
          facts.candidateDigest = m_candidateDigest;
          facts.contributionDigest = m_localContributionDigest;
          facts.validSamples = m_localRoundSamples;
          facts.lossSum = m_localLossSum;
          facts.previousAdvanceDigest = m_previousAdvanceDigest;
          publishObject("READY", 0, facts, {});
          m_phase = RoundPhase::Decision;
          break;
        }
        const auto requests = memberRequests("READY", false);
        if (const auto wait = awaitObjects(requests)) return *wait;
        for (const auto& request : requests) {
          const auto& facts = m_admitted.at(request.key).facts;
          if (facts.candidateDigest != m_candidateDigest)
            throw std::runtime_error("training candidate differs from a member's Ready");
          const auto contribution = m_contributions.find(request.writer);
          if (contribution == m_contributions.end() ||
              contribution->second.contributionDigest != facts.contributionDigest ||
              contribution->second.validSamples != facts.validSamples ||
              contribution->second.lossSum != facts.lossSum) {
            throw std::runtime_error("training Ready disagrees with the member's contribution");
          }
          if (facts.previousAdvanceDigest != m_previousAdvanceDigest)
            throw std::runtime_error("training Ready does not confirm the previous Advance");
        }
        m_phase = RoundPhase::Decide;
        break;
      }
      case RoundPhase::Decide: {
        // One serial critical section: the whole-member check, the decision and
        // its publication happen together, and the decision is recorded before
        // it is published.
        std::lock_guard<std::mutex> lock(m_decisionMutex);
        if (m_admission.executionGuard) m_admission.executionGuard();
        TrainingDecisionRecord decision;
        decision.planDigest = m_planDigest;
        decision.requestId = m_admission.requestId;
        decision.attemptEpoch = m_admission.attemptEpoch;
        decision.version = m_roundVersion + 1;
        decision.members = m_memberNames;
        decision.parameterDigest = m_candidateDigest;
        m_store->commit(decision, m_candidate.parameters);
        m_state = m_candidate;
        m_committedVersion = decision.version;
        auto facts = baseFacts("DECISION", 0);
        facts.version = decision.version;
        facts.decision = "commit";
        facts.candidateDigest = m_candidateDigest;
        facts.members = m_roles;
        facts.totalValidSamples = m_roundSamples;
        publishObject("DECISION", 0, facts, {});
        report("applied");
        m_phase = RoundPhase::Applied;
        break;
      }
      case RoundPhase::Decision: {
        const ObjectRequest request{objectKey("DECISION", coordinator, 0), "DECISION",
                                    coordinator, 0, false};
        if (const auto wait = awaitObjects({request})) return *wait;
        const auto& facts = m_admitted.at(request.key).facts;
        if (facts.decision != "commit")
          throw std::runtime_error("training round was aborted before any commit");
        if (facts.version != m_roundVersion + 1 || facts.candidateDigest != m_candidateDigest ||
            facts.members != m_roles || facts.totalValidSamples != m_roundSamples) {
          throw std::invalid_argument("training decision does not describe this round's candidate");
        }
        TrainingDecisionRecord decision;
        decision.planDigest = m_planDigest;
        decision.requestId = m_admission.requestId;
        decision.attemptEpoch = m_admission.attemptEpoch;
        decision.version = facts.version;
        decision.members = m_memberNames;
        decision.parameterDigest = m_candidateDigest;
        m_store->commit(decision, m_candidate.parameters);
        m_state = m_candidate;
        m_committedVersion = decision.version;
        ++m_localSteps;
        report("applied");
        auto applied = baseFacts("APPLIED", 0);
        applied.version = decision.version;
        applied.candidateDigest = m_candidateDigest;
        publishObject("APPLIED", 0, applied, {});
        m_phase = RoundPhase::Advance;
        break;
      }
      case RoundPhase::Applied: {
        const auto requests = memberRequests("APPLIED", false);
        if (const auto wait = awaitObjects(requests)) return *wait;
        for (const auto& request : requests) {
          const auto& facts = m_admitted.at(request.key).facts;
          if (facts.version != m_committedVersion || facts.candidateDigest != m_candidateDigest)
            throw std::runtime_error("training Applied does not describe the decided version");
        }
        const auto finalStep = m_committedVersion >= m_totalSteps;
        auto facts = baseFacts("ADVANCE", 0);
        facts.version = m_committedVersion;
        facts.candidateDigest = m_candidateDigest;
        facts.final = finalStep;
        m_advanceDigest = publishObject("ADVANCE", 0, facts, {});
        m_previousAdvanceDigest = m_advanceDigest;
        if (finalStep) {
          m_phase = RoundPhase::Complete;
          break;
        }
        report("advance");
        clearRound();
        m_phase = RoundPhase::Start;
        return NativeTrainingAdvanceResult{NativeTrainingAdvance::LocalExecution, {}};
      }
      case RoundPhase::Advance: {
        // A lost Advance is refetched under the same object name.
        const ObjectRequest request{objectKey("ADVANCE", coordinator, 0), "ADVANCE", coordinator,
                                    0, true};
        if (const auto wait = awaitObjects({request})) return *wait;
        const auto& facts = m_admitted.at(request.key).facts;
        const auto finalStep = m_committedVersion >= m_totalSteps;
        if (facts.version != m_committedVersion || facts.candidateDigest != m_candidateDigest ||
            facts.final != finalStep) {
          throw std::invalid_argument("training advance does not describe the committed version");
        }
        m_advanceDigest = nativePlanningDigest(
          nativeCanonicalJson(encodeTrainingObjectFacts(facts)));
        m_previousAdvanceDigest = m_advanceDigest;
        if (finalStep) {
          auto complete = baseFacts("COMPLETE", 0);
          complete.version = m_committedVersion;
          complete.advanceDigest = m_advanceDigest;
          publishObject("COMPLETE", 0, complete, {});
          clearRound();
          m_phase = RoundPhase::Finished;
          break;
        }
        report("advance");
        clearRound();
        m_phase = RoundPhase::Start;
        return NativeTrainingAdvanceResult{NativeTrainingAdvance::LocalExecution, {}};
      }
      case RoundPhase::Complete: {
        // A lost final acknowledgement is refetched under the same object name;
        // the coordinator answers only after every member confirmed the final
        // Advance.
        const auto requests = memberRequests("COMPLETE", true);
        if (const auto wait = awaitObjects(requests)) return *wait;
        for (const auto& request : requests) {
          const auto& facts = m_admitted.at(request.key).facts;
          if (facts.version != m_committedVersion || facts.advanceDigest != m_advanceDigest)
            throw std::runtime_error("training completion does not confirm the final Advance");
        }
        m_phase = RoundPhase::Finished;
        break;
      }
    }
  }
}

NativeTrainingAdvanceResult
NativeTrainingSession::advance()
{
  // A released session stays terminal: the worker must be able to observe the
  // terminal state after release without resurrecting any retained state.
  if (m_released || m_terminal)
    return NativeTrainingAdvanceResult{NativeTrainingAdvance::Terminal, {}};
  try {
    if (m_admission.executionGuard) m_admission.executionGuard();
    if (!m_executor) start();
    // A multi-replica plan drives the sealed edge classes; the local path below
    // stays exactly as it is for a single-replica session.
    if (m_admission.plan->spec.replicas > 1) return advanceMulti();
    if (m_committedVersion >= m_totalSteps) {
      finish();
      return NativeTrainingAdvanceResult{NativeTrainingAdvance::Terminal, {}};
    }

    auto step = loadStepShard(m_committedVersion);
    if (!step.load.reader) {
      if (!step.load.pending.valid())
        throw std::runtime_error("training shard source returned no reader and no pending load");
      // Park the caller: the worker returns its thread and resumes through its
      // own wait/ready queues once the shard becomes readable.
      return NativeTrainingAdvanceResult{NativeTrainingAdvance::Wait, step.load.pending};
    }

    if (m_admission.executionGuard) m_admission.executionGuard();
    report("computing");
    const auto& range = step.range;
    const auto batchRows = static_cast<std::size_t>(range.batchRows);
    TrainingStepStats stats;
    TrainingLocalState next;
    if (m_admission.plan->spec.mode == TrainingReplicaMode::SyncDp) {
      next = m_executor->runDpStep(m_state, *step.load.reader,
                                   static_cast<std::size_t>(range.begin),
                                   static_cast<std::size_t>(range.count),
                                   batchRows, &stats);
    }
    else {
      next = m_executor->runFedAvgEpoch(m_state, *step.load.reader, batchRows, &stats);
    }
    m_localBatches += stats.batches;
    m_localValidSamples += stats.validSamples;
    report("ready");

    TrainingDecisionRecord decision;
    decision.planDigest = m_planDigest;
    decision.requestId = m_admission.requestId;
    decision.attemptEpoch = m_admission.attemptEpoch;
    decision.version = m_committedVersion + 1;
    decision.members = {m_admission.role};
    decision.parameterDigest = nativeTrainingParameterDigest(
      m_admission.program.layout(), next.parameters);
    m_store->commit(decision, next.parameters);
    m_state = std::move(next);
    m_committedVersion = decision.version;
    ++m_localSteps;
    report("applied");
    if (m_committedVersion < m_totalSteps) report("advance");
    return NativeTrainingAdvanceResult{NativeTrainingAdvance::LocalExecution, {}};
  }
  catch (const std::exception& error) {
    // Cancellation, an expired attempt and every admission failure release the
    // retained objects and leave no terminal result behind.
    try { report("failed", error.what()); }
    catch (...) { }
    release();
    throw;
  }
}

NativeTrainingSessionRunner::NativeTrainingSessionRunner(
  std::shared_ptr<NativeTrainingSession> session)
  : m_session(std::move(session))
{
  if (!m_session)
    throw std::invalid_argument("training session runner requires a session");
}

std::map<std::string, TensorBundle>
NativeTrainingSessionRunner::run(const RoleExecutionContext&)
{
  throw std::logic_error("a training session runner produces no ordinary role output");
}

std::shared_ptr<NativeTrainingSession>
nativeTrainingSessionOf(const std::shared_ptr<NativeModelRunner>& runner)
{
  const auto training = std::dynamic_pointer_cast<NativeTrainingSessionRunner>(runner);
  return training ? training->session() : nullptr;
}

} // namespace ndnsf::di
