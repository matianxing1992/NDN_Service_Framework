#ifndef NDNSF_DISTRIBUTED_INFERENCE_TRAINING_HPP
#define NDNSF_DISTRIBUTED_INFERENCE_TRAINING_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-local.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace ndnsf::di {

/** Replica collaboration mode of one training request. */
enum class TrainingReplicaMode
{
  SyncDp,
  FedAvg,
};

/** One immutable local data range owned by a training role. */
struct TrainingShardRange
{
  /** Opaque Provider-local shard identifier; never a host path. */
  std::string id;
  /** Immutable shard version label bound into the request contract. */
  std::string version;
  /** Content digest of the full shard. */
  std::string digest;
  std::uint64_t begin = 0;
  std::uint64_t count = 0;
  /** Local microbatch row cap for this range. */
  std::uint64_t batchRows = 0;
};

/** One logical role's total owned data range. Role 0 is the coordinator. */
struct TrainingRoleAssignment
{
  std::uint64_t roleIndex = 0;
  TrainingShardRange shard;
};

/** One role's slice for one global step. */
struct TrainingStepRoleRange
{
  std::uint64_t roleIndex = 0;
  TrainingShardRange range;
};

/** One synchronous step or federated round's per-role sample ranges. */
struct TrainingStepAssignment
{
  std::uint64_t stepIndex = 0;
  std::vector<TrainingStepRoleRange> ranges;
};

/**
 * Structured reference of one explicitly restored training snapshot.
 *
 * It names the immutable Producer-owned protected object a restore reads: the
 * saver that owns it, the Producer prefix it was published under, the owner
 * encryption certificate, the exact protected wire and its key envelope. It
 * also names the original request and attempt that produced the snapshot, which
 * is what lets a Provider prove that attempt has ended, and the content digest
 * of the canonical snapshot wire the restore continues from.
 *
 * The key envelope is the protected object's public ciphertext-key metadata; it
 * is never a plaintext key, and a restore still requires the original saver to
 * authorize the read.
 */
struct TrainingRestoreReferenceV1
{
  /** Producer identity that saved and owns the protected object. */
  std::string saverIdentity;
  /** Producer-owned name prefix of the immutable protected object. */
  std::string producerPrefix;
  /** Owner encryption certificate of the protected object and its digest. */
  std::string ownerCertificateName;
  std::string ownerCertificateDigest;
  /** Digest of the protected checkpoint identity the key envelope belongs to. */
  std::string checkpointIdentityDigest;
  /** Content digest and extent of the exact protected wire. */
  std::string protectedWireDigest;
  std::uint64_t protectedWireBytes = 0;
  /** Canonical ciphertext-key metadata of the protected object. */
  std::string keyEnvelope;
  /** Content digest of the canonical snapshot wire the restore continues from. */
  std::string snapshotDigest;
  /** Request and attempt that produced the snapshot; a restore must differ. */
  std::string originalRequestId;
  std::uint64_t originalAttemptEpoch = 0;

  /** Reject an empty, non-canonical or escaping component. */
  void validate() const;
  std::string canonicalJson() const;
  static TrainingRestoreReferenceV1 fromCanonicalJson(const std::string& json);
};

/**
 * Validate one sealed restore reference against the existing protected
 * checkpoint envelope rules and bind it to the snapshot it names.
 *
 * It reuses the protected KV envelope validator; it grants nothing and unwraps
 * no key.
 *
 * @throws std::invalid_argument when the reference does not describe one
 *         protected object whose plaintext is exactly the named snapshot.
 */
void
nativeValidateTrainingRestoreReference(const TrainingRestoreReferenceV1& reference);

/** Complete training request description. Every field is part of the
 * canonical contract digest; changing any computation field changes it. */
struct TrainingSpec
{
  TrainingReplicaMode mode = TrainingReplicaMode::SyncDp;
  std::uint64_t replicas = 1;
  std::vector<TrainingRoleAssignment> roles;
  /** SyncDp: ordered global steps. FedAvg: consecutive slices covering each shard
   *  in one pass, or empty to traverse the complete shard in every round. */
  std::vector<TrainingStepAssignment> steps;
  /** FedAvg: number of rounds. SyncDp: zero. */
  std::uint64_t rounds = 0;
  /** SyncDp microbatch cap K; FedAvg requires one. */
  std::uint64_t accumulation = 1;
  TrainingOptimizerConfig optimizer;
  /** Save a snapshot after every N committed steps; zero disables saving. */
  std::uint64_t checkpointEvery = 0;
  /** Empty, or content digest of an explicitly restored snapshot. */
  std::string restoreReference;
  /** Structured restore reference of `restoreReference`; empty for a sealed
   *  plan that restores nothing. */
  std::optional<TrainingRestoreReferenceV1> restore;
  std::uint64_t maxResultBytes = 0;
  /** Keep the first scheduled snapshot for an explicit branch from that step. */
  bool checkpointOnce = false;
  /** Reduce gradients or sample-weighted deltas in pairs (0,1) and (2,3). */
  bool hierarchical = false;
  /** Hash the ordered FP32 moments in hierarchical AdamW READY messages.
   *  Checkpoints and the public result keep their canonical JSON encoding. */
  bool binaryOptimizerDigest = false;
  /** Ordered non-coordinator roles computing the next FedAvg slice one version early. */
  std::vector<std::uint64_t> lookaheadRoles;

  /** Reject zero members, overlapping work, incompatible optimizers,
   * non-finite hyperparameters and integer overflow. */
  void validate() const;
  /** Canonical schema "ndnsf-di-training-spec-v1". */
  std::string canonicalJson() const;
  std::string digest() const;
  static TrainingSpec fromCanonicalJson(const std::string& json);
  /** Extended global steps: `steps.size()` for DP, `rounds` for FedAvg. */
  std::uint64_t totalSteps() const;
  /** Base model for a sealed FedAvg contribution targeting parentVersion + 1. */
  std::uint64_t
  fedAvgBaseVersion(std::uint64_t roleIndex, std::uint64_t parentVersion) const;
  /** Unique shard identifiers each role may read, sorted per role. */
  std::map<std::uint64_t, std::vector<std::string>> roleShardIds() const;
};

/** Fixed sample and parameter geometry of one training program. */
struct NativeTrainingGeometryV1
{
  std::uint64_t parameterCount = 0;
  std::uint64_t sampleCapacity = 0;
  std::uint64_t featureWidth = 0;
  std::uint64_t labelWidth = 0;

  void validate() const;
};

/** Lower bound of the encoded training result for this geometry: parameter
 * bytes plus the bounded control/header allowance. Throws std::overflow_error
 * when the result bytes exceed uint64. */
std::uint64_t nativeTrainingResultBytes(const NativeTrainingGeometryV1& geometry);

/** Training resource add-on beyond the baseline material charge. */
struct TrainingResourceIncrement
{
  std::uint64_t trainingHostBytes = 0;
  std::uint64_t trainingStagingBytes = 0;
};

/** Deterministic training resource lower bound for one role. The formula is
 * shared by requester planning, placement, lease charge and provider recheck.
 * Throws std::overflow_error if any intermediate sum or product overflows. */
TrainingResourceIncrement
trainingResourceIncrement(const TrainingSpec& spec, std::size_t parameterCount,
                          std::size_t sampleCapacity, std::size_t featureWidth,
                          std::size_t labelWidth);

TrainingResourceIncrement
trainingResourceIncrement(const TrainingSpec& spec, const NativeTrainingGeometryV1& geometry);

/** Derive the fixed training geometry from a validated layout. Feature and
 * label widths are the trailing dimensions of the `X` and `Y` inputs; a
 * rank-one input is a single scalar per row. */
NativeTrainingGeometryV1 nativeTrainingGeometryFromLayout(const TrainingLayout& layout);

/** One opaque local shard identity a training role is authorized to read. */
struct NativeTrainingShardIdentityV1
{
  std::string id;
  std::string version;
  std::string digest;

  void validate() const;
  bool operator==(const NativeTrainingShardIdentityV1& other) const noexcept
  {
    return id == other.id && version == other.version && digest == other.digest;
  }
  bool operator<(const NativeTrainingShardIdentityV1& other) const noexcept
  {
    return std::tie(id, version, digest) < std::tie(other.id, other.version, other.digest);
  }
};

/** Immutable sealed role view of one training request. Every role carries the
 * program binding, its logical role position, required shard identities and
 * the resource geometry; requester placement, lease charge and the Provider
 * recheck recompute the same lower bound from these fields. */
struct NativeTrainingRoleBindingV1
{
  std::string programDigest;
  std::string layoutDigest;
  std::string initializerDigest;
  std::string frozenBaseDigest;
  std::string trainingSourceDigest;
  std::string trainingGraphDigest;
  /** Digest of the sealed training plan template; together with specDigest this
   * binds every edge, bucket and step table into the role view. */
  std::string specDigest;
  std::string planDigest;
  std::uint64_t roleIndex = 0;
  std::uint64_t replicas = 0;
  /** "sync-dp" or "fedavg". */
  std::string mode;
  std::uint64_t accumulation = 1;
  /** "SGD", "AdamW" or "LocalAdamW". */
  std::string optimizer;
  std::uint64_t checkpointEvery = 0;
  /** Sorted unique shard identities this role may read. */
  std::vector<NativeTrainingShardIdentityV1> shards;
  NativeTrainingGeometryV1 geometry;
  std::uint64_t trainingHostBytes = 0;
  std::uint64_t trainingStagingBytes = 0;

  /** Sealed upper bound on the snapshot each role receives during restore. */
  std::uint64_t restoreBytes = 0;
  /** Include the hierarchical reduction buffers in this role's charge. */
  bool hierarchical = false;

  void validate() const;
  std::string canonicalJson() const;
  static NativeTrainingRoleBindingV1 fromCanonicalJson(const std::string& json);
};

/** Local Provider data permission for one prepared training graph. It binds
 * the caller identity, the training program, the immutable source and graph
 * identity, the local shard identities the Provider allows this program to
 * read, and the Provider identities allowed to receive this Provider's
 * published update objects. */
struct NativeTrainingOfferGrantV1
{
  std::string requesterIdentity;
  std::string programDigest;
  std::string trainingSourceDigest;
  std::string trainingGraphDigest;
  std::vector<NativeTrainingShardIdentityV1> shards;
  /** Sorted unique canonical Provider names allowed to read updates. */
  std::vector<std::string> updateReceivers;

  void validate() const;
  std::string canonicalJson() const;
  static NativeTrainingOfferGrantV1 fromCanonicalJson(const std::string& json);
};

/** Signed training permission block carried by a V3 offer. */
inline constexpr char NATIVE_TRAINING_CAPABILITY_V1[] = "native-training-v1";
inline constexpr char NATIVE_TRAINING_OFFER_SCHEMA_V1[] = "ndnsf-di-training-offer-v1";

struct NativeTrainingOfferBlockV1
{
  std::string schema = NATIVE_TRAINING_OFFER_SCHEMA_V1;
  /** Authenticated caller identity this signed permission view is disclosed to. */
  std::string requesterIdentity;
  std::string programDigest;
  std::string trainingSourceDigest;
  std::string trainingGraphDigest;
  /** Matched shard identities this Provider authorizes for this request. */
  std::vector<NativeTrainingShardIdentityV1> shards;
  /** Sorted unique canonical Provider names allowed to read this Provider's updates. */
  std::vector<std::string> updateReceivers;

  void validate() const;
  std::string canonicalJson() const;
  static NativeTrainingOfferBlockV1 fromCanonicalJson(const std::string& json);
};

/** Immutable training binding carried by a prepared training request. */
struct NativeTrainingRequestBinding
{
  /** Canonical requester identity authenticated by the request envelope. */
  std::string requesterIdentity;
  std::string programDigest;
  std::string layoutDigest;
  std::string initializerDigest;
  std::string frozenBaseDigest;
  std::string trainingSourceDigest;
  std::string trainingGraphDigest;
  TrainingSpec spec;
  NativeTrainingGeometryV1 geometry;
  /** Per-parameter FP32 byte sizes in TrainingLayout parameter order. Together
   * with the spec and geometry this fixes the sealed bucket layout. */
  std::vector<std::uint64_t> parameterByteSizes;

  void validate() const;
  std::string canonicalJson() const;
  static NativeTrainingRequestBinding fromCanonicalJson(const std::string& json);
};

inline constexpr char NATIVE_TRAINING_DISCOVERY_SCHEMA_V1[] =
  "ndnsf-di-training-discovery-v1";

/** Resolve each logical role's own sorted unique shard identities from the
 * validated spec. Every shard id must bind exactly one version and digest. */
std::map<std::uint64_t, std::vector<NativeTrainingShardIdentityV1>>
nativeTrainingRoleShardIdentities(const TrainingSpec& spec);

/** One logical role's required opaque shard identities. */
struct NativeTrainingRoleShardsV1
{
  std::uint64_t roleIndex = 0;
  std::vector<NativeTrainingShardIdentityV1> shards;

  void validate() const;
};

/** Input-free discovery projection of one training request. It carries only the
 * authorization-relevant program/source/graph identity, opaque shard IDs and
 * resource needs; no raw samples, paths or keys. */
struct NativeTrainingDiscoveryV1
{
  std::string schema = NATIVE_TRAINING_DISCOVERY_SCHEMA_V1;
  std::string requesterIdentity;
  std::string specDigest;
  /** "sync-dp" or "fedavg". */
  std::string mode;
  std::string programDigest;
  std::string trainingSourceDigest;
  std::string trainingGraphDigest;
  std::uint64_t replicas = 0;
  NativeTrainingGeometryV1 geometry;
  std::vector<NativeTrainingRoleShardsV1> roles;
  std::uint64_t trainingHostBytes = 0;
  std::uint64_t trainingStagingBytes = 0;
  /** The reduction strategy determines the authorized update readers. */
  bool hierarchical = false;

  void validate() const;
  std::string canonicalJson() const;
  static NativeTrainingDiscoveryV1 fromCanonicalJson(const std::string& json);
};

/** Derive the bounded discovery projection from a validated request binding. */
NativeTrainingDiscoveryV1
nativeTrainingDiscoveryFor(const NativeTrainingRequestBinding& binding);

/** Match local Provider data permissions against a training request. Returns
 * nullopt when the caller is unauthorized, the program/source/graph differs,
 * or no requested shard matches; otherwise only matched shards and receivers
 * are disclosed. */
std::optional<NativeTrainingOfferBlockV1>
nativeTrainingOfferBlockFor(const std::vector<NativeTrainingOfferGrantV1>& permissions,
                            const std::string& requesterIdentity,
                            const NativeTrainingRequestBinding& binding,
                            std::string* diagnostic = nullptr);

/** Match local permissions against a discovery projection. */
std::optional<NativeTrainingOfferBlockV1>
nativeTrainingOfferBlockFor(const std::vector<NativeTrainingOfferGrantV1>& permissions,
                            const std::string& requesterIdentity,
                            const NativeTrainingDiscoveryV1& discovery,
                            std::string* diagnostic = nullptr);

/** Sealed training resource increment beyond the baseline material charge. */
struct NativeTrainingChargeV1
{
  std::uint64_t hostBytes = 0;
  std::uint64_t stagingBytes = 0;
};

/** Return the validated sealed training increment of one role. Throws when the
 * role carries no training binding or the binding is invalid. */
NativeTrainingChargeV1
nativeTrainingRoleCharge(const struct NativeSelectionRoleV3& role);

/** Compute the full host/staging charge of one role: its baseline
 * material/assembly bound for `backend` plus, when present, the sealed training
 * increment, with checked addition and the host >= staging floor. This is the
 * single computation shared by placement, lease charge and Provider recheck. */
std::optional<NativeTrainingChargeV1>
nativeTrainingRoleTotalCharge(const struct NativeSelectionRoleV3& role,
                              std::string_view backend);

/** Recompute the role resource increment from an already validated role
 * binding's sealed fields. Shared by binding validation and lease charging. */
TrainingResourceIncrement
trainingResourceIncrementForRole(const NativeTrainingRoleBindingV1& binding);

/** Sorted union of the writer's authorized numerical and control readers.
 * Empty for a single-member plan. */
std::vector<std::uint64_t>
nativeTrainingReaderRoleIndexes(TrainingReplicaMode mode, std::uint64_t replicas,
                                bool hierarchical, std::uint64_t writerRoleIndex);

/** Validate the full discovery contract before selecting update readers. */
std::vector<std::uint64_t>
nativeTrainingReaderRoleIndexes(const NativeTrainingDiscoveryV1& discovery,
                                std::uint64_t writerRoleIndex);

} // namespace ndnsf::di

#endif // NDNSF_DISTRIBUTED_INFERENCE_TRAINING_HPP
