#pragma once
#include "placement-advice.hpp"
#include <stdexcept>
#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeOfferAdmission.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"

namespace ndnsf::di {
struct NativeRolePlacementProposalV3;

/** One source, CPU profile and input/context bucket, indexed by stage degree. */
struct NativePlacementCalibration
{
  struct Timing
  {
    double coldMs;
    double warmMs;
    double prefillMsPerLayer;
    double decodeMsPerLayer;
  };

  std::string sourceDigest;
  std::string precision;
  std::string quantization;
  std::string backend;
  std::string cpu;
  std::uint64_t maxInputTokens = 0;
  std::uint64_t maxContextTokens = 0;
  double resultMs = 0;
  std::map<std::uint64_t, Timing> byDegree;

  static NativePlacementCalibration parse(const NativeJson& value);
};

/** Immutable, local linear predictor. The feature order is part of the schema. */
struct NativePlacementWeights
{
  struct Feature
  {
    double mean;
    double scale;
    double minimum;
    double maximum;
    double coefficient;
  };

  std::string mode;
  std::string digest;
  std::string calibrationDigest;
  std::vector<Feature> features;
  double intercept = 0;
  double minimumLogRatio = 0;
  double maximumLogRatio = 0;
  bool shadow = true;

  static NativePlacementWeights
  parse(const std::string& wire, const std::string& expectedDigest, const std::string& mode,
        const std::string& calibrationDigest, bool shadow);
};

std::optional<double>
predictPlacementValue(const NativePlacementWeights& weights, const std::vector<double>& input);

struct NativePlacementPrediction;

struct NativePlacementCostInput
{
  NativePlacementPrediction* prediction = nullptr;
  const NativePlacementCalibration* calibration = nullptr;
  const NativeExecutionPlan* plan = nullptr;
  std::string sourceDigest;
  std::string precision;
  std::string quantization;
  std::uint64_t inputTokens = 0;
  std::uint64_t generatedTokens = 0;
  std::string tokenName;
  std::string outputRole;
  std::vector<std::string> tokenConsumers;
  // Cardinality from the candidate, keyed by the exact producing port.
  std::map<std::pair<std::string, std::string>, std::uint64_t> elementsPerToken;
  // The bounded exact oracle observes complete assignments, without replacing
  // the strategy or authorizing an assignment.
  std::function<void(const std::map<std::string, std::string>&,
                     std::optional<double>)> visit;
};
/** Expected feasibility outcome, distinct from malformed or unauthenticated input. */
class NativeNoFeasiblePlacement : public std::runtime_error
{
public:
  using std::runtime_error::runtime_error;
};

/**
 * Deterministic operator-supplied role-to-Provider placement for controlled
 * two-node experiments.  The map keys are the exact V3 role keys: a single
 * rank uses `role`, while a ranked role uses `role#rank`.  The strategy still
 * runs the normal offer, backend, device, and memory feasibility checks; it
 * only replaces the generic spread/reuse ranking with the fixed assignment.
 * Layer ranges remain owned by the authenticated splitter/role contract.
 */
class NativeFixedProviderPlacement final : public CooperativePlacementStrategy
{
public:
  explicit NativeFixedProviderPlacement(
    std::map<std::string, std::string> providerByRole,
    NativeStrategyIdentity identity = {
      "native-fixed-provider-map", "1",
      "sha256:0000000000000000000000000000000000000000000000000000000000000000"});

  NativeStrategyIdentity identity() const override;

  NativeRolePlacementProposalV3 proposeRoles(
    const NativeOfferBindingContext&, const std::string&,
    const std::vector<NativeSelectionRoleV3>&,
    const std::vector<NativeAdmittedOfferV3>&, std::uint64_t,
    const ExtensionControl&) const override;

private:
  NativeRolePlacementProposalV3 proposeRolesImpl(
    const NativeOfferBindingContext&, const std::string&,
    const std::vector<NativeSelectionRoleV3>&,
    const std::vector<NativeAdmittedOfferV3>&, std::uint64_t,
    const ExtensionControl*) const;

  std::map<std::string, std::string> m_providerByRole;
  NativeStrategyIdentity m_identity;
};
/** Complete role/rank proposal from admitted observations. No lease authority. */
struct NativeRolePlacementProposalV3
{
  NativeOfferBindingContext context;
  std::string ackClosedDigest;
  NativeStrategyIdentity strategy;
  std::vector<NativeSelectionRoleV3> roles;
  std::map<std::string, std::string> providerByRole;
  std::map<std::string, std::string> offerDigestByProvider;
  /** Present for the V4 observation-aware policy; included in the sealed core digest. */
  std::optional<NativeJson> placementDecisionV4;
  /** Present only when the first pass needs a bounded targeted measurement round. */
  std::optional<NativePlacementProbeIntentV1> placementProbeIntent;
};

/** Optional model choice. The analytical proposal remains independently available. */
struct NativePlacementPrediction
{
  std::optional<NativeRolePlacementProposalV3> proposal;
  bool shadow = true;
};

struct NativeChirpBandwidthEstimateV4
{
  std::string status = "UNKNOWN";
  std::string reason = "INCOMPLETE_OR_INVALID_SIGNATURE";
  std::optional<double> lowerMbps;
  std::optional<double> upperMbps;
};

/** Conservative offered-rate interpretation of one complete four-Data chirp. */
NativeChirpBandwidthEstimateV4 estimateNativeChirpBandwidthV4(
  const std::array<double, 3>& interestSendGapsMs,
  const std::array<double, 3>& dataArrivalGapsMs,
  const std::array<std::uint64_t, 4>& dataWireBytes,
  bool complete, bool signatureValid);

/** V4 whole-assignment policy; V3 admission and wire contracts remain unchanged.
 * network-only excludes preparation and queue wait from the numeric objective,
 * while retaining their observations. Neither mode estimates inference time.
 */
class NativeObservationAwarePlacementV4 final : public CooperativePlacementStrategy
{
public:
  explicit NativeObservationAwarePlacementV4(
    std::size_t beamWidth = 32, std::size_t maxAssignmentStates = 4096,
    std::string scoreMode = "preparation-and-network");
  NativeObservationAwarePlacementV4(std::size_t beamWidth, std::size_t maxAssignmentStates,
    std::string scoreMode, std::shared_ptr<const NativePlacementWeights> weights,
    NativePlacementAdvisorMode advisor = NativePlacementAdvisorMode::Off);

  NativeStrategyIdentity identity() const override;
  NativeRolePlacementProposalV3 proposeRoles(
    const NativeOfferBindingContext&, const std::string&,
    const std::vector<NativeSelectionRoleV3>&,
    const std::vector<NativeAdmittedOfferV3>&, std::uint64_t) const;
  NativeRolePlacementProposalV3 proposeRoles(
    const NativeOfferBindingContext&, const std::string&,
    const std::vector<NativeSelectionRoleV3>&,
    const std::vector<NativeAdmittedOfferV3>&, std::uint64_t,
    const ExtensionControl&) const override;

private:
  NativeRolePlacementProposalV3 proposeRolesImpl(
    const NativeOfferBindingContext&, const std::string&,
    const std::vector<NativeSelectionRoleV3>&,
    const std::vector<NativeAdmittedOfferV3>&, std::uint64_t,
    const ExtensionControl*) const;

  std::size_t m_beamWidth;
  std::size_t m_maxAssignmentStates;
  std::string m_scoreMode;
  std::shared_ptr<const NativePlacementWeights> m_weights;
  NativePlacementAdvisorMode m_advisor;
};

/** Policy-neutral validation: feasible custom assignments need not equal the default ranking. */
void validateNativeRolePlacement(const NativeRolePlacementProposalV3& proposal,
  const std::vector<NativeSelectionRoleV3>& preparedRoles,
  const std::vector<NativeAdmittedOfferV3>& offers, std::uint64_t nowMs);
/** Reuse structural validation only for exact immutable role interfaces.
 * Current placement and admitted-offer checks still execute synchronously. */
void validateNativeRolePlacementWithFixedCore(const NativeRolePlacementProposalV3& proposal,
  const std::vector<NativeSelectionRoleV3>& preparedRoles, const NativeFixedPlacementCoreV1& fixed,
  const std::vector<NativeAdmittedOfferV3>& offers, std::uint64_t nowMs);
/** Caller has bound the cached certificates to this invocation's publication. */
void validateNativePublishedRolePlacement(const NativeRolePlacementProposalV3& proposal,
  const NativeFixedPlacementCoreV1& fixed, const std::vector<NativeAdmittedOfferV3>& offers, std::uint64_t nowMs);
} // namespace ndnsf::di
