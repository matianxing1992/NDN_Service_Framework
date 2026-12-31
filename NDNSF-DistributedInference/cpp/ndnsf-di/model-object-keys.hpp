#ifndef NDNSF_DI_MODEL_OBJECT_KEYS_HPP
#define NDNSF_DI_MODEL_OBJECT_KEYS_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeGroupKeyAdmission.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestPreparation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-manifest.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-repository.hpp"
#include "ndn-service-framework/ServiceProvider.hpp"

#include <map>
#include <set>

namespace ndn_service_framework { class ServiceUser; }

namespace ndnsf::di {

inline constexpr char NATIVE_STORED_MODEL_PARTS_CAPABILITY[] = "stored-model-publication-parts-v1";

struct NativePreparedCanonicalPublication;
struct NativeModelObjectKeyIndexV2;

/** Committed part identity bound to an object's current-recipient capsule. */
struct NativeModelObjectPartBinding
{
  std::string partId;
  std::string partRootWireDigest;
  ndn::Name partRootName;
};

struct NativePreparedPlanningCache;

/** Requester-local cold acquisition facts. No object keys or storage handles cross discovery. */
struct NativeStoredModelAcquisition
{
  std::string repoProvider;
  std::map<std::vector<std::uint64_t>, std::uint64_t> bytesByNodes;
};

struct NativeModelObjectKeyIndexV1
{
  std::optional<NativeStoredModelReference> storedPublication;
  std::map<std::string, NativeStoredModelIndexedObject> storedObjectsByName;
  std::set<std::string> providerAssemblyMetadataNames;
  std::set<std::string> nonProviderObjectNames;
  std::set<std::string> templatePayloadIds;
  std::map<std::uint64_t, std::set<std::string>> payloadIdsByNode;
  std::map<std::string, std::set<std::string>> payloadIdsByDataName;
  bool deferredStoredBundles = false;
  std::string tokenizerName;
  std::string ggufFolderIndexName;
};

/** Request-scoped Provider keys for one admitted stored-model assignment.
 * Raw keys never leave this move-only lease and are wiped when it drains.
 */
class NativeStoredModelObjectKeyLease
{
public:
  NativeStoredModelObjectKeyLease(NativeStoredModelReference publication,
                                  ndn::Name forwardingHint,
                                  std::string observedSourceBoot = {});
  ~NativeStoredModelObjectKeyLease() noexcept;
  NativeStoredModelObjectKeyLease(const NativeStoredModelObjectKeyLease&) = delete;
  NativeStoredModelObjectKeyLease& operator=(const NativeStoredModelObjectKeyLease&) = delete;

  /** Bind the lease to a sealed assignment: only objects of the assigned roles'
   *  weight parts may be added afterwards. Without a binding the historical
   *  behavior is preserved for the existing single-publication callers. */
  void bindAssignment(const NativeModelObjectKeyIndexV2& index,
                      const NativeStoredModelManifest& manifest,
                      const std::vector<std::string>& roles);
  void add(NativeStoredModelIndexedObject object, std::vector<std::uint8_t> key,
           std::optional<NativeModelObjectPartBinding> part = std::nullopt);
  void finalize();
  const NativeStoredModelReference& publication() const noexcept { return m_publication; }
  const ndn::Name& forwardingHint() const noexcept { return m_forwardingHint; }
  const std::string& observedSourceBoot() const noexcept { return m_observedSourceBoot; }
  std::set<std::string> objectNames() const;
  bool hasSharedSource() const noexcept { return !m_sharedSource.empty(); }
  std::vector<std::uint8_t> readShared(const ndn::Name& name) const;
  const std::string& cacheIdentity() const noexcept { return m_cacheIdentity; }
  bool contains(const ndn::Name& name) const;
  const NativeStoredModelObject& object(const ndn::Name& name) const;
  std::uint32_t segmentBytes(const ndn::Name& name) const;
  std::vector<std::uint8_t> open(const ndn::Name& name,
                                 const std::vector<std::uint8_t>& ciphertext) const;

private:
  friend class NativeSharedModelSource;
  void bindSharedSource(const std::string& directory);

  struct Entry
  {
    Entry(NativeStoredModelObject object, std::uint32_t segmentBytes,
          std::vector<std::uint8_t> key);
    Entry(Entry&&) = default;
    Entry(const Entry&) = delete;
    Entry& operator=(Entry&&) = delete;
    Entry& operator=(const Entry&) = delete;
    ~Entry() noexcept;

    NativeStoredModelObject object;
    std::uint32_t segmentBytes = 0;
    std::vector<std::uint8_t> key;
    std::optional<NativeModelObjectPartBinding> part;
  };

  const Entry& find(const ndn::Name& name) const;
  NativeStoredModelReference m_publication;
  ndn::Name m_forwardingHint;
  std::string m_observedSourceBoot;
  std::map<std::string, Entry> m_entries;
  std::map<std::string, NativeModelObjectPartBinding> m_parts;
  std::set<ndn::Name> m_partRoots;
  std::string m_cacheIdentity;
  std::string m_sharedSource;
  bool m_finalized = false;
  /** Objects admitted by the bound assignment; empty means unbound. */
  std::set<std::string> m_assignedObjects;
  bool m_hasAssignment = false;
};

/** V2 request-scoped table: every stored object is bound to a declared weight
 *  part, so an object key cannot be replayed across parts of the same model. */
struct NativeModelObjectKeyIndexV2
{
  NativeModelObjectKeyIndexV1 v1;
  /** Canonical object Name URI -> owning part. */
  std::map<std::string, NativeModelObjectPartBinding> partByObjectName;
  /** partId -> pinned root wire digest. */
  std::map<std::string, std::string> rootWireDigestByPartId;
};

/** Validate the V2 table: object bindings must cover exactly the V1 objects,
 *  reference declared parts and agree with the part root digests. */
void
nativeValidateModelObjectKeyIndexV2(const NativeModelObjectKeyIndexV2& index);

/** AAD for one V2 object; differs from the V1 schema by the part binding. */
NativeJson
nativeStoredModelObjectKeyAssociatedDataV2(const NativeJson& context,
  const NativeStoredModelReference& publication,
  const NativeModelObjectPartBinding& part,
  const NativeStoredModelIndexedObject& object, const ndn::Name& forwardingHint);

/** Assignment-scoped object selection from the V2 part table.
 *
 * A selected Provider reads only the objects bound to its admitted weight part,
 * and the part digest it pins must equal the manifest's declared root wire
 * digest. Unselected parts' objects are never returned; a selection that names
 * an undeclared part, or an object bound to a part that cannot be matched to the
 * manifest, fails closed.
 */
struct NativeModelObjectPartSelection
{
  std::set<std::string> objectNames;
  std::map<std::string, std::string> rootWireDigestByPartId;
};

/** Role-scoped selection: resolve the manifest's part covers for the assigned
 *  roles and return only the objects of those parts.
 *
 * This is the assignment boundary: the caller names the sealed roles it was
 * granted, the manifest decides which weight parts cover them, and the object
 * key index decides which objects belong to each part. A role without a
 * declared part, a duplicate role or an empty role list fails closed.
 */
/** Validate that a requested object set is exactly scoped to the assigned roles.
 *
 * The requested names (for example the objects a sealed plan says it will read)
 * must all belong to the roles' manifest parts; any object owned by another part
 * is rejected, so a role cannot widen its own read set by naming foreign
 * objects. The check does not mutate the index.
 */
/** Resolve already-selected object names to their V2 part bindings.
 *
 * The Requester/Provider selection path keeps V1 object references; this maps
 * each selected object to the declared weight part it belongs to, failing closed
 * when an object has no part binding (never assuming a default part).
 */
std::map<std::string, NativeModelObjectPartBinding>
nativeBindSelectedObjectsToParts(const NativeModelObjectKeyIndexV2& index,
                                 const std::vector<std::string>& selectedObjects);

void
nativeValidateModelObjectSelectionForRoles(const NativeModelObjectKeyIndexV2& index,
                                           const NativeStoredModelManifest& manifest,
                                           const std::vector<std::string>& roles,
                                           const std::vector<std::string>& requestedObjects);

NativeModelObjectPartSelection
nativeSelectModelObjectPartsForRoles(const NativeModelObjectKeyIndexV2& index,
                                     const NativeStoredModelManifest& manifest,
                                     const std::vector<std::string>& roles);


NativeModelObjectPartSelection
nativeSelectModelObjectPartsForAssignment(const NativeModelObjectKeyIndexV2& index,
                                          const NativeStoredModelManifest& manifest,
                                          const std::set<std::string>& selectedPartIds);

std::set<std::string>
nativeSelectModelObjectKeyDataNames(const NativeModelObjectKeyIndexV1& index,
                                    const std::vector<std::uint64_t>& nodeIndices);

/** Account for complete encrypted objects selected by each prepared role. */
std::shared_ptr<const NativeStoredModelAcquisition>
nativeStoredModelAcquisition(const NativeModelObjectKeyIndexV1& index,
                             const NativeStoredModelBundleReceipts& receipts,
                             const ndn::Name& repoProvider,
                             const NativePreparedPlanningCache& cache, std::size_t limit);

std::shared_ptr<const NativeModelObjectKeyIndexV1>
nativeBuildStoredModelObjectKeyIndex(const NativeStoredModelReference& publication,
  const NativeStoredModelCatalog& objects,
  const NativePreparedCanonicalPublication& preparedPublication,
  bool deferredStoredBundles = false);

/** Project a previously opened whole-model GGUF package into the object-key path. */
std::shared_ptr<const NativeModelObjectKeyIndexV1>
nativeBuildStoredGgufObjectKeyIndex(const NativeStoredModelCatalog& objects);

/** Request-owned port to read authenticated indexes for selected weight bundles. */
struct NativeStoredModelPartAccess
{
  const NativeStoredModelBundleReceipts& receipts;
  const NativeStoredModelPacketIo& io;
  const std::string& modelDigest;
};

NativeJson
nativeModelObjectKeyContext(const NativeSelectionProjectionV3& projection,
  const ndn::Name& requester, const ndn::Name& service, const std::string& providerBootId,
  const ndn::Name& certificate, const std::string& publicKeyDigest,
  std::uint64_t expiresAtMs, std::uint64_t nowMs);

ndn_service_framework::LargeDataPublishResult
nativePublishModelObjectKeys(const std::shared_ptr<ndn_service_framework::ServiceUser>& user,
  const std::string& service, const NativeArtifactBinding& artifacts,
  const NativeSelectionProjectionV3& projection, const NativeFixedRoleAssignmentV1& fixed,
  const NativeRecipientKeyMaterialV1& recipient, const std::string& providerBootId,
  std::uint64_t expiresAtMs, const NativeRequestControl& control);

ndn_service_framework::LargeDataPublishResult
nativePublishStoredModelObjectKeys(const std::shared_ptr<ndn_service_framework::ServiceUser>& user,
  const std::string& service, const NativeArtifactBinding& artifacts,
  const NativeStoredModelHandle& handle, const ndn::Name& forwardingHint,
  const NativeSelectionProjectionV3& projection,
  const NativeFixedRoleAssignmentV1& fixed, const NativeRecipientKeyMaterialV1& recipient,
  const std::string& providerBootId, std::uint64_t expiresAtMs,
  const NativeRequestControl& control, const NativeStoredModelPartAccess* parts = nullptr);

std::shared_ptr<NativeStoredModelObjectKeyLease>
nativeInstallModelObjectKeys(ndn_service_framework::ServiceProvider::CollaborationContext& context,
  const NativeSelectionProjectionV3& projection, const std::string& providerBootId,
  std::chrono::steady_clock::time_point deadline,
  const std::shared_ptr<NativeWorkStatistics>& workStatistics = {});

class NativeSharedModelSource;

std::uint64_t
nativeAcquireSharedModelSource(ndn_service_framework::ServiceProvider::CollaborationContext& context,
  NativeStoredModelObjectKeyLease& lease, const NativeSelectionProjectionV3& projection,
  NativeSharedModelSource& source);

std::optional<ndn::Buffer>
nativeFetchAndOpenStoredModelObjectCurrent(
  ndn_service_framework::ServiceProvider::CollaborationContext& context,
  const NativeStoredModelObjectKeyLease& lease, const ndn::Name& name,
  std::chrono::steady_clock::time_point deadline, bool assemblyRead = false);

} // namespace ndnsf::di

#endif // NDNSF_DI_MODEL_OBJECT_KEYS_HPP
