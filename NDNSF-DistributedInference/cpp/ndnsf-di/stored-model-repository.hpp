#ifndef NDNSF_DI_STORED_MODEL_REPOSITORY_HPP
#define NDNSF_DI_STORED_MODEL_REPOSITORY_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-capability.hpp"

#include <ndn-cxx/security/key-chain.hpp>

#include <atomic>
#include <deque>
#include <exception>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <thread>
#include <utility>

namespace ndnsf_distributed_repo {
// The bounded commit scheduler is a private Repo implementation. This
// installed compatibility header only names it through shared_ptr and the
// alias below; the full definition stays with the constructors and callers.
class RepoCommitPipeline;
} // namespace ndnsf_distributed_repo

namespace ndnsf::di {

/** Private handle export owned by its locked journal. An empty path binds only the key. */
struct NativeStoredModelHandleOutput
{
  const std::filesystem::path& path;
  const NativeFileProtectionKey& protection;
  // Bind dependent publications before the locked final export.
  std::function<std::vector<NativeStoredModelPartReference>(const NativeStoredModelHandle&)>
    loadParts = {};
};

inline constexpr std::uint64_t NATIVE_STORED_MODEL_MAX_PUBLICATION_BYTES = 100000000000ULL;

/** Upload-only bounds for binary owned INSERT; retrieval keeps its smaller fetch windows. */
inline constexpr std::size_t NATIVE_STORED_MODEL_UPLOAD_PACKETS = 4096;
inline constexpr std::size_t NATIVE_STORED_MODEL_UPLOAD_NAMES = 512U << 10;
inline constexpr std::uint64_t NATIVE_STORED_MODEL_UPLOAD_WIRE = 32U << 20;

/** Existing Repo adapters own transport, current storage authorization and cancellation.
 * Calls are synchronous, off the Face thread. Each bounded commit confirms durable original
 * wire storage against expectedDigest before returning. Fetch returns the exact requested order.
 * The owner supplies a deadline/close check; no new worker or authorization state lives here.
 */
struct NativeStoredModelPacketIo
{
  using PacketWires = std::vector<std::vector<std::uint8_t>>;
  std::function<void(PacketWires, const std::string& expectedDigest)> commit;
  std::function<PacketWires(const std::vector<ndn::Name>&)> fetch;
  std::function<void()> requireCurrent;
  /** Preparing owner only: confirm an earlier exact packet group through authenticated Repo
   * metadata, without uploading/downloading its model payload again. Throw if missing/mismatched.
   */
  std::function<void(const ndn::Name&, const std::string&, std::uint64_t)> requireCommitted;
  /** Explicit native capability: synchronous durable commit may run concurrently.
   * Both the original current check and this additional cancellation check must
   * be honored. The original check must be thread-safe. Generic IO omits this
   * capability and retains caller-thread serial commit behavior.
   */
  std::function<void(PacketWires, const std::string&, const std::function<void()>&)>
    commitConcurrent;
  /** Per-group wire bound the transport behind this io accepts, taken from Repo's own
   *  configuration. Zero means the io has no Repo behind it and the caller's default
   *  applies. */
  std::uint64_t publicationGroupWireBytes = 0;
  /** One scheduler for the whole publication scope. When present, every commit in the
   *  scope shares its per-pipeline commit cap and its drain instead of each call owning a copy. */
  std::shared_ptr<ndnsf_distributed_repo::RepoCommitPipeline> commitPipeline;
  /** Sign with the actual publication owner and return the exact signed Data wire. */
  std::function<std::vector<std::uint8_t>(const ndn::Name&, const std::vector<std::uint8_t>&)>
    signProducerProof;
  /** Retrieve one exact proof and validate signer trust and Producer namespace authority. */
  std::function<std::vector<std::uint8_t>(const ndn::Name&, const ndn::Name&)> fetchProducerProof;
};

inline constexpr char NATIVE_STORED_MODEL_PRODUCER_PROOF_CONTENT[] =
  "ndnsf-di-stored-model-producer-proof-v1";

ndn::Name
nativeStoredModelProducerProofName(const NativeStoredModelReference& reference);

/** Recognize the proof format before signing or admitting it. Validate trust separately. */
bool
nativeIsStoredModelProducerProof(const ndn::Name& producer, const ndn::Name& repository,
                                 const ndn::Data& proof);

/** Own at most five asynchronous original-packet commits on one caller thread.
 * Tasks must honor their supplied cancellation check. Observers record verified
 * durable successes on the owner thread in submission order, including during
 * failure drain; they must not advance an object/journal or publish a root.
 * All referenced observer inputs must outlive this scope. Destruction cancels
 * and drains without throwing; normal callers explicitly finish before use.
 * Five in-flight groups consume at most 160 MiB of wires. A caller preparing a
 * sixth group can retain another 32 MiB. RSS includes other allocations.
 */
/** The batching scheduler now belongs to Repo; DI keeps using it under its old
 *  name so model code reads unchanged. */
using NativeModelCommitPipeline = ndnsf_distributed_repo::RepoCommitPipeline;


struct NativeStoredModelIndexedObject
{
  NativeStoredModelObject object;
  std::uint32_t segmentBytes = 0;
};

struct NativeStoredModelBundleReceipt
{
  std::string partId;
  std::string plaintextDigest;
  std::uint64_t plaintextBytes;
};

/** Canonical object Name to its authenticated prepared-meta receipt. */
using NativeStoredModelBundleReceipts = std::map<std::string, NativeStoredModelBundleReceipt>;

/** One owned logical object from the existing model/material preparation owner. */
struct NativeStoredModelInput
{
  std::string id;
  std::vector<std::uint8_t> plaintext;
};

struct NativeStoredModelPublication;

/** Factory-owned root-authenticated index; callers cannot modify its admitted object mapping. */
/** Verified `<ModelPath>` facts for one stored-model package. Empty facts mean the preparation established
 * nothing and are rendered as `unspecified`; an all-empty context keeps the legacy package prefix. */
struct NativeStoredModelSemanticContext
{
  std::string modelFamily;
  std::string modelSize;
  std::string quantization;
  std::string sourceRevisionLabel;

  bool empty() const
  {
    return modelFamily.empty() && modelSize.empty() && quantization.empty() &&
      sourceRevisionLabel.empty();
  }
};

class NativeStoredModelCatalog
{
public:
  const std::string& modelDigest() const noexcept { return m_modelDigest; }
  const std::string& catalogId() const noexcept { return m_catalogId; }
  const std::string& manifestId() const noexcept { return m_manifestId; }
  const std::map<std::string, NativeStoredModelIndexedObject>& objects() const noexcept
  { return m_objects; }
  const NativeStoredModelReference& publication() const noexcept { return m_publication; }

private:
  NativeStoredModelCatalog() = default;
  friend NativeStoredModelCatalog nativeLoadStoredModelCatalog(
    const NativeStoredModelReference&, const NativeStoredModelPacketIo&);
  friend NativeStoredModelPublication nativePublishStoredModel(ndn::KeyChain&,
    const ndn::Name&, const ndn::Name&, const ndn::Name&, const std::string&,
    const std::string&, const std::string&,
    const std::function<std::optional<NativeStoredModelInput>()>&, const NativeStoredModelPacketIo&);
  friend NativeStoredModelPublication nativePublishStoredModel(ndn::KeyChain&,
    const ndn::Name&, const ndn::Name&, const ndn::Name&, const std::string&,
    const std::string&, const std::string&,
    const std::function<std::optional<NativeStoredModelInput>()>&, const NativeStoredModelPacketIo&,
    const std::filesystem::path&);
  friend NativeStoredModelPublication nativePublishStoredModel(ndn::KeyChain&,
    const ndn::Name&, const ndn::Name&, const ndn::Name&, const std::string&,
    const std::string&, const std::string&,
    const std::function<std::optional<NativeStoredModelInput>()>&, const NativeStoredModelPacketIo&,
    const std::filesystem::path&, const std::function<void(const ndn::Name&)>&,
    const NativeStoredModelSemanticContext&, bool,
    const NativeStoredModelHandleOutput*);
  friend std::uint64_t nativePreflightStoredModelPublication(ndn::KeyChain&,
    const ndn::Name&, const ndn::Name&, const std::string&, const std::string&,
    const std::string&, const std::vector<std::pair<std::string, std::uint64_t>>&);

  NativeStoredModelReference m_publication;
  std::string m_modelDigest;
  std::string m_catalogId;
  std::string m_manifestId;
  std::map<std::string, NativeStoredModelIndexedObject> m_objects;
};

struct NativeStoredModelPublication
{
  NativeStoredModelHandle handle;
  std::uint64_t sourceBytes = 0;
  std::uint64_t wireBytes = 0;
  std::uint64_t packetGroups = 0;
  std::uint64_t objectCount = 0;
};

/** Derive the original prefix of one immutable object in this publication. */
ndn::Name
nativeStoredModelObjectName(const ndn::Name& publicationPrefix, const std::string& id);

/** N4 `<StoredModelPrefix>`: one package publication for a prepared model. */
ndn::Name nativeStoredModelPackagePrefix(const ndn::Name& producer,
                                         const std::vector<std::string>& modelPath,
                                         const std::string& packagePublicationId);

/** True when the prefix is the N4 package prefix and therefore uses the role object names. */
bool nativeStoredModelSemanticPrefix(const ndn::Name& publicationPrefix);

/** Validate the actual object/index/root geometry before publication and return a conservative
 * original-wire byte bound. Uses fixed-width digest placeholders, never reads model payloads.
 */
std::uint64_t
nativePreflightStoredModelPublication(ndn::KeyChain& keyChain, const ndn::Name& producer,
  const ndn::Name& publicationPrefix, const std::string& modelDigest,
  const std::string& catalogId, const std::string& manifestId,
  const std::vector<std::pair<std::string, std::uint64_t>>& objects);

/** Publish objects, then index, then root. The private handle is returned only after all commits.
 * publicationPrefix is a fresh Producer-owned immutable version selected by the preparation owner.
 * The lazy source must honor io.requireCurrent and never retains all model objects in memory.
 * Ambiguous failure leaves committed groups for the existing preparation owner's reconciliation.
 */
NativeStoredModelPublication
nativePublishStoredModel(ndn::KeyChain& keyChain, const ndn::Name& producer,
  const ndn::Name& repository, const ndn::Name& publicationPrefix,
  const std::string& modelDigest, const std::string& catalogId, const std::string& manifestId,
  const std::function<std::optional<NativeStoredModelInput>()>& nextObject,
  const NativeStoredModelPacketIo& io);

/** Persist one locked private preparation state and at most one encrypted object spool.
 * Resume reuses the original keys/Names/ciphertext and confirms prior Repo commits. A ready hit
 * uses no source callback or publication. Keep this state outside Repo and Provider mounts.
 */
NativeStoredModelPublication
nativePublishStoredModel(ndn::KeyChain& keyChain, const ndn::Name& producer,
  const ndn::Name& repository, const ndn::Name& publicationPrefix,
  const std::string& modelDigest, const std::string& catalogId, const std::string& manifestId,
  const std::function<std::optional<NativeStoredModelInput>()>& nextObject,
  const NativeStoredModelPacketIo& io, const std::filesystem::path& preparationState);

/** Resolve an omitted prefix inside the existing locked journal, then bind source metadata.
 * An empty prefix requires preparationState. bindPrefix runs synchronously under that owner
 * before nextObject or writes, and is skipped for READY recovery. It must not publish objects.
 */
NativeStoredModelPublication
nativePublishStoredModel(ndn::KeyChain& keyChain, const ndn::Name& producer,
  const ndn::Name& repository, const ndn::Name& publicationPrefix,
  const std::string& modelDigest, const std::string& catalogId, const std::string& manifestId,
  const std::function<std::optional<NativeStoredModelInput>()>& nextObject,
  const NativeStoredModelPacketIo& io, const std::filesystem::path& preparationState,
  const std::function<void(const ndn::Name&)>& bindPrefix);

NativeStoredModelPublication
nativePublishStoredModel(ndn::KeyChain& keyChain, const ndn::Name& producer,
  const ndn::Name& repository, const ndn::Name& publicationPrefix,
  const std::string& modelDigest, const std::string& catalogId, const std::string& manifestId,
  const std::function<std::optional<NativeStoredModelInput>()>& nextObject,
  const NativeStoredModelPacketIo& io, const std::filesystem::path& preparationState,
  const std::function<void(const ndn::Name&)>& bindPrefix, bool importLegacyJournal,
  const NativeStoredModelHandleOutput* output = nullptr);

/** Same journal-aware entry with the verified semantic facts. The journal allocates and persists the package
 * prefix and its `<PackagePublicationId>` together with the seed, and reuses them on resume. */
NativeStoredModelPublication
nativePublishStoredModel(ndn::KeyChain& keyChain, const ndn::Name& producer,
  const ndn::Name& repository, const ndn::Name& publicationPrefix,
  const std::string& modelDigest, const std::string& catalogId, const std::string& manifestId,
  const std::function<std::optional<NativeStoredModelInput>()>& nextObject,
  const NativeStoredModelPacketIo& io, const std::filesystem::path& preparationState,
  const std::function<void(const ndn::Name&)>& bindPrefix,
  const NativeStoredModelSemanticContext& semantic);

NativeStoredModelPublication
nativePublishStoredModel(ndn::KeyChain& keyChain, const ndn::Name& producer,
  const ndn::Name& repository, const ndn::Name& publicationPrefix,
  const std::string& modelDigest, const std::string& catalogId, const std::string& manifestId,
  const std::function<std::optional<NativeStoredModelInput>()>& nextObject,
  const NativeStoredModelPacketIo& io, const std::filesystem::path& preparationState,
  const std::function<void(const ndn::Name&)>& bindPrefix,
  const NativeStoredModelSemanticContext& semantic, bool importLegacyJournal,
  const NativeStoredModelHandleOutput* output = nullptr);

/** Read-only admission; no source loader or commit callback is invoked. */
NativeStoredModelCatalog
nativeLoadStoredModelCatalog(const NativeStoredModelReference& publication,
                             const NativeStoredModelPacketIo& io);

/** Fetch only the named admitted logical object; does not load or publish other objects. */
std::vector<std::uint8_t>
nativeReadStoredModelObject(const NativeStoredModelHandle& handle,
                            const NativeStoredModelCatalog& catalog, const std::string& id,
                            const NativeStoredModelPacketIo& io);

} // namespace ndnsf::di

#endif // NDNSF_DI_STORED_MODEL_REPOSITORY_HPP
