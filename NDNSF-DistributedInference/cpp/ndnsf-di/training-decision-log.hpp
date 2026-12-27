#ifndef NDNSF_DISTRIBUTED_INFERENCE_TRAINING_DECISION_LOG_HPP
#define NDNSF_DISTRIBUTED_INFERENCE_TRAINING_DECISION_LOG_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-state-store.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace ndnsf::di {

/** Canonical schema of one persisted training decision record. */
inline constexpr char TRAINING_DECISION_RECORD_SCHEMA_V1[] =
  "ndnsf-di-training-decision-record-v1";

/** Outcome of one decision slot lookup. */
enum class TrainingDecisionLookup
{
  /** The slot is empty; no decision was recorded for it. */
  Undecided,
  /** The slot holds exactly one decision. */
  Decided,
  /** The slot exists but could not be read or decoded. It is never treated as
   *  undecided: an unreadable slot blocks the decision instead of reopening it. */
  ReadFailure,
};

/** Outcome of scanning one plan/request/attempt for recorded decisions. */
enum class TrainingDecisionScan
{
  /** No slot of this plan, request and attempt holds a decision. */
  None,
  /** At least one slot holds a decision. */
  Decided,
  /** At least one slot could not be read, so the attempt's history is unknown. */
  ReadFailure,
};

/** Identity of one decision slot. */
struct TrainingDecisionKey
{
  std::string planDigest;
  std::string requestId;
  std::uint64_t attemptEpoch = 0;
  std::uint64_t version = 0;
};

/** How long one record must stay readable. */
struct TrainingDecisionRetention
{
  /** Validity of the request the decision belongs to. */
  std::uint64_t requestValidityMs = 0;
  /** Replay window that follows the request validity. */
  std::uint64_t replayWindowMs = 0;

  /** Checked sum of both windows; the bound one record is reserved for. */
  std::uint64_t boundMs() const;
};

/**
 * Restart-surviving record of applied training decisions.
 *
 * One slot per plan, request, attempt and version. Recording accepts only an
 * empty slot or a byte-identical replay of the decision already in it; a
 * different decision for the same slot is rejected and the slot is left
 * untouched. A slot that exists but cannot be read or decoded is reported as
 * a read failure, never as undecided.
 *
 * The log persists only small digests and dedup markers. It never holds
 * parameters, gradients, moments or samples. Every record is retained for the
 * request validity plus the replay window, and the reserved record capacity is
 * checked before a new slot is written, so the log never grows without bound.
 */
class TrainingDecisionLog
{
public:
  struct Options
  {
    /** Restricted directory owned by this process's effective user. */
    std::filesystem::path directory;
    TrainingDecisionRetention retention;
    /** Reserved number of retained records; recording beyond it is refused. */
    std::uint64_t maxRecords = 0;
    /** Wall clock in milliseconds; defaults to the system clock. */
    std::function<std::uint64_t()> nowMs;
  };

  explicit TrainingDecisionLog(Options options);

  TrainingDecisionLog(const TrainingDecisionLog&) = delete;
  TrainingDecisionLog& operator=(const TrainingDecisionLog&) = delete;

  /** Read one slot. `record` is filled only for a decided slot. */
  TrainingDecisionLookup
  lookup(const TrainingDecisionKey& key, TrainingDecisionRecord* record = nullptr) const;

  /**
   * Record one decision in its slot.
   * @param requireNew Refuse even an identical replay when claiming publication.
   *
   * @return Decided when the slot holds exactly this decision, either because
   *         it was just written or because it already held a byte-identical
   *         replay.
   * @throws std::invalid_argument when the slot already holds a different
   *         decision, or the decision itself is invalid.
   * @throws std::runtime_error when a required new slot is already occupied,
   *         when the slot exists but cannot be read, when
   *         the reserved capacity is exhausted, or when the slot cannot be
   *         written. In every case the slot keeps its previous content.
   */
  TrainingDecisionLookup
  record(const TrainingDecisionRecord& decision, bool requireNew = false);

  /** Collect the recorded decisions of one plan, request and attempt, in
   *  ascending version order. A read failure is reported, never skipped. */
  TrainingDecisionScan
  scan(const std::string& planDigest, const std::string& requestId,
       std::uint64_t attemptEpoch, std::vector<TrainingDecisionRecord>* records = nullptr) const;

  /** Remove only the records whose retention bound has ended. */
  std::uint64_t
  pruneExpired();

  /** Number of retained slots, including slots that cannot be read. */
  std::uint64_t
  retainedRecords() const;

private:
  std::filesystem::path
  slotPath(const TrainingDecisionKey& key) const;

  Options m_options;
  mutable std::mutex m_mutex;
};

/** Canonical bytes of one decision record; the byte identity a replay must
 *  reproduce exactly. */
std::string
nativeTrainingDecisionRecordWire(const TrainingDecisionRecord& decision);

/** Validate one decision record's own fields and return its canonical JSON. */
std::string
nativeTrainingDecisionRecordCanonical(const TrainingDecisionRecord& decision);

/** Reject a directory that is not a real, owner-only directory of this
 *  process's effective user. The directory is created with mode 0700 when it
 *  does not exist yet. */
void
nativeTrainingRequireRestrictedDirectory(const std::filesystem::path& directory);

} // namespace ndnsf::di

#endif // NDNSF_DISTRIBUTED_INFERENCE_TRAINING_DECISION_LOG_HPP
