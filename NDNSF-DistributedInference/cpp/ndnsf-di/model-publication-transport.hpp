#ifndef NDNSF_DI_MODEL_PUBLICATION_TRANSPORT_HPP
#define NDNSF_DI_MODEL_PUBLICATION_TRANSPORT_HPP

#include <string>

namespace ndnsf::di {

/** Transport used for model/publication packet sets.
 *
 * `SEGMENT_MANIFEST` is the default: a locally prepared, producer-signed
 * segment manifest is inserted with the compact manifest INSERT. `LEGACY`
 * publishes the original per-packet set and exists only as the fallback when
 * the manifest path is not available for the current writer/model naming.
 */
enum class NativeModelPublicationTransport
{
  SegmentManifest,
  Legacy,
};

/** Why the manifest transport cannot be used for a given publication yet. */
enum class NativeManifestTransportReadiness
{
  /** The writer can prepare a manifest and the packet names follow the scheme. */
  Ready,
  /** The writer has no public manifest-preparation entry point yet. */
  RequiresWriterManifestPreparation,
  /** The stored-model packet names do not follow the MANIFEST/DATA scheme. */
  RequiresStoredModelNameMigration,
};

/** Requested transport from the environment; `SEGMENT_MANIFEST` when unset.
 *  Only the exact value `legacy` selects the fallback; any other value is an
 *  explicit configuration error rather than a silent downgrade.
 */
NativeModelPublicationTransport
nativeRequestedModelPublicationTransport();

const char*
toString(NativeModelPublicationTransport transport) noexcept;

const char*
toString(NativeManifestTransportReadiness readiness) noexcept;

/** Effective decision for the current writer/publication kind. */
struct NativeModelPublicationTransportDecision
{
  NativeModelPublicationTransport requested = NativeModelPublicationTransport::SegmentManifest;
  NativeModelPublicationTransport effective = NativeModelPublicationTransport::Legacy;
  NativeManifestTransportReadiness readiness =
    NativeManifestTransportReadiness::RequiresWriterManifestPreparation;
  /** True when the effective transport is the legacy fallback rather than a request. */
  bool fallback = true;
};

/** Resolve the transport for one publication. The manifest path is preferred by
 *  default; the legacy path is only selected when the requested transport is
 *  legacy or when the current writer/model naming cannot prepare a manifest,
 *  and the reason is reported instead of being hidden.
 */
NativeModelPublicationTransportDecision
nativeResolveModelPublicationTransport(NativeManifestTransportReadiness readiness);

} // namespace ndnsf::di

#endif // NDNSF_DI_MODEL_PUBLICATION_TRANSPORT_HPP
