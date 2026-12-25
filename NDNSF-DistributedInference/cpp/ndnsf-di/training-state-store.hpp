#ifndef NDNSF_DISTRIBUTED_INFERENCE_TRAINING_STATE_STORE_HPP
#define NDNSF_DISTRIBUTED_INFERENCE_TRAINING_STATE_STORE_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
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
 * The snapshot option is deliberately not opened here.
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

private:
  const std::string m_planDigest;
  const std::string m_requestId;
  const std::uint64_t m_attemptEpoch;
  const TrainingLayout m_layout;
  mutable std::mutex m_mutex;
  std::vector<float> m_parameters;
  std::uint64_t m_version = 0;
  std::optional<TrainingDecisionRecord> m_lastDecision;
};

} // namespace ndnsf::di

#endif // NDNSF_DISTRIBUTED_INFERENCE_TRAINING_STATE_STORE_HPP
