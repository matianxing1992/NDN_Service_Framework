#ifndef NDNSF_DI_STORED_MODEL_MANIFEST_HPP
#define NDNSF_DI_STORED_MODEL_MANIFEST_HPP

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

#include <ndn-cxx/name.hpp>

namespace ndnsf::di {

/** Schema of the multi-publication manifest carried by the meta part. */
inline constexpr char STORED_MODEL_MANIFEST_SCHEMA[] = "ndnsf-di-publication-manifest-v1";

/** A weight part may not exceed the effective material budget of one publication. */
inline constexpr std::uint64_t STORED_MODEL_PART_MATERIAL_LIMIT = 96'480'000'000ULL;
/** One publication carries at most this many indexed objects. */
inline constexpr std::uint64_t STORED_MODEL_PART_OBJECT_LIMIT = 4096;
/** One bundle segment may not exceed 64 MiB. */
inline constexpr std::uint64_t STORED_MODEL_PART_BUNDLE_LIMIT = 64ULL * 1024 * 1024;
/** The meta part is partId 0; weight parts are 1..N. */
inline constexpr std::uint32_t STORED_MODEL_META_PART_ID = 0;

/** Raised when a manifest or one of its parts violates the C11 contract. */
class StoredModelManifestError : public std::runtime_error
{
public:
  using std::runtime_error::runtime_error;
};

/** One published weight part of a multi-publication stored model. */
struct NativeStoredModelPart
{
  /** Canonical decimal identifier; weight parts are "1".."N". */
  std::string partId;
  /** Root and manifest Names of this publication, under the real producer prefix. */
  ndn::Name root;
  ndn::Name manifest;
  /** Pinned root-wire digest of this part. */
  std::string rootWireDigest;
  /** Digest of the catalog/material coverage this part carries. */
  std::string catalogDigest;
  std::uint64_t materialBytes = 0;
  std::uint64_t objectCount = 0;
  std::uint64_t bundleBytes = 0;
  /** Logical tensors, layers or roles this part covers. */
  std::vector<std::string> covers;
  // C11.1 part fields. Empty/zero values fall back to the legacy aliases above
  // where a single producer/bundle limit/coverage digest is enough.
  ndn::Name producer;
  std::uint64_t bundleObjectMaxBytes = 0;
  std::string coverageDigest;
  /** C11 area: roleIds == covers, plus optional rank/layer/object ranges. */
  std::vector<std::string> rankRanges;
  std::uint64_t layerBegin = 0;
  std::uint64_t layerEnd = 0;
  std::vector<std::string> objectIdRanges;
};

/** C11.1 manifest coverage over the weight material (meta part excluded). */
struct NativeStoredModelManifestCoverage
{
  std::uint64_t objectCount = 0;
  std::uint64_t materialBytes = 0;
  std::vector<std::string> roles;
  std::vector<std::string> rankCoverage;
  std::vector<std::string> missing;
};

/** Meta-part payload listing the weight parts of one logical stored model. */
struct NativeStoredModelManifest
{
  std::string modelDigest;
  std::string canonicalGraphDigest;
  std::string initializerDigest;
  /** Producer that owns every weight-part publication (C11.1). */
  ndn::Name producer;
  /** Frozen source revision of the exported text AR model (C11.1). */
  std::string sourceRevision;
  /** Computed/validated coverage of the weight parts. */
  NativeStoredModelManifestCoverage coverage;
  /** Legacy field, not part of the C11.1 wire; kept empty. */
  std::string modelKey;
  /** Weight parts only; the meta part is not listed. The meta publication's root
   *  wire digest is bound by the private handle, not by this payload (it cannot
   *  appear here without making the manifest self-referential). */
  std::vector<NativeStoredModelPart> parts;
};

/** Encode a validated manifest into canonical JSON bytes. Throws StoredModelManifestError. */
std::string
nativeEncodeStoredModelManifest(const NativeStoredModelManifest& manifest);

/** Decode and validate canonical manifest bytes.
 *  Rejects oversized input, unknown keys, non-canonical identifiers and duplicate covers.
 */
NativeStoredModelManifest
nativeDecodeStoredModelManifest(const std::string& wire,
                                std::size_t maxBytes = 4 * 1024 * 1024);

/** Digest of the canonical manifest bytes (sha256:...). */
std::string
nativeStoredModelManifestDigest(const NativeStoredModelManifest& manifest);

/** Validate all C11 manifest invariants. Throws StoredModelManifestError with a
 *  `DI_STORED_MANIFEST_*` reason code.
 */
void
nativeValidateStoredModelManifest(const NativeStoredModelManifest& manifest);

/** Weight part identifiers required by one assignment role; empty means the role is unknown. */
std::vector<std::string>
nativeStoredModelPartsForRole(const NativeStoredModelManifest& manifest, const std::string& role);

} // namespace ndnsf::di

#endif // NDNSF_DI_STORED_MODEL_MANIFEST_HPP
