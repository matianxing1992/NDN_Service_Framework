#pragma once
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanSealer.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeOfferAdmission.hpp"

namespace ndnsf::di {

class NativeWorkStatistics;

struct NativeDependencyProjectionBinding
{
  std::string groupId, groupEpoch;
  std::map<std::string, std::string> producerNamespaces;
  std::uint64_t operationIndex = 0;
  bool directionalMembers = false;
};

struct NativeTensorPrefetchEstimate
{
  std::uint64_t bundleBytes = 0;
  std::vector<std::string> tensorNames;
};

/** Values frozen by the request and Core group owners, not a new authority. */
struct NativeProjectionContext
{
  std::uint64_t nowMs = 0, noProgressMs = 0;
  std::size_t maxSegments = 0;
  // Required iff the candidate declares an application input role.
  std::string logicalInputDigest, inputLayoutDigest;
  // Exact index in the sealed dependency vector; feedback edges are omitted.
  std::map<std::size_t, NativeDependencyProjectionBinding> dependencies;
  std::map<std::string, std::string> groupCapabilitiesByRole;
  // Current authenticated ACK declarations and exact input-bound estimates.
  std::map<std::string, std::uint64_t> tensorSegmentBytesByProvider;
  std::map<std::size_t, NativeTensorPrefetchEstimate> tensorPrefetchByDependency;
  bool inlineFirstSegment = false;
  std::shared_ptr<const NativeStaticProjectionLayout>* layoutOwner = nullptr;
  bool compactGenerationEndpoints = false;
  std::shared_ptr<NativeWorkStatistics> workStatistics;
  std::string publicRequestId;
  std::string segmentManifestDependencyId;
  bool requireTensorSegmentManifests = false;
  // Both fields originate from the same authenticated ACK for this request.
  std::map<std::string, std::uint64_t> manifestSegmentBytesByProvider;
  // Resolved from the current authenticated token input, excluding any retained prefix.
  std::size_t prefillTokenCount = 0;
};

class NativePlanProjectionBuilder final
{
public:
  static std::map<std::string, NativeRoleProjectionInputs> build(
    const NativeSealedPlan& sealed, const NativeSplitCandidate& candidate,
    const std::vector<NativeAdmittedOfferV3>& offers, const NativeProjectionContext& context);
  static std::map<std::string, NativeRoleProjectionInputs> build(
    const NativeOwnedSealedPlan& sealed, const NativeSplitCandidate& candidate,
    const std::vector<NativeAdmittedOfferV3>& offers, const NativeProjectionContext& context);
  /** Refresh all endpoint, readiness and dataflow bindings after authorized remapping. */
  static void certify(std::map<std::string, NativeRoleProjectionInputs>& projections,
                      const NativeSealedPlan& sealed,
                      const std::shared_ptr<NativeWorkStatistics>& statistics = {});
  static void certifyEndpoint(NativeTensorEndpointV3& endpoint);
  static NativeTensorEndpointV3
  deriveGenerationEndpoint(const NativeTensorEndpointV3& base,
                           const NativeGenerationEndpointRangeV1& range,
                           std::uint64_t sequence);
  /** Number of bounded slices for one signed prefill length; zero when the
   * length is absent or outside the qualified derivation bound. */
  static std::uint32_t prefillChunkCount(std::uint32_t tokenCount);
  /** Admitted token count of one ordered slice, or zero when out of bounds. */
  static std::uint32_t prefillChunkTokenCount(std::uint32_t tokenCount,
                                              std::uint32_t ordinal);
  /** Derive and certify one exact ordered slice from the signed base endpoint.
   * Ordinal zero returns the base unchanged, so the initial endpoint and its
   * lineage remain the ordinary path. */
  static NativeTensorEndpointV3
  derivePrefillChunkEndpoint(const NativeTensorEndpointV3& base, std::uint32_t ordinal);

private:
  friend class NativeGroupProjectionBuilder;
  // The caller has validated this same sealed plan for this construction.
  static std::map<std::string, NativeRoleProjectionInputs> buildFromValidatedSealed(
    const NativeSealedPlan& sealed, const NativeSplitCandidate& candidate,
    const std::vector<NativeAdmittedOfferV3>& offers, const NativeProjectionContext& context);
};

} // namespace ndnsf::di
