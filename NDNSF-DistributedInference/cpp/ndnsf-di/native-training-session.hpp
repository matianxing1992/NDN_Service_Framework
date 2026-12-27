#ifndef NDNSF_DISTRIBUTED_INFERENCE_NATIVE_TRAINING_SESSION_HPP
#define NDNSF_DISTRIBUTED_INFERENCE_NATIVE_TRAINING_SESSION_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeModelRunner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-checkpoint.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-decision-log.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-local.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-object-delivery.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-plan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-state-store.hpp"

#include <chrono>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace ndnsf::di {

class DependencyIo;
class PromptCancellableDependencyIo;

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

  /** Sources without internal stages are already timed by the caller. */
  virtual NativeTrainingShardLoad
  loadObserved(const NativeTrainingShardIdentityV1& shard,
               const std::shared_ptr<NativeWorkStatistics>&) const
  {
    return load(shard);
  }
};

/** One progress report: the canonical details payload plus the counters the
 *  status envelope needs. */
struct NativeTrainingProgressReport
{
  std::string details;
  std::string phase;
  std::uint64_t completed = 0;
  std::uint64_t total = 0;

  /** Validate the V1 payload against the authenticated role and the sealed plan. */
  static bool
  matchesPlan(const NativeJson& details, const std::string& role,
              const NativeTrainingPlanV1& plan);
};

/** The three states one advance() call can move to. */
enum class NativeTrainingAdvance
{
  /** Local work is ready to continue. Call advance() again. */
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
  /** Sealed object kind or SHARD for a wait, empty on local and terminal returns. */
  std::string waitKind = {};
};

/**
 * Delivery port of one admitted multi-replica training role.
 *
 * The projected sealed edges are the only transport identity the session uses:
 * one endpoint per sealed edge class, carried by the existing protected
 * dependency path. The session instantiates the current global step and bucket
 * from those edges and never mints a Producer prefix of its own.
 */
struct NativeTrainingTransport
{
  std::shared_ptr<DependencyIo> io;
  std::string sessionId;
  /** Sealed edges this role reads. */
  std::vector<DependencyEdge> inputs;
  /** Sealed edges this role writes. */
  std::vector<DependencyEdge> outputs;
};

/**
 * Fault-boundary and on-demand snapshot ports of one admitted training role.
 *
 * Every port is empty unless the sealed plan saves or restores. The session
 * itself never persists parameters, gradients, moments or samples: with no save
 * configuration no snapshot store may be attached at all.
 */
struct NativeTrainingCheckpointing
{
  /** Restricted snapshot directory of the coordinator saver. */
  std::shared_ptr<TrainingCheckpointStore> store;
  /** Producer-identity publication of one complete snapshot. */
  std::shared_ptr<TrainingCheckpointPublisher> publisher;
  /** Authorized read of an explicitly named snapshot from its original saver. */
  std::shared_ptr<TrainingCheckpointSource> source;
  /** Restart-surviving record of applied decisions; small digests only. */
  std::shared_ptr<TrainingDecisionLog> decisions;
  /** Producer identity of this saver. */
  std::string saverIdentity;
  /** Producer-owned name prefix of this saver's immutable snapshots. */
  std::string producerPrefix;
  /** Returns true while the original attempt of a restored reference may still
   *  continue. Checked at the original saver before releasing a snapshot. */
  std::function<bool()> originalAttemptActive;
  /** Record completion only after the last required acknowledgement. */
  std::function<void()> markCompleted;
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
 * initial values, unless it explicitly names a saved snapshot to restore.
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
    /** Earliest of the request, lease and local resource deadlines. Every wait
     *  of the session is bounded by it; a timeout implies nothing about any
     *  other node. An empty deadline leaves the waits unbounded. */
    std::function<std::chrono::steady_clock::time_point()> waitDeadline;
    /** Fault-boundary and on-demand snapshot ports. */
    NativeTrainingCheckpointing checkpointing;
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
  /** Sample-weighted global loss of the version this round aggregated from, as
   *  held by the role that aggregated the round. It is never written into a
   *  member-local loss field and never travels on a Delta, Ready, Candidate or
   *  Decision object; zero before this role aggregated a round. */
  double globalRoundLoss() const noexcept { return m_roundLossSum; }
  bool terminal() const noexcept { return m_terminal; }
  /** Whether the first local step has already started. */
  bool started() const noexcept { return m_started; }

  /** Install the invocation fence before the first advance(). The fence must
   *  throw when the attempt is cancelled or no longer current. */
  void
  setExecutionGuard(std::function<void()> guard);

  /** Attribute local work and publication to the owning request. */
  void
  setWorkStatistics(std::shared_ptr<NativeWorkStatistics> statistics);

  /** Install the progress sink before the first advance(). */
  void
  setProgressSink(std::function<void(const NativeTrainingProgressReport&)> sink);

  /**
   * Install the delivery port of a multi-replica role before the first
   * advance(). Every edge must be a sealed training edge of this role's plan
   * that this role writes or reads; an ordinary role edge is rejected. A
   * single-replica session carries no edge and never needs a port.
   */
  void
  attachTransport(NativeTrainingTransport transport);

  /** Move to exactly one local execution completion, one wait, or the terminal
   *  state. The terminal state is stable: later calls keep returning it. */
  NativeTrainingAdvanceResult advance();

  /** Canonical encoded training result; only valid at the terminal state. */
  const std::vector<std::uint8_t>& terminalResult() const;

  /** Destroy every retained object, including the encoded result. */
  void release();

  /** Boundary of the failure that ended this session, or empty. */
  const std::string& failureBoundary() const noexcept { return m_failureBoundary; }

  /** Failure met while releasing this session, or empty. It is recorded
   *  separately from the failure boundary that ended the attempt. */
  const std::string& releaseFailure() const noexcept { return m_releaseFailure; }

  /** Reference of the snapshot this session saved or restored, or empty. */
  const std::string& latestSnapshotReference() const noexcept { return m_latestSnapshotReference; }

private:
  /** One global step's authorized range and its local shard load. */
  struct StepShard
  {
    TrainingShardRange range;
    NativeTrainingShardLoad load;
  };

  /** The next round's private delta uses m_localDelta after publication. */
  struct PendingDelta
  {
    std::uint64_t parentVersion;
    std::uint64_t baseVersion;
    TrainingShardRange range;
    double lossSum;
  };

  /** One sealed object this round still has to read. */
  struct ObjectRequest
  {
    /** Stable local key: kind, writer and bucket. */
    std::string key;
    std::string kind;
    std::string writer;
    std::uint64_t bucket = 0;
    /** A lost Applied, Advance or final acknowledgement is refetched under the same
     *  object name; every other missing object fails the round. */
    bool refetchable = false;
  };

  /** One outstanding or admitted object read. */
  struct ObjectFetch
  {
    DependencyEdge edge;
    std::shared_future<TensorBundle> result;
    /** Present only for a transport without a completion notification; it
     *  observes the settled read off the worker pool. */
    std::shared_future<void> waiter;
    bool refetched = false;
    /** Round generation this read belongs to. A late package of an earlier
     *  generation can never be admitted into a later round. */
    std::uint64_t generation = 0;
  };

  /** Phases of one multi-replica global step, in sealed edge order. */
  enum class RoundPhase
  {
    Restore,
    Start,
    Compute,
    Publish,
    Lookahead,
    Collect,
    /** Both group leaders have published their local sum before reading the other. */
    Exchange,
    /** FedAvg only: the coordinator publishes CANDIDATE and a member verifies
     *  it before it publishes Ready. */
    Candidate,
    Ready,
    Decide,
    Decision,
    Applied,
    Advance,
    Complete,
    Finished,
  };

  /** Re-armable wake token of the multi-replica wait. An outstanding object
   *  read fulfills it as soon as it settles; the observer only fulfills a
   *  promise, so the Face delivers events and never submits to the worker
   *  pool. Every waiter of one arm generation observes the same shared
   *  future; a fired generation is retired and the next arm starts a fresh
   *  promise, so repeated arm calls before fire never retrieve one future
   *  twice. */
  struct Wake
  {
    std::mutex mutex;
    std::shared_ptr<std::promise<void>> promise = std::make_shared<std::promise<void>>();
    std::shared_future<void> future;

    std::shared_future<void>
    arm();

    void
    fire();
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

  /** Reject a wait that outlived the earliest request, lease and local
   *  resource deadline. The timeout implies nothing about any other node. */
  void
  requireWaitNotExpired();

  /** Bound one parked wait by the earliest deadline. */
  std::shared_future<void>
  boundedWait(std::shared_future<void> token);

  /** Commit one decision and record it. Returns true when the decision's
   *  package still has to be published; false when an identical decision was
   *  already recorded and its published package is reused. */
  bool
  commitDecision(TrainingDecisionRecord decision, const std::vector<float>& candidate);

  /** Refuse to re-execute an attempt whose decisions already survived a
   *  restart. The original terminal response must be refetched instead. The
   *  refusal happens before anything of the attempt runs and is repeated by
   *  every later advance. */
  void
  requireNoRecordedDecisions();

  /** Restore the committed state of one explicitly named snapshot. */
  void
  restoreCheckpoint(const std::vector<std::uint8_t>& wire);

  /** Save the committed state as the most recent complete snapshot and publish
   *  its immutable Producer-owned reference once the file is complete. */
  void
  saveCommittedCheckpoint();

  /** Drop every retained object of this session. The idempotent body of
   *  release(); a failure ends the attempt through the same teardown. */
  void
  teardown();

  /** Multi-replica advance: one phase transition, one wait, or the terminal
   *  state. */
  NativeTrainingAdvanceResult
  advanceMulti();

  /** The sealed projected edge this role reads for one kind and writer. */
  const DependencyEdge&
  sealedInputEdge(const std::string& kind, const std::string& writer) const;

  /** The sealed projected edge this role writes for one kind. */
  const DependencyEdge&
  sealedOutputEdge(const std::string& kind) const;

  /** Check one projected edge against the sealed plan edge of its class. */
  void
  requireSealedEdge(const DependencyEdge& edge, const std::string& kind,
                    const std::string& writer, bool output) const;

  /** Start one object read and return its fetch entry. */
  ObjectFetch
  startObjectFetch(const DependencyEdge& edge);

  /** Read and admit every requested object. Returns nothing when all of them
   *  are admitted, or the wait the caller must park on. */
  std::optional<NativeTrainingAdvanceResult>
  awaitObjects(const std::vector<ObjectRequest>& requests);

  /** Admit one fetched object for its exact sealed class and round. */
  TrainingObjectAdmission
  admitObject(const ObjectRequest& request, const TensorBundle& bundle);

  /** Admit the control facts every training object of this round carries. */
  void
  requireRoundFacts(const TrainingObjectFacts& facts, const std::string& kind,
                    const std::string& writer) const;

  /** Encode and publish one object of this role on its sealed output edge and
   *  return the digest of its canonical control facts. */
  std::string
  publishObject(const std::string& kind, std::uint64_t bucket,
                const TrainingObjectFacts& facts, const std::vector<float>& values);

  /** The facts every object of this round carries. */
  TrainingObjectFacts
  baseFacts(const std::string& kind, std::uint64_t bucket) const;

  /** Publish one contribution or sum, returning its digest over every bucket. */
  std::string
  publishBuckets(const std::string& kind, const std::vector<float>& source,
                 const std::vector<std::string>& members = {});

  /** Read one complete hierarchical gradient and verify its sealed member table. */
  std::optional<NativeTrainingAdvanceResult>
  awaitGradient(const std::string& kind, std::size_t writerIndex);

  /** Recompute the commitment over the admitted buckets in sealed order. */
  void
  verifyContribution(const std::string& kind, std::size_t writerIndex);

  /** Release borrowed tensor views before the packages backing them. */
  void
  releaseBuckets(const std::string& kind, const std::vector<std::string>& writers);

  /** Sum the admitted buckets in the specified sealed writer order. */
  std::vector<float>
  sumGradients(const std::string& kind, const std::vector<std::string>& writers);

  /** Sum every admitted contribution in sealed role order and divide once. */
  void
  aggregateContributions(const std::string& kind, const std::vector<std::string>& writers);

  /** Add weighted local deltas or a group's already weighted sum, without dividing. */
  void
  addDeltas(std::vector<double>& total, const std::string& kind,
            const std::vector<std::string>& writers);

  /** FedAvg: the remote leader publishes its weighted sum. Only the coordinator
   *  computes theta' = theta_t + sum(n_i * delta_i) / sum(n_i). */
  void
  aggregateDeltas();

  /** FedAvg: publish the aggregated candidate, one object per sealed bucket. */
  void
  publishCandidate();

  /** FedAvg: verify every admitted Candidate bucket of this round and install
   *  the candidate a member commits after its Ready. */
  void
  verifyCandidate();

  std::size_t
  sealedRoleIndex(const std::string& writer) const;

  /** Require one contribution's valid sample count to be exactly the
   *  sample count the sealed plan assigns to that writer's shard. */
  void
  requireSealedSampleCount(const std::string& writer, std::uint64_t samples) const;

  /** Encode the object key of one read. */
  static std::string
  objectKey(const std::string& kind, const std::string& writer, std::uint64_t bucket);

  /** Drop every per-round object; the previous Advance digest is kept until
   *  the peers confirmed it. */
  void
  clearRound();

  Admission m_admission;
  std::shared_ptr<NativeWorkStatistics> m_statistics;
  std::string m_planDigest;
  std::uint64_t m_totalSteps = 0;
  bool m_coordinator = false;
  /** Multi-replica federated averaging; false for DP and single-replica. */
  bool m_fedAvg = false;
  std::unique_ptr<TrainingLocalExecutor> m_executor;
  std::unique_ptr<TrainingStateStore> m_store;
  TrainingLocalState m_state;
  std::uint64_t m_committedVersion = 0;
  /** Applied locally for a member, confirmed by all roles for the coordinator. */
  std::uint64_t m_completedSteps = 0;
  std::uint64_t m_localBatches = 0;
  std::uint64_t m_localValidSamples = 0;
  std::uint64_t m_sequence = 0;
  bool m_started = false;
  bool m_terminal = false;
  bool m_released = false;
  /** True once the invocation owner released this session itself. */
  bool m_ownerReleased = false;
  /** The failure that ended this attempt; every later advance rethrows it. */
  std::exception_ptr m_failure;
  std::vector<std::uint8_t> m_result;

  /** Multi-replica state. Empty for a single-replica session. */
  std::optional<NativeTrainingTransport> m_transport;
  /** Sealed role names in sealed order; the summation order. */
  std::vector<std::string> m_roles;
  /** Sorted unique sealed role names; the decision member set. */
  std::vector<std::string> m_memberNames;
  TrainingBucketLayout m_buckets;
  RoundPhase m_phase = RoundPhase::Start;
  /** Committed version this round started from. */
  std::uint64_t m_roundVersion = 0;
  /** Outstanding and admitted object reads of the current phase. */
  std::map<std::string, ObjectFetch> m_fetches;
  /** Admitted objects of this round, keyed by object key. The bundle stays in
   *  `m_retained` so every borrowed view keeps its underlying package. */
  std::map<std::string, TrainingObjectAdmission> m_admitted;
  std::map<std::string, TensorBundle> m_retained;
  /** Per-writer contribution facts, used to reject conflicting duplicates. */
  std::map<std::string, TrainingObjectFacts> m_contributions;
  /** This role's own accumulated gradient sum, loss sum and valid samples. */
  std::vector<float> m_localGradient;
  /** FedAvg: one delta buffer, reused after publishing the current contribution. */
  std::vector<float> m_localDelta;
  std::optional<PendingDelta> m_lookahead;
  /** The current round's evidence stays valid through Ready, even during lookahead. */
  std::optional<std::uint64_t> m_localDeltaBase;
  double m_localLossSum = 0.0;
  std::uint64_t m_localRoundSamples = 0;
  std::string m_localContributionDigest;
  /** The same global sum and optimizer state must be confirmed by every Ready. */
  std::string m_gradientDigest;
  std::string m_optimizerDigest;
  /** Candidate of this round and its canonical parameter digest. */
  TrainingLocalState m_candidate;
  std::string m_candidateDigest;
  /** FedAvg: per-contribution identity of the aggregated candidate, in sealed
   *  role order; every Candidate bucket carries it. */
  std::vector<std::string> m_candidateContributionDigests;
  std::vector<std::uint64_t> m_candidateContributionSamples;
  /** Total valid samples of the aggregated round; divided exactly once. */
  std::uint64_t m_roundSamples = 0;
  double m_roundLossSum = 0.0;
  /** Digest of the Advance object of the previous version, carried by the next
   *  Ready so the coordinator releases it only after its peers confirmed. */
  std::string m_previousAdvanceDigest;
  /** Digest of the Advance object of this round. */
  std::string m_advanceDigest;
  /** Serializes the coordinator's Ready check, decision and its publication. */
  std::mutex m_decisionMutex;
  /** Wake token of the current multi-replica wait. */
  std::shared_ptr<Wake> m_wake;
  /** Stable computation contract of this session's plan; built only when the
   *  plan saves or restores. */
  std::optional<TrainingCheckpointContract> m_contract;
  /** Reference of the snapshot this session saved or restored. */
  std::string m_latestSnapshotReference;
  /** Last committed version this session already saved. */
  std::uint64_t m_savedVersion = 0;
  std::uint64_t m_restoredVersion = 0;
  /** Round generation; a late package of an earlier generation is dropped. */
  std::uint64_t m_generation = 0;
  /** Boundary of the failure that ended this session. */
  std::string m_failureBoundary;
  /** Failure met while releasing this session. */
  std::string m_releaseFailure;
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
