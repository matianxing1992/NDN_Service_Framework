#ifndef NDNSF_DISTRIBUTED_INFERENCE_NATIVE_TRAINING_SESSION_HPP
#define NDNSF_DISTRIBUTED_INFERENCE_NATIVE_TRAINING_SESSION_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeModelRunner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-local.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-plan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-state-store.hpp"

#include <cstdint>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ndnsf::di {

/** Canonical wire identities of the training progress and result payloads. */
inline constexpr char NATIVE_TRAINING_PROGRESS_SCHEMA_V1[] =
  "ndnsf-di-training-progress-v1";
inline constexpr char NATIVE_TRAINING_RESULT_SCHEMA_V1[] =
  "ndnsf-di-training-result-v1";
/** Scope the session's terminal result is returned under. It is not a
 *  dependency edge and is never published to a peer. */
inline constexpr char NATIVE_TRAINING_RESULT_SCOPE[] = "training/result";

/** One local shard load. A source that is still admitting the shard returns an
 *  empty reader and a future that becomes ready once the shard can be read. */
struct NativeTrainingShardLoad
{
  std::optional<TrainingShardReader> reader;
  std::shared_future<void> pending;
};

/** Provider-local source of the shards a sealed role binding authorizes. */
class NativeTrainingShardSource
{
public:
  virtual ~NativeTrainingShardSource() = default;

  /** Load exactly one authorized shard identity. The session verifies the
   *  returned reader's version and digest before it reads a single sample. */
  virtual NativeTrainingShardLoad
  load(const NativeTrainingShardIdentityV1& shard) const = 0;
};

/** One progress report: the canonical details payload plus the counters the
 *  status envelope needs. */
struct NativeTrainingProgressReport
{
  std::string details;
  std::string phase;
  std::uint64_t completed = 0;
  std::uint64_t total = 0;
};

/** The three states one advance() call can move to. */
enum class NativeTrainingAdvance
{
  /** One local execution completed and committed; call advance() again. */
  LocalExecution,
  /** The session needs data it does not have yet; park and resume later. */
  Wait,
  /** The session reached its terminal state. */
  Terminal,
};

/** Result of one advance() call. `resume` is valid only for a wait. */
struct NativeTrainingAdvanceResult
{
  NativeTrainingAdvance state = NativeTrainingAdvance::Wait;
  std::shared_future<void> resume;
};

/**
 * Request-scoped Provider training session.
 *
 * The session owns the current global step, local computation through the T001
 * chain, the local dependency callbacks, the candidate and its own release. It
 * reads only the shards its sealed role binding authorizes, keeps every loss
 * and gradient inside the session, commits once per global step through
 * TrainingStateStore, and reports progress through the training progress wire.
 *
 * Weights, gradients, cursors and optimizer state live only inside the session
 * and are destroyed with it; a later request starts again from the sealed
 * initial values.
 */
class NativeTrainingSession
{
public:
  /** Everything one admitted training role contributes to its session. */
  struct Admission
  {
    std::shared_ptr<const NativeTrainingPlanV1> plan;
    NativeTrainingRoleBindingV1 binding;
    TrainingProgram program;
    /** Logical role name `trainer-N`. */
    std::string role;
    std::string requestId;
    std::uint64_t attemptEpoch = 0;
    /** Adapter identity this session was prepared for. */
    std::string adapterId;
    std::shared_ptr<NativeModelRunner> trainingRunner;
    std::shared_ptr<NativeTrainingShardSource> shards;
    /** Cancellation and attempt-expiry fence; must throw when the attempt is
     *  no longer current. */
    std::function<void()> executionGuard;
    /** Receives one canonical progress report per phase change. */
    std::function<void(const NativeTrainingProgressReport&)> progressSink;
  };

  /** Validate the admitted role against its sealed plan and program. No sample
   *  is read and no computation starts here. */
  explicit NativeTrainingSession(Admission admission);

  NativeTrainingSession(const NativeTrainingSession&) = delete;
  NativeTrainingSession& operator=(const NativeTrainingSession&) = delete;

  const std::string& role() const noexcept { return m_admission.role; }
  const std::string& adapterId() const noexcept { return m_admission.adapterId; }
  const std::string& requestId() const noexcept { return m_admission.requestId; }
  std::uint64_t attemptEpoch() const noexcept { return m_admission.attemptEpoch; }
  const NativeTrainingRoleBindingV1& binding() const noexcept { return m_admission.binding; }
  const std::string& planDigest() const noexcept { return m_planDigest; }
  /** Committed global version; zero before the first commit. */
  std::uint64_t committedVersion() const noexcept { return m_committedVersion; }
  bool terminal() const noexcept { return m_terminal; }
  /** Whether the first local step has already started. */
  bool started() const noexcept { return m_started; }

  /** Install the invocation fence before the first advance(). The fence must
   *  throw when the attempt is cancelled or no longer current. */
  void
  setExecutionGuard(std::function<void()> guard);

  /** Install the progress sink before the first advance(). */
  void
  setProgressSink(std::function<void(const NativeTrainingProgressReport&)> sink);

  /** Move to exactly one local execution completion, one wait, or the terminal
   *  state. The terminal state is stable: later calls keep returning it. */
  NativeTrainingAdvanceResult advance();

  /** Canonical encoded training result; only valid at the terminal state. */
  const std::vector<std::uint8_t>& terminalResult() const;

  /** Destroy every retained object, including the encoded result. */
  void release();

private:
  /** One global step's authorized range and its local shard load. */
  struct StepShard
  {
    TrainingShardRange range;
    NativeTrainingShardLoad load;
  };

  void
  start();

  StepShard
  loadStepShard(std::uint64_t stepIndex) const;

  void
  report(const std::string& phase, const std::string& failureBoundary = {});

  void
  finish();

  void
  releaseTrainingState();

  Admission m_admission;
  std::string m_planDigest;
  std::uint64_t m_totalSteps = 0;
  bool m_coordinator = false;
  std::unique_ptr<TrainingLocalExecutor> m_executor;
  std::unique_ptr<TrainingStateStore> m_store;
  TrainingLocalState m_state;
  std::uint64_t m_committedVersion = 0;
  std::uint64_t m_localSteps = 0;
  std::uint64_t m_localBatches = 0;
  std::uint64_t m_localValidSamples = 0;
  std::uint64_t m_sequence = 0;
  bool m_started = false;
  bool m_terminal = false;
  bool m_released = false;
  std::vector<std::uint8_t> m_result;
};

/** Return the training session a runner carries, or null when the runner is
 *  not a training session runner. */
std::shared_ptr<NativeTrainingSession>
nativeTrainingSessionOf(const std::shared_ptr<NativeModelRunner>& runner);

/**
 * Runner facade that carries one request-scoped training session into
 * ProviderRoleWorker through the existing runner port.
 *
 * It is never an ordinary role runner: run() refuses, because a training role
 * must not produce ordinary role outputs.
 */
class NativeTrainingSessionRunner final : public NativeModelRunner
{
public:
  explicit NativeTrainingSessionRunner(std::shared_ptr<NativeTrainingSession> session);

  const std::shared_ptr<NativeTrainingSession>& session() const noexcept { return m_session; }

  std::map<std::string, TensorBundle>
  run(const RoleExecutionContext& ctx) override;

private:
  std::shared_ptr<NativeTrainingSession> m_session;
};

} // namespace ndnsf::di

#endif // NDNSF_DISTRIBUTED_INFERENCE_NATIVE_TRAINING_SESSION_HPP
