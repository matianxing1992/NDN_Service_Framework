#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-training-session.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"

#include <algorithm>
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

} // namespace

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

  // Cross-node training edges are not admitted yet, and the snapshot option is
  // not open: a plan that needs either must not start a local session.
  if (plan.spec.replicas != 1 || !plan.edges.empty())
    throw std::invalid_argument("training session admits a single-replica plan only");
  if (plan.spec.checkpointEvery != 0 || !plan.spec.restoreReference.empty())
    throw std::invalid_argument("training session does not admit the snapshot option");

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
