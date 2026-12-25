#pragma once

#include "NDNSF-DistributedInference/cpp/ndnsf-di/training.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace ndnsf::di {

inline constexpr const char* NATIVE_TENSOR_RECIPIENT_V1 = "ndnsf.di.tensor-recipient-v1";

/** Signed capability to prepare compatible roles from an admitted Selection. */
inline constexpr const char* NATIVE_SELECTION_ROLE_PREPARATION_V1 =
  "selection-role-preparation-v1";

inline bool
nativeProviderAcceptsRole(const std::vector<std::string>& acceptedRoles,
                          const std::vector<std::string>& capabilities,
                          const std::string& role)
{
  if (role.empty())
    return false;
  if (!acceptedRoles.empty())
    return std::find(acceptedRoles.begin(), acceptedRoles.end(), role) != acceptedRoles.end();
  return std::find(capabilities.begin(), capabilities.end(),
                   NATIVE_SELECTION_ROLE_PREPARATION_V1) != capabilities.end();
}

/** Signed Provider capability for exact resident GGUF device-memory credit. */
inline constexpr const char* NATIVE_GGUF_RESIDENT_DEVICE_MEMORY_V1 =
  "gguf-resident-device-memory-v1";

/** Signed Provider capability for exact idle warm-headroom accounting. */
inline constexpr const char* NATIVE_GGUF_RESIDENT_WARM_DEVICE_MEMORY_V1 =
  "gguf-resident-warm-device-memory-v1";

struct NativeDeviceResourceObservationV3
{
  std::string device;
  std::uint64_t totalMemoryMb = 0;
  std::uint64_t freeMemoryMb = 0;
  std::uint64_t activeRequests = 0;
  std::uint64_t resourceSequence = 1;
  std::uint64_t capturedAtMs = 1;
  std::string topologyDigest;
};

struct NativeResidencyObservationV3
{
  std::string artifactDigest;
  std::string role;
  std::uint64_t rank = 0;
  std::string tier;
  std::vector<std::string> deviceSet;
  std::string bootEpoch;
  std::string processEpoch;
  std::string topologyDigest;
  std::uint64_t capturedAtMs = 1;
  std::uint64_t expiresAtMs = 2;
  std::string proofDigest;
  std::string residencyClass = "CANONICAL";
  std::string identityDigest;
  std::string assemblySpecDigest;
  std::string modelManifestDigest;
  std::string artifactProfileDigest;
  std::string graphDigest;
  std::string backend;
  std::string protectionEpoch;
  std::uint64_t runtimeGeneration = 0;
  std::string fencingToken;
  std::uint64_t missingVerifiedBytes = 0;
  double estimatedAssemblyMs = 0;
  double estimatedLoadMs = 0;
  /** Signed exact loaded resident device bytes; absent (zero) keeps legacy cost. */
  std::uint64_t residentDeviceMemoryMb = 0;
  /** Signed free headroom required for a new request on an idle exact loaded
   * Strata session; it is not a claimed device allocation. Zero is absent and
   * never appears together with residentDeviceMemoryMb. */
  std::uint64_t residentWarmDeviceMemoryMb = 0;
  /** Lower bound on the idle Strata child's private anonymous RSS. Zero is absent. */
  std::uint64_t residentHostPrivateBytes = 0;
};

/** Data-only decoded observation: no authentication, admission or lease authority.
 * Both Core ACK provenance and the policy-bound offer signature must be verified
 * before these values may be passed to planning. hasModel is never exact reuse.
 */
struct NativeObservedProviderOfferV3
{
  std::string requestId;
  std::uint64_t attempt = 0;
  std::string service;
  std::string provider;
  std::string modelDigest;
  std::string graphDigest;
  bool status = false;
  std::string executionDisposition;
  bool preparationAccepted = false;
  std::vector<std::string> devices;
  std::string topologyBackend;
  std::string declaredTopologyDigest;
  std::string topologyDigest;
  std::vector<NativeDeviceResourceObservationV3> resources;
  std::vector<NativeResidencyObservationV3> residency;
  std::vector<std::string> acceptedRoles;
  std::vector<std::string> backends;
  std::uint64_t queueDepth = 0;
  double estimatedWaitMs = 0;
  double rttMs = 0;
  double bandwidthMbps = 0;
  std::string bootEpoch;
  std::uint64_t capturedAtMs = 1;
  std::uint64_t expiresAtMs = 2;
  std::string signerKeyId;
  std::string signature;
  bool canProvision = false;
  bool hasModel = false;
  // Execution capabilities this Provider actually implements, such as
  // step-plan-v1 and sum-v1. Empty means only the legacy whole-role path is
  // supported. A plan that needs a sealed step template must not be admitted
  // to a Provider that did not declare the matching capability.
  std::vector<std::string> capabilities;
  std::string offerDigest;
  /** Canonical hex wire of the encryption certificate nominated by the signed offer. */
  std::string tensorRecipientV1;
  std::uint64_t tensorRetentionBytes = 0;
  std::uint32_t onnxCpuThreads = 1;
  /** Authenticated training permission block; retained in the signed digest. */
  std::optional<NativeTrainingOfferBlockV1> training;
};

NativeObservedProviderOfferV3 decodeNativeProviderOfferV3(const std::string& wire);

} // namespace ndnsf::di
