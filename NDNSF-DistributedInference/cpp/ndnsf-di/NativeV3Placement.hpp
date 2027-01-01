#pragma once
#include "placement-advice.hpp"
#include <stdexcept>
#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeOfferAdmission.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"

namespace ndnsf::di {
struct NativeRolePlacementProposalV3;
struct NativeJointSplitPlacementRequest;

/** Tail rate from a verified stored-object read. The local cold calibration
 * excludes remote acquisition. Charge the first segment only once. */
struct NativeRepoReadRate
{
  double firstMs;
  double tailMbps;
  std::uint64_t firstBytes;

  double estimateMs(std::uint64_t missingBytes) const;
};

/** Return comparable rates only when every reported cold receiver has one. */
std::map<std::string, NativeRepoReadRate>
nativeRepoReadRates(const NativeOfferBindingContext& context, std::uint64_t nowMs);

/** Maximum age accepted for one-shot requester ACK_RTT/telemetry samples
 * during an invocation's ACK and probe collection window. Bounded to stay
 * within the 30 s provider observation budget while tolerating high-RTT WANs. */
inline constexpr std::uint64_t MAX_REQUESTER_SAMPLE_AGE_MS = 15000;

/** Consume exactly the observations accepted by final V4 scoring. */
NativePlacementProbeIntentV1
bindJointPlacementLinks(NativeJointSplitPlacementRequest& request,
                        const NativeOfferBindingContext& context, std::uint64_t nowMs,
                        bool collectUnpriced = false,
                        const std::vector<NativePlacementProbeEdgeV1>& preferred = {});

/** Audit the chosen Data directions separately from the frozen decision inputs. */
NativePlacementProbeIntentV1
sampledDependencyProbes(const NativeExecutionPlan& plan, const NativeProviderAssignment& assignment,
                        const NativeOfferBindingContext& context, std::uint64_t nowMs,
                        bool roundAvailable, NativeJson& paths);

/** One source, CPU profile and input/context bucket, indexed by stage degree.
 *
 * Two schemas are accepted by parse():
 * - `ndnsf-di-cpu-calibration-v1` (legacy): exactly 12 top-level keys, one
 *   thread, rows keyed by degree only with six keys
 *   (degree, samples, cold_ms, warm_ms, prefill_ms_per_layer,
 *   decode_ms_per_layer). `cold_ms` was measured from cold material assembly
 *   through runner readiness; `warm_ms` is one reused session. Because v1 has
 *   no assembled-only observation, an `ASSEMBLED` residency keeps `coldMs` as
 *   its preparation estimate (conservative; existing v1 expectations rely on
 *   it). The legacy `byDegree` map and all v1 behavior are unchanged.
 * - `ndnsf-di-cpu-calibration-v2` (Spec 295): three residency states
 *   (`cold_ms`, `assembled_ms`, `warm_ms`), multi-thread buckets keyed by
 *   (degree, threads), optional `embedding_ms`/`head_ms` fixed terms and an
 *   optional per-step tensor-parallel `tp_sync_ms` barrier coefficient.
 *   Exact top-level keys: schema, unit, source_digest, precision,
 *   quantization, backend, cpu, max_input_tokens, max_context_tokens,
 *   result_ms, total_layers, rows. Every row carries the eight required keys
 *   (degree, threads, samples, cold_ms, assembled_ms, warm_ms,
 *   prefill_ms_per_layer, decode_ms_per_layer) plus optional fixed terms and at most 64
 *   pipeline_cold_ms samples for degree 1. Unknown, duplicate, missing or out-of-range fields are rejected.
 */
struct NativePlacementCalibration
{
  struct Compute
  {
    double prefillMsPerLayer = 0;
    double decodeMsPerLayer = 0;
    std::uint64_t observedAtMs = 0;
    std::uint64_t expiresAtMs = 0;
    double prefillMultiplier = 1;
    double decodeMultiplier = 1;
    bool fromBenchmark = false;
  };

  struct Timing
  {
    double coldMs;
    double warmMs;
    double prefillMsPerLayer;
    double decodeMsPerLayer;
    /** Three-state v2 extension. v1 rows alias assembledMs to coldMs because
     * v1 had no assembled-only observation. */
    double assembledMs = 0.0;
    /** Threads this bucket was calibrated with; v1 rows are always 1. */
    std::uint64_t threads = 1;
    /** Fixed boundary-operator terms: embedding runs once per prefill, head
     * runs once per prefill and once per decode token, tpSyncMs is a barrier
     * cost per tensor-parallel forward step. Zero for v1. */
    double embeddingMs = 0.0;
    double headMs = 0.0;
    double tpSyncMs = 0.0;
    /** Optional v2 pipeline_cold_ms rows [layer begin, layer end, milliseconds]. */
    std::map<std::pair<std::uint64_t, std::uint64_t>, double> pipelineColdMs;
    /** Local observations indexed by exact ACK name and generation shape. */
    std::map<std::tuple<std::string, std::uint64_t, std::uint64_t>, Compute> providerCompute;

    /** Validated, backend- and degree-specific reference. Absent means shadow only. */
    std::string benchmarkSuite;
    double referenceScoreMs = 0;
    double prefillExponent = 0;
    double decodeExponent = 0;

    Compute
    computeFor(const std::string& provider, std::uint64_t providerThreads,
               std::uint64_t inputTokens, std::uint64_t generatedTokens,
               std::uint64_t atMs, const NativeJson* offer = nullptr,
               const std::string& device = {}) const;
  };

  std::string schema;
  std::string sourceDigest;
  std::string precision;
  std::string quantization;
  std::string backend;
  std::string cpu;
  std::uint64_t maxInputTokens = 0;
  std::uint64_t maxContextTokens = 0;
  double resultMs = 0;
  /** v2 total decoder layer count used to place embedding/head fixed terms.
   * Zero for v1 (no fixed terms). */
  std::uint64_t totalLayers = 0;
  /** Degree-only index kept for v1 and for v2 rows calibrated at one thread. */
  std::map<std::uint64_t, Timing> byDegree;
  /** v2 (degree, threads) buckets; v1 rows populate only (degree, 1). */
  std::map<std::pair<std::uint64_t, std::uint64_t>, Timing> byDegreeAndThreads;
  /** v13 multi-backend buckets keyed by concrete backend ("onnxruntime-cpu" /
   * "onnxruntime-cuda") then (degree, threads). Legacy v1/v2 populate their
   * single backend key automatically. */
  std::map<std::string, std::map<std::pair<std::uint64_t, std::uint64_t>, Timing>>
    byBackendDegreeAndThreads;

  /** Resolve a timing bucket: exact (degree, threads), then the one-thread
   * bucket of that degree, then the legacy degree-only bucket. Null when no
   * accepted bucket covers the pair. */
  const Timing* timingFor(std::uint64_t degree, std::uint64_t threads) const;

  /** Resolve a timing bucket within one concrete backend (no cross-backend
   * fallback). Falls back to (degree, 1) inside the same backend only. */
  const Timing*
  timingFor(std::string_view concreteBackend, std::uint64_t degree, std::uint64_t threads) const;

  /** True when this calibration carries timing rows for `concreteBackend` (or
   * any backend when queried with the portable "onnxruntime" tag). */
  bool supportsBackend(std::string_view concreteBackend) const;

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
  /** Expected user turns served by one plan for request-cost-v2 amortization.
   * providerPrepareMs is divided by this value; providerWaitMs is never
   * amortized. Ignored by the legacy modes. Defaults to one turn. */
  std::uint64_t expectedTurns = 1;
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
