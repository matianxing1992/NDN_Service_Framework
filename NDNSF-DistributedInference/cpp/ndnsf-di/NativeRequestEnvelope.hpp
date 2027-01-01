#pragma once
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeInferenceClient.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-automatic-shape-seed.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training.hpp"

namespace ndnsf::di {

struct NativePreparedPlanningCache;
struct NativeStoredModelAcquisition;

struct NativeCandidateArtifactInventoryV4
{
  std::vector<NativeJson> identities;
  std::string digest;
};

/** Build the exact placement-independent artifact inventory from the same
 * prepared candidate prefix considered by the planner. `nullopt` means the
 * inventory is unavailable or exceeds the V4 bound and the request must use
 * the V3 profile. */
std::optional<NativeCandidateArtifactInventoryV4>
buildNativeCandidateArtifactInventoryV4(
  const NativePreparedPlanningCache& planningCache, std::size_t maxCandidates,
  const std::string& residencyManifestDigest = {},
  const NativeStoredModelAcquisition* acquisition = nullptr);

struct NativePlacementProbePairV4
{
  std::string sourceProvider;
  std::string destinationProvider;

  bool operator<(const NativePlacementProbePairV4& other) const
  {
    return sourceProvider < other.sourceProvider ||
      (sourceProvider == other.sourceProvider &&
       destinationProvider < other.destinationProvider);
  }
};

struct NativePlacementProbeAllowlistV4
{
  // For RTT, sourceProvider is the observer and destinationProvider is the
  // target. Goodput uses the same pair shape for payload source and receiver.
  std::vector<NativePlacementProbePairV4> rttPairs;
  std::vector<NativePlacementProbePairV4> goodputEdges;
};

/** Derive the deterministic bounded Provider pair scope from the prepared
 * prefix. Prioritize known dependencies within the roster, then fill the
 * remaining budget in canonical order. Omitted pairs remain unknown. */
std::optional<NativePlacementProbeAllowlistV4>
buildNativePlacementProbeAllowlistV4(
  const NativePreparedPlanningCache& planningCache,
  std::size_t maxCandidates,
  const std::vector<std::string>& candidateProviders,
  bool adaptive = false,
  const std::vector<NativePlacementProbeEdgeV1>& preferred = {});

struct NativeGenerationRecovery
{
  std::string generationId;
  std::string originalRequestId;
  std::string recoveryRequestId;
  std::string originalInputManifestDigest;
  std::string priorPlanDigest;
  std::string failedProvider;
  std::vector<std::int64_t> committedTokenIds;
};

struct NativeEncodedRequest
{
  std::vector<std::uint8_t> wire;
  std::string modelIntentDigest;
  std::string logicalInputDigest;
  std::string inputManifestDigest;
  std::string invocationId;
  std::string requestContractDigest;
  std::string requesterIdentity;
  std::vector<NativeJson> candidateArtifacts;
  std::vector<std::string> candidateProviders;
  std::string candidateSetDigest;
  std::string candidateArtifactSetDigest;
  std::vector<NativeJson> allowedRttPairs;
  std::vector<NativeJson> allowedGoodputEdges;
  std::string probeScopeDigest;
  std::optional<NativeGenerationRecovery> recovery;
  std::optional<NativeAutomaticShapeSeed> automaticShapeSeed;
  std::optional<std::vector<std::uint8_t>> discoveryPayload;
  std::optional<NativeTrainingRequestBinding> training;
  std::optional<NativeTrainingDiscoveryV1> trainingDiscovery;
  /** Local record of the capability actually sent with this attempt. */
  bool computeBenchmarkRequested = false;
  /** Encoded training program material of a training request. It is protected
   *  request input: it is never projected into a discovery summary or an ACK. */
  std::optional<std::string> trainingProgramMaterial;
};

/** Classify native requests before any legacy fallback. Invalid or unsupported
 * native JSON throws; a non-native payload returns nullopt. */
std::optional<NativeJson>
parseNativeRequestEnvelope(const std::string& wire);

/** Read a complete envelope or a bounded, input-free ACK discovery summary. */
std::optional<NativeJson>
parseNativeRequestOffer(const std::string& wire);

/** Recompute the public offer fields from the admitted private request. */
bool
matchesNativeRequestDiscovery(const std::string& wire, const std::string& discovery);

/** Return the encoded training program material of a parsed complete envelope,
 *  or nothing when the request carries none. The value is already validated
 *  against the request's own training binding by the parser. */
std::optional<std::string>
nativeRequestTrainingProgramMaterial(const NativeJson& envelope);

/** Validate the version boundary and read the portable automatic shape seed. */
std::optional<NativeAutomaticShapeSeed>
nativeRequestAutomaticShapeSeed(const NativeJson& envelope);

/** Recheck the automatic wire and its derived DTO before planner side effects. */
void
validateNativeAutomaticRequestBinding(
  const NativeEncodedRequest& request, const NativeModelDescriptor& model,
  const NativeRequestContract& contract,
  const std::string& requestId, std::uint64_t attempt,
  const std::optional<NativeGenerationExecutionContractV1>& generation);

void
validateNativeAutomaticSelectionRequestBinding(
  const std::string& requestWire, const NativeSelectionProjectionV3& projection);

/** Check the immutable wire header before fixed-role cache/source lookup. */
void
validateNativeAutomaticSelectionRequestBinding(
  const std::string& requestWire, const NativeJson& selectionHeader);

/** Return whether a request contract uses a generation mode understood by the
 * native requester/provider wire contract.  All public construction paths use
 * this predicate so direct C++ callers cannot bypass the JSON configuration
 * gate. */
bool
isSupportedNativeGenerationMode(const std::string& mode) noexcept;

/** Check a complete non-streamed answer against the admitted request. */
bool
matchesNativeGenerationResult(const NativeJson& value, const std::string& requestId,
                              const NativeGenerationExecutionContractV1& generation);

/** Derive the generation values from the same application options bytes bound
 * into the request envelope. Placement adds stride and authenticated recovery
 * prefixes later; it cannot substitute different sampling or tokenizer data. */
NativeGenerationExecutionContractV1 nativeGenerationFromOptions(
  const std::vector<std::uint8_t>& options, const std::string& generationId);

/** Prepared state ports reject application overrides and are bound during placement. */
NativeGenerationExecutionContractV1 nativeGenerationFromOptions(
  const std::vector<std::uint8_t>& options, const std::string& generationId,
  bool preparedStatePorts);

/** Exact DIRequestEnvelopeV2 compatibility wire, shared by native requester
 * and offline SDK parity tests. Payload is already encoded by its adapter. */
NativeEncodedRequest encodeNativeRequestEnvelope(
  const NativeModelDescriptor& model, const NativeApplicationInput& input,
  const NativeRequestContract& contract, const std::string& requestId,
  std::uint64_t attempt, std::uint64_t deadlineMs,
  const std::optional<NativeGenerationRecovery>& recovery = std::nullopt,
  const std::vector<std::string>& candidateProviders = {},
  const std::optional<NativeCandidateArtifactInventoryV4>& candidateArtifactInventory = std::nullopt,
  const std::optional<NativePlacementProbeAllowlistV4>& probeAllowlist = std::nullopt,
  std::string requesterIdentity = {},
  const std::optional<NativeAutomaticShapeSeed>& automaticShapeSeed = std::nullopt,
  const std::optional<NativeTrainingRequestBinding>& training = std::nullopt,
  const std::optional<std::string>& trainingProgramMaterial = std::nullopt);

namespace detail {
/** Runtime encoder variant carrying an optional authenticated training binding. */
NativeEncodedRequest encodeNativeRequestEnvelopeForRuntime(
  const NativeModelDescriptor& model, const NativeApplicationInput& input,
  const NativeRequestContract& contract, const std::string& requestId,
  std::uint64_t attempt, std::uint64_t deadlineMs,
  const std::optional<NativeGenerationRecovery>& recovery,
  const std::vector<std::string>& candidateProviders,
  const std::optional<NativeCandidateArtifactInventoryV4>& candidateArtifactInventory,
  const std::optional<NativePlacementProbeAllowlistV4>& probeAllowlist,
  std::string requesterIdentity, const std::string& optionsTransport,
  const std::shared_ptr<NativeWorkStatistics>& statistics,
  const std::optional<NativeAutomaticShapeSeed>& automaticShapeSeed,
  const std::optional<NativeTrainingRequestBinding>& training,
  const std::optional<std::string>& trainingProgramMaterial = std::nullopt);
} // namespace detail

} // namespace ndnsf::di
