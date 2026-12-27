#ifndef NDNSF_DISTRIBUTED_INFERENCE_PROVIDER_GROUP_COORDINATOR_HPP
#define NDNSF_DISTRIBUTED_INFERENCE_PROVIDER_GROUP_COORDINATOR_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NdnsfCollectiveControl.hpp"

#include <ndn-cxx/encoding/buffer.hpp>
#include <ndn-cxx/name.hpp>
#include <ndn-cxx/util/span.hpp>

#include <chrono>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ndnsf::di {

class NativeWorkStatistics;
class NdnsfCollaborationDependencyIo;

using ProviderGroupBytes = std::vector<std::uint8_t>;

struct GroupMemberV1
{
  std::string provider;
  std::uint64_t rank = 0;
  std::string offerDigest;
  std::string endpointPrefix;
  /** The Provider advertised that it can unwrap a capability edge salt
   *  (approved Spec 285 edge-salt exception). The sealer issues a salt only for
   *  operations whose participants all support it. */
  bool supportsEdgeSalt = false;
};

struct GroupOperationV1
{
  std::uint64_t operationIndex = 0;
  std::string kind;
  std::vector<std::string> producerRanks;
  std::vector<std::string> consumerRanks;
  std::string tensorLayoutDigest;
  std::uint64_t maxBytes = 0;
  std::uint64_t maxSegments = 0;
};

struct GroupOperationRunV1
{
  GroupOperationV1 first;
  std::uint64_t count = 1;
  std::uint64_t stride = 0;
};

/**
 * The authenticated, request-scoped capability projected to each Provider.
 * The plaintext epoch key is deliberately not a field of this structure.
 */
struct GroupCapabilityV1
{
  std::string requestId;
  std::string attemptId;
  std::string planDigest;
  std::string groupId;
  std::uint64_t epoch = 0;
  std::vector<GroupMemberV1> orderedMembers;
  std::vector<GroupOperationV1> permittedOperations;
  std::uint64_t maxInflightBytes = 0;
  std::uint64_t noProgressMs = 0;
  std::uint64_t hardDeadlineMs = 0;
  std::string epochKeyId;
  /** Signed commitments for every member's Provider-specific envelope. */
  std::map<std::string, std::string> wrappedEpochKeyDigestByProvider;
  /** Delivery projection: all envelopes at the sealer, one at a Provider. */
  std::map<std::string, ProviderGroupBytes> wrappedEpochKeyByProvider;
  /** One random salt per capability, wrapped separately for each admitted
   *  endpoint of the pair or each member of the selected group. */
  std::map<std::string, ProviderGroupBytes> wrappedEdgeSaltByProvider;
  std::map<std::string, std::string> wrappedEdgeSaltDigestByProvider;
  std::string capabilityDigest;
  ProviderGroupBytes sealerSignature;

  // One active representation; V2 preserves authenticated logical order lazily.
  std::vector<GroupOperationRunV1> operationRuns;
  /** All selected members authenticate internal tensor Data with one group key. */
  bool groupMac = false;

  std::size_t operationCount() const;
  GroupOperationV1 operation(std::uint64_t operationIndex) const;

  void validate() const;
  ProviderGroupBytes canonicalBytes(bool includeDigest = false) const;
  GroupCapabilityV1 projectForProvider(const std::string& provider) const;

private:
  friend class ProviderGroupCoordinator;
  ProviderGroupBytes encodeFields(bool includeDigest, bool compactOperations) const;
};

struct CollectiveOperationManifestV1
{
  std::string capabilityDigest;
  std::string epochKeyId;
  std::string requestId;
  std::string attemptId;
  std::string planDigest;
  std::string groupId;
  std::uint64_t epoch = 0;
  std::uint64_t operationIndex = 0;
  std::string operationKind;
  std::string producerRank;
  std::string sourceLayoutDigest;
  std::string targetLayoutDigest;
  std::string tensorDigest;
  std::uint64_t totalBytes = 0;
  std::uint64_t segmentSize = 0;
  std::uint64_t segmentCount = 0;
  std::vector<std::string> orderedSegmentDigests;
  std::uint64_t createdAtMs = 0;
  std::uint64_t noProgressMs = 0;
  std::uint64_t hardDeadlineMs = 0;
  ProviderGroupBytes producerSignature;

  // Compact exact-segment transport omits the operation-wide plaintext
  // digest list and group signature because the outer signed tensor manifest
  // authenticates the complete ciphertext object. These fields are transient
  // decode state and are deliberately excluded from canonicalBytes()/digest().
  bool externalSegmentDigests = false;
  std::string transportManifestDigest;

  void validate() const;
  ProviderGroupBytes canonicalBytes(bool includeSignature = false) const;
  std::string digest() const;
};

struct ProviderGroupCoordinatorOptions
{
  using RandomBytesFn = std::function<ProviderGroupBytes(std::size_t)>;
  using KeyWrapFn = std::function<ProviderGroupBytes(
    const std::string& provider, const ProviderGroupBytes& epochKey)>;
  using KeyUnwrapFn = std::function<ProviderGroupBytes(
    const std::string& provider, const ProviderGroupBytes& wrappedEpochKey)>;
  using SignFn = std::function<ProviderGroupBytes(const ProviderGroupBytes&)>;
  using VerifyFn = std::function<bool(const ProviderGroupBytes&,
                                     const ProviderGroupBytes&)>;

  RandomBytesFn randomBytes;
  /** Provider identity used to unwrap a Selection-delivered epoch key. */
  std::string localProvider;
  KeyWrapFn wrapEpochKey;
  KeyUnwrapFn unwrapEpochKey;
  SignFn signCapability;
  VerifyFn verifyCapability;
  SignFn signManifest;
  VerifyFn verifyManifest;
  // When explicit callbacks are absent, the coordinator uses HMAC-SHA256
  // with the request-scoped epoch key.  The outer authenticated Selection
  // binds the capability issuer. Group MACs authenticate membership only.
  // The inner MAC prevents tampering/replay across
  // request, attempt, group, epoch, and operation bindings.
  std::size_t maxSegments = 1U << 20;
  std::uint64_t maxInflightBytes = 64ULL << 20;
  /** Request observation owner; the coordinator never extends its lifetime. */
  std::weak_ptr<NativeWorkStatistics> workStatistics;
  /** Issuer only. Requires an affirmative offer from every group member. */
  bool groupMac = false;
  /** Verify the receipt against the admitted writer of this specific object. */
  std::function<bool(const std::string&, const ProviderGroupBytes&,
                     const ProviderGroupBytes&)> verifyProducerManifest;
};

struct SealedCollectiveOperationV1
{
  CollectiveOperationManifestV1 manifest;
  std::vector<NdnsfDataV1Segment> segments;
};

/**
 * Request-scoped coordinator for the mandatory cross-Provider data profile.
 * It owns the epoch key only until terminal completion/cancellation and
 * refuses to expose plaintext until the complete authenticated operation is
 * assembled.
 */
class ProviderGroupCoordinator
{
public:
  // Install/create and destruction require exclusive ownership. Capability
  // and options stay immutable while runtime operations share this instance.
  explicit ProviderGroupCoordinator(ProviderGroupCoordinatorOptions options = {});
  ~ProviderGroupCoordinator();

  GroupCapabilityV1
  createCapability(std::string requestId,
                   std::string attemptId,
                   std::string planDigest,
                   std::string groupId,
                   std::uint64_t epoch,
                   std::vector<GroupMemberV1> orderedMembers,
                   std::vector<GroupOperationV1> permittedOperations,
                   std::uint64_t maxInflightBytes,
                   std::uint64_t noProgressMs,
                   std::uint64_t hardDeadlineMs);

  GroupCapabilityV1
  createCapabilityFromRuns(std::string requestId,
                          std::string attemptId,
                          std::string planDigest,
                          std::string groupId,
                          std::uint64_t epoch,
                          std::vector<GroupMemberV1> orderedMembers,
                          std::vector<GroupOperationRunV1> operationRuns,
                          std::uint64_t maxInflightBytes,
                          std::uint64_t noProgressMs,
                          std::uint64_t hardDeadlineMs);

  void
  installCapability(GroupCapabilityV1 capability,
                    ProviderGroupBytes epochKey,
                    bool verifySignature = true);

  /** These operations use a Selection key shared only by the two sealed endpoints. */
  static bool
  usesTrainingEdgeKey(std::string_view kind) noexcept;

  void
  installTrainingEdgeKey(std::uint64_t operationIndex, const ndn::Buffer& key);

  /** Original FedAvg entry point. */
  void
  installTrainingDeltaKey(std::uint64_t operationIndex, const ndn::Buffer& key);

  const GroupCapabilityV1& capability() const;
  bool hasCapability() const noexcept;

  /**
   * One admitted capability member paired with the typed Provider Name and
   * canonical decimal rank prepared once after authenticated create/install.
   * The references and rank view remain valid until exclusive capability
   * replacement or destruction.
   */
  struct MemberBinding
  {
    const GroupMemberV1& member;
    const ndn::Name& name;
    std::string_view rank;
  };

  /**
   * First prepared member whose typed Provider Name equals provider.
   * Reuses the parsed Name for an exact signed spelling and supports equivalent
   * URI spellings. Returns no binding if no capability or matching member exists.
   */
  std::optional<MemberBinding>
  findMemberBindingByProviderUri(std::string_view provider) const;

  /**
   * First prepared member whose canonical decimal rank equals rank exactly, so
   * leading-zero aliases do not match. Returns no binding if no capability or
   * matching member exists.
   */
  std::optional<MemberBinding>
  findMemberBinding(std::string_view rank) const;

  /** Unwrap this Provider's copy of an operation's edge salt, if the capability
   *  carries one (approved Spec 285 edge-salt exception). The unwrapped salt
   *  is cached for this capability generation: unwrapping costs a private-key operation, and
   *  every transfer of the same edge would otherwise repeat it. */
  std::optional<ProviderGroupBytes>
  unwrapEdgeSalt(std::uint64_t operationIndex) const;

  /**
   * Bounded lookup in the installed authenticated capability.  The index is
   * built once after create/install validation and never expands compact runs.
   * Throws std::logic_error without an installed capability and
   * std::invalid_argument when the operation is not permitted.
   */
  GroupOperationV1
  findOperation(std::uint64_t operationIndex) const;

  /**
   * Bounded lookup whose observation is charged to the caller's work owner.
   * Transport paths use this to retain their existing lookup metric scope.
   */
  GroupOperationV1
  findOperation(std::uint64_t operationIndex,
                const std::shared_ptr<NativeWorkStatistics>& workStatistics) const;

  ProviderGroupBytes
  epochKeyForProvider(const std::string& provider) const;

  /**
   * Bounded assignment wire: V2 folds repeated operation runs when smaller.
   * Both wire versions restore the same V1 canonical signed capability.
   */
  static ProviderGroupBytes
  encodeCapability(const GroupCapabilityV1& capability);

  static GroupCapabilityV1
  decodeCapability(const ProviderGroupBytes& wire);

  CollectiveOperationManifestV1
  makeManifest(const GroupOperationV1& operation,
               const std::string& producerRank,
               const std::string& sourceLayoutDigest,
               const std::string& targetLayoutDigest,
               const std::string& tensorDigest,
               const std::vector<ProviderGroupBytes>& plaintextSegments,
               std::uint64_t createdAtMs) const;

  SealedCollectiveOperationV1
  // exactDataNames must come from the sealed tensor endpoint. The default
  // retains source compatibility and fails explicitly when context is absent.
  sealOperation(const GroupOperationV1& operation,
                const std::string& producerRank,
                const std::string& sourceLayoutDigest,
                const std::string& targetLayoutDigest,
                const std::string& tensorDigest,
                const std::vector<ProviderGroupBytes>& plaintextSegments,
                std::uint64_t createdAtMs,
                const std::vector<std::string>& exactDataNames = {});

  /**
   * Seal using exact Data names already parsed for wire publication. Each name
   * is checked against the complete Producer and canonicalized before sealing;
   * this avoids reparsing the names at the publication boundary.
   */
  SealedCollectiveOperationV1
  sealOperationWithNames(const GroupOperationV1& operation,
                         const std::string& producerRank,
                         const std::string& sourceLayoutDigest,
                         const std::string& targetLayoutDigest,
                         const std::string& tensorDigest,
                         const std::vector<ProviderGroupBytes>& plaintextSegments,
                         std::uint64_t createdAtMs,
                         const std::vector<ndn::Name>& exactDataNames);

  ProviderGroupBytes
  signTensorObjectManifest(const ProviderGroupBytes& signingBytes) const;

  bool
  verifyTensorObjectManifest(const ProviderGroupBytes& signingBytes,
                             const ProviderGroupBytes& signature,
                             std::string_view producerRank = {}) const;

  /** EP3 compact envelope bytes excluding ciphertext. Verified by the codec. */
  static constexpr std::size_t EP_SEGMENT_OVERHEAD = 95;

  /** Maximum plaintext bytes for one compact, MAC-authenticated Data packet. */
  static std::size_t
  memberCapacity(std::size_t segmentNameWireBytes, bool packedExpert);

  /** Bounded transport framing for the signed manifest followed by segments. */
  static ProviderGroupBytes
  encodeOperation(const SealedCollectiveOperationV1& operation);

  static SealedCollectiveOperationV1
  decodeOperation(const ProviderGroupBytes& wire);

  /**
   * Encode one manifest-bound segment for publication through SVSPubSub.
   * Each segment is independently fetchable and repairable; the manifest's
   * segmentCount remains the operation-wide count.
   */
  static ProviderGroupBytes
  encodeSegment(const CollectiveOperationManifestV1& manifest,
                const NdnsfDataV1Segment& segment);

  /**
   * Encode one exact tensor segment without repeating the operation-wide
   * manifest. The caller must authenticate the outer tensor manifest and pass
   * the exact Data name to decodeSegment().
   */
  static ProviderGroupBytes
  encodeSegmentCompact(const CollectiveOperationManifestV1& manifest,
                       const NdnsfDataV1Segment& segment);

  /** Encode a complete ordered operation using one validated manifest digest. */
  static std::vector<ProviderGroupBytes>
  encodeSegmentsCompact(const SealedCollectiveOperationV1& operation);

  /**
   * Immutable receive-side exact tensor Data name.  Construction owns the
   * parsed Name and canonicalizes its URI once, so admission never re-parses
   * caller-owned storage or trusts a separately supplied spelling.
   */
  class ExactSegmentName
  {
  public:
    explicit ExactSegmentName(ndn::Name name);

    /** Borrow the first member only during construction to reuse a matching URI prefix. */
    ExactSegmentName(ndn::Name name, const ExactSegmentName* first);

    const ndn::Name&
    name() const noexcept;

    const std::string&
    uri() const noexcept;

  private:
    const ndn::Name m_name;
    const std::string m_uri;
  };

  static SealedCollectiveOperationV1
  decodeSegment(const ProviderGroupBytes& wire,
                const std::string& expectedDataName = {});

  ProviderGroupBytes
  openSegment(const CollectiveOperationManifestV1& manifest,
              const NdnsfDataV1Segment& segment,
              const std::string& expectedDataName = {});

  DataSegmentReplayWindow::Result
  acceptSegment(const CollectiveOperationManifestV1& manifest,
                const NdnsfDataV1Segment& segment,
                const std::string& expectedDataName = {});

  /** Authenticate and decrypt once, commit bounded replay/progress state,
   * then return owning plaintext. Identical duplicates remain readable.
   * No plaintext is returned if the runtime key changes before acceptance. */
  std::pair<DataSegmentReplayWindow::Result, ProviderGroupBytes>
  acceptAndOpenSegment(const CollectiveOperationManifestV1& manifest,
                       const NdnsfDataV1Segment& segment,
                       const std::string& expectedDataName = {});

  /**
   * Typed receive-side entry.  The manifest Producer rank is resolved to one
   * complete admitted capability member and the owned exact name is validated
   * there before any runtime key, progress or replay state is touched.
   */
  std::pair<DataSegmentReplayWindow::Result, ProviderGroupBytes>
  acceptAndOpenSegmentWithName(const CollectiveOperationManifestV1& manifest,
                               const NdnsfDataV1Segment& segment,
                               const ExactSegmentName& expectedDataName);

  /** Restrict a fresh two-Provider expert group to one ordered input at a time.
   * Dispatches use even indices and returns use odd indices. */
  void
  enableSerialExpertInputs(bool receiveReturns);

  /** Release a complete input after consumer validation. Reject late packets. */
  void
  retireSerialExpertInput(std::uint64_t operationIndex);

  /**
   * Start a new transport operation without extending the group hard
   * deadline.  The no-progress clock is scoped to the operation; runner
   * preparation and idle time between operations must not terminate it.
   */
  bool beginOperation(std::uint64_t nowMs);
  bool recordProgress(std::uint64_t nowMs);
  bool deadlineExpired(std::uint64_t nowMs) const;
  void cancel(std::string reason);
  void fail(std::string reason);
  bool terminal() const noexcept;
  bool cancelled() const noexcept;
  bool failed() const noexcept;
  // Empty before terminal; the published reason is immutable until exclusive
  // lifecycle reset/destruction, which also bounds returned reference lifetime.
  const std::string& terminalReason() const noexcept;
  void clearEpochKey() noexcept;

  static std::string
  // Compatibility symbol: capability/manifest alone cannot derive C04;
  // always rejects. Callers use their endpoint's exact tensor Names.
  makeDataName(const GroupCapabilityV1& capability,
               const CollectiveOperationManifestV1& manifest,
               std::uint64_t segmentNo);

  static ProviderGroupBytes
  deriveOperationKey(const ProviderGroupBytes& epochKey,
                     const GroupCapabilityV1& capability,
                     const CollectiveOperationManifestV1& manifest);

  static ProviderGroupBytes
  deriveNonce(const GroupCapabilityV1& capability,
              const CollectiveOperationManifestV1& manifest,
              const std::string& exactDataName,
              std::uint64_t segmentNo);

private:
  struct OperationLookupIndex;
  struct RuntimeKeySnapshot
  {
    RuntimeKeySnapshot(const ProviderGroupBytes& bytes, std::uint64_t value);
    ~RuntimeKeySnapshot();
    RuntimeKeySnapshot(const RuntimeKeySnapshot&) = delete;
    RuntimeKeySnapshot& operator=(const RuntimeKeySnapshot&) = delete;
    ProviderGroupBytes key;
    std::uint64_t generation;
  };
  // One compact fetch owns its immutable operation context. No key survives the fetch.
  struct SegmentBatch
  {
    SegmentBatch(const ProviderGroupCoordinator& group, CollectiveOperationManifestV1&& first,
                 bool usesDirectionMac)
      : owner(group)
      , manifest(std::move(first))
      , directionMac(usesDirectionMac)
    {
    }

    ~SegmentBatch();
    SegmentBatch(const SegmentBatch&) = delete;
    SegmentBatch& operator=(const SegmentBatch&) = delete;

    const ProviderGroupCoordinator& owner;
    const CollectiveOperationManifestV1 manifest;
    const bool directionMac;
    ndn::Buffer key;
    std::uint64_t generation = 0;
  };
  struct OpenedSegment
  {
    ProviderGroupBytes plaintext;
    std::string manifestDigest;
  };
  friend class NdnsfCollaborationDependencyIo;

  /**
   * Fill a default-constructed manifest in place. When digest is non-null,
   * store the SHA-256 hex of exactly the canonical bytes passed to the signer,
   * so callers that need the digest do not serialize it again. The segment
   * container may own bytes or hold borrowed read-only views; its definition
   * lives in ProviderGroupCoordinator.cpp.
   */
  template <typename SegmentContainer>
  void
  makeManifestImpl(CollectiveOperationManifestV1& manifest,
                   const GroupOperationV1& operation,
                   const std::string& producerRank,
                   const std::string& sourceLayoutDigest,
                   const std::string& targetLayoutDigest,
                   const std::string& tensorDigest,
                   const SegmentContainer& plaintextSegments,
                   std::uint64_t createdAtMs,
                   std::string* digest,
                   bool memberOnly = false) const;

  /** Return either the complete operation or its privately staged compact packets. */
  template <bool Compact, typename SegmentContainer>
  auto
  sealOperationWithNamesImpl(
    const GroupOperationV1& operation,
    const std::string& producerRank,
    const std::string& sourceLayoutDigest,
    const std::string& targetLayoutDigest,
    const std::string& tensorDigest,
    const SegmentContainer& plaintextSegments,
    std::uint64_t createdAtMs,
    const std::vector<ndn::Name>& exactDataNames,
    bool memberOnly = false, bool directionMac = false,
    const std::shared_ptr<NativeWorkStatistics>& encodeStatistics = {});

  /**
   * Seal and compact-encode with the digest derived once from the signed bytes.
   * Exposed only to NdnsfCollaborationDependencyIo for the exact tensor path.
   * The plaintext spans are borrowed read-only for this synchronous call and
   * are never retained or copied in bulk.
   */
  std::vector<ProviderGroupBytes>
  sealAndEncodeSegmentsCompact(
    const GroupOperationV1& operation,
    const std::string& producerRank,
    const std::string& sourceLayoutDigest,
    const std::string& targetLayoutDigest,
    const std::string& tensorDigest,
    const std::vector<ndn::span<const std::uint8_t>>& plaintextSegments,
    std::uint64_t createdAtMs,
    const std::vector<ndn::Name>& exactDataNames,
    const std::shared_ptr<NativeWorkStatistics>& encodeStatistics,
    bool memberOnly = false, bool directionMac = false);

  /**
   * With a non-null output, a secure compact segment may borrow its ciphertext
   * from the caller's wire. The caller must keep that wire alive and immutable
   * through synchronous admission. A null output requests an owning decode.
   */
  static SealedCollectiveOperationV1
  decodeSegmentImpl(ndn::span<const std::uint8_t> wire,
                    const std::string& expectedDataName,
                    ndn::span<const std::uint8_t>* borrowedCiphertext,
                    bool directionMac = false);

  RuntimeKeySnapshot
  captureRuntimeKey(std::string_view kind = {}, std::uint64_t operationIndex = 0) const;
  bool runtimeKeyActive(const RuntimeKeySnapshot& snapshot) const;
  bool runtimeKeyActiveLocked(const RuntimeKeySnapshot& snapshot) const;
  bool deadlineExpiredLocked(std::uint64_t nowMs) const;
  void terminateLocked(std::string reason, bool cancelled);
  void clearEpochKeyLocked() noexcept;
  GroupCapabilityV1
  createCapabilityImpl(std::string requestId, std::string attemptId,
                       std::string planDigest, std::string groupId, std::uint64_t epoch,
                       std::vector<GroupMemberV1> orderedMembers,
                       std::vector<GroupOperationV1> permittedOperations,
                       std::vector<GroupOperationRunV1> operationRuns,
                       std::uint64_t maxInflightBytes, std::uint64_t noProgressMs,
                       std::uint64_t hardDeadlineMs);
  // Borrowed installed-capability view for synchronous permission checks.
  // Callers must not retain it across a user callback or capability replacement.
  const GroupOperationV1&
  lookupOperation(std::uint64_t operationIndex) const;
  const GroupOperationV1&
  findOperationBorrowed(std::uint64_t operationIndex) const;
  void validateManifestAgainstCapability(
    const CollectiveOperationManifestV1& manifest) const;
  OpenedSegment
  openBoundSegment(const CollectiveOperationManifestV1& manifest,
                   const NdnsfDataV1Segment& segment,
                   ndn::span<const std::uint8_t> ciphertext,
                   const std::string& canonicalName,
                   const RuntimeKeySnapshot& snapshot, SegmentBatch* batch = nullptr);
  std::pair<DataSegmentReplayWindow::Result, ProviderGroupBytes>
  acceptAndOpenBoundSegment(const CollectiveOperationManifestV1& manifest,
                            const NdnsfDataV1Segment& segment,
                            ndn::span<const std::uint8_t> ciphertext,
                            const std::string& canonicalName, SegmentBatch* batch = nullptr);
  std::pair<DataSegmentReplayWindow::Result, ProviderGroupBytes>
  acceptAndOpenSegmentWithNameBorrowed(
    const CollectiveOperationManifestV1& manifest,
    const NdnsfDataV1Segment& segment,
    ndn::span<const std::uint8_t> ciphertext,
    const ExactSegmentName& expectedDataName, SegmentBatch* batch = nullptr);
  DataSegmentReplayWindow&
  replayWindow(std::uint64_t operationIndex, const std::string& manifestDigest);

private:
  ProviderGroupCoordinatorOptions m_options;
  GroupCapabilityV1 m_capability;
  std::unique_ptr<OperationLookupIndex> m_operationIndex;
  ProviderGroupBytes m_epochKey;
  std::map<std::uint64_t, ProviderGroupBytes> m_trainingEdgeKeys;
  bool m_hasCapability = false;
  mutable ProviderGroupBytes m_edgeSaltCache;
  std::atomic<bool> m_cancelled{false};
  std::atomic<bool> m_failed{false};
  std::string m_terminalReason;
  std::uint64_t m_groupStartedAtMs = 0;
  std::uint64_t m_lastProgressMs = 0;
  std::optional<std::uint64_t> m_serialExpertInput;
  std::map<std::string, std::unique_ptr<DataSegmentReplayWindow>> m_replayWindows;
  mutable std::mutex m_stateMutex;
  std::uint64_t m_keyGeneration = 0;
};

} // namespace ndnsf::di

#endif // NDNSF_DISTRIBUTED_INFERENCE_PROVIDER_GROUP_COORDINATOR_HPP
