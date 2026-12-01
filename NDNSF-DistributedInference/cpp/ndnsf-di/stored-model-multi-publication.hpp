#ifndef NDNSF_DI_STORED_MODEL_MULTI_PUBLICATION_HPP
#define NDNSF_DI_STORED_MODEL_MULTI_PUBLICATION_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/model-object-keys.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-partition.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-manifest.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-repository.hpp"

#include <filesystem>
#include <map>
#include <optional>

namespace ndnsf::di {

/** Object identifier of the manifest inside the meta part. */
inline constexpr char STORED_MODEL_MANIFEST_OBJECT_ID[] = "publication-manifest";
inline constexpr std::size_t STORED_MODEL_MANIFEST_OBJECT_MAX_BYTES = 4U << 20;
/** Catalog identifier used by the meta part publication. The publication's
 *  manifest object id is the same object that carries the manifest payload. */
inline constexpr char STORED_MODEL_MANIFEST_CATALOG_ID[] = "meta-catalog";

/** Result of publishing the meta part of a multi-part stored model. */
struct NativeStoredModelManifestPublication
{
  /** Single-object publication carrying the canonical manifest payload. */
  NativeStoredModelPublication publication;
  NativeStoredModelManifest manifest;
  std::string manifestDigest;
};

/** Publish the meta part (C11). The payload is one sealed object named
 *  `manifest`; the returned handle binds the meta root wire.
 *  Weight parts must already be durable before calling this function.
 */
NativeStoredModelManifestPublication
nativePublishStoredModelManifest(ndn::KeyChain& keyChain, const ndn::Name& producer,
                                 const ndn::Name& repository,
                                 const ndn::Name& publicationPrefix,
                                 const NativeStoredModelManifest& manifest,
                                 const NativeStoredModelPacketIo& io,
                                 const std::filesystem::path* preparationState = nullptr);

/** Read the meta part back through its private handle and decode the manifest.
 * The index must match either the manifest-only or canonical prepared meta inventory.
 */
NativeStoredModelManifest
nativeLoadStoredModelManifest(const NativeStoredModelHandle& handle,
                              const NativeStoredModelPacketIo& io);

/** Validate the manifest using an already authenticated index of this meta root. */
NativeStoredModelManifest
nativeLoadStoredModelManifest(const NativeStoredModelHandle& handle,
                             const NativeStoredModelCatalog& catalog,
                             const NativeStoredModelPacketIo& io);

/** Check the exact canonical preparation object inventory of a prepared meta part. */
bool
nativeIsStoredPreparedModelMeta(const NativeStoredModelCatalog& catalog);

/** Object-name index over every weight part of a v2 model handle (C11 Requester side).
 *
 * Loads each part's catalog once, rejects duplicate object names across parts and
 * keeps the owning part handle so an object can be read without guessing which
 * part (and which part key) owns it. A v1 handle is a one-part model.
 */
class NativeStoredModelMultiObjectIndex
{
public:
  /** One part's catalog/handle, shared by every object of that part. */
  struct Part
  {
    std::string partId;
    NativeStoredModelHandle handle;
    NativeStoredModelCatalog catalog;
  };

  struct Entry
  {
    std::shared_ptr<const Part> part;
    std::string objectId;
  };

  static NativeStoredModelMultiObjectIndex
  build(const NativeStoredModelHandle& model, const NativeStoredModelPacketIo& io);

  const Entry& lookup(const ndn::Name& objectName) const;
  std::vector<std::uint8_t> read(const ndn::Name& objectName,
                                 const NativeStoredModelPacketIo& io) const;
  std::size_t size() const noexcept { return m_entries.size(); }
  const std::vector<Entry>& entries() const noexcept { return m_entries; }
  const NativeStoredModelHandle& model() const noexcept { return m_model; }
  const std::string& manifestDigest() const noexcept { return m_manifestDigest; }
  const std::vector<std::shared_ptr<const Part>>& parts() const noexcept
  {
    return m_parts;
  }

private:
  NativeStoredModelHandle m_model;
  std::string m_manifestDigest;
  std::vector<std::shared_ptr<const Part>> m_parts;
  std::vector<Entry> m_entries;
};

/** One selected weight part expanded after the meta-only open.
 *
 * C11.1 staged read order: `openStoredModel` reads only the meta part; once the
 * roles are known the Requester expands exactly the selected parts' authenticated
 * indexes, and never opens an unselected part.
 */
struct NativeStoredModelPartView
{
  std::string partId;
  NativeStoredModelHandle handle;
  NativeStoredModelCatalog catalog;
};

/** Read the meta manifest and expand only the selected part catalogs. */
std::vector<NativeStoredModelPartView>
nativeExpandSelectedModelParts(const NativeStoredModelHandle& model,
                               const NativeStoredModelPacketIo& io,
                               const std::vector<std::string>& selectedPartIds);

/** Read one object through the expanded selected parts (never an unselected one). */
std::vector<std::uint8_t>
nativeReadSelectedModelObject(const std::vector<NativeStoredModelPartView>& parts,
                              const ndn::Name& objectName,
                              const NativeStoredModelPacketIo& io);

/** One requested object resolved to the selected part that must serve it. */
struct NativeStoredModelIndexSelection
{
  ndn::Name name;
  std::string partId;
};

/** Resolve requested object names against selected part ids (T12 slice).
 *
 * Every requested name must exist in the model index and belong to a selected
 * part; a request for an unselected part fails rather than reading it. The
 * resolved list preserves the request order and contains no unselected part.
 */
std::vector<NativeStoredModelIndexSelection>
nativeResolveModelIndexSelection(const NativeStoredModelMultiObjectIndex& index,
                                 const std::vector<ndn::Name>& requested,
                                 const std::vector<std::string>& selectedPartIds);

/** Part ids declared by the manifest for the assigned roles (T12 slice).
 *
 * Every role must be covered by at least one part; a role the manifest does not
 * cover fails instead of silently selecting every part.
 */
std::vector<std::string>
nativeSelectedPartIdsForRoles(const NativeStoredModelManifest& manifest,
                              const std::vector<std::string>& roles);

/** Resolve requested objects for an assignment's roles. */
std::vector<NativeStoredModelIndexSelection>
nativeResolveModelIndexSelectionForRoles(const NativeStoredModelMultiObjectIndex& index,
                                         const std::vector<ndn::Name>& requested,
                                         const NativeStoredModelManifest& manifest,
                                         const std::vector<std::string>& roles);

/** Build the Provider V2 object-key index from the model index and manifest.
 *  Every object is bound to its owning part and the manifest's root digest. */
NativeModelObjectKeyIndexV2
nativeBuildModelObjectKeyIndexV2(const NativeStoredModelMultiObjectIndex& index,
                                 const NativeStoredModelManifest& manifest);

/** Add the resolved objects (and part-derived keys) to an already bound lease.
 *  The lease rejects an object outside its assignment, so an unselected part
 *  cannot be read through this path. */
void
nativeAddIndexSelectionToLease(const NativeStoredModelMultiObjectIndex& index,
                               const std::vector<NativeStoredModelIndexSelection>& selection,
                               NativeStoredModelObjectKeyLease& lease);


/** Read-only metadata view of one multi-part stored model (T10b).
 *
 * Only the meta part is fetched: the trace records exactly the meta objects the
 * implementation read, so a reopened model does not touch weight part objects.
 * Manifest decode/validation and the meta-part shape check are the same as
 * `nativeLoadStoredModelManifest`; a malformed meta or a trace outside the meta
 * part fails closed.
 */
struct NativeStoredPreparedModelMetadata
{
  NativeStoredModelManifest manifest;
  /** Model digest authenticated by the meta catalog (must equal the manifest's). */
  std::string modelDigest;
  /** Root identity of the authenticated meta publication. */
  ndn::Name rootName;
  std::string rootWireDigest;
  std::string manifestDigest;
  /** Object Name URIs decoded from the fetched meta wires, in read order. */
  std::vector<std::string> readObjectNames;
  std::uint64_t readWireBytes = 0;
};

NativeStoredPreparedModelMetadata
nativeOpenStoredModelMetadata(const NativeStoredModelHandle& handle,
                              const NativeStoredModelPacketIo& io);

/** Durable per-part record of one multi-publication attempt (C11, D5).
 *  A journal is bound to one logical model and one manifest; weight parts are
 *  recorded as they become durable and the meta part may only be committed
 *  after every declared part is recorded (meta last). */
struct NativeStoredModelPartRecord
{
  std::string partId;
  NativeStoredModelReference publication;
  std::uint64_t objectCount = 0;
};

class NativeStoredModelMultiPublicationJournal
{
public:
  /** Open an existing journal or create an empty one. The manifest is the
   *  authority for the declared parts and the model digest. */
  static NativeStoredModelMultiPublicationJournal open(
    const std::filesystem::path& path, const NativeStoredModelManifest& manifest);

  NativeStoredModelMultiPublicationJournal(const NativeStoredModelMultiPublicationJournal&) = delete;
  NativeStoredModelMultiPublicationJournal& operator=(const NativeStoredModelMultiPublicationJournal&) = delete;
  NativeStoredModelMultiPublicationJournal(NativeStoredModelMultiPublicationJournal&&) noexcept = default;
  NativeStoredModelMultiPublicationJournal& operator=(NativeStoredModelMultiPublicationJournal&&) noexcept = default;

  const NativeStoredModelManifest& manifest() const noexcept { return m_manifest; }
  bool hasPart(const std::string& partId) const;
  const std::vector<NativeStoredModelPartRecord>& parts() const noexcept { return m_parts; }

  /** Record one durable weight part; duplicate ids or undeclared parts are rejected. */
  void record(const std::string& partId, const NativeStoredModelPublication& publication);

  /** True when every declared weight part is recorded. */
  bool readyForMeta() const;

  /** Commit the meta part reference; rejected until every weight part is recorded. */
  void commitMeta(const NativeStoredModelReference& metaReference);

  bool metaCommitted() const noexcept { return m_meta.has_value(); }
  const std::optional<NativeStoredModelReference>& meta() const noexcept { return m_meta; }

  /** Canonical journal payload bytes (for receipts/tests). */
  std::string encode() const;

private:
  NativeStoredModelMultiPublicationJournal(NativeStoredModelManifest manifest,
                                           std::filesystem::path path);
  void flush() const;

  NativeStoredModelManifest m_manifest;
  std::filesystem::path m_path;
  std::vector<NativeStoredModelPartRecord> m_parts;
  std::optional<NativeStoredModelReference> m_meta;
};


/** Outcome of a complete multi-part publication attempt. */
struct NativeStoredModelMultiPublicationResult
{
  /** Private handle of the committed meta part. */
  NativeStoredModelHandle handle;
  NativeStoredModelManifest manifest;
  std::string manifestDigest;
  NativeStoredModelPublication metaPublication;
};

/** Publish every weight part once, then commit the meta part last (C11/D5).
 *
 *  `publishPart` must produce exactly the objects of one declared part; already
 *  recorded parts are skipped so an interrupted run resumes from its journal.
 *  A failed part leaves the journal resumable and never exposes a meta handle.
 */
NativeStoredModelMultiPublicationResult
nativePublishStoredModelMultiPart(ndn::KeyChain& keyChain, const ndn::Name& producer,
                                  const ndn::Name& repository, const ndn::Name& metaPrefix,
                                  const NativeStoredModelManifest& manifest,
                                  const std::filesystem::path& journalPath,
                                  const std::function<NativeStoredModelPublication(
                                    const NativeStoredModelPart&)>& publishPart,
                                  const NativeStoredModelPacketIo& io,
                                  /** Part handles retained by the caller across an
                                   *  interrupted attempt; a resumed run uses them
                                   *  to rebuild the v2 handle part keys. */
                                  const std::map<std::string, NativeStoredModelHandle>*
                                    resumedPartHandles = nullptr,
                                  /** Existing locked meta preparation state. When the
                                   *  journal already committed the meta part, this
                                   *  lets a fresh process recover the same private
                                   *  handle without republishing or re-keying. */
                                  const std::filesystem::path* metaPreparationState = nullptr,
                                  /** When supplied, the declared objects must place
                                   *  unambiguously into the manifest parts before
                                   *  anything is published (object identity and
                                   *  per-part budgets are checked up front). */
                                  const std::vector<NativeStoredModelObjectPlacement>*
                                    expectedObjects = nullptr);

} // namespace ndnsf::di

#endif // NDNSF_DI_STORED_MODEL_MULTI_PUBLICATION_HPP
