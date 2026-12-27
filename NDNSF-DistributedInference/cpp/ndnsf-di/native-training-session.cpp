#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-training-session.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ProviderRoleWorker.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/request-work-statistics.hpp"

#include <ndn-cxx/util/scope.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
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
         kind == "GRADIENT_UP" || kind == "GRADIENT_GROUP" || kind == "GRADIENT_DOWN" ||
         kind == "DELTA_GROUP" || kind == "READY" || kind == "DECISION" || kind == "APPLIED" ||
         kind == "ADVANCE" || kind == "COMPLETE";
}

float
checkedFedAvgValue(double value, const char* message)
{
  if (!std::isfinite(value) || std::abs(value) > std::numeric_limits<float>::max())
    throw std::runtime_error(message);
  return static_cast<float>(value);
}

// TrainingSpec::validate seals role and range tables in role-index order.
const TrainingShardRange&
roundRange(const TrainingSpec& spec, std::uint64_t version, std::uint64_t role)
{
  return spec.steps.empty() ? spec.roles.at(role).shard
                            : spec.steps.at(version).ranges.at(role).range;
}

bool
sameRange(const TrainingShardRange& a, const TrainingShardRange& b)
{
  return a.id == b.id && a.version == b.version && a.digest == b.digest &&
         a.begin == b.begin && a.count == b.count && a.batchRows == b.batchRows;
}

std::string
optimizerDigest(const AdamWState& adam)
{
  return nativePlanningDigest(nativeCanonicalJson(NativeJson{
    {"step", adam.step}, {"m", adam.m}, {"v", adam.v}}));
}

std::string
momentDigest(const std::vector<float>& values)
{
  static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
  const auto* bytes = reinterpret_cast<const std::uint8_t*>(values.data());
  const auto size = values.size() * sizeof(float);
  const std::uint32_t one = 1;
  if (*reinterpret_cast<const unsigned char*>(&one) == 1)
    return nativePlanningDigest(bytes, size);

  std::vector<std::uint8_t> littleEndian(size);
  for (std::size_t i = 0; i < size; i += sizeof(float))
    std::reverse_copy(bytes + i, bytes + i + sizeof(float), littleEndian.data() + i);
  return nativePlanningDigest(littleEndian.data(), size);
}

// applyTrainingAdamW has already validated equal lengths and finite moments.
std::string
binaryReadyOptimizerDigest(const AdamWState& adam)
{
  return nativePlanningDigest(nativeCanonicalJson(NativeJson{
    {"schema", "ndnsf-di-ready-adamw-f32le-v1"}, {"step", adam.step},
    {"count", adam.m.size()}, {"m", momentDigest(adam.m)}, {"v", momentDigest(adam.v)}}));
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

  // The snapshot option is admitted only with the ports that own it. With no
  // save configuration nothing may persist parameters, moments or samples, so
  // a snapshot store or publisher is refused outright.
  const auto& checkpointing = m_admission.checkpointing;
  const bool coordinator = m_admission.binding.roleIndex == 0;
  if (plan.spec.checkpointEvery != 0) {
    if (!coordinator && (checkpointing.store || checkpointing.publisher)) {
      throw std::invalid_argument("only the training coordinator may save a snapshot");
    }
    if (coordinator && (!checkpointing.store || !checkpointing.publisher ||
                        checkpointing.saverIdentity.empty() ||
                        checkpointing.producerPrefix.empty())) {
      throw std::invalid_argument(
        "training snapshot saving requires a store, a publisher and a Producer identity");
    }
  }
  else if (checkpointing.store || checkpointing.publisher) {
    throw std::invalid_argument(
      "training session admits no snapshot store without a save interval");
  }
  if (!plan.spec.restoreReference.empty() && (coordinator || !plan.spec.restore) &&
      (!checkpointing.source || !checkpointing.originalAttemptActive)) {
    throw std::invalid_argument(
      "training restore requires an authorized snapshot source and an original attempt check");
  }
  if (plan.spec.checkpointEvery != 0 || !plan.spec.restoreReference.empty())
    m_contract = TrainingCheckpointContract::fromPlan(plan);
  if (plan.spec.replicas == 1) {
    // A single-replica plan carries no edge and keeps the local path.
    if (!plan.edges.empty())
      throw std::invalid_argument("single-replica training plan cannot carry network edges");
  }
  else {
    // Multi-replica training drives the sealed edge classes. The plan already
    // sealed and validated the complete edge graph.
    if (plan.spec.mode != TrainingReplicaMode::SyncDp &&
        plan.spec.mode != TrainingReplicaMode::FedAvg) {
      throw std::invalid_argument(
        "training session admits a multi-replica synchronous DP or FedAvg plan only");
    }
    m_fedAvg = plan.spec.mode == TrainingReplicaMode::FedAvg;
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
                                                       plan.spec.optimizer, nullptr, m_statistics);
  // A warm round starts from the sealed initial values: the state is built here
  // from the immutable program and never from a previous request.
  m_state = m_executor->initialState();
  m_store = std::make_unique<TrainingStateStore>(m_planDigest, m_admission.requestId,
                                                 m_admission.attemptEpoch,
                                                 m_admission.program.layout(),
                                                 m_state.parameters);
  if (plan.spec.restore && !m_coordinator) {
    // Only the original saver may open the protected file. Members receive
    // the verified state over their sealed coordinator-to-member START edge.
    m_phase = RoundPhase::Restore;
  }
  else if (!plan.spec.restoreReference.empty()) {
    NativeWorkScope work(m_statistics, "training-restore", NativeWorkKind::LOCAL);
    const auto& checkpointing = m_admission.checkpointing;
    if (checkpointing.originalAttemptActive())
      throw std::runtime_error(
        "the original attempt of this snapshot may still continue; restore is refused");
    const auto wire = checkpointing.source->recover(plan.spec.restoreReference);
    restoreCheckpoint(wire);
    if (plan.spec.restore && plan.spec.replicas > 1) {
      if (!m_transport)
        throw std::logic_error("training restore requires the sealed START transport");
      const auto edge = deriveTrainingObjectEdge(sealedOutputEdge("START"), 0, 0);
      auto facts = baseFacts("START", 0);
      facts.stateDigest = plan.spec.restoreReference;
      facts.parameterCount = plan.geometry.parameterCount;
      facts.members = m_roles;
      const auto bundle = encodeTrainingObject(edge.tensors.front(), facts, {}, {}, wire);
      m_transport->io->publishOutput(m_transport->sessionId, edge, bundle);
    }
  }
  m_started = true;
  report("start");
}

NativeTrainingSession::StepShard
NativeTrainingSession::loadStepShard(std::uint64_t stepIndex) const
{
  NativeWorkScope work(m_statistics, "training-shard", NativeWorkKind::LOCAL);
  const auto& spec = m_admission.plan->spec;
  const auto roleIndex = m_admission.binding.roleIndex;
  const auto& range = roundRange(spec, stepIndex, roleIndex);

  // Read only what the sealed role binding authorizes.
  const NativeTrainingShardIdentityV1 identity{range.id, range.version, range.digest};
  const auto& authorized = m_admission.binding.shards;
  if (std::find(authorized.begin(), authorized.end(), identity) == authorized.end())
    throw std::invalid_argument("training step names a shard this role may not read");

  StepShard step;
  step.range = range;
  step.load = m_admission.shards->loadObserved(identity, m_statistics);
  if (step.load.reader) {
    if (step.load.reader->version() != identity.version ||
        step.load.reader->digest() != identity.digest) {
      throw std::invalid_argument("training shard differs from its admitted identity");
    }
    if (range.begin + range.count > step.load.reader->sampleCount())
      throw std::out_of_range("training step range exceeds the admitted shard");
    // The owned FedAvg shard must still be complete when this round reads a slice.
    const auto& owned = spec.roles.at(roleIndex).shard;
    if (spec.mode == TrainingReplicaMode::FedAvg &&
        (owned.begin != 0 || owned.count != step.load.reader->sampleCount())) {
      throw std::invalid_argument(
        "training federated shard range does not cover its admitted shard");
    }
  }
  return step;
}

bool
NativeTrainingProgressReport::matchesPlan(const NativeJson& details, const std::string& role,
                                          const NativeTrainingPlanV1& plan)
{
  const auto hasString = [&] (const char* field) {
    return details.contains(field) && details.at(field).is_string();
  };
  if (!hasString("schema") || details.at("schema") != NATIVE_TRAINING_PROGRESS_SCHEMA_V1 ||
      !hasString("role") || details.at("role") != role ||
      !hasString("request_id") || !hasString("plan_digest") || !hasString("phase") ||
      !hasString("loss_basis") || !hasString("latest_snapshot_digest") ||
      !hasString("failure_boundary"))
    return false;
  for (const auto* field : {"completed", "total", "sequence"}) {
    if (!details.contains(field) || !details.at(field).is_number_unsigned())
      return false;
  }
  const auto completed = details.at("completed").get<std::uint64_t>();
  const auto total = plan.totalSteps();
  const auto* basis = role == plan.coordinatorRole() ? "global" : "local";
  if (details.at("loss_basis") != basis || details.at("total") != total ||
      completed > total || details.at("sequence") == 0)
    return false;
  const auto& phase = details.at("phase");
  return phase == "start" || phase == "restored" || phase == "computing" || phase == "ready" ||
         phase == "applied" || phase == "advance" || phase == "failed" ||
         (phase == "complete" && completed == total);
}

void
NativeTrainingSession::report(const std::string& phase, const std::string& failureBoundary)
{
  const auto sequence = ++m_sequence;
  if (!m_admission.progressSink) return;
  const NativeJson details{
    {"schema", NATIVE_TRAINING_PROGRESS_SCHEMA_V1},
    {"request_id", m_admission.requestId},
    {"plan_digest", m_planDigest},
    {"role", m_admission.role},
    {"completed", m_completedSteps},
    {"total", m_totalSteps},
    {"phase", phase},
    {"local_batch", m_localBatches},
    {"local_valid_samples", m_localValidSamples},
    {"loss_basis", m_coordinator ? "global" : "local"},
    {"latest_snapshot_digest", m_latestSnapshotReference},
    {"failure_boundary", failureBoundary},
    {"sequence", sequence}};
  NativeTrainingProgressReport entry;
  entry.details = nativeCanonicalJson(details);
  entry.phase = phase;
  entry.completed = m_completedSteps;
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
NativeTrainingSession::setWorkStatistics(std::shared_ptr<NativeWorkStatistics> statistics)
{
  if (m_started || m_released)
    throw std::logic_error("training statistics cannot change after the session starts");
  m_statistics = std::move(statistics);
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
  const auto parameterDigest = m_store->parameterDigest(parameters);
  NativeJson result{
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
    {"parameter_digest", parameterDigest}};
  if (plan.spec.optimizer.kind == TrainingOptimizerKind::AdamW) {
    NativeWorkScope work(m_statistics, "training-result-optimizer-digest", NativeWorkKind::LOCAL);
    result["optimizer_digest"] = optimizerDigest(m_state.adam);
  }
  if (m_restoredVersion != 0)
    result["restored_version"] = m_restoredVersion;
  const auto& checkpointing = m_admission.checkpointing;
  if (m_coordinator && checkpointing.publisher) {
    if (const auto ref = checkpointing.publisher->publishedReference()) {
      if (ref->snapshotDigest != m_latestSnapshotReference ||
          ref->originalRequestId != m_admission.requestId ||
          ref->originalAttemptEpoch != m_admission.attemptEpoch)
        throw std::runtime_error("training checkpoint publication differs from this attempt");
      result["checkpoint"] = nativeParseJson(ref->canonicalJson());
    }
  }
  const auto wire = nativeCanonicalJson(result);
  if (wire.size() > plan.spec.maxResultBytes)
    throw std::runtime_error("training result exceeds the sealed result bound");
  m_result.assign(wire.begin(), wire.end());
  if (m_coordinator && checkpointing.markCompleted)
    checkpointing.markCompleted();
  // Weights, gradients, cursors and optimizer state do not outlive the last
  // committed version; only the encoded result is retained.
  releaseTrainingState();
  report("complete");
  m_terminal = true;
}

void
NativeTrainingSession::releaseTrainingState()
{
  if (!m_executor && !m_store) return;
  NativeWorkScope work(m_statistics, "training-release", NativeWorkKind::LOCAL);
  m_executor.reset();
  m_store.reset();
  m_state = TrainingLocalState{};
  m_lookahead.reset();
  std::vector<float>().swap(m_localDelta);
  m_admission.checkpointing = NativeTrainingCheckpointing{};
}

void
NativeTrainingSession::requireWaitNotExpired()
{
  if (!m_admission.waitDeadline)
    return;
  if (std::chrono::steady_clock::now() >= m_admission.waitDeadline()) {
    // A timeout says nothing about any other node: no rollback, reselection or
    // resume is implied, and no state changes here.
    throw std::runtime_error(
      "training wait deadline expired; no peer state is implied by this timeout");
  }
}

std::shared_future<void>
NativeTrainingSession::boundedWait(std::shared_future<void> token)
{
  if (!m_admission.waitDeadline)
    return token;
  const auto deadline = m_admission.waitDeadline();
  // The parked wait becomes ready at the earliest of its own completion and the
  // deadline; the observer never submits work to the Face.
  return std::async(std::launch::async, [token, deadline] {
    token.wait_until(deadline);
  }).share();
}

void
NativeTrainingSession::requireNoRecordedDecisions()
{
  const auto& log = m_admission.checkpointing.decisions;
  if (!log)
    return;
  switch (log->scan(m_planDigest, m_admission.requestId, m_admission.attemptEpoch)) {
    case TrainingDecisionScan::None:
      return;
    case TrainingDecisionScan::Decided:
      throw std::runtime_error(
        "training attempt already holds committed decisions; its terminal response must be "
        "refetched instead of re-executed");
    case TrainingDecisionScan::ReadFailure:
      throw std::runtime_error(
        "training attempt decision history cannot be read; its state is unknown");
  }
  throw std::logic_error("training decision scan returned no outcome");
}

bool
NativeTrainingSession::commitDecision(TrainingDecisionRecord decision,
                                      const std::vector<float>& candidate)
{
  NativeWorkScope work(m_statistics, "training-commit", NativeWorkKind::LOCAL);
  if (m_admission.executionGuard) m_admission.executionGuard();
  requireWaitNotExpired();
  const auto& log = m_admission.checkpointing.decisions;
  if (!log) {
    m_store->commit(decision, candidate);
    return true;
  }
  // Only a replay by the session that applied the decision may reuse it.
  const TrainingDecisionKey key{decision.planDigest, decision.requestId, decision.attemptEpoch,
                                decision.version};
  TrainingDecisionRecord recorded;
  const auto state = log->lookup(key, &recorded);
  if (state == TrainingDecisionLookup::ReadFailure)
    throw std::runtime_error("training decision slot exists but cannot be read");
  if (state == TrainingDecisionLookup::Decided) {
    // Only an identical decision may reuse the slot, and the package it
    // describes is already published: it is never republished under its
    // original name.
    if (nativeTrainingDecisionRecordCanonical(recorded) !=
        nativeTrainingDecisionRecordCanonical(decision)) {
      throw std::invalid_argument("training decision slot already holds a different decision");
    }
    if (m_committedVersion != decision.version) {
      throw std::runtime_error(
        "training decision was already published by another attempt; it is not re-executed");
    }
    return false;
  }
  if (decision.version <= m_committedVersion)
    throw std::runtime_error("training decision record disappeared after commit");
  m_store->commit(decision, candidate);
  // Recheck the slot under the cross-process lock. An identical record written
  // since lookup() belongs to another publisher and cannot authorize a new packet.
  const auto started = std::chrono::steady_clock::now();
  const auto countRecord = ndn::make_scope_exit([&] {
    if (!m_statistics) return;
    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now() - started).count();
    work.finish();
    m_statistics->addCount("training-decision-record-calls", 1);
    m_statistics->addCount("training-decision-record-ns", elapsed);
  });
  log->record(decision, true);
  return true;
}

void
NativeTrainingSession::restoreCheckpoint(const std::vector<std::uint8_t>& wire)
{
  const auto& spec = m_admission.plan->spec;
  const auto& reference = spec.restoreReference;
  if (nativeTrainingCheckpointReference(wire) != reference)
    throw std::invalid_argument("recovered training snapshot differs from the named reference");
  const auto snapshot = decodeTrainingCheckpoint(wire, *m_contract);
  if (spec.restore) {
    const auto& sealed = *spec.restore;
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
    if (wire.size() > sealed.protectedWireBytes ||
        snapshot.saverIdentity != sealed.saverIdentity ||
        snapshot.originalRequestId != sealed.originalRequestId ||
        snapshot.originalAttemptEpoch != sealed.originalAttemptEpoch ||
        m_admission.attemptEpoch <= sealed.originalAttemptEpoch ||
        now < 0 || static_cast<std::uint64_t>(now) < snapshot.createdAtMs ||
        static_cast<std::uint64_t>(now) >= snapshot.validUntilMs)
      throw std::invalid_argument("training snapshot violates its sealed origin or lifetime");
  }
  // A restore is an explicit new branch: it names the reference with a new
  // request and a new attempt, and it never claims the original attempt's work.
  if (snapshot.originalRequestId == m_admission.requestId ||
      snapshot.originalAttemptEpoch == m_admission.attemptEpoch) {
    throw std::invalid_argument("training restore requires a new request and a new attempt");
  }
  const auto& layout = m_admission.program.layout();
  if (nativeTrainingParameterDigest(layout, snapshot.parameters) != snapshot.parameterDigest)
    throw std::invalid_argument("training snapshot parameters differ from this program layout");
  const auto expectedRanges = trainingNextRanges(*m_admission.plan, snapshot.completedVersion);
  if (snapshot.nextRanges.size() != expectedRanges.size()) {
    throw std::invalid_argument("training snapshot next ranges differ from the sealed plan");
  }
  for (std::size_t index = 0; index < expectedRanges.size(); ++index) {
    if (!sameRange(snapshot.nextRanges[index], expectedRanges[index])) {
      throw std::invalid_argument("training snapshot next ranges differ from the sealed plan");
    }
  }

  TrainingCommittedState state;
  state.version = snapshot.completedVersion;
  state.parameters = snapshot.parameters;
  state.adam = snapshot.adam;
  state.updates = snapshot.updates;
  state.decisions = snapshot.decisions;
  m_store->restoreCommittedState(std::move(state));
  m_state.parameters = snapshot.parameters;
  m_state.adam = snapshot.adam;
  m_state.updates = snapshot.updates;
  m_committedVersion = snapshot.completedVersion;
  m_completedSteps = snapshot.completedVersion;
  m_restoredVersion = snapshot.completedVersion;
  m_latestSnapshotReference = reference;
}

void
NativeTrainingSession::saveCommittedCheckpoint()
{
  const auto& plan = *m_admission.plan;
  const auto& checkpointing = m_admission.checkpointing;
  if (plan.spec.checkpointEvery == 0 || !m_coordinator || !m_contract)
    return;
  if (m_committedVersion == 0 || m_committedVersion % plan.spec.checkpointEvery != 0 ||
      m_savedVersion == m_committedVersion || (plan.spec.checkpointOnce && m_savedVersion)) {
    return;
  }

  NativeWorkScope work(m_statistics, "training-save", NativeWorkKind::LOCAL);
  TrainingCommittedState state;
  state.version = m_committedVersion;
  state.parameters = m_state.parameters;
  state.adam = m_state.adam;
  state.updates = m_state.updates;
  if (checkpointing.decisions) {
    std::vector<TrainingDecisionRecord> records;
    const auto scan = checkpointing.decisions->scan(m_planDigest, m_admission.requestId,
                                                    m_admission.attemptEpoch, &records);
    if (scan != TrainingDecisionScan::Decided)
      throw std::runtime_error("training snapshot has no complete decision credentials");
    state.decisions = std::move(records);
  }
  else {
    const auto last = m_store->lastDecision();
    if (!last)
      throw std::logic_error("training snapshot has no committed decision");
    state.decisions = {*last};
  }
  state = m_store->saveCheckpoint(std::move(state));

  TrainingCheckpointSnapshot snapshot;
  snapshot.contract = *m_contract;
  snapshot.completedVersion = state.version;
  snapshot.parentVersion = state.version - 1;
  snapshot.parameters = state.parameters;
  snapshot.parameterDigest = state.decisions.back().parameterDigest;
  snapshot.adam = state.adam;
  snapshot.updates = state.updates;
  snapshot.nextRanges = trainingNextRanges(plan, state.version);
  snapshot.decisions = state.decisions;
  snapshot.originalRequestId = m_admission.requestId;
  snapshot.originalAttemptEpoch = m_admission.attemptEpoch;
  snapshot.saverIdentity = checkpointing.saverIdentity;

  // The store writes the file and publishes its immutable Producer-owned
  // reference only once that file is complete.
  TrainingCheckpointPublication publication;
  publication.publisher = checkpointing.publisher;
  publication.saverIdentity = checkpointing.saverIdentity;
  publication.producerPrefix = checkpointing.producerPrefix;
  const auto file = checkpointing.store->saveCheckpoint(std::move(snapshot), publication);
  m_latestSnapshotReference = file.reference;
  m_savedVersion = state.version;
}

void
NativeTrainingSession::release()
{
  // The owner released this session itself, so a later advance reports the
  // terminal state instead of the failure that may have ended it.
  m_ownerReleased = true;
  teardown();
}

void
NativeTrainingSession::teardown()
{
  // Teardown is idempotent: a second call must not cancel and drain the
  // transport again or re-drop state another path already released.
  if (m_released) return;
  // Stop producing first: a released session never advances again.
  m_released = true;
  // Cancel and drain outstanding I/O before any retained object is dropped.
  if (m_transport) {
    auto* cancellable = dynamic_cast<PromptCancellableDependencyIo*>(m_transport->io.get());
    if (cancellable != nullptr) {
      try { cancellable->cancelPendingPrefetches(); }
      catch (const std::exception& error) { m_releaseFailure = error.what(); }
      try { cancellable->drainPendingPrefetches(); }
      catch (const std::exception& error) {
        if (m_releaseFailure.empty())
          m_releaseFailure = error.what();
      }
    }
  }
  // Then release the working copies and the cache references.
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
  m_admission.checkpointing = {};
  m_statistics.reset();
  // Leases are owned by the invocation owner and are released after this
  // session reports its terminal state.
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
  if (edge.consumerRoles != found->readers ||
      (!output && std::find(found->readers.begin(), found->readers.end(), m_admission.role) ==
                    found->readers.end()))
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
  if (kind == "DELTA" || kind == "READY")
    facts.deltaBaseVersion = m_localDeltaBase;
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
  fetch.generation = m_generation;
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
  if (kind == "DELTA" || kind == "READY") {
    const auto& spec = m_admission.plan->spec;
    std::optional<std::uint64_t> expected;
    if (!spec.lookaheadRoles.empty())
      expected = spec.fedAvgBaseVersion(sealedRoleIndex(writer), m_roundVersion);
    if (facts.deltaBaseVersion != expected)
      throw std::invalid_argument("training delta base version differs from the sealed schedule");
  }
  if (facts.bucketCount != m_buckets.bucketCount() || facts.bucket >= m_buckets.bucketCount())
    throw std::invalid_argument("training object bucket differs from the sealed bucket table");
}

TrainingObjectAdmission
NativeTrainingSession::admitObject(const ObjectRequest& request, const TensorBundle& bundle)
{
  const auto bound = m_phase == RoundPhase::Restore ? m_admission.binding.restoreBytes : 0;
  auto admission = admitTrainingObject(bundle, request.kind, bound);
  const auto& facts = admission.facts;
  requireRoundFacts(facts, request.kind, request.writer);
  if (facts.bucket != request.bucket)
    throw std::invalid_argument("training object bucket differs from its sealed instance");
  const bool sum = request.kind == "GRADIENT_GROUP" || request.kind == "GRADIENT_DOWN" ||
                   request.kind == "DELTA_GROUP";
  if (request.kind != "GRADIENT" && request.kind != "GRADIENT_UP" && !sum &&
      request.kind != "DELTA" && request.kind != "CANDIDATE")
    return admission;

  const auto candidate = request.kind == "CANDIDATE";
  const auto offset = m_buckets.offsets[static_cast<std::size_t>(request.bucket)];
  const auto count = m_buckets.counts[static_cast<std::size_t>(request.bucket)];
  if (facts.elementOffset != offset || facts.elementCount != count) {
    throw std::invalid_argument(candidate
      ? "training candidate carries the wrong sealed slice"
      : "training contribution carries the wrong sealed slice");
  }
  const auto valueName = trainingObjectValueTensorName(bundle.name);
  const NamedTensorView* values = nullptr;
  for (const auto& tensor : admission.tensors) {
    if (tensor.name == valueName) values = &tensor;
  }
  if (values == nullptr ||
      facts.bucketDigest != sha256TensorBytesView(values->payload)) {
    throw std::invalid_argument(candidate
      ? "training candidate payload differs from its digest"
      : "training contribution payload differs from its digest");
  }
  if (candidate || sum) return admission;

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
  else {
    requireSealedSampleCount(request.writer, facts.validSamples);
  }
  return admission;
}

std::size_t
NativeTrainingSession::sealedRoleIndex(const std::string& writer) const
{
  const auto position = std::find(m_roles.begin(), m_roles.end(), writer);
  if (position == m_roles.end())
    throw std::invalid_argument("training contribution names an unknown sealed role");
  return static_cast<std::size_t>(std::distance(m_roles.begin(), position));
}

void
NativeTrainingSession::requireSealedSampleCount(const std::string& writer,
                                               std::uint64_t samples) const
{
  const auto& spec = m_admission.plan->spec;
  const auto expected = roundRange(spec, m_roundVersion, sealedRoleIndex(writer)).count;
  if (samples != expected)
    throw std::invalid_argument("training contribution count differs from the sealed shard");
}

std::optional<NativeTrainingAdvanceResult>
NativeTrainingSession::awaitObjects(const std::vector<ObjectRequest>& requests)
{
  // A late package of an earlier round can never revive a work item: its read
  // is dropped and the current round starts its own.
  for (auto entry = m_fetches.begin(); entry != m_fetches.end();) {
    if (entry->second.generation != m_generation)
      entry = m_fetches.erase(entry);
    else
      ++entry;
  }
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
      return NativeTrainingAdvanceResult{NativeTrainingAdvance::Wait, boundedWait(token),
                                         request.kind};
  }

  const ObjectRequest* refetched = nullptr;
  for (const auto& request : requests) {
    if (m_admitted.count(request.key) != 0) continue;
    const auto entry = m_fetches.find(request.key);
    TensorBundle bundle;
    try {
      bundle = entry->second.result.get();
    }
    catch (...) {
      if (!request.refetchable || entry->second.refetched) throw;
      // A lost Applied, Advance or final acknowledgement is refetched under the same
      // object name: the round stays open and no success is reported.
      // Permit one additional read after the transport has exhausted its retries.
      auto retry = startObjectFetch(entry->second.edge);
      retry.refetched = true;
      entry->second = std::move(retry);
      refetched = &request;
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
    return NativeTrainingAdvanceResult{NativeTrainingAdvance::Wait, boundedWait(token),
                                       refetched->kind};
  return std::nullopt;
}

std::string
NativeTrainingSession::publishObject(const std::string& kind, std::uint64_t bucket,
                                     const TrainingObjectFacts& facts,
                                     const std::vector<float>& values)
{
  NativeWorkScope work(m_statistics, "training-publish", NativeWorkKind::LOCAL);
  const auto edge = deriveTrainingObjectEdge(sealedOutputEdge(kind), m_roundVersion, bucket);
  const auto bundle = encodeTrainingObject(edge.tensors.front(), facts, values);
  m_transport->io->publishOutput(m_transport->sessionId, edge, bundle);
  return nativePlanningDigest(nativeCanonicalJson(encodeTrainingObjectFacts(facts)));
}

std::string
NativeTrainingSession::publishBuckets(const std::string& kind, const std::vector<float>& source,
                                      const std::vector<std::string>& members)
{
  NativeWorkScope work(m_statistics, "training-publish", NativeWorkKind::LOCAL);
  // Coordinators and group leaders add their own input locally under the
  // same tensor name as the received input. No self-edge is created.
  const auto& spec = m_admission.plan->spec;
  const bool leader = spec.hierarchical && m_admission.binding.roleIndex % 2 == 0;
  const bool publish = !(kind == "DELTA" && (m_coordinator || leader)) &&
                       !(kind == "GRADIENT_UP" && leader);
  std::string localBundleName;
  if (!publish) {
    const auto peer = m_admission.binding.roleIndex + 1;
    localBundleName = sealedInputEdge(kind, m_roles.at(peer)).tensors.at(0);
  }
  const auto bucketCount = m_buckets.bucketCount();
  if (source.size() != m_buckets.parameterCount)
    throw std::logic_error("training contribution differs from the sealed parameter count");
  std::vector<std::string> bucketDigests;
  bucketDigests.reserve(bucketCount);
  for (std::size_t bucket = 0; bucket < bucketCount; ++bucket) {
    const auto* data = source.data() + m_buckets.offsets[bucket];
    bucketDigests.push_back(sha256TensorBytesView(ndn::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(data), m_buckets.counts[bucket] * sizeof(float))));
  }
  auto facts = baseFacts(kind, 0);
  facts.members = members;
  if (members.empty()) {
    facts.validSamples = m_localRoundSamples;
    facts.lossSum = m_localLossSum;
  }
  for (const auto& member : members) {
    const auto& contribution = m_contributions.at(member);
    facts.contributionDigests.push_back(contribution.contributionDigest);
    facts.contributionSamples.push_back(contribution.validSamples);
    facts.contributionLosses.push_back(contribution.lossSum);
  }
  facts.contributionDigest = trainingContributionDigest(facts, bucketDigests);
  for (std::size_t bucket = 0; bucket < bucketCount; ++bucket) {
    if ((spec.hierarchical || !spec.lookaheadRoles.empty()) && m_admission.executionGuard)
      m_admission.executionGuard();
    facts.bucket = bucket;
    facts.elementOffset = m_buckets.offsets[bucket];
    facts.elementCount = m_buckets.counts[bucket];
    facts.bucketDigest = bucketDigests[bucket];
    std::optional<DependencyEdge> edge;
    if (publish) {
      edge = deriveTrainingObjectEdge(sealedOutputEdge(kind), m_roundVersion, bucket);
    }
    const auto bundleName = edge ? edge->tensors.front() : localBundleName;
    const auto begin = source.begin() + facts.elementOffset;
    auto bundle = encodeTrainingObject(bundleName, facts, {begin, begin + facts.elementCount});
    if (kind == "GRADIENT_DOWN" || kind == "DELTA_GROUP") {
      // Only the reader needs this sum for its next reduction or update.
      m_transport->io->publishOutput(m_transport->sessionId, *edge, bundle);
      continue;
    }
    const auto key = objectKey(kind, m_admission.role, bucket);
    auto slot = m_retained.emplace(key, std::move(bundle));
    if (!slot.second)
      throw std::logic_error("training role published one bucket twice");
    // The own contribution goes through the same layout and numeric admission
    // as a remote one; it never travels back over the network.
    const ObjectRequest request{key, kind, m_admission.role, bucket, false};
    m_admitted.emplace(key, admitObject(request, slot.first->second));
    if (edge) m_transport->io->publishOutput(m_transport->sessionId, *edge,
                                             slot.first->second);
  }
  return facts.contributionDigest;
}

std::optional<NativeTrainingAdvanceResult>
NativeTrainingSession::awaitGradient(const std::string& kind, std::size_t writerIndex)
{
  const auto& writer = m_roles.at(writerIndex);
  const auto bucketCount = m_buckets.bucketCount();
  std::vector<ObjectRequest> requests;
  for (std::size_t bucket = 0; bucket < bucketCount; ++bucket)
    requests.push_back({objectKey(kind, writer, bucket), kind, writer, bucket, false});
  if (const auto wait = awaitObjects(requests)) return wait;
  verifyContribution(kind, writerIndex);
  return std::nullopt;
}

void
NativeTrainingSession::verifyContribution(const std::string& kind, std::size_t writerIndex)
{
  const auto& writer = m_roles.at(writerIndex);
  const auto& first = m_admitted.at(objectKey(kind, writer, 0)).facts;
  const std::string label = m_fedAvg ? "training delta" : "training gradient";
  std::vector<std::string> buckets;
  for (std::size_t bucket = 0; bucket < m_buckets.bucketCount(); ++bucket) {
    const auto& facts = m_admitted.at(objectKey(kind, writer, bucket)).facts;
    if (facts.contributionDigest != first.contributionDigest || facts.members != first.members ||
        facts.contributionDigests != first.contributionDigests ||
        facts.contributionSamples != first.contributionSamples ||
        facts.contributionLosses != first.contributionLosses) {
      throw std::invalid_argument(label + " buckets disagree on contributions");
    }
    buckets.push_back(facts.bucketDigest);
  }
  if (kind != "GRADIENT_UP" && kind != "DELTA") {
    const auto members = kind == "GRADIENT_DOWN" ? m_roles :
      std::vector<std::string>{writer, m_roles.at(writerIndex + 1)};
    if (first.members != members || first.contributionDigests.size() != members.size() ||
        first.contributionSamples.size() != members.size() ||
        first.contributionLosses.size() != members.size()) {
      throw std::invalid_argument(label + " members differ from the sealed group");
    }
    for (std::size_t index = 0; index < members.size(); ++index) {
      const auto& role = members[index];
      TrainingObjectFacts original;
      original.writer = role;
      original.validSamples = first.contributionSamples[index];
      original.lossSum = first.contributionLosses[index];
      original.contributionDigest = first.contributionDigests[index];
      requireSealedSampleCount(role, original.validSamples);
      const auto& digest = original.contributionDigest;
      if (digest.size() != 71 || digest.compare(0, 7, "sha256:") != 0 ||
          digest.find_first_not_of("0123456789abcdef", 7) != std::string::npos) {
        throw std::invalid_argument(label + " contribution has an invalid digest");
      }
      if (role == m_admission.role &&
          (digest != m_localContributionDigest || original.validSamples != m_localRoundSamples ||
           original.lossSum != m_localLossSum)) {
        throw std::invalid_argument(label + " contribution differs from local input");
      }
      m_contributions.emplace(role, std::move(original));
    }
  }
  if (trainingContributionDigest(first, buckets) != first.contributionDigest)
    throw std::invalid_argument(label + " digest differs from the complete buckets");
  if (kind == "GRADIENT_DOWN")
    m_gradientDigest = first.contributionDigest;
}

std::vector<float>
NativeTrainingSession::sumGradients(const std::string& kind,
                                    const std::vector<std::string>& writers)
{
  std::vector<float> total(static_cast<std::size_t>(m_buckets.parameterCount), 0.0f);
  for (std::size_t bucket = 0; bucket < m_buckets.bucketCount(); ++bucket) {
    // Sealed role order decides the summation order for every rank.
    std::vector<TrainingObjectAdmission> ordered;
    ordered.reserve(writers.size());
    for (const auto& role : writers)
      ordered.push_back(m_admitted.at(objectKey(kind, role, bucket)));
    const auto& first = m_retained.at(objectKey(kind, writers.front(), bucket));
    const auto contributions = trainingValueContributions(
      ordered, trainingObjectValueTensorName(first.name));
    auto* data = total.data() + m_buckets.offsets[bucket];
    sumSingleTensorBundleViewsInto(contributions, ndn::span<std::uint8_t>(
      reinterpret_cast<std::uint8_t*>(data), m_buckets.counts[bucket] * sizeof(float)));
  }
  // The next reduction stage needs only the original role facts and this
  // ordered sum. Drop the borrowed views before releasing their wire storage.
  releaseBuckets(kind, writers);
  return total;
}

void
NativeTrainingSession::releaseBuckets(const std::string& kind,
                                      const std::vector<std::string>& writers)
{
  for (const auto& role : writers) {
    for (std::size_t bucket = 0; bucket < m_buckets.bucketCount(); ++bucket) {
      const auto key = objectKey(kind, role, bucket);
      m_admitted.erase(key);
      m_retained.erase(key);
    }
  }
}

void
NativeTrainingSession::aggregateContributions(const std::string& kind,
                                              const std::vector<std::string>& writers)
{
  NativeWorkScope work(m_statistics, "training-aggregate", NativeWorkKind::LOCAL);
  NativeWorkScope reduceWork(m_statistics, "training-reduce", NativeWorkKind::LOCAL);
  const auto total = sumGradients(kind, writers);
  // Each contribution's counts are added exactly once.
  std::uint64_t samples = 0;
  double lossSum = 0.0;
  for (const auto& role : m_roles) {
    const auto& facts = m_contributions.at(role);
    if (facts.validSamples > std::numeric_limits<std::uint64_t>::max() - samples)
      throw std::runtime_error("training gradient contribution count overflow");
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
  reduceWork.finish();
  if (kind == "GRADIENT_GROUP")
    m_gradientDigest = publishBuckets("GRADIENT_DOWN", total, m_roles);
  m_candidate = m_executor->applyUpdate(m_state, gradient);
  NativeWorkScope digestWork(m_statistics, "training-parameter-digest", NativeWorkKind::LOCAL);
  m_candidateDigest = m_store->parameterDigest(m_candidate.parameters);
  digestWork.finish();
  const auto& spec = m_admission.plan->spec;
  if (spec.hierarchical) {
    NativeWorkScope ready(m_statistics, "training-ready-optimizer-digest", NativeWorkKind::LOCAL);
    m_optimizerDigest = spec.binaryOptimizerDigest ? binaryReadyOptimizerDigest(m_candidate.adam)
                                                  : optimizerDigest(m_candidate.adam);
  }
}

void
NativeTrainingSession::addDeltas(std::vector<double>& total, const std::string& kind,
                                 const std::vector<std::string>& writers)
{
  const auto& spec = m_admission.plan->spec;
  for (std::size_t bucket = 0; bucket < m_buckets.bucketCount(); ++bucket) {
    if ((spec.hierarchical || !spec.lookaheadRoles.empty()) && m_admission.executionGuard)
      m_admission.executionGuard();
    std::vector<TrainingObjectAdmission> ordered;
    ordered.reserve(writers.size());
    for (const auto& role : writers) {
      const auto entry = m_admitted.find(objectKey(kind, role, bucket));
      if (entry == m_admitted.end())
        throw std::runtime_error("training round aborted: a member bucket is missing");
      ordered.push_back(entry->second);
    }
    const auto& first = m_retained.at(objectKey(kind, writers.front(), bucket));
    const auto contributions = trainingValueContributions(
      ordered, trainingObjectValueTensorName(first.name));
    for (std::size_t role = 0; role < contributions.size(); ++role) {
      const auto weight = kind == "DELTA_GROUP" ? 1.0 :
        static_cast<double>(m_contributions.at(writers[role]).validSamples);
      const auto& payload = contributions[role].front().payload;
      for (std::size_t element = 0; element < m_buckets.counts[bucket]; ++element) {
        float value = 0.0f;
        std::memcpy(&value, payload.data() + element * sizeof(float), sizeof(float));
        total[m_buckets.offsets[bucket] + element] += weight * static_cast<double>(value);
      }
    }
  }
  releaseBuckets(kind, writers);
}

void
NativeTrainingSession::aggregateDeltas()
{
  NativeWorkScope work(m_statistics, "training-aggregate", NativeWorkKind::LOCAL);
  if (m_state.parameters.size() != static_cast<std::size_t>(m_buckets.parameterCount))
    throw std::logic_error("training state does not match the sealed bucket table");

  // Only the remote group crosses an FP32 wire boundary. Neither group divides.
  std::vector<double> total(m_state.parameters.size(), 0.0);
  if (m_admission.plan->spec.hierarchical) {
    if (!m_coordinator) {
      const std::vector<std::string> members{m_roles.at(2), m_roles.at(3)};
      addDeltas(total, "DELTA", members);
      std::vector<float> group;
      group.reserve(total.size());
      for (const auto value : total)
        group.push_back(checkedFedAvgValue(value, "training delta group sum is non-finite"));
      publishBuckets("DELTA_GROUP", group, members);
      return;
    }
    addDeltas(total, "DELTA", {m_roles.at(0), m_roles.at(1)});
    addDeltas(total, "DELTA_GROUP", {m_roles.at(2)});
  }
  else {
    addDeltas(total, "DELTA", m_roles);
  }

  // Each contribution's count is added exactly once, in sealed role order.
  std::uint64_t samples = 0;
  double lossSum = 0.0;
  m_candidateContributionDigests.clear();
  m_candidateContributionSamples.clear();
  for (const auto& role : m_roles) {
    const auto& facts = m_contributions.at(role);
    if (facts.validSamples > std::numeric_limits<std::uint64_t>::max() - samples)
      throw std::overflow_error("training delta contribution count overflow");
    samples += facts.validSamples;
    lossSum += facts.lossSum;
    m_candidateContributionDigests.push_back(facts.contributionDigest);
    m_candidateContributionSamples.push_back(facts.validSamples);
  }
  if (samples == 0)
    throw std::runtime_error("training round has no valid sample");

  // Average the factor deltas separately, dividing only by the global count.
  m_candidate = m_state;
  m_candidate.adam = {};
  m_candidate.updates = m_state.updates + 1;
  for (std::size_t index = 0; index < total.size(); ++index) {
    const auto value = static_cast<double>(m_state.parameters[index]) +
                       total[index] / static_cast<double>(samples);
    m_candidate.parameters[index] =
      checkedFedAvgValue(value, "aggregated training candidate is non-finite");
  }
  const auto loss = lossSum / static_cast<double>(samples);
  if (!std::isfinite(loss))
    throw std::runtime_error("normalized training loss is non-finite");

  m_roundSamples = samples;
  m_roundLossSum = loss;
  m_candidateDigest = m_store->parameterDigest(m_candidate.parameters);
}

void
NativeTrainingSession::publishCandidate()
{
  const auto bucketCount = m_buckets.bucketCount();
  for (std::uint64_t bucket = 0; bucket < bucketCount; ++bucket) {
    const auto index = static_cast<std::size_t>(bucket);
    const auto offset = static_cast<std::size_t>(m_buckets.offsets[index]);
    const auto count = static_cast<std::size_t>(m_buckets.counts[index]);
    if (offset + count > m_candidate.parameters.size())
      throw std::logic_error("training candidate exceeds the aggregated parameters");
    const std::vector<float> slice(m_candidate.parameters.begin() + offset,
                                   m_candidate.parameters.begin() + offset + count);
    auto facts = baseFacts("CANDIDATE", bucket);
    facts.elementOffset = m_buckets.offsets[index];
    facts.elementCount = m_buckets.counts[index];
    facts.bucketDigest = trainingValueDigest(slice);
    facts.candidateDigest = m_candidateDigest;
    facts.parameterCount = m_admission.program.layout().parameterCount();
    facts.contributionDigests = m_candidateContributionDigests;
    facts.contributionSamples = m_candidateContributionSamples;
    facts.totalValidSamples = m_roundSamples;
    publishObject("CANDIDATE", bucket, facts, slice);
  }
}

void
NativeTrainingSession::verifyCandidate()
{
  const auto coordinator = m_admission.plan->coordinatorRole();
  const auto bucketCount = m_buckets.bucketCount();
  const auto parameterCount = static_cast<std::size_t>(m_buckets.parameterCount);
  const auto& layout = m_admission.program.layout();
  const auto& first = m_admitted.at(objectKey("CANDIDATE", coordinator, 0)).facts;
  if (first.parameterCount != layout.parameterCount())
    throw std::invalid_argument("training candidate parameter count differs from the layout");
  if (first.contributionDigests.size() != m_roles.size() ||
      first.contributionSamples.size() != m_roles.size()) {
    throw std::invalid_argument("training candidate member count differs from the sealed roles");
  }
  std::uint64_t total = 0;
  for (const auto count : first.contributionSamples) {
    if (count > std::numeric_limits<std::uint64_t>::max() - total)
      throw std::overflow_error("training candidate sample total overflows uint64");
    total += count;
  }
  if (total != first.totalValidSamples)
    throw std::invalid_argument("training candidate sample total is inconsistent");
  const auto position = std::find(m_roles.begin(), m_roles.end(), m_admission.role);
  if (position == m_roles.end())
    throw std::logic_error("training role is outside the sealed roles");
  const auto own = static_cast<std::size_t>(std::distance(m_roles.begin(), position));
  if (first.contributionDigests[own] != m_localContributionDigest ||
      first.contributionSamples[own] != m_localRoundSamples) {
    throw std::invalid_argument("training candidate misreports this member's contribution");
  }

  for (std::size_t index = 0; index < m_roles.size(); ++index) {
    requireSealedSampleCount(m_roles[index], first.contributionSamples[index]);
    // The remote group leader also knows the original contribution of its peer.
    const auto seen = m_contributions.find(m_roles[index]);
    if (seen != m_contributions.end() &&
        first.contributionDigests[index] != seen->second.contributionDigest) {
      throw std::invalid_argument("training candidate misreports a group contribution");
    }
  }

  std::vector<float> parameters(parameterCount, 0.0f);
  for (std::uint64_t bucket = 0; bucket < bucketCount; ++bucket) {
    const auto index = static_cast<std::size_t>(bucket);
    const auto key = objectKey("CANDIDATE", coordinator, bucket);
    const auto& facts = m_admitted.at(key).facts;
    if (facts.candidateDigest != first.candidateDigest ||
        facts.contributionDigests != first.contributionDigests ||
        facts.contributionSamples != first.contributionSamples ||
        facts.totalValidSamples != first.totalValidSamples ||
        facts.parameterCount != first.parameterCount) {
      throw std::invalid_argument("training candidate buckets disagree");
    }
    const auto valueName = trainingObjectValueTensorName(m_retained.at(key).name);
    const NamedTensorView* values = nullptr;
    for (const auto& tensor : m_admitted.at(key).tensors) {
      if (tensor.name == valueName) values = &tensor;
    }
    const auto count = static_cast<std::size_t>(m_buckets.counts[index]);
    if (values == nullptr || values->payload.size() != count * sizeof(float))
      throw std::invalid_argument("training candidate carries no admitted values");
    const auto offset = static_cast<std::size_t>(m_buckets.offsets[index]);
    for (std::size_t element = 0; element < count; ++element) {
      float value = 0.0f;
      std::memcpy(&value, values->payload.data() + element * sizeof(float), sizeof(float));
      if (!std::isfinite(value))
        throw std::invalid_argument("training candidate holds a non-finite value");
      parameters[offset + element] = value;
    }
  }
  if (m_store->parameterDigest(parameters) != first.candidateDigest)
    throw std::invalid_argument("training candidate differs from its recomputed digest");

  m_candidate = m_state;
  m_candidate.adam = {};
  m_candidate.updates = m_state.updates + 1;
  m_candidate.parameters = std::move(parameters);
  m_candidateDigest = first.candidateDigest;
  m_roundSamples = first.totalValidSamples;
}

void
NativeTrainingSession::clearRound()
{
  // Every outstanding read of this round belongs to an earlier generation and
  // can no longer be admitted.
  ++m_generation;
  m_fetches.clear();
  m_admitted.clear();
  m_retained.clear();
  m_contributions.clear();
  m_localGradient.clear();
  if (!m_lookahead)
    m_localDelta.clear();
  m_localDeltaBase.reset();
  m_localLossSum = 0.0;
  m_localRoundSamples = 0;
  m_localContributionDigest.clear();
  m_gradientDigest.clear();
  m_optimizerDigest.clear();
  m_candidate = TrainingLocalState{};
  m_candidateDigest.clear();
  m_candidateContributionDigests.clear();
  m_candidateContributionSamples.clear();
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
  const auto roleIndex = m_admission.binding.roleIndex;
  const auto& spec = m_admission.plan->spec;
  const bool hierarchical = spec.hierarchical;
  const bool lookahead = !spec.lookaheadRoles.empty();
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
      case RoundPhase::Restore: {
        const ObjectRequest request{objectKey("START", coordinator, 0), "START", coordinator};
        if (const auto wait = awaitObjects({request})) return *wait;
        NativeWorkScope work(m_statistics, "training-restore", NativeWorkKind::LOCAL);
        const auto& admitted = m_admitted.at(request.key);
        const auto& facts = admitted.facts;
        if (facts.stateDigest != m_admission.plan->spec.restoreReference ||
            facts.members != m_roles || facts.parameterCount != layout.parameterCount())
          throw std::invalid_argument("training restore START differs from the sealed plan");
        const auto name = trainingObjectValueTensorName(m_retained.at(request.key).name);
        const auto value = std::find_if(admitted.tensors.begin(), admitted.tensors.end(),
          [&name] (const auto& tensor) { return tensor.name == name; });
        if (value == admitted.tensors.end())
          throw std::invalid_argument("training restore START lacks its snapshot");
        const auto& bytes = value->payload;
        restoreCheckpoint({bytes.data(), bytes.data() + bytes.size()});
        clearRound();
        report("restored");
        m_phase = RoundPhase::Start;
        break;
      }
      case RoundPhase::Start: {
        if (m_committedVersion == m_totalSteps) {
          // A terminal restore has no update round. Keep the parent version
          // of the restore START until all roles confirm the snapshot.
          m_phase = RoundPhase::Complete;
          break;
        }
        m_roundVersion = m_committedVersion;
        if (m_coordinator) {
          auto facts = baseFacts("START", 0);
          facts.stateDigest = m_store->parameterDigest(m_state.parameters);
          facts.parameterCount = layout.parameterCount();
          facts.members = m_roles;
          publishObject("START", 0, facts, {});
          m_phase = RoundPhase::Compute;
          break;
        }
        // START must match the committed parent before a member can use a
        // private lookahead delta or compute this round from scratch.
        const ObjectRequest request{objectKey("START", coordinator, 0), "START", coordinator, 0,
                                    false};
        if (const auto wait = awaitObjects({request})) return *wait;
        const auto& facts = m_admitted.at(request.key).facts;
        if (facts.stateDigest != m_store->parameterDigest(m_state.parameters))
          throw std::invalid_argument("training START state differs from the committed version");
        if (facts.members != m_roles)
          throw std::invalid_argument("training START member set differs from the sealed roles");
        if (facts.parameterCount != layout.parameterCount())
          throw std::invalid_argument("training START parameter count differs from the layout");
        m_phase = RoundPhase::Compute;
        break;
      }
      case RoundPhase::Compute:
      case RoundPhase::Lookahead: {
        const bool ahead = m_phase == RoundPhase::Lookahead;
        const auto target = m_roundVersion + (ahead ? 1 : 0);
        if (lookahead) {
          requireWaitNotExpired();
          if (m_admission.executionGuard) m_admission.executionGuard();
          const auto base = spec.fedAvgBaseVersion(roleIndex, target);
          if (base != m_committedVersion) {
            if (ahead || !m_lookahead || m_lookahead->parentVersion != target ||
                m_lookahead->baseVersion != base ||
                !sameRange(m_lookahead->range, roundRange(spec, target, roleIndex)) ||
                m_localDelta.size() != m_state.parameters.size()) {
              throw std::logic_error("training lookahead delta differs from its sealed round");
            }
            // The executor already counted this range when it ran on the prior base.
            m_localDeltaBase = m_lookahead->baseVersion;
            m_localLossSum = m_lookahead->lossSum;
            m_localRoundSamples = m_lookahead->range.count;
            m_lookahead.reset();
            m_phase = RoundPhase::Publish;
            break;
          }
          if (m_lookahead)
            throw std::logic_error("training lookahead delta would be overwritten");
        }
        auto step = loadStepShard(target);
        if (!step.load.reader) {
          if (!step.load.pending.valid()) {
            throw std::runtime_error(
              "training shard source returned no reader and no pending load");
          }
          return NativeTrainingAdvanceResult{NativeTrainingAdvance::Wait,
                                             boundedWait(step.load.pending), "SHARD"};
        }
        if (m_admission.executionGuard) m_admission.executionGuard();
        report("computing");
        const auto& range = step.range;
        if (m_fedAvg) {
          // The committed state stays unchanged while a member computes ahead.
          TrainingStepStats stats;
          NativeWorkScope timing(lookahead && m_roundVersion == 0 ? m_statistics : nullptr,
                                 ahead ? "training-first-lookahead" : "training-initial-local",
                                 NativeWorkKind::LOCAL);
          const auto local = m_executor->runFedAvgRange(
            m_state, *step.load.reader, range.begin, range.count, range.batchRows,
            &stats, m_admission.executionGuard);
          timing.finish();
          if (local.parameters.size() != m_state.parameters.size())
            throw std::logic_error("training local epoch changed the parameter count");
          // Delta_i = theta_i,local - theta_t, computed once per round.
          m_localDelta.resize(m_state.parameters.size());
          for (std::size_t index = 0; index < m_localDelta.size(); ++index) {
            const auto delta = static_cast<double>(local.parameters[index]) -
                               static_cast<double>(m_state.parameters[index]);
            m_localDelta[index] = checkedFedAvgValue(delta, "training local delta is non-finite");
          }
          m_localBatches += stats.batches;
          m_localValidSamples += stats.validSamples;
          if (ahead) {
            m_lookahead = PendingDelta{target, m_committedVersion, std::move(step.range),
                                       stats.lossSum};
            if (m_statistics) m_statistics->addCount("training-lookahead-calls", 1);
            m_phase = RoundPhase::Collect;
            break;
          }
          if (lookahead)
            m_localDeltaBase = m_committedVersion;
          m_localLossSum = stats.lossSum;
          m_localRoundSamples = stats.validSamples;
          m_phase = RoundPhase::Publish;
          break;
        }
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
        const auto kind = m_fedAvg ? "DELTA" : hierarchical ? "GRADIENT_UP" : "GRADIENT";
        m_localContributionDigest = publishBuckets(kind, m_fedAvg ? m_localDelta : m_localGradient);
        m_phase = RoundPhase::Collect;
        if (lookahead && !m_coordinator) {
          // Keep only the current contribution's evidence for Candidate and Ready.
          releaseBuckets("DELTA", {m_admission.role});
          const auto next = m_roundVersion + 1;
          if (next < m_totalSteps && spec.fedAvgBaseVersion(roleIndex, next) == m_roundVersion)
            m_phase = RoundPhase::Lookahead;
        }
        break;
      }
      case RoundPhase::Collect: {
        if (m_fedAvg) {
          if (m_coordinator || (hierarchical && roleIndex == 2)) {
            // Start every sealed input at once, including the remote group sum.
            std::vector<ObjectRequest> requests;
            for (const auto& edge : m_transport->inputs) {
              const auto& kind = edge.operationKind;
              if (kind != "DELTA" && kind != "DELTA_GROUP") continue;
              const auto& writer = edge.producerRole;
              for (std::uint64_t bucket = 0; bucket < m_buckets.bucketCount(); ++bucket) {
                requests.push_back({objectKey(kind, writer, bucket), kind, writer, bucket, false});
              }
            }
            if (const auto wait = awaitObjects(requests)) return *wait;
            if (hierarchical) {
              verifyContribution("DELTA", roleIndex + 1);
              if (m_coordinator)
                verifyContribution("DELTA_GROUP", 2);
            }
            else if (lookahead) {
              for (std::size_t index = 1; index < m_roles.size(); ++index)
                verifyContribution("DELTA", index);
            }
            aggregateDeltas();
          }
          m_phase = RoundPhase::Candidate;
          break;
        }
        if (hierarchical) {
          if (roleIndex % 2 == 0) {
            if (const auto wait = awaitGradient("GRADIENT_UP", roleIndex + 1)) return *wait;
            const std::vector<std::string> members{m_admission.role, m_roles.at(roleIndex + 1)};
            NativeWorkScope reduceWork(m_statistics, "training-reduce", NativeWorkKind::LOCAL);
            const auto group = sumGradients("GRADIENT_UP", members);
            if (!std::all_of(group.begin(), group.end(), [] (float v) { return std::isfinite(v); }))
              throw std::runtime_error("training gradient group sum is non-finite");
            reduceWork.finish();
            // Leaders must both publish before either waits for the peer.
            publishBuckets("GRADIENT_GROUP", group, members);
            m_phase = RoundPhase::Exchange;
            break;
          }
          if (const auto wait = awaitGradient("GRADIENT_DOWN", roleIndex - 1)) return *wait;
          aggregateContributions("GRADIENT_DOWN", {m_roles.at(roleIndex - 1)});
          report("ready");
          m_phase = RoundPhase::Ready;
          break;
        }
        std::vector<ObjectRequest> requests;
        for (const auto& role : m_roles) {
          if (role == m_admission.role) continue;
          for (std::uint64_t bucket = 0; bucket < m_buckets.bucketCount(); ++bucket) {
            requests.push_back(ObjectRequest{objectKey("GRADIENT", role, bucket), "GRADIENT",
                                             role, bucket, false});
          }
        }
        if (const auto wait = awaitObjects(requests)) return *wait;
        aggregateContributions("GRADIENT", m_roles);
        report("ready");
        m_phase = RoundPhase::Ready;
        break;
      }
      case RoundPhase::Exchange: {
        if (const auto wait = awaitGradient("GRADIENT_GROUP", 2 - roleIndex)) return *wait;
        aggregateContributions("GRADIENT_GROUP", {m_roles.at(0), m_roles.at(2)});
        report("ready");
        m_phase = RoundPhase::Ready;
        break;
      }
      case RoundPhase::Candidate: {
        if (m_coordinator) {
          publishCandidate();
          report("ready");
          m_phase = RoundPhase::Ready;
          break;
        }
        std::vector<ObjectRequest> requests;
        for (std::uint64_t bucket = 0; bucket < m_buckets.bucketCount(); ++bucket) {
          requests.push_back(ObjectRequest{objectKey("CANDIDATE", coordinator, bucket),
                                           "CANDIDATE", coordinator, bucket, false});
        }
        if (const auto wait = awaitObjects(requests)) return *wait;
        verifyCandidate();
        report("ready");
        m_phase = RoundPhase::Ready;
        break;
      }
      case RoundPhase::Ready: {
        if (!m_coordinator) {
          auto facts = baseFacts("READY", 0);
          facts.candidateDigest = m_candidateDigest;
          facts.contributionDigest = m_localContributionDigest;
          facts.gradientDigest = m_gradientDigest;
          facts.optimizerDigest = m_optimizerDigest;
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
          if (facts.gradientDigest != m_gradientDigest ||
              facts.optimizerDigest != m_optimizerDigest) {
            throw std::runtime_error("training READY gradient or optimizer mismatch");
          }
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
        TrainingDecisionRecord decision;
        decision.planDigest = m_planDigest;
        decision.requestId = m_admission.requestId;
        decision.attemptEpoch = m_admission.attemptEpoch;
        decision.version = m_roundVersion + 1;
        decision.members = m_memberNames;
        decision.parameterDigest = m_candidateDigest;
        const bool publish = commitDecision(decision, m_candidate.parameters);
        if (publish) {
          m_state = m_candidate;
          m_committedVersion = decision.version;
        }
        auto facts = baseFacts("DECISION", 0);
        facts.version = decision.version;
        facts.decision = "commit";
        facts.candidateDigest = m_candidateDigest;
        facts.members = m_roles;
        facts.totalValidSamples = m_roundSamples;
        // An already recorded decision keeps its published package; it is never
        // republished under its original name. An unknown outcome of the
        // publication itself is resolved from the record on the next advance,
        // so it does not end the attempt.
        if (publish) {
          try {
            publishObject("DECISION", 0, facts, {});
          }
          catch (const std::exception&) {
            if (!m_admission.checkpointing.decisions)
              throw;
            // The worker treats exceptions as terminal. Re-enter Decide once
            // to verify the durable record, then wait for every Applied.
            return NativeTrainingAdvanceResult{NativeTrainingAdvance::LocalExecution, {}};
          }
        }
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
        const bool publish = commitDecision(decision, m_candidate.parameters);
        if (publish) {
          m_state = m_candidate;
          m_committedVersion = decision.version;
          m_completedSteps = decision.version;
        }
        report("applied");
        if (publish) {
          auto applied = baseFacts("APPLIED", 0);
          applied.version = decision.version;
          applied.candidateDigest = m_candidateDigest;
          publishObject("APPLIED", 0, applied, {});
        }
        m_phase = RoundPhase::Advance;
        break;
      }
      case RoundPhase::Applied: {
        const auto requests = memberRequests("APPLIED", true);
        if (const auto wait = awaitObjects(requests)) return *wait;
        for (const auto& request : requests) {
          const auto& facts = m_admitted.at(request.key).facts;
          if (facts.version != m_committedVersion || facts.candidateDigest != m_candidateDigest)
            throw std::runtime_error("training Applied does not describe the decided version");
        }
        const auto finalStep = m_committedVersion >= m_totalSteps;
        // Every member has Applied, so the replicas are identical at this global
        // boundary and one snapshot may be saved.
        m_completedSteps = m_committedVersion;
        report("applied");
        saveCommittedCheckpoint();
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
          m_phase = RoundPhase::Complete;
          break;
        }
        report("advance");
        clearRound();
        m_phase = RoundPhase::Start;
        return NativeTrainingAdvanceResult{NativeTrainingAdvance::LocalExecution, {}};
      }
      case RoundPhase::Complete: {
        const auto& digest = m_restoredVersion == m_totalSteps
          ? m_admission.plan->spec.restoreReference : m_advanceDigest;
        if (!m_coordinator) {
          auto complete = baseFacts("COMPLETE", 0);
          complete.version = m_committedVersion;
          complete.advanceDigest = digest;
          publishObject("COMPLETE", 0, complete, {});
          clearRound();
          m_phase = RoundPhase::Finished;
          break;
        }
        // Refetch lost confirmations under the same object name.
        const auto requests = memberRequests("COMPLETE", true);
        if (const auto wait = awaitObjects(requests)) return *wait;
        for (const auto& request : requests) {
          const auto& facts = m_admitted.at(request.key).facts;
          if (facts.version != m_committedVersion || facts.advanceDigest != digest)
            throw std::runtime_error("training completion does not confirm the final state");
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
  if (m_terminal)
    return NativeTrainingAdvanceResult{NativeTrainingAdvance::Terminal, {}};
  if (m_released) {
    // A released session stays terminal: the worker must be able to observe the
    // terminal state after release without resurrecting any retained state. An
    // attempt that failed keeps reporting that failure instead, so an ended
    // attempt is never read as a completed one.
    if (!m_ownerReleased && m_failure)
      std::rethrow_exception(m_failure);
    return NativeTrainingAdvanceResult{NativeTrainingAdvance::Terminal, {}};
  }
  // An attempt whose decisions already survived a restart is never re-executed
  // from an empty state; its original terminal response must be refetched
  // instead. The refusal precedes every other step and repeats on every
  // advance, because nothing of the attempt may run.
  if (!m_started)
    requireNoRecordedDecisions();
  try {
    requireWaitNotExpired();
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
      return NativeTrainingAdvanceResult{NativeTrainingAdvance::Wait,
                                         boundedWait(step.load.pending), "SHARD"};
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
      next = m_executor->runFedAvgRange(m_state, *step.load.reader, range.begin, range.count,
                                        batchRows, &stats, m_admission.executionGuard);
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
    NativeWorkScope digestWork(m_statistics, "training-parameter-digest", NativeWorkKind::LOCAL);
    decision.parameterDigest = m_store->parameterDigest(next.parameters);
    digestWork.finish();
    const bool publish = commitDecision(decision, next.parameters);
    if (publish) {
      m_state = std::move(next);
      m_committedVersion = decision.version;
      m_completedSteps = decision.version;
    }
    report("applied");
    saveCommittedCheckpoint();
    if (m_committedVersion < m_totalSteps) report("advance");
    return NativeTrainingAdvanceResult{NativeTrainingAdvance::LocalExecution, {}};
  }
  catch (const std::exception& error) {
    // Cancellation, an expired attempt and every admission failure release the
    // retained objects and leave no terminal result behind. The failure
    // boundary is recorded separately from any release failure, and every
    // later advance reports the same failure.
    m_failureBoundary = error.what();
    m_failure = std::current_exception();
    try { report("failed", error.what()); }
    catch (...) { }
    teardown();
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
