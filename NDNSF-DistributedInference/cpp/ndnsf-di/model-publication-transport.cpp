#include "NDNSF-DistributedInference/cpp/ndnsf-di/model-publication-transport.hpp"

#include <cstdlib>
#include <stdexcept>
#include <string>

namespace ndnsf::di {
namespace {

constexpr char ENV_NAME[] = "NDNSF_MODEL_PUBLICATION_TRANSPORT";

} // namespace

NativeModelPublicationTransport
nativeRequestedModelPublicationTransport()
{
  const char* value = std::getenv(ENV_NAME);
  if (value == nullptr || *value == '\0')
    return NativeModelPublicationTransport::SegmentManifest;
  const std::string text(value);
  if (text == "segment-manifest")
    return NativeModelPublicationTransport::SegmentManifest;
  if (text == "legacy")
    return NativeModelPublicationTransport::Legacy;
  throw std::invalid_argument(std::string("invalid ") + ENV_NAME +
                              ": expected 'segment-manifest' or 'legacy'");
}

const char*
toString(NativeModelPublicationTransport transport) noexcept
{
  switch (transport) {
  case NativeModelPublicationTransport::SegmentManifest:
    return "segment-manifest";
  case NativeModelPublicationTransport::Legacy:
    return "legacy";
  }
  return "legacy";
}

const char*
toString(NativeManifestTransportReadiness readiness) noexcept
{
  switch (readiness) {
  case NativeManifestTransportReadiness::Ready:
    return "ready";
  case NativeManifestTransportReadiness::RequiresWriterManifestPreparation:
    return "requires-writer-manifest-preparation";
  case NativeManifestTransportReadiness::RequiresStoredModelNameMigration:
    return "requires-stored-model-name-migration";
  }
  return "requires-writer-manifest-preparation";
}

NativeModelPublicationTransportDecision
nativeResolveModelPublicationTransport(NativeManifestTransportReadiness readiness)
{
  NativeModelPublicationTransportDecision decision;
  decision.requested = nativeRequestedModelPublicationTransport();
  decision.readiness = readiness;
  const bool manifestReady = readiness == NativeManifestTransportReadiness::Ready;
  if (decision.requested == NativeModelPublicationTransport::SegmentManifest && manifestReady) {
    decision.effective = NativeModelPublicationTransport::SegmentManifest;
    decision.fallback = false;
  }
  else {
    // The legacy path is the explicit fallback (requested legacy, or the
    // manifest path is not available); the reason stays observable.
    decision.effective = NativeModelPublicationTransport::Legacy;
    decision.fallback = decision.requested != NativeModelPublicationTransport::Legacy;
  }
  return decision;
}

} // namespace ndnsf::di
