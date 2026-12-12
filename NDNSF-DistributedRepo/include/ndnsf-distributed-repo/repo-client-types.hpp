#ifndef NDNSF_DISTRIBUTED_REPO_REPO_CLIENT_TYPES_HPP
#define NDNSF_DISTRIBUTED_REPO_REPO_CLIENT_TYPES_HPP

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace ndn_service_framework {
struct SegmentManifestScope;
}

namespace ndnsf_distributed_repo {

struct RepoObjectManifest;
class VerifiedRepoUserStoragePacketSetV1;

/** Completion strength requested by a publication. DURABLE only reports
 *  success once the requested consistency is confirmed; ACCEPTED only reports
 *  that a persistent operation was accepted. */
/** Normalise a sha256 commitment to lowercase so hex case never decides whether
 *  data is accepted. Any other string (wrong prefix or length) is returned
 *  unchanged, because silently repairing an invalid commitment would hide it. */
std::string
canonicalSha256Digest(std::string digest);

/** The bounds this client enforces on one publication group. A scheduler must not
 *  demand groups the client would refuse, so it takes its budget from here instead of
 *  carrying its own constant. */
struct RepoPublicationLimits
{
  uint64_t maxGroupWireBytes = 0;
};

enum class RepoCompletion
{
  DURABLE,
  ACCEPTED
};

/** Lifecycle state of a publication result. */
enum class RepoPublishState
{
  ACCEPTED,
  COMMITTED
};

/** Outcome of one replica target. */
enum class RepoTargetState
{
  COMMITTED,
  ACCEPTED,
  FAILED,
  UNKNOWN
};

/** One Repo target as the deployment states it. A Repo node name is not derivable
 *  from the provider identity, so all three parts travel together. */
struct RepoTarget
{
  std::string repoNode;
  std::string providerIdentity;
  std::string servicePrefix;

  bool
  operator==(const RepoTarget& other) const
  {
    return repoNode == other.repoNode && providerIdentity == other.providerIdentity &&
           servicePrefix == other.servicePrefix;
  }
};

/** Read-only, copyable claim reference; it carries no payload bytes. */
struct RepoClaimReference
{
  RepoTarget target;
  std::string ownerIdentity;
  std::string objectName;
  uint64_t ownerEpoch = 0;
  uint64_t generation = 0;
};

/** Optional per-target result; an unconfirmed target is never reported as
 *  committed. */
struct RepoReplicaResult
{
  std::string targetId;
  RepoTargetState state = RepoTargetState::UNKNOWN;
  std::string receiptId;
  std::string message;
};

/** Bounded per-operation controls. The deadline is absolute and mandatory; a
 *  callback is only invoked before the call returns. */
struct RepoOperationOptions
{
  std::chrono::steady_clock::time_point deadline{};
  std::function<void()> requireCurrent;
  /** Called with (completed, total) units; total may be zero when unknown. */
  std::function<void(uint64_t, uint64_t)> onProgress;
};

/** File identity. Field semantics follow the existing artifact reference; the
 *  wire codecs and format strings are unchanged. */
struct FileReference
{
  std::string logicalName;
  std::string digestAlgorithm = "sha256";
  std::string contentDigest;
  uint64_t sizeBytes = 0;
  std::string formatVersion = "artifact-manifest-v2";
  std::string rootManifestName;
  std::string publisherIdentity;
  std::string policyEpoch;
};

/** Ordered set of original named packets with their wire identity. */
struct ExactPacketSetReference
{
  std::string objectName;
  std::vector<std::string> packetNames;
  uint64_t wireBytes = 0;
  std::string wireDigest;
};

/** One application object described as bounded segments. */
struct SegmentedObjectReference
{
  std::string producer;
  std::string prefix;
  uint64_t payloadBytes = 0;
  std::string payloadDigest;
  uint64_t segmentBytes = 0;
  uint64_t finalSegment = 0;
};

/** Closed reference variant: an operation must know which representation it
 *  addresses before it produces any side effect. */
using RepoReference =
  std::variant<FileReference, ExactPacketSetReference, SegmentedObjectReference>;

/** One committed replica, with the identity and operation that produced it. */
struct RepoReplicaCommit
{
  RepoTarget target;
  std::string receiptId;
  std::string operationId;
  uint64_t generation = 0;
  std::string contentDigest;
  uint64_t persistedBytes = 0;
  uint64_t completedAtMs = 0;
  uint64_t locationVersion = 0;
  std::string routeState;
  /** Receipt outcome: COMMITTED, FAILED or SKIPPED. It is reported rather than inferred, because
   *  a handle lists the replica attempts of one publication and the engine keeps them apart. */
  std::string state;
  /** Retrieval hint for a routable replica; the engine keeps it with the receipt, not in the
   *  object's name. */
  std::string forwardingHint;
  /** The artifact this replica committed. A handle lists one entry per replica attempt, so each
   *  entry carries its own reference instead of borrowing the handle's. */
  FileReference reference;
  std::string failureReason;
};

/** Public storage reference. It is not an authorization or decryption
 *  credential, and a static receipt does not replace a current claim. */
struct RepoHandle
{
  uint32_t schemaVersion = 1;
  RepoReference reference;
  std::vector<std::string> commitReceiptIds;
  std::vector<RepoTarget> selectedTargets;
  std::vector<RepoReplicaCommit> replicaCommits;
  std::string seedRepoId;
  std::string writeConsistency;
  std::string lifecycleMode;
};

/** Local read-only source plus its verified pre-existing Repo state. */
struct StoredFileSource
{
  RepoHandle handle;
  std::string logicalName;
};

/** Requested file publication. */
struct RepoFilePublication
{
  std::string sourcePath;
  std::optional<StoredFileSource> storedSource;
  FileReference reference;
  /** Empty means the default target set the engine resolves; a non-empty list is
   *  the caller's explicit selection and is honoured instead of replaced. */
  std::vector<RepoTarget> selectedTargets;
  std::string seedRepoId;
  std::string writeConsistency;
  uint32_t replicaCount = 1;
  std::string idempotencyKey;
  RepoCompletion completion = RepoCompletion::DURABLE;
};

/** The committed tuple of an original packet set. It is not a file reference: the
 *  wire digest, geometry and generation belong to the packet set, and no content
 *  digest or file format can stand in for them. */
struct RepoPacketSetResult
{
  std::string objectName;
  std::vector<std::string> packetNames;
  uint64_t wireBytes = 0;
  std::string wireDigest;
  uint64_t generation = 0;
  std::string operationId;
  std::string lifecycleState = "COMMITTED";
};

/** What the Repo committed for a publication: the identity, the achievement counts and
 *  the per-replica commits. It records what happened; it is not an authorization. */
struct RepoCommitReceipt
{
  std::string receiptId;
  std::string operationId;
  uint64_t generation = 0;
  std::string lifecycleMode;
  std::string placementState;
  uint32_t requestedReplicas = 0;
  uint32_t requiredAcks = 0;
  uint32_t achievedReplicas = 0;
  std::string writeConsistency;
  std::string state;
  uint64_t completedAtMs = 0;
  std::vector<RepoReplicaCommit> replicaCommits;
};

/** Result of a publication or write authorization. */
struct RepoPublishResult
{
  /** File publications only; a packet-set publication fills packetSet instead. */
  std::optional<RepoReference> reference;
  std::optional<RepoPacketSetResult> packetSet;
  RepoPublishState state = RepoPublishState::COMMITTED;
  std::optional<RepoHandle> committedHandle;
  std::vector<std::string> receiptIds;
  std::optional<std::string> operationReference;
  std::vector<RepoReplicaResult> replicas;
  /** Present when the Repo issued a commit receipt. */
  std::optional<RepoCommitReceipt> receipt;
  bool deduplicated = false;
  bool resumed = false;
  /** Engine-side timing, kept so a caller can see where a publication spent its time
   *  instead of only how long it took. */
  double totalDurationMs = 0;
  std::vector<std::pair<std::string, double>> phaseDurationsMs;
};

/** Requested file retrieval. Exactly one of reference or handle identifies the
 *  object; an optional range never claims a whole-file verification. */
struct RepoFileFetch
{
  std::optional<FileReference> reference;
  std::optional<RepoHandle> handle;
  std::string targetPath;
  bool hasRange = false;
  uint64_t rangeOffsetBytes = 0;
  uint64_t rangeLengthBytes = 0;
};

/** One retrieval attempt, for callers that need to see why a source was dropped. */
struct RepoFetchAttempt
{
  std::string sourceId;
  std::string outcome;
  std::string failureClass;
  uint64_t elapsedMs = 0;
  uint64_t bytesTransferred = 0;
  uint64_t bytesVerified = 0;
};

/** Result of a file retrieval. Written and verified bytes are reported separately,
 *  because a transport can move bytes that were never checked. */
struct RepoFetchResult
{
  uint64_t bytesWritten = 0;
  uint64_t bytesVerified = 0;
  bool digestVerified = false;
  std::string digestAlgorithm = "sha256";
  std::string contentDigest;
  uint64_t totalElapsedMs = 0;
  std::vector<RepoFetchAttempt> attempts;
  std::vector<std::string> attemptedSources;
};

/** Bounded pull source of original Data packets. The source is owned by the
 *  running operation; a background task must not outlive the call. */
struct PacketSource
{
  std::function<bool(std::vector<uint8_t>&)> next;  // false when exhausted
  /** Ordered names and their wire offsets (size = names + 1). The caller owns
   *  the geometry; the facade never infers a packet set from pulled bytes. */
  std::vector<std::string> packetNames;
  std::vector<uint64_t> packetOffsets;
  uint64_t expectedWireBytes = 0;
  uint64_t expectedPacketCount = 0;
  std::string expectedDigest;
};

/** The Producer's own application payload for one immutable object.
 *
 * This is the ordinary publication input: the caller supplies the payload and the
 * object prefix below its own Producer identity, and the client prepares and signs
 * the Segment Manifest that carries it. The application keeps its master key and
 * its encoding; the client owns only the transport preparation. */
struct ProducerObjectSource
{
  /** Object prefix strictly below the publishing Producer identity. */
  std::string prefix;
  uint64_t payloadBytes = 0;
  uint64_t segmentBytes = 0;
  std::string payloadDigest;
  /** Ordered payload chunks; false when exhausted. */
  std::function<bool(std::vector<uint8_t>&)> nextPayload;
};

/** Requested original-Data publication. The wire verifier is caller-owned; the
 *  Repo never invents producer trust, so a publication that needs verification
 *  must supply it (the vector is the exact original wire). */
struct RepoDataPublication
{
  std::optional<PacketSource> packets;
  std::optional<ProducerObjectSource> object;
  std::string producerIdentity;
  RepoTarget target;
  /** Owner authorization the writer was given; empty means self-owned. */
  std::string ownerIdentity;
  std::string grantId;
  uint64_t ownerEpoch = 0;
  uint64_t generation = 0;
  /** Immutable object name; required when the packet source is empty. */
  std::string objectName;
  /** The caller's own committed manifest for this packet set. Publication must not
   *  synthesise a replacement: the manifest carries protection, codec and root
   *  fields that a geometry-only reconstruction loses. */
  std::shared_ptr<const RepoObjectManifest> packetSetManifest;
  std::string idempotencyKey;
  /** Shared so copying a publication never deep-copies the verifier. */
  std::shared_ptr<const std::function<bool(const std::vector<uint8_t>&)>> verifyWire;
  /** Selects the authenticated manifest path with the writer's configured trust. */
  std::shared_ptr<const ndn_service_framework::SegmentManifestScope> segmentManifest;
  /** Explicitly select compact INSERT for a Repo that supports version 4. */
  bool compactSegmentManifestInsert = false;
};


/** Manifest-bound retrieval: the caller already holds a committed manifest for
 *  the object (for example from an Owner commitment) and asks Repo for exactly
 *  those packets. This is not a current Owner claim and confers no authority. */
struct RepoManifestBoundFetch
{
  /** Committed manifest the caller holds; Repo transfers exactly its packets. */
  std::shared_ptr<const RepoObjectManifest> manifest;
  std::string objectName;
  std::string dataPrefix;
  std::string expectedSha256;
  uint64_t expectedWireBytes = 0;
  std::string producerIdentity;
  /** Producer scope for the signed manifest path. When set, the reader checks the
   *  root, every page and every segment against this scope, so the caller does not
   *  supply a per-packet verifier; an empty scope is the historical exact-packet
   *  path and still requires one. */
  std::shared_ptr<const ndn_service_framework::SegmentManifestScope> segmentManifest;
  uint64_t maxPacketCount = 65536;
  uint64_t maxPacketWireBytes = 256ULL * 1024 * 1024;
  uint64_t maxManifestWireBytes = 4ULL * 1024 * 1024;
  uint32_t ackCollectionTimeMs = 1000;
};

/** Owner-claim retrieval: the same fetch operation in its verified Owner mode.
 *  The result carries the transport proof RepoClient mints, never an execution
 *  authorization. */
struct RepoOwnerClaimFetch
{
  std::string objectName;
  RepoTarget target;
  uint32_t ackCollectionTimeMs = 1000;
  uint64_t maxPacketCount = 65536;
  uint64_t maxPacketWireBytes = 256ULL * 1024 * 1024;
  uint64_t maxManifestWireBytes = 4ULL * 1024 * 1024;
  /** Expected Producer, object prefix and binding for the owner's root validator. */
  std::shared_ptr<const ndn_service_framework::SegmentManifestScope> segmentManifest;
  /** Per-operation exact Interest cap. Zero preserves the adaptive default. */
  uint32_t manifestFetchWindow = 0;
  /** Opt in only for Providers supporting targeted Owner queries. */
  bool targetedExactOwnerClaims = false;
};

/** Requested original-Data retrieval. */
struct RepoDataFetch
{
  std::optional<ExactPacketSetReference> packets;
  std::optional<SegmentedObjectReference> object;
  /** Ordered names with a byte budget but no whole-set digest commitment: the
   *  shape a caller uses when it verifies each packet itself (an established
   *  fetcher contract). Never treated as a verified packet set. */
  std::vector<std::string> packetNames;
  uint64_t maxWireBytes = 0;
  RepoTarget target;
  /** When set, the retrieval verifies and returns an Owner-claimed packet set
   *  instead of an unproven wire list. */
  std::optional<RepoOwnerClaimFetch> ownerClaim;
  /** When set, the retrieval is bound to the caller's committed manifest. */
  std::optional<RepoManifestBoundFetch> manifestBound;
  uint64_t rangeOffsetBytes = 0;
  uint64_t rangeLengthBytes = 0;
  bool hasRange = false;
  std::shared_ptr<const std::function<bool(const std::vector<uint8_t>&)>> verifyWire;
  /** Optional owner lease for named packet reads, retained until their Face callbacks drain. */
  std::shared_ptr<void> operationLifetime;
};

/** Result of an original-Data retrieval. */
struct RepoDataFetchResult
{
  std::vector<std::vector<uint8_t>> packets;
  uint64_t wireBytes = 0;
  std::string wireDigest;
  bool digestVerified = false;
  std::vector<std::string> attemptedSources;
  /** Present only for an Owner-claim fetch; minted by RepoClient after matching
   *  the manifest, every indexed packet and the ordered wire digest. */
  std::shared_ptr<const VerifiedRepoUserStoragePacketSetV1> ownerPacketSet;

  /** Owner reads keep the wires in the proof only. Other reads use packets. */
  const std::vector<std::vector<uint8_t>>& packetWires() const noexcept;
};

/** Owner-scoped listing or a Repo inventory page. */
enum class RepoListScope
{
  OWNER_OBJECTS,
  REPO_INVENTORY
};

struct RepoListRequest
{
  RepoListScope scope = RepoListScope::OWNER_OBJECTS;
  RepoTarget target;
  std::string cursor;
  uint32_t limit = 100;
  std::string catalogRevision;
};

struct RepoListItem
{
  RepoReference reference;
  /** The claim the entry actually came from: owner, epoch, generation and target.
   *  A list entry is not a FileReference, and deleting needs these exact values. */
  RepoClaimReference claim;
  uint64_t storedBytes = 0;
  std::string generation;
  std::string lifecycleState;
};

struct RepoPage
{
  std::vector<RepoListItem> items;
  std::string nextCursor;
  std::string catalogRevision;
};

/** Closed inspection targets. */
struct RepoOwnerScope
{
  std::string ownerIdentity;
  std::string objectName;
};

struct RepoInspectionRequest
{
  enum class Kind
  {
    OBJECT,
    RECEIPT,
    OPERATION,
    OWNER,
    NODE,
    CLAIM
  };
  Kind kind = Kind::OBJECT;
  std::optional<RepoHandle> object;
  std::string receiptId;
  std::string operationReference;
  /** Seed of the publication operation being inspected; the Repo answers status for
   *  that seed-owned operation. */
  std::optional<RepoTarget> operationSeed;
  RepoOwnerScope owner;
  std::string nodeId;
  RepoClaimReference claim;
  bool probeMetadata = true;
  bool probeLiveness = false;
};

/** Typed observation with its time and observer, never an authorization. */
struct RepoInspection
{
  enum class Availability
  {
    AVAILABLE,
    UNAVAILABLE,
    UNKNOWN
  };
  Availability availability = Availability::UNKNOWN;
  std::chrono::system_clock::time_point observedAt{};
  std::string observerId;
  /** When the observation was made and until when the answer is considered fresh, plus
   *  which probe produced it. A caller must not treat a stale AVAILABLE as current. */
  uint64_t observedAtMs = 0;
  uint64_t validUntilMs = 0;
  std::string probeKind;
  std::optional<RepoHandle> handle;
  std::optional<uint64_t> storedBytes;
  /** The object's lifecycle state when the probe can observe it. An OBJECT inspection reports
   *  availability and stored bytes, not a lifecycle state, so this stays empty there. */
  std::string lifecycleState;
  std::optional<uint64_t> claimEpoch;
  /** True only when the same claim still validates against authority. */
  bool claimStillCurrent = false;
};

struct RepoDeleteRequest
{
  /** A claim taken from a list entry; preferred when present. */
  std::optional<RepoClaimReference> claim;
  RepoReference reference;
  std::string generation;
  std::string expectedEpoch;
  std::vector<RepoTarget> targets;
};

struct RepoDeleteResult
{
  std::vector<RepoReplicaResult> targets;
  uint32_t removedCount = 0;
  uint64_t releasedBytes = 0;
  bool confirmed = false;
  /** Validated reply JSON, for callers that must reproduce the wire form. */
  std::string replyWire;
};

/** Results reuse the maintained candidate type so discovery keeps one shape;
 *  the facade only projects the requested requirements. */
struct RepoDiscoveryRequest
{
  std::vector<std::string> requiredCapabilities;
  std::string providerScope;
  uint32_t ackCollectionMs = 1000;
};

struct RepoWriteAuthorization
{
  RepoTarget target;
  std::string writerIdentity;
  std::string objectName;
  std::string grantId;
  uint64_t expiresAtMs = 0;
};

struct RepoWriteGrant
{
  std::string ownerIdentity;
  std::string writerIdentity;
  std::string objectName;
  RepoTarget target;
  std::string grantId;
  uint64_t ownerEpoch = 0;
  uint64_t expiresAtMs = 0;
};

/** Confirmed progress retained by a structured failure. It never contains
 *  secrets or a claim proof that could be reused as authorization. */
/** Confirmed progress attached to a failure. Every member is empty when the failing
 *  path cannot report progress: a Repo that never confirmed a group, or an in-app engine
 *  that fails before committing anything, has nothing to report and must not be given
 *  invented entries. A caller should treat an empty value as "unknown", not "none". */
struct RepoPartialProgress
{
  std::vector<std::string> confirmedGroups;
  std::vector<std::string> replicaReceipts;
  std::vector<std::string> unconfirmedTargets;
  std::vector<std::string> failedAttempts;
};

/** Structured operation failure: a stable code, the phase it failed in, the
 *  operation reference when one was allocated, and confirmed progress. */
class RepoClientError : public std::runtime_error
{
public:
  RepoClientError(std::string code, std::string message,
                  std::string phase, std::string operationReference = {},
                  RepoPartialProgress partial = {})
    : std::runtime_error(std::move(message))
    , m_code(std::move(code))
    , m_phase(std::move(phase))
    , m_operationReference(std::move(operationReference))
    , m_partial(std::move(partial))
  {
  }

  const std::string&
  code() const noexcept
  {
    return m_code;
  }

  const std::string&
  phase() const noexcept
  {
    return m_phase;
  }

  const std::optional<std::string>&
  operationReference() const noexcept
  {
    return m_operationReference;
  }

  const RepoPartialProgress&
  partial() const noexcept
  {
    return m_partial;
  }

private:
  std::string m_code;
  std::string m_phase;
  std::optional<std::string> m_operationReference;
  RepoPartialProgress m_partial;
};

} // namespace ndnsf_distributed_repo

#endif // NDNSF_DISTRIBUTED_REPO_REPO_CLIENT_TYPES_HPP
