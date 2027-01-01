#pragma once

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderResidencyV4.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderReadiness.hpp"
#include "ndn-service-framework/NetworkTelemetry.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ndnsf::di {

class ProviderArtifactCache;
class NativeProviderRunnerReuseCache;
class OnnxRuntimeSessionCache;
class NativeProtectedPlaintextCache;
class NativePersistentRecipeResidencyIndex;

inline constexpr char NATIVE_REPO_PROBE_V1[] = "DI_REPO_PROBE_V1";
inline constexpr char NATIVE_COMPUTE_BENCHMARK_V1[] = "DI_COMPUTE_BENCHMARK_V1";
inline constexpr char NATIVE_PROVIDER_OFFER_V4_FIELD[] =
  "ndnsf.di.placement.v4";
/** Optional transport declaration covered by the enclosing Core ACK signature. */
inline constexpr char NATIVE_PROVIDER_TENSOR_TRANSPORT_V1_FIELD[] =
  "ndnsf.di.tensor-transport.v1";
inline constexpr char NATIVE_PROVIDER_SEGMENT_MANIFEST_V1_FIELD[] =
  "ndnsf.di.segment-manifest.v1";
inline constexpr char NATIVE_PROVIDER_SEGMENT_MANIFEST_V1_VALUE[] =
  "manifest-wire-v1";
inline constexpr char NATIVE_GENERATION_SEGMENT_MANIFEST_REQUEST[] = "optional-generation";
inline constexpr char NATIVE_GENERATION_SEGMENT_MANIFEST_CAPABILITY[] = "manifest-generation-v1";

/** Shared packet-train metadata for ACK and targeted response producers. */
NativeJson nativeProbeTrainRateMetadataV4(
  const ndn_service_framework::NetworkTelemetrySnapshot& sample);

struct NativeProviderOfferV4Config
{
  std::string provider;
  std::string service;
  std::string bootEpoch;
  std::string signerKeyId;
  std::function<std::string(const std::string&)> signDigest;
  /** Optional sink publishing the canonical offer bytes as a provider-owned
   * signed Data object. Returns the exact object name on success and an empty
   * string on failure; when absent the offer stays inline in the ACK. */
  std::function<std::string(const std::string&)> publishOfferObject;
  std::uint64_t telemetryMaxAgeMs = 30000;
  // Observation freshness only; does not limit the base ACK execution lifetime.
  std::uint64_t offerTtlMs = 30000;
  bool segmentManifestEnabled = true;
  /** Optional conservative wait bound per queued item, in milliseconds. */
  double queueWaitBoundMsPerItem = 0.0;
  /** Immutable local timings. No measurement is performed during ACK processing. */
  std::vector<NativeJson> computeBenchmarks;
  /** Passive query for the configured Repo only. Never initiates network activity. */
  std::function<std::vector<NativeJson>(const std::string&, std::uint64_t, std::uint64_t)>
    repoProbeHistory;
};

struct NativeProviderOfferV4Decision
{
  std::string capabilityFieldValue;
  std::vector<std::string> fallbackCapabilityFieldValues;
  std::uint64_t pendingStateTtlMs = 0;
};

/** Combine exact owner queries. Missing, duplicate, or incomplete owners make
 * the whole request-scoped residency view UNKNOWN; a local owner's empty
 * answer is never treated as provider-wide KNOWN_EMPTY. */
NativeProviderResidencySnapshotV4 combineNativeProviderResidencyOwnersV4(
  const std::vector<NativeProviderResidencyOwnerResultV4>& owners);

/** Query the five production cache owners through their bounded exact-match APIs. */
NativeProviderResidencySnapshotV4 queryNativeProviderResidencyOwnersV4(
  const std::vector<NativeJson>& candidateArtifacts,
  const std::string& processEpoch,
  std::uint64_t capturedAtMs,
  std::uint64_t expiresAtMs,
  const ProviderArtifactCache* artifactCache,
  const NativeProviderRunnerReuseCache* runnerCache,
  const OnnxRuntimeSessionCache* sessionCache,
  const NativeProtectedPlaintextCache* protectedPlaintextCache,
  const NativePersistentRecipeResidencyIndex* persistentRecipeIndex,
  const std::string& offeredBackend = {},
  const std::vector<std::string>& offeredDevices = {});

using NativeProviderResidencyQueryV4 = std::function<NativeProviderResidencySnapshotV4(
  const std::vector<NativeJson>& candidateArtifacts,
  const std::string& processEpoch,
  std::uint64_t capturedAtMs,
  std::uint64_t expiresAtMs)>;

/** Add bounded local resource and DI residency facts to an existing ACK.
 * Ordinary ACK processing never starts Provider-to-Provider probes; selected
 * measurements use the separate targeted invocation path. */
ndn_service_framework::ServiceProvider::AsyncAckStrategyHandler
makeNativeProviderObservationAckHandlerV4(
  ndn_service_framework::ServiceProvider::AckStrategyHandler baseAckHandler,
  NativeProviderOfferV4Config config,
  std::function<NativeProviderTelemetrySnapshot()> telemetrySnapshot,
  NativeProviderResidencyQueryV4 residencyQuery = {});

/** Local-only historical telemetry lookup; no active probe or expiry refresh. */
using NativeProviderCachedLinkQueryV4 = std::function<std::vector<NativeJson>(
  const NativeJson& request, const NativeProviderTelemetrySnapshot& telemetry,
  std::uint64_t nowMs, std::uint64_t offerExpiresAtMs)>;

/** The original four-argument ABI remains available without cached links. */
ndn_service_framework::ServiceProvider::AsyncAckStrategyHandler
makeNativeProviderObservationAckHandlerV4(
  ndn_service_framework::ServiceProvider::AckStrategyHandler baseAckHandler,
  NativeProviderOfferV4Config config,
  std::function<NativeProviderTelemetrySnapshot()> telemetrySnapshot,
  NativeProviderResidencyQueryV4 residencyQuery,
  NativeProviderCachedLinkQueryV4 cachedLinks);

/** Actual producer payload chunk size; zero keeps the historical ACK behavior.
 * This declaration is a prefetch hint, never manifest or content authority. */
ndn_service_framework::ServiceProvider::AsyncAckStrategyHandler
makeNativeProviderObservationAckHandlerV4(
  ndn_service_framework::ServiceProvider::AckStrategyHandler baseAckHandler,
  NativeProviderOfferV4Config config,
  std::function<NativeProviderTelemetrySnapshot()> telemetrySnapshot,
  NativeProviderResidencyQueryV4 residencyQuery,
  NativeProviderCachedLinkQueryV4 cachedLinks,
  std::size_t tensorSegmentBytes);

/** Convert fresh Core-owned directed samples into canonical signed V4 link
 * rows bound to the Provider's measured resource topology digest.
 * Unsupported or incomplete sample kinds are omitted. */
std::vector<NativeJson> makeNativeProviderLinkObservationsV4(
  const std::vector<ndn_service_framework::NetworkTelemetrySnapshot>& observations,
  const std::string& localProvider,
  const std::string& bootEpoch,
  const std::string& topologyDigest,
  std::uint64_t nowMs,
  std::uint64_t expiresAtMs,
  ndn_service_framework::NetworkProbeTrain train = ndn_service_framework::NetworkProbeTrain::WARMED);

/**
 * Issue the request-scoped, separately signed V4 observation extension.
 * Incomplete request binding returns nullopt so the unchanged V3 offer can
 * continue to be used.
 */
/** Reference to an offer published as a separately signed Data object.
 * The enclosing ACK carries only this bounded reference; the referenced object
 * carries the canonical offer JSON bytes (same bytes as the inline field). */
inline constexpr char NATIVE_PROVIDER_OFFER_V4_REF_FIELD[] =
  "ndnsf.di.placement.v4-ref";
inline constexpr char NATIVE_PROVIDER_OFFER_V4_REF_SCHEMA[] =
  "ndnsf-di-provider-offer-v4-ref-v1";

struct NativeProviderOfferV4Reference
{
  std::string digest;
  std::string name;
  std::string bootEpoch;
  std::uint64_t expiresAtMs = 0;
};

/** Canonical bounded ACK reference for an out-of-line offer object. */
std::string makeNativeProviderOfferV4Reference(const std::string& offerWire,
                                               const std::string& name,
                                               const std::string& bootEpoch,
                                               std::uint64_t expiresAtMs);

/** Parse and locally validate an ACK offer reference; malformed input is
 * rejected without exposing partial values. */
std::optional<NativeProviderOfferV4Reference>
parseNativeProviderOfferV4Reference(const std::string& value);

/** Exact provider-owned object name for a published canonical offer. */
std::string makeNativeProviderOfferV4ObjectName(const std::string& provider,
                                                const std::string& offerWire);

std::optional<NativeProviderOfferV4Decision>
issueNativeProviderOfferV4(const std::vector<std::uint8_t>& requestPayload,
                           const NativeProviderOfferV4Config& config,
                           const NativeProviderTelemetrySnapshot& telemetry,
                           std::uint64_t nowMs,
                           const std::vector<NativeJson>& linkObservations = {},
                           const NativeProviderResidencySnapshotV4& residency = {},
                           bool benchmarkRequested = false,
                           const std::string& repoTarget = {});

} // namespace ndnsf::di
