#ifndef NDNSF_DISTRIBUTED_INFERENCE_TRAINING_CHECKPOINT_HPP
#define NDNSF_DISTRIBUTED_INFERENCE_TRAINING_CHECKPOINT_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-local.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-plan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-state-store.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ndnsf::di {

/** Canonical schema of one saved training snapshot body. */
inline constexpr char TRAINING_CHECKPOINT_SCHEMA_V1[] = "ndnsf-di-training-checkpoint-v1";
/** Canonical schema of the checksum envelope one snapshot is stored as. */
inline constexpr char TRAINING_CHECKPOINT_ENVELOPE_SCHEMA_V1[] =
  "ndnsf-di-training-checkpoint-envelope-v1";
/** Canonical schema of the stable computation contract of a snapshot. */
inline constexpr char TRAINING_CHECKPOINT_CONTRACT_SCHEMA_V1[] =
  "ndnsf-di-training-checkpoint-contract-v1";

/**
 * Stable computation contract of one training run.
 *
 * It carries only what a restore must reproduce: the stable program, the
 * initial values, the logical roles, the data batches and the optimizer
 * conventions. The request id, the lease and the physical placement are not
 * part of it; a restore rebinds them separately.
 */
struct TrainingCheckpointContract
{
  std::string programDigest;
  std::string layoutDigest;
  std::string initializerDigest;
  std::string frozenBaseDigest;
  std::string trainingSourceDigest;
  std::string trainingGraphDigest;
  /** "sync-dp" or "fedavg". */
  std::string mode;
  std::uint64_t replicas = 0;
  std::uint64_t accumulation = 1;
  std::uint64_t totalSteps = 0;
  NativeTrainingGeometryV1 geometry;
  /** Logical role names in logical order. */
  std::vector<std::string> roleOrder;
  /** Each logical role's owned shard, in logical role order. */
  std::vector<TrainingRoleAssignment> roles;
  /** Ordered steps or rounds. Empty for FedAvg with a full local epoch per round. */
  std::vector<TrainingStepAssignment> steps;
  TrainingOptimizerConfig optimizer;
  /** Preserve the gradient or delta reduction order across restores. */
  bool hierarchical = false;

  /** Reject an incomplete or internally inconsistent contract. */
  void validate() const;
  NativeJson canonicalJson() const;
  std::string digest() const;

  /** Derive the contract of one sealed plan. */
  static TrainingCheckpointContract fromPlan(const NativeTrainingPlanV1& plan);
};

/** One role's next data range after `completedVersion` committed versions, in
 *  logical role order. Explicit schedules end with an empty cursor. Full-epoch
 *  FedAvg retains its whole-shard cursor for compatibility with existing snapshots. */
std::vector<TrainingShardRange>
trainingNextRanges(const NativeTrainingPlanV1& plan, std::uint64_t completedVersion);

/** One saved global training snapshot. */
struct TrainingCheckpointSnapshot
{
  TrainingCheckpointContract contract;
  /** Committed global version this snapshot holds; at least one. */
  std::uint64_t completedVersion = 0;
  /** Version the applied decision started from. */
  std::uint64_t parentVersion = 0;
  /** One global theta, in layout parameter order. */
  std::vector<float> parameters;
  /** Digest of the canonical parameter table of `parameters`. */
  std::string parameterDigest;
  /** Optimizer moments and step number of the committed version. */
  AdamWState adam;
  /** Completed optimizer updates; at least `completedVersion`. */
  std::uint64_t updates = 0;
  /** Each shard's next range, in logical role order. */
  std::vector<TrainingShardRange> nextRanges;
  /** Applied decision credentials, in ascending version order. */
  std::vector<TrainingDecisionRecord> decisions;
  /** Request and attempt that produced this snapshot; a restore must differ. */
  std::string originalRequestId;
  std::uint64_t originalAttemptEpoch = 0;
  /** Authenticated Selection expiry, if supplied by the saving Provider. */
  std::uint64_t originalRequestDeadlineMs = 0;
  /** Producer identity that saved and published this snapshot. */
  std::string saverIdentity;
  std::uint64_t createdAtMs = 0;
  std::uint64_t validUntilMs = 0;

  /** Reject an incomplete or self-inconsistent snapshot. */
  void validate() const;
  NativeJson canonicalJson() const;
};

/** Encode one snapshot as its checksum envelope. */
std::vector<std::uint8_t>
encodeTrainingCheckpoint(const TrainingCheckpointSnapshot& snapshot);

/** Content reference of one encoded snapshot. */
std::string
nativeTrainingCheckpointReference(const std::vector<std::uint8_t>& wire);

/**
 * Decode and verify one snapshot wire.
 *
 * The envelope checksum, the schema, the contract digest and the snapshot's own
 * consistency are all verified before the snapshot is returned, so a
 * half-written, truncated or foreign file is rejected.
 *
 * @throws std::invalid_argument on any disagreement with `expectedContract`.
 */
TrainingCheckpointSnapshot
decodeTrainingCheckpoint(const std::vector<std::uint8_t>& wire,
                         const TrainingCheckpointContract& expectedContract);

/** Producer-owned immutable reference of one complete snapshot. */
struct TrainingCheckpointReference
{
  /** Producer identity that owns and published the object. */
  std::string saverIdentity;
  /** Producer-owned name prefix of the immutable object. */
  std::string producerPrefix;
  /** Content reference of the exact snapshot wire. */
  std::string reference;
  std::uint64_t wireBytes = 0;
  std::uint64_t validUntilMs = 0;

  void validate() const;
  /** Immutable Producer-owned object name of this snapshot. */
  std::string objectName() const;
};

/** One complete snapshot file in the coordinator's restricted directory. */
struct TrainingCheckpointFile
{
  std::string reference;
  std::filesystem::path path;
  std::vector<std::uint8_t> wire;
  std::uint64_t validUntilMs = 0;
};

class TrainingCheckpointPublisher;

/**
 * Producer-identity publication of one complete snapshot.
 *
 * The store owns the file and is the only place that knows the file is
 * complete, so the immutable Producer-owned reference is published here, after
 * the atomic replace. Without a publisher nothing is published: the store then
 * only writes the file.
 */
struct TrainingCheckpointPublication
{
  std::shared_ptr<TrainingCheckpointPublisher> publisher;
  std::string saverIdentity;
  std::string producerPrefix;
};

/**
 * Restricted on-disk home of one coordinator's snapshots.
 *
 * A save writes into the coordinator's restricted directory with a reserved
 * quota, a temporary file, a checksum, a synchronous flush and an atomic
 * replace, and keeps the most recent complete snapshot. The immutable
 * protected reference is published under the saver's own Producer identity
 * only after that file is complete.
 */
class TrainingCheckpointStore
{
public:
  struct Options
  {
    /** Restricted directory owned by this process's effective user. */
    std::filesystem::path directory;
    /** Total bytes one save may occupy, counting the replaced snapshot. */
    std::uint64_t quotaBytes = 0;
    /** Validity of one saved snapshot. */
    std::uint64_t validityMs = 0;
    /** Wall clock in milliseconds; defaults to the system clock. */
    std::function<std::uint64_t()> nowMs;
    std::uint64_t requestDeadlineMs = 0;
  };

  explicit TrainingCheckpointStore(Options options);

  TrainingCheckpointStore(const TrainingCheckpointStore&) = delete;
  TrainingCheckpointStore& operator=(const TrainingCheckpointStore&) = delete;

  /**
   * Write one snapshot as the most recent complete snapshot and publish its
   * immutable Producer-owned reference once the file is complete.
   *
   * `snapshot.createdAtMs` and `snapshot.validUntilMs` must be zero; the store
   * stamps them from its own clock and validity.
   *
   * @throws std::invalid_argument on an invalid snapshot or an incomplete
   *         publication identity, and std::runtime_error when the quota would
   *         be exceeded or the file cannot be written. No partial file is left
   *         behind and nothing is published for a save that did not complete.
   */
  TrainingCheckpointFile
  saveCheckpoint(TrainingCheckpointSnapshot snapshot,
                 const TrainingCheckpointPublication& publication = {});

  /**
   * Read back the retained snapshot by reference and verify it against
   * `expectedContract`. When requested, return the verified wire unchanged for
   * delivery to the other admitted members.
   *
   * @throws std::invalid_argument when the retained file is not exactly
   *         `reference` or does not match the contract, and
   *         std::runtime_error when it cannot be read or its validity ended.
   */
  TrainingCheckpointSnapshot
  loadCheckpoint(const std::string& reference,
                 const TrainingCheckpointContract& expectedContract,
                 std::vector<std::uint8_t>* verifiedWire = nullptr) const;

  const std::filesystem::path& directory() const noexcept { return m_options.directory; }

private:
  Options m_options;
};

/** Publication port of one complete snapshot. The owner publishes the
 *  immutable protected reference under its own Producer identity; it is called
 *  only after the snapshot file is complete. */
class TrainingCheckpointPublisher
{
public:
  virtual ~TrainingCheckpointPublisher() = default;

  virtual void
  publish(const TrainingCheckpointReference& reference) = 0;

  /** Protected reference returned to the caller in the coordinator's Response. */
  virtual std::optional<TrainingRestoreReferenceV1>
  publishedReference() const
  {
    return std::nullopt;
  }
};

/** Authorized read port of one immutable snapshot. The implementation must
 *  require the original saver to be online and this reader to be authorized,
 *  and must refuse an unknown or expired reference. */
class TrainingCheckpointSource
{
public:
  virtual ~TrainingCheckpointSource() = default;

  /** Recover the exact canonical snapshot wire of `reference`. */
  virtual std::vector<std::uint8_t>
  recover(const std::string& reference) = 0;
};

} // namespace ndnsf::di

#endif // NDNSF_DISTRIBUTED_INFERENCE_TRAINING_CHECKPOINT_HPP
