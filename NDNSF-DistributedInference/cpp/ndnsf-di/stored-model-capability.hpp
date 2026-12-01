#ifndef NDNSF_DI_STORED_MODEL_CAPABILITY_HPP
#define NDNSF_DI_STORED_MODEL_CAPABILITY_HPP

#include <ndn-cxx/data.hpp>
#include <ndn-cxx/name.hpp>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace ndnsf::di {

/** Public commitment passed in authenticated request controls; contains no model key. */
struct NativeStoredModelReference
{
  ndn::Name producer;
  ndn::Name repository;
  ndn::Name rootName;
  std::string rootWireDigest;
  void validate() const;
};

/** One weight part of a multi-publication model (C11 handle v2).
 *
 * The part carries its own publication reference and part-level master key; the
 * meta handle remains the public trust anchor and owns this list.
 */
struct NativeStoredModelPartReference
{
  std::string partId;
  NativeStoredModelReference publication;
  std::vector<std::uint8_t> masterKey;

  NativeStoredModelPartReference() = default;
  NativeStoredModelPartReference(const NativeStoredModelPartReference&) = default;
  NativeStoredModelPartReference(NativeStoredModelPartReference&&) noexcept = default;
  NativeStoredModelPartReference& operator=(const NativeStoredModelPartReference&) = default;
  NativeStoredModelPartReference& operator=(NativeStoredModelPartReference&&) noexcept = default;
  /** Wipe the part key when the reference is destroyed. */
  ~NativeStoredModelPartReference();

  void validate() const;
};

/** Private capability transferred through a trusted channel, never public Repo metadata.
 * The root wire digest is the trust anchor; DigestSha256 alone does not prove origin.
 */
struct NativeStoredModelHandle : NativeStoredModelReference
{
  std::vector<std::uint8_t> masterKey;
  /** Empty for a v1 single-publication handle; non-empty for a multi-part v2
   *  handle whose meta publication anchors every weight part. */
  std::vector<NativeStoredModelPartReference> parts;

  NativeStoredModelHandle() = default;
  NativeStoredModelHandle(const NativeStoredModelHandle&) = default;
  NativeStoredModelHandle(NativeStoredModelHandle&&) noexcept = default;
  NativeStoredModelHandle& operator=(const NativeStoredModelHandle&);
  NativeStoredModelHandle& operator=(NativeStoredModelHandle&&) noexcept;
  ~NativeStoredModelHandle();
  void validate() const;
  /** Effective part list: v1 handles degrade to one implicit part (read-only). */
  std::vector<NativeStoredModelPartReference> partReferences() const;
  /** Handle (publication reference + part key) that owns `objectName`.
   *  A v1 handle returns itself; a v2 handle selects the part whose publication
   *  prefix contains the object, failing closed when no part matches. */
  NativeStoredModelHandle objectHandle(const ndn::Name& objectName) const;
};

/** Atomic private-file export. The parent directory must already exist. */
void
nativeExportStoredModelHandle(const NativeStoredModelHandle& handle,
                              const std::filesystem::path& destination);

/** Dedicated file-protection key, addressed by the ID recorded in a sealed envelope. */
struct NativeFileProtectionKey
{
  std::string keyId;
  std::vector<std::uint8_t> key;
};

/** Check that a planned handle fits the private file format before committing any Data. */
void
nativePreflightSealedStoredModelHandle(const NativeStoredModelHandle& handle,
                                     const NativeFileProtectionKey& protection);

/** Resolve a recorded key ID to its key. An empty result means "unknown" and must be
 * rejected rather than falling back to a plaintext read. */
using NativeFileKeyResolver =
  std::function<std::optional<std::vector<std::uint8_t>>(const std::string& keyId)>;

/** Seal the handle so no key material is written in the clear. */
void
nativeExportSealedStoredModelHandle(const NativeStoredModelHandle& handle,
                                    const std::filesystem::path& destination,
                                    const NativeFileProtectionKey& protection);

/** Open a sealed handle with the key its envelope names. */
NativeStoredModelHandle
nativeLoadSealedStoredModelHandle(const std::filesystem::path& source,
                                  const NativeFileKeyResolver& resolve);

/** Read the active write key from the private file named by `NDNSF_FILE_KEYRING`. */
std::optional<NativeFileProtectionKey>
nativeFileProtectionKeyFromEnvironment();

/** Resolve any recorded key ID from the same ring, so a rotation can still open old material. */
NativeFileKeyResolver
nativeFileKeyResolverFromKeyRing();

/** Open a sealed handle by its recorded key ID. Legacy files require explicit import. */
NativeStoredModelHandle
nativeOpenStoredModelHandle(const std::filesystem::path& source,
                            const NativeFileKeyResolver& resolve);

/** Load a bounded, current-user-owned regular 0600 file without following a final symlink. */
NativeStoredModelHandle
nativeLoadStoredModelHandle(const std::filesystem::path& source);

/** Seal a legacy handle only when it matches the caller's verified publication identity. */
void
nativeImportLegacyStoredModelHandle(const std::filesystem::path& source,
  const std::filesystem::path& destination, const ndn::Name& expectedRoot,
  const std::string& expectedWireDigest, const NativeFileProtectionKey& protection);

/** Public root points to one segmented logical-object index, not all segment Names. */
struct NativeStoredModelRoot
{
  std::string modelDigest;
  ndn::Name indexName;
  std::string indexDigest;
  std::uint64_t indexBytes = 0;
  std::uint32_t segmentBytes = 6144;
  std::uint32_t segmentCount = 0;
};

/** Verify the pinned root wire. Producer signer authority is checked separately. */
NativeStoredModelRoot
nativeAdmitStoredModelRoot(const NativeStoredModelReference& reference, const ndn::Data& root);

/** One logical object, with segment Names inferred from its original prefix. */
struct NativeStoredModelObject
{
  ndn::Name name;
  std::string plaintextDigest;
  std::string ciphertextDigest;
  std::uint64_t plaintextBytes = 0;
  std::uint64_t ciphertextBytes = 0;
};

/** Encrypt one immutable logical object. Wire = 12-byte nonce || ciphertext || 16-byte tag.
 * Publication must allocate a new immutable object Name for changed content/protection.
 */
std::vector<std::uint8_t>
nativeSealStoredModelObject(const std::vector<std::uint8_t>& masterKey,
                            const ndn::Name& producer, const ndn::Name& objectName,
                            const std::vector<std::uint8_t>& plaintext,
                            NativeStoredModelObject& reference);

/** Object reference must come from the root-authenticated index, never an untrusted peer. */
std::vector<std::uint8_t>
nativeOpenStoredModelObject(const NativeStoredModelHandle& handle,
                            const NativeStoredModelObject& reference,
                            const std::vector<std::uint8_t>& wire);

/** Provider-side opening after authenticated assignment admission of this object's key.
 * No master capability is needed or accepted at this boundary.
 */
std::vector<std::uint8_t>
nativeOpenStoredModelObjectWithKey(const NativeStoredModelReference& publication,
                                  const NativeStoredModelObject& reference,
                                  const std::vector<std::uint8_t>& objectKey,
                                  const std::vector<std::uint8_t>& wire);

/** Derive only an assigned object's key for the existing protected Provider control channel.
 * Callers must enforce assignment membership before delivering this key.
 */
std::vector<std::uint8_t>
nativeStoredModelObjectKey(const std::vector<std::uint8_t>& masterKey,
                           const ndn::Name& producer, const ndn::Name& objectName);

} // namespace ndnsf::di

#endif // NDNSF_DI_STORED_MODEL_CAPABILITY_HPP
