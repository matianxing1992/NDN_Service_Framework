#ifndef NDNSF_DISTRIBUTED_INFERENCE_TRAINING_STATE_STORE_HPP
#define NDNSF_DISTRIBUTED_INFERENCE_TRAINING_STATE_STORE_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-optimizer.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-program.hpp"

#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace ndnsf::di {

/** One committed global training decision.
 *
 * The record is the minimal local evidence a committed version rests on: the
 * sealed plan and request it belongs to, the attempt that produced it, the
 * committed global version, the contributing member set and the digest of the
 * canonical parameter table that version committed.
 */
struct TrainingDecisionRecord
{
  /** Sealed training plan digest this decision belongs to. */
  std::string planDigest;
  /** Canonical request id this decision belongs to. */
  std::string requestId;
  /** Execution attempt that produced this decision. */
  std::uint64_t attemptEpoch = 0;
  /** Committed global version, 1-based. */
  std::uint64_t version = 0;
  /** Sorted unique logical role names that contributed to this version. */
  std::vector<std::string> members;
  /** Digest over the canonical parameter table this version committed. */
  std::string parameterDigest;
};

/** Canonical parameter table of one committed version, in layout order. */
NativeJson
nativeTrainingParameterTableJson(const TrainingLayout& layout,
                                 const std::vector<float>& parameters);

/** Digest over the canonical parameter table of one committed version. */
std::string
nativeTrainingParameterDigest(const TrainingLayout& layout,
                              const std::vector<float>& parameters);

/** Committed state one snapshot saves: the committed parameters of one
 *  version, the optimizer moments and step number that version holds, and the
 *  credentials of the decisions applied up to it. */
struct TrainingCommittedState
{
  /** Committed global version; at least one. */
  std::uint64_t version = 0;
  /** Committed parameters in layout order. */
  std::vector<float> parameters;
  /** Optimizer moments of the committed version. */
  AdamWState adam;
  /** Completed optimizer updates; at least `version`. */
  std::uint64_t updates = 0;
  /** Applied decision credentials, in ascending version order. */
  std::vector<TrainingDecisionRecord> decisions;
};

/**
 * Minimal local decision record plus one atomic parameter switch.
 *
 * The store owns the committed parameters of one request attempt. A committed
 * version advances only through commit(), and commit() validates the whole
 * decision before it changes any state: a decision for another plan, request
 * or attempt, a replayed or non-consecutive version, an empty or unordered
 * member set and a parameter digest that does not describe the candidate are
 * all rejected with the committed version and parameters unchanged.
 *
 * The store itself never persists anything: it validates the committed state
 * a snapshot may save and installs a verified restored state, while the
 * snapshot file and its protected reference are owned by the checkpoint store.
 */
class TrainingStateStore
{
public:
  TrainingStateStore(std::string planDigest, std::string requestId,
                     std::uint64_t attemptEpoch, const TrainingLayout& layout,
                     std::vector<float> initialParameters);

  TrainingStateStore(const TrainingStateStore&) = delete;
  TrainingStateStore& operator=(const TrainingStateStore&) = delete;

  const std::string& planDigest() const noexcept { return m_planDigest; }
  const std::string& requestId() const noexcept { return m_requestId; }
  std::uint64_t attemptEpoch() const noexcept { return m_attemptEpoch; }

  /** Committed global version; zero before the first commit. */
  std::uint64_t committedVersion() const;

  /** Copy of the committed parameters in layout order. */
  std::vector<float> committedParameters() const;

  /** The last committed decision, or nothing before the first commit. */
  std::optional<TrainingDecisionRecord> lastDecision() const;

  /** Canonical identity under this store's immutable layout. Reuse only locally
   *  validated values across aggregation, commit and the next START. */
  std::string
  parameterDigest(const std::vector<float>& parameters);

  /**
   * Atomically switch the committed parameters to `candidate` and record the
   * decision. `decision.version` must be exactly one past the committed
   * version, and `decision.parameterDigest` must be the digest of `candidate`'s
   * canonical parameter table.
   *
   * @throws std::invalid_argument before any state changes when the decision
   *         belongs to another plan, request or attempt, replays or skips a
   *         version, carries an invalid member set, or does not describe the
   *         candidate parameters.
   */
  TrainingDecisionRecord commit(TrainingDecisionRecord decision,
                                const std::vector<float>& candidate);

  /**
   * Validate the committed state a snapshot may save.
   *
   * The store stays the only authority on what is committed: `committedState`
   * must carry exactly the committed parameters and version, a moment and
   * update count consistent with that version, and applied decision credentials
   * whose last entry describes the committed version. Nothing is persisted
   * here; the caller writes the returned state.
   *
   * @throws std::invalid_argument when the state does not describe the
   *         committed version.
   */
  TrainingCommittedState
  saveCheckpoint(TrainingCommittedState committedState) const;

  /**
   * Install one verified committed state as this store's committed state.
   *
   * Only a fresh store may be restored, so a restored snapshot can never
   * overwrite or replay a version this store already committed.
   *
   * @throws std::logic_error when this store already committed a version, and
   *         std::invalid_argument when the state is not self-consistent.
   */
  void
  restoreCommittedState(TrainingCommittedState state);

private:
  std::string
  parameterDigestLocked(const std::vector<float>& parameters);

  const std::string m_planDigest;
  const std::string m_requestId;
  const std::uint64_t m_attemptEpoch;
  const TrainingLayout m_layout;
  mutable std::mutex m_mutex;
  std::vector<float> m_parameters;
  std::uint64_t m_version = 0;
  std::optional<TrainingDecisionRecord> m_lastDecision;
  std::string m_valueBytesDigest;
  std::string m_parameterDigest;
};

} // namespace ndnsf::di

#endif // NDNSF_DISTRIBUTED_INFERENCE_TRAINING_STATE_STORE_HPP
