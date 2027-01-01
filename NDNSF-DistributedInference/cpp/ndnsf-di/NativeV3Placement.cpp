#include "NativeJointSplitPlacementCoordinator.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/placement-host-memory.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/placement-probe-budget.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ExecutionLeaseService.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeV3Placement.hpp"

#include <iostream>
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-backend-variant.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanSealer.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestCatalog.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/model-object-keys.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-gguf-folder.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-plan.hpp"
#include "ndn-service-framework/NetworkProbeRate.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeSelectionJsonValues.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/RuntimeTiming.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <functional>
#include <limits>
#include <locale>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <tuple>
#include <unordered_map>

namespace ndnsf::di {

double
NativeRepoReadRate::estimateMs(std::uint64_t missingBytes) const
{
  if (missingBytes == 0)
    return 0;
  const auto tail = missingBytes - std::min(missingBytes, firstBytes);
  return firstMs + 8.0 * static_cast<double>(tail) / (1000.0 * tailMbps);
}

std::map<std::string, NativeRepoReadRate>
nativeRepoReadRates(const NativeOfferBindingContext& context, std::uint64_t nowMs)
{
  const auto& snapshot = context.placementObservationSnapshot;
  if (!context.storedAcquisition || !snapshot.contains("repo_path_observations") ||
      !snapshot.contains("provider_offers"))
    return {};
  const auto source = ndn::Name(context.storedAcquisition->repoProvider).toUri();
  std::map<std::string, NativeRepoReadRate> rates;
  for (const auto& offer : snapshot.at("provider_offers")) {
    const auto& values = offer.at("values");
    if (!values.contains("residency") || !values.at("residency").is_array())
      continue;
    const auto& entries = values.at("residency");
    const bool missing = std::any_of(entries.begin(), entries.end(), [] (const NativeJson& entry) {
      return entry.value("state", std::string{}) == "ABSENT_ACQUIRABLE" &&
             entry.value("acquirable", false) &&
             entry.contains("missing_verified_bytes") &&
             entry.at("missing_verified_bytes").is_number_unsigned() &&
             entry.at("missing_verified_bytes").get<std::uint64_t>() > 0;
    });
    if (!missing)
      continue;
    const auto peer = offer.at("provider").get<std::string>();
    for (const auto& wrapper : snapshot.at("repo_path_observations")) {
      const auto& row = wrapper.at("row");
      if (row.at("kind") != "DATA_FETCH" || wrapper.at("reported_by") != peer ||
          wrapper.at("source_kind") != "TARGETED_RESPONSE" || row.at("src_peer") != source ||
          row.at("dst_peer") != peer || row.at("dst_boot_epoch") != offer.at("boot_epoch") ||
          row.at("captured_at_ms").get<std::uint64_t>() > nowMs ||
          row.at("expires_at_ms").get<std::uint64_t>() <= nowMs)
        continue;
      const auto first = row.at("first_byte_ms").get<double>();
      const auto rate = row.at("goodput_mbps").get<double>();
      const auto bytes = row.at("encoded_bytes").get<std::uint64_t>();
      const auto tail = row.at("tail_bytes").get<std::uint64_t>();
      if (bytes > tail && tail > 0 && first > 0 && std::isfinite(first) &&
          rate > 0 && std::isfinite(rate))
        rates.emplace(peer, NativeRepoReadRate{first, rate, bytes - tail});
    }
    // Charging only the measured receivers would make an unknown path cheaper.
    // Incomplete groups retain the local-only baseline for all assignments.
    if (!rates.count(peer))
      return {};
  }
  return rates;
}

namespace {
using detail::RoleResidencyTier;

bool contains(const std::vector<std::string>& values, const std::string& value)
{
  return std::find(values.begin(), values.end(), value) != values.end();
}
bool sameAssemblyTensors(const std::vector<NativeAssemblyTensorContractV3>& left,
                         const std::vector<NativeAssemblyTensorContractV3>& right)
{
  return left.size() == right.size() && std::equal(left.begin(), left.end(), right.begin(),
    [](const auto& a, const auto& b) {
      return a.name == b.name && a.dtype == b.dtype && a.shape == b.shape;
    });
}

bool samePreparedAssemblyMetadata(const NativeSelectionRoleV3& prepared,
                                  const NativeSelectionRoleV3& proposed)
{
  // Match the assembly wire fields in NativeSelectionJson.cpp. Placement
  // intentionally substitutes backend/deviceSet; selectedRole is checked
  // separately, and materializedRole is not part of this wire identity.
  return prepared.role == proposed.role && prepared.rank == proposed.rank &&
    prepared.layerBegin == proposed.layerBegin && prepared.layerEnd == proposed.layerEnd &&
    prepared.requiredDeviceMemoryMb == proposed.requiredDeviceMemoryMb &&
    prepared.nicBytesPerSecond == proposed.nicBytesPerSecond &&
    prepared.artifactDigest == proposed.artifactDigest &&
    prepared.recipeDigest == proposed.recipeDigest && prepared.roleKind == proposed.roleKind &&
    prepared.tensorParallelDegree == proposed.tensorParallelDegree &&
    prepared.tensorParallelRank == proposed.tensorParallelRank &&
    prepared.tensorShardV1 == proposed.tensorShardV1 &&
    prepared.adapterId == proposed.adapterId && prepared.adapterVersion == proposed.adapterVersion &&
    prepared.modelManifestDigest == proposed.modelManifestDigest &&
    prepared.artifactProfileDigest == proposed.artifactProfileDigest &&
    prepared.graphDigest == proposed.graphDigest &&
    prepared.canonicalInitializerDigest == proposed.canonicalInitializerDigest &&
    prepared.ggufMaterialIndexDigest == proposed.ggufMaterialIndexDigest &&
    prepared.adapterDescriptorDigest == proposed.adapterDescriptorDigest &&
    prepared.assemblerDescriptorDigest == proposed.assemblerDescriptorDigest &&
    prepared.backendAbi == proposed.backendAbi &&
    prepared.customOpDomains == proposed.customOpDomains &&
    prepared.nodeIndices == proposed.nodeIndices &&
    sameAssemblyTensors(prepared.expectedInputs, proposed.expectedInputs) &&
    sameAssemblyTensors(prepared.expectedOutputs, proposed.expectedOutputs) &&
    prepared.precision == proposed.precision && prepared.quantization == proposed.quantization &&
    prepared.layout == proposed.layout && prepared.padding == proposed.padding &&
    prepared.protectionEpoch == proposed.protectionEpoch && prepared.mergeKind == proposed.mergeKind &&
    prepared.postprocessIdentity == proposed.postprocessIdentity &&
    prepared.postprocessOutputName == proposed.postprocessOutputName &&
    std::isfinite(prepared.postprocessConfidenceThreshold) &&
    std::isfinite(proposed.postprocessConfidenceThreshold) &&
    prepared.postprocessConfidenceThreshold == proposed.postprocessConfidenceThreshold &&
    std::signbit(prepared.postprocessConfidenceThreshold) ==
      std::signbit(proposed.postprocessConfidenceThreshold) &&
    prepared.postprocessSort == proposed.postprocessSort &&
    prepared.maxSourceBytes == proposed.maxSourceBytes &&
    prepared.maxAssembledBytes == proposed.maxAssembledBytes &&
    prepared.maxNodes == proposed.maxNodes;
}
bool cpuBackend(std::string value)
{
  const auto first = value.find_first_not_of(" \t\r\n");
  if (first == std::string::npos) return false;
  value = value.substr(first, value.find_last_not_of(" \t\r\n") - first + 1);
  std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) { return std::tolower(c); });
  return value == "cpu" || (value.size() >= 4 && value.substr(value.size() - 4) == "-cpu");
}
bool digest(const std::string& value)
{
  return value.size() == 71 && value.compare(0, 7, "sha256:") == 0 &&
    std::all_of(value.begin() + 7, value.end(), [](char c) {
      return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}
std::optional<std::uint64_t> jsonUnsigned(const NativeJson& value);
std::optional<double> jsonNonnegativeNumber(const NativeJson& value);

// The planner owns and authenticates the entire immutable ACK snapshot. Policy
// can exclude Providers, but the remaining rows must still bind to current boots.
const NativeJson*
boundProviderOffers(const NativeOfferBindingContext& context,
                    const std::vector<NativeAdmittedOfferV3>& offers, std::uint64_t nowMs)
{
  const auto& snapshot = context.placementObservationSnapshot;
  if (context.placementObservationSnapshotDigest.empty() ||
      !context.placementObservationFallbackReason.empty() ||
      !snapshot.is_object() || snapshot.value("expires_at_ms", std::uint64_t{0}) <= nowMs ||
      !snapshot.contains("provider_offers") || !snapshot.at("provider_offers").is_array() ||
      !snapshot.contains("provider_roster") || !snapshot.at("provider_roster").is_array())
    return nullptr;
  const auto& rows = snapshot.at("provider_offers");
  std::set<std::string> remaining;
  for (const auto& name : snapshot.at("provider_roster")) {
    if (!name.is_string() || !remaining.insert(name.get<std::string>()).second)
      return nullptr;
  }
  if (remaining.size() != rows.size())
    return nullptr;
  for (const auto& admitted : offers) {
    if (!remaining.count(admitted.observation().provider))
      return nullptr;
  }
  for (const auto& row : rows) {
    if (!row.is_object() || !row.contains("provider") || !row.at("provider").is_string() ||
        !row.contains("captured_at_ms") || !row.at("captured_at_ms").is_number_unsigned() ||
        !row.contains("expires_at_ms") || !row.at("expires_at_ms").is_number_unsigned())
      return nullptr;
    const auto provider = row.at("provider").get<std::string>();
    const auto admitted = std::find_if(offers.begin(), offers.end(), [&](const auto& candidate) {
      return candidate.observation().provider == provider;
    });
    const auto captured = row.at("captured_at_ms").get<std::uint64_t>();
    if (remaining.erase(provider) == 0 ||
        row.value("signer_identity", std::string{}) != provider ||
        row.value("signer_key_locator", std::string{}).empty() ||
        !digest(row.value("ack_wire_digest", std::string{})) ||
        !digest(row.value("offer_digest", std::string{})) ||
        row.value("boot_epoch", std::string{}).empty() ||
        (admitted != offers.end() && row.at("boot_epoch") != admitted->observation().bootEpoch) ||
        captured == 0 || captured > nowMs || row.at("expires_at_ms").get<std::uint64_t>() <= nowMs ||
        !row.contains("values") || !row.at("values").is_object())
      return nullptr;
  }
  return &rows;
}

struct ProviderResourceUsage
{
  std::uint64_t hostBytes = 0;
  std::uint64_t stagingBytes = 0;
  std::uint64_t cpuMillicores = 0;
  std::uint64_t nicBytesPerSecond = 0;

  bool
  fitsNic(const NativeSelectionRoleV3& role, const NativeJson* offer) const
  {
    if (role.nicBytesPerSecond == 0)
      return true;
    const NativeJson::json_pointer capPath("/values/resources/limits/nic_bytes_per_second");
    const NativeJson::json_pointer nicPath("/values/resources/network_interface");
    if (offer == nullptr || !offer->contains(capPath) || !offer->contains(nicPath))
      return false;
    const auto& nic = offer->at(nicPath);
    const auto limit = jsonUnsigned(offer->at(capPath));
    if (!limit || !nic.is_object() || !nic.contains("link_bytes_per_second"))
      return false;
    const auto speed = jsonUnsigned(nic.at("link_bytes_per_second"));
    const auto capacity = std::min(*limit, speed.value_or(*limit));
    return nicBytesPerSecond <= capacity && role.nicBytesPerSecond <= capacity - nicBytesPerSecond;
  }

  /** Host/staging charge of one role. A training role charges the sealed
   * training total through the function shared with the lease proof and the
   * Provider recheck; every other role keeps its baseline material charge. */
  static std::optional<std::pair<std::uint64_t, std::uint64_t>>
  roleCharge(const NativeSelectionRoleV3& role, std::string_view backend)
  {
    if (role.trainingBinding) {
      const auto charge = nativeTrainingRoleTotalCharge(role, backend);
      if (!charge)
        return std::nullopt;
      return std::make_pair(charge->hostBytes, charge->stagingBytes);
    }
    const auto charge = detail::roleHostMemoryCharge(role.maxSourceBytes,
                                                     role.maxAssembledBytes, backend,
                                                     role.requiredDeviceMemoryMb);
    if (!charge)
      return std::nullopt;
    return std::make_pair(charge->hostBytes, charge->stagingBytes);
  }

  bool
  fits(const NativeSelectionRoleV3& role, std::string_view backend, const NativeJson* offer,
       bool requireEvidence, std::uint64_t residentBytes, std::uint32_t threads,
       std::string* firstShortfall = nullptr) const
  {
    const auto charge = roleCharge(role, backend);
    if (!charge || !fitsNic(role, offer)) {
      if (role.trainingBinding) {
        std::cerr << "NDNSF_DI_TRAINING_ROLE_FIT_REJECTED role=" << role.role
                  << " backend=" << backend
                  << " charge=" << (charge ? "present" : "missing")
                  << " roleNicBytesPerSecond=" << role.nicBytesPerSecond
                  << " offerFacts=" << (offer == nullptr ? "none" : "present")
                  << " maxSourceBytes=" << role.maxSourceBytes
                  << " maxAssembledBytes=" << role.maxAssembledBytes
                  << " requiredDeviceMemoryMb=" << role.requiredDeviceMemoryMb
                  << std::endl;
      }
      return false;
    }
    const auto host = charge->first;

    // A legacy offer may omit a dimension. Even there, reject addition overflow.
    const auto fitsLimit = [&](const char* dimension, std::uint64_t used, std::uint64_t requested,
                               std::optional<std::uint64_t> capacity) {
      if (requested == 0)
        return true;
      if (!capacity && requireEvidence)
        return false;
      const auto limit = capacity.value_or(std::numeric_limits<std::uint64_t>::max());
      if (used <= limit && requested <= limit - used)
        return true;
      // Report one measured constraint only. A missing observation is not a zero budget.
      if (capacity && firstShortfall && firstShortfall->empty()) {
        *firstShortfall = " firstShortfall=" + std::string(dimension) +
          " provider=" + offer->at("provider").get<std::string>() +
          " capacity=" + std::to_string(limit) + " assigned=" + std::to_string(used) +
          " requested=" + std::to_string(requested);
      }
      return false;
    };
    const auto cpu = detail::roleCpuMillicores(backend, threads);
    if (requireEvidence && (!offer || host == 0 || cpu == 0))
      return false;
    return fitsLimit("host_bytes", hostBytes, host,
                     offer ? detail::advertisedHostMemoryBytes(*offer, residentBytes)
                           : std::nullopt) &&
           fitsLimit("staging_bytes", stagingBytes, charge->second,
                     offer ? detail::advertisedDiskBytes(*offer) : std::nullopt) &&
           fitsLimit("cpu_millicores", cpuMillicores, cpu,
                     offer ? detail::advertisedCpuMillicores(*offer) : std::nullopt);
  }

  void
  add(const NativeSelectionRoleV3& role, std::string_view backend, std::uint32_t threads)
  {
    if (role.trainingBinding) {
      const auto charge = roleCharge(role, backend);
      if (!charge)
        throw std::invalid_argument("training role requires a bounded host memory charge");
      if (hostBytes > std::numeric_limits<std::uint64_t>::max() - charge->first ||
          stagingBytes > std::numeric_limits<std::uint64_t>::max() - charge->second)
        throw std::overflow_error("V3 Provider training resource usage overflows uint64");
      hostBytes += charge->first;
      stagingBytes += charge->second;
    }
    else {
      const auto charge = detail::roleHostMemoryCharge(role.maxSourceBytes,
                                                       role.maxAssembledBytes, backend,
                                                       role.requiredDeviceMemoryMb);
      if (!charge)
        throw std::overflow_error("V3 Provider role host memory charge overflows uint64");
      hostBytes += charge->hostBytes;
      stagingBytes += charge->stagingBytes;
    }
    cpuMillicores += detail::roleCpuMillicores(backend, threads);
    nicBytesPerSecond += role.nicBytesPerSecond;
  }
};

ProviderResourceUsage
providerResourceUsage(const std::map<std::string, ProviderResourceUsage>& usage, const std::string& provider)
{
  const auto found = usage.find(provider);
  return found == usage.end() ? ProviderResourceUsage{} : found->second;
}

std::vector<std::string> residentDeviceSet(const std::string& device)
{
  return device == "cpu" ? std::vector<std::string>{}
                         : std::vector<std::string>{device};
}

bool residentBaseMatches(const NativeSelectionRoleV3& role,
                         const NativeObservedProviderOfferV3& offer,
                         const NativeResidencyObservationV3& p, std::uint64_t nowMs)
{
  return p.role == role.role && p.rank == role.rank && p.capturedAtMs <= nowMs &&
    p.expiresAtMs > nowMs &&
    (role.modelManifestDigest.empty() || p.modelManifestDigest == role.modelManifestDigest) &&
    (role.artifactProfileDigest.empty() || p.artifactProfileDigest == role.artifactProfileDigest) &&
    p.graphDigest == (role.graphDigest.empty() ? offer.graphDigest : role.graphDigest) &&
    p.protectionEpoch == role.protectionEpoch;
}

bool residentIdentityCommon(const NativeSelectionRoleV3& role,
                            const NativeResidencyObservationV3& p)
{
  return !p.identityDigest.empty() && !p.assemblySpecDigest.empty() &&
    !p.modelManifestDigest.empty() && !p.artifactProfileDigest.empty() && !p.graphDigest.empty() &&
    !p.backend.empty() && !p.protectionEpoch.empty() &&
    p.artifactDigest == role.artifactDigest && p.assemblySpecDigest == role.recipeDigest;
}

bool loadedRuntimeFieldsMatch(const NativeObservedProviderOfferV3& offer,
                              const NativeResidencyObservationV3& p,
                              const std::string& device, const std::string& backend)
{
  return (p.tier == "GPU" || p.tier == "RAM") && p.runtimeGeneration &&
    !p.fencingToken.empty() && !p.processEpoch.empty() && p.backend == backend &&
    p.deviceSet == residentDeviceSet(device) && p.bootEpoch == offer.bootEpoch &&
    p.topologyDigest == offer.topologyDigest;
}

using Reuse = std::tuple<int, std::uint64_t, double, double>;
Reuse reuseCost(const NativeSelectionRoleV3& role, const NativeObservedProviderOfferV3& offer,
                const std::string& device, const std::string& backend, std::uint64_t nowMs,
                const ExtensionControl* control)
{
  const auto inf = std::numeric_limits<double>::infinity();
  Reuse best{3, std::numeric_limits<std::int64_t>::max(), inf, inf};
  for (const auto& p : offer.residency) {
    if (control) control->requireActive();
    if (!residentBaseMatches(role, offer, p, nowMs)) continue;
    if (p.residencyClass == "CANONICAL") {
      if (p.tier == "CANONICAL") best = std::min(best, Reuse{2, p.missingVerifiedBytes,
        p.estimatedAssemblyMs, p.estimatedLoadMs});
      continue;
    }
    if (!residentIdentityCommon(role, p)) continue;
    if (p.residencyClass == "ASSEMBLED_FRAGMENT") {
      if ((p.tier == "DISK" || p.tier == "RAM") && (p.backend == role.backend || p.backend == backend))
        best = std::min(best, Reuse{1, 0, 0.0, p.estimatedLoadMs});
      continue;
    }
    if (loadedRuntimeFieldsMatch(offer, p, device, backend))
      best = std::min(best, Reuse{0, 0, 0.0, 0.0});
  }
  return best;
}

std::uint64_t residentDeviceMemoryCreditMb(
  const NativeSelectionRoleV3& role, const NativeObservedProviderOfferV3& offer,
  const std::string& device, const std::string& backend, std::uint64_t nowMs)
{
  // Only a signed GGUF-folder CUDA offer that advertises the capability may
  // discount its own loaded residency, and only against the selected device.
  if (role.backend != GGUF_FOLDER_CUDA_BACKEND || backend != GGUF_FOLDER_CUDA_BACKEND ||
      device.rfind("cuda:", 0) != 0 ||
      !contains(offer.capabilities, NATIVE_GGUF_RESIDENT_DEVICE_MEMORY_V1))
    return 0;
  const auto resource = std::find_if(offer.resources.begin(), offer.resources.end(),
    [&device] (const auto& item) { return item.device == device; });
  if (resource == offer.resources.end() || resource->freeMemoryMb > resource->totalMemoryMb)
    return 0;
  const auto physicalUsedMb = resource->totalMemoryMb - resource->freeMemoryMb;
  std::uint64_t creditMb = 0;
  for (const auto& p : offer.residency) {
    if (!residentBaseMatches(role, offer, p, nowMs) ||
        p.residencyClass != "LOADED_RUNTIME" || p.tier != "GPU" ||
        p.processEpoch != offer.bootEpoch || p.expiresAtMs > offer.expiresAtMs ||
        !residentIdentityCommon(role, p) ||
        !loadedRuntimeFieldsMatch(offer, p, device, backend) ||
        p.residentDeviceMemoryMb == 0 || p.residentDeviceMemoryMb > physicalUsedMb)
      continue;
    creditMb = std::max(creditMb, p.residentDeviceMemoryMb);
  }
  // Never let a signed claim discount more than the role's cold requirement.
  return std::min(creditMb, role.requiredDeviceMemoryMb);
}

struct WarmMemory
{
  std::uint64_t deviceMb = 0;
  std::uint64_t privateBytes = 0;
};

WarmMemory
residentWarmMemory(
  const NativeSelectionRoleV3& role, const NativeObservedProviderOfferV3& offer,
  const std::string& device, const std::string& backend, std::uint64_t nowMs)
{
  // Warm headroom is only valid on the Strata CUDA path and only while the
  // Provider signed the scoped capability. It is a new-request charge, not a
  // claimed allocation, so it never participates in the cold credit.
  if (role.backend != GGUF_STRATA_CUDA_BACKEND || backend != GGUF_STRATA_CUDA_BACKEND ||
      device.rfind("cuda:", 0) != 0 ||
      !contains(offer.capabilities, NATIVE_GGUF_RESIDENT_WARM_DEVICE_MEMORY_V1))
    return {};
  const auto resource = std::find_if(offer.resources.begin(), offer.resources.end(),
    [&device] (const auto& item) { return item.device == device; });
  if (resource == offer.resources.end() || resource->freeMemoryMb > resource->totalMemoryMb)
    return {};
  WarmMemory memory;
  for (const auto& p : offer.residency) {
    if (!residentBaseMatches(role, offer, p, nowMs) ||
        p.residencyClass != "LOADED_RUNTIME" || p.tier != "GPU" ||
        p.processEpoch != offer.bootEpoch || p.expiresAtMs > offer.expiresAtMs ||
        !residentIdentityCommon(role, p) ||
        !loadedRuntimeFieldsMatch(offer, p, device, backend) ||
        p.residentDeviceMemoryMb != 0 || p.residentWarmDeviceMemoryMb == 0 ||
        p.residentWarmDeviceMemoryMb > role.requiredDeviceMemoryMb ||
        p.residentWarmDeviceMemoryMb > resource->freeMemoryMb)
      continue;
    // Ambiguous generations cannot establish which private pages are reusable.
    memory.privateBytes = memory.deviceMb == 0 ? p.residentHostPrivateBytes : 0;
    memory.deviceMb = std::max(memory.deviceMb, p.residentWarmDeviceMemoryMb);
  }
  return memory;
}

std::uint64_t
residentSourceBytes(const NativeSelectionRoleV3& role, const NativeObservedProviderOfferV3& offer,
                    const std::string& device, const std::string& backend,
                    std::uint64_t nowMs, std::size_t roleCount)
{
  // No cross-role credits. Transactional leases still require full cold capacity.
  if (roleCount != 1 || role.backendAbi != GGUF_STRATA_WHOLE_ABI ||
      role.maxAssembledBytes != 0 || contains(offer.capabilities, NATIVE_EXECUTION_LEASE_CAPABILITY))
    return 0;
  const auto bytes = residentWarmMemory(role, offer, device, backend, nowMs).privateBytes;
  return bytes < role.maxSourceBytes ? bytes : 0;
}

Reuse v4FallbackReuseCost(const NativeSelectionRoleV3& role,
                          const NativeObservedProviderOfferV3& offer,
                          const std::string& device, const std::string& backend,
                          const std::string& manifest,
                          const NativeJson& providerOffer, std::uint64_t nowMs,
                          const ExtensionControl* control)
{
  const auto inf = std::numeric_limits<double>::infinity();
  Reuse best{3, std::numeric_limits<std::uint64_t>::max(), inf, inf};
  if (!providerOffer.is_object() || !providerOffer.contains("values") ||
      !providerOffer.at("values").is_object())
    return best;
  const auto& values = providerOffer.at("values");
  if (!values.contains("residency") || !values.at("residency").is_array())
    return best;
  const std::vector<std::string> expectedDevices = device == "cpu" ?
    std::vector<std::string>{} : std::vector<std::string>{device};
  const auto expectedGraph = role.graphDigest.empty() ? offer.graphDigest : role.graphDigest;
  const auto bootEpoch = providerOffer.value("boot_epoch", std::string{});
  for (const auto& row : values.at("residency")) {
    if (control) control->requireActive();
    if (!row.is_object() || row.value("artifact_digest", std::string{}) != role.artifactDigest ||
        row.value("role", std::string{}) != role.role ||
        row.value("rank", std::uint64_t{std::numeric_limits<std::uint64_t>::max()}) != role.rank ||
        (!manifest.empty() && row.value("model_manifest_digest", std::string{}) != manifest) ||
        row.value("graph_digest", std::string{}) != expectedGraph ||
        row.value("protection_epoch", std::string{}) != role.protectionEpoch ||
        !row.contains("device_set") || !row.at("device_set").is_array())
      continue;
    std::vector<std::string> devices;
    bool validDevices = true;
    for (const auto& value : row.at("device_set")) {
      if (!value.is_string()) {
        validDevices = false;
        break;
      }
      devices.push_back(value.get<std::string>());
    }
    if (!validDevices || devices != expectedDevices)
      continue;
    if (!row.contains("captured_at_ms") || !row.at("captured_at_ms").is_number_unsigned() ||
        !row.contains("expires_at_ms") || !row.at("expires_at_ms").is_number_unsigned())
      continue;
    const auto capturedAt = row.at("captured_at_ms").get<std::uint64_t>();
    const auto expiresAt = row.at("expires_at_ms").get<std::uint64_t>();
    if (capturedAt == 0 || capturedAt > nowMs || expiresAt <= nowMs ||
        expiresAt <= capturedAt ||
        row.value("process_epoch", std::string{}) != bootEpoch ||
        (row.value("backend", std::string{}) != backend &&
         row.value("backend", std::string{}) != role.backend))
      continue;
    const auto state = row.value("state", std::string{});
    const auto missing = row.contains("missing_verified_bytes") ?
      jsonUnsigned(row.at("missing_verified_bytes")) : std::nullopt;
    const auto assembly = row.contains("estimated_assembly_ms") ?
      jsonNonnegativeNumber(row.at("estimated_assembly_ms")) : std::nullopt;
    const auto load = row.contains("estimated_load_ms") ?
      jsonNonnegativeNumber(row.at("estimated_load_ms")) : std::nullopt;
    const auto missingValue = missing.value_or(std::numeric_limits<std::uint64_t>::max());
    const auto assemblyValue = assembly.value_or(inf);
    const auto loadValue = load.value_or(inf);
    if (state == "EXACT_LOADED") {
      const auto runtime = row.value("runtime_generation", std::string{});
      if (runtime.empty() || row.value("backend", std::string{}) != backend)
        continue;
      best = std::min(best, Reuse{0, 0, 0.0, 0.0});
    }
    else if (state == "ASSEMBLED") {
      best = std::min(best, Reuse{1, missingValue, assemblyValue, loadValue});
    }
    else if (state == "CANONICAL_ONLY" || state == "KNOWN_MISS") {
      best = std::min(best, Reuse{2, missingValue, assemblyValue, loadValue});
    }
    else if (state == "ABSENT_ACQUIRABLE") {
      // An artifact this Provider does not hold is priceable only when the
      // Provider states that acquisition still fits its budget.
      if (!row.value("acquirable", false)) continue;
      best = std::min(best, Reuse{3, missingValue, assemblyValue, loadValue});
    }
  }
  return best;
}
  using Cost = std::tuple<int, std::uint64_t, double, double, std::uint64_t,
                          double, double, double, std::string, std::string, std::string,
                          std::uint32_t>;

std::uint64_t
chargedDeviceMemoryMb(const NativeSelectionRoleV3& role, const NativeObservedProviderOfferV3& offer,
                      const std::string& device, const std::string& backend, std::uint64_t nowMs,
                      const NativeOfferBindingContext* context)
{
  const auto warm = residentWarmMemory(role, offer, device, backend, nowMs).deviceMb;
  if (warm != 0)
    return warm;
  if (context != nullptr && device.rfind("cuda:", 0) == 0 &&
      offer.devices.size() == 1 && offer.devices.front() == device &&
      contains(offer.backends, "onnxruntime-cuda") &&
      contains(offer.capabilities, NATIVE_RESIDENT_CONVERSATION_CUDA_V1)) {
    const auto provider = context->preferredProvidersByRole.find(role.role);
    const auto budget = context->pinnedConversationDeviceBudget.find(role.role);
    if (provider != context->preferredProvidersByRole.end() && provider->second == offer.provider &&
        budget != context->pinnedConversationDeviceBudget.end() && budget->second.first == device &&
        budget->second.second > 0 && budget->second.second <= role.requiredDeviceMemoryMb)
      return budget->second.second;
  }
  const auto credit = residentDeviceMemoryCreditMb(role, offer, device, backend, nowMs);
  return role.requiredDeviceMemoryMb - credit;
}

/** Spec 294: a training role may only read shards its Provider's signed block
 * authorizes. Every shard identity of the sealed role binding must appear in the
 * offer's training block with the same id, version and digest. */
bool
trainingShardsAuthorized(const NativeSelectionRoleV3& role,
                        const NativeObservedProviderOfferV3& offer)
{
  if (!role.trainingBinding)
    return true;
  if (!offer.training)
    return false;
  const auto& authorized = offer.training->shards;
  return std::all_of(role.trainingBinding->shards.begin(), role.trainingBinding->shards.end(),
    [&authorized] (const auto& shard) {
      return std::find(authorized.begin(), authorized.end(), shard) != authorized.end();
    });
}

/** Whether a logical role writes at least one sealed training edge. */
bool
roleWritesTrainingEdge(const NativeTrainingPlanV1& plan, const std::string& role)
{
  return std::any_of(plan.edges.begin(), plan.edges.end(),
    [&role] (const auto& edge) { return contains(edge.writers, role); });
}

std::vector<Cost> feasibleChoices(const NativeSelectionRoleV3& role,
  const NativeObservedProviderOfferV3& offer,
  const NativeOfferBindingContext& context, std::uint64_t nowMs,
  const ExtensionControl* control, const NativeJson* v4FallbackOffer = nullptr,
  const NativeOfferBindingContext* pinned = nullptr)
{
  std::vector<Cost> choices;
  if (control) control->requireActive();
  // A rejected training candidate records why, so a placement failure can be
  // diagnosed without guessing which condition disagreed.
  const auto reject = [&] (const std::string& reason) {
    if (role.trainingBinding) {
      std::cerr << "NDNSF_DI_TRAINING_CANDIDATE_REJECTED role=" << role.role
                << " provider=" << offer.provider
                << " roleBackend=" << role.backend
                << " offerBackends=" << nativeCanonicalJson(NativeJson(offer.backends))
                << " requiredCapabilities=" << nativeCanonicalJson(
                     NativeJson(context.requiredExecutionCapabilities))
                << " reason=" << reason << std::endl;
    }
    return choices;
  };
  if (context.requireTensorRecipient && offer.tensorRecipientV1.empty())
    return reject("tensor recipient required but the offer has none");
  if (!role.tensorShardV1.empty() && !contains(offer.capabilities, NATIVE_TENSOR_SHARD_CAPABILITY_V1))
    return reject("tensor shard capability missing");
  if (role.trainingBinding) {
    if (context.trainingPlan && context.trainingPlan->spec.restore &&
        role.role == context.trainingPlan->coordinatorRole() &&
        offer.provider != context.trainingPlan->spec.restore->saverIdentity)
      return reject("restore requires the original training saver as coordinator");
    if (!trainingShardsAuthorized(role, offer))
      return reject("offer does not authorize every training shard of this role");
    // The assignment is unknown here: a writer role only needs a non-empty
    // receiver list. The reader identities are checked against the assignment.
    if (context.trainingPlan && roleWritesTrainingEdge(*context.trainingPlan, role.role) &&
        offer.training->updateReceivers.empty())
      return reject("role writes a training edge but the offer lists no update receiver");
  }
  const auto& requiredCapabilities = context.requiredExecutionCapabilities;
  if (!std::all_of(requiredCapabilities.begin(), requiredCapabilities.end(),
        [&offer] (const auto& capability) { return contains(offer.capabilities, capability); }))
    return reject("offer lacks a required execution capability");
      const auto offersVariant = [&] (const std::string& variant) {
        return matchesNativeBackendVariant(role.backend, variant) &&
               contains(offer.backends, variant);
      };
      const bool offersCpuVariant = offersVariant("onnxruntime-cpu");
      const bool offersCudaVariant = offersVariant("onnxruntime-cuda");
      const bool offersExactBackend = contains(offer.backends, role.backend);
      if (!nativeProviderAcceptsRole(offer.acceptedRoles, offer.capabilities, role.role))
        return reject("offer does not accept this role");
      if (!offersExactBackend && !offersCpuVariant && !offersCudaVariant)
        return reject("offer backend does not match the role backend");
      auto devices = offer.devices;
      const bool cpu = cpuBackend(role.backend) || offersCpuVariant;
      if (devices.empty() && cpu) devices.push_back("cpu");
      for (const auto& device : devices) {
        if (control) control->requireActive();
        if (!role.deviceSet.empty() && !contains(role.deviceSet, device)) continue;
        auto backend = role.backend;
        if (device == "cpu" && offersCpuVariant) backend = "onnxruntime-cpu";
        else if (device != "cpu" && offersCudaVariant) backend = "onnxruntime-cuda";
        if (device == "cpu") { if (!cpu) continue; }
        else {
          if (cpuBackend(role.backend)) continue;
          auto r = offer.resources.end();
          for (auto it = offer.resources.begin(); it != offer.resources.end(); ++it) {
            if (control) control->requireActive();
            if (it->device == device) { r = it; break; }
          }
          if ((!offersExactBackend && !offersCudaVariant) ||
              r == offer.resources.end() || r->totalMemoryMb < role.requiredDeviceMemoryMb ||
              r->freeMemoryMb < chargedDeviceMemoryMb(
                role, offer, device, backend, nowMs, pinned)) continue;
        }
        const auto reuse = v4FallbackOffer == nullptr ?
          reuseCost(role, offer, device, backend, nowMs, control) :
          v4FallbackReuseCost(role, offer, device, backend,
            context.residencyManifestDigest.empty() ? role.modelManifestDigest :
                                                      context.residencyManifestDigest,
            *v4FallbackOffer, nowMs, control);
        const bool exact = std::get<0>(reuse) <= 1;
        if ((!exact && offer.executionDisposition != "ACCEPT_WITH_PREPARATION") ||
            (offer.executionDisposition == "ACCEPT_IF_EXACT_REUSE" && !exact)) continue;
        const auto queueDepth = v4FallbackOffer == nullptr ? offer.queueDepth : [&] {
          const auto& values = v4FallbackOffer->at("values");
          const bool capacityObserved = values.contains("capacity_state") &&
            values.at("capacity_state").is_string() &&
            values.at("capacity_state").get<std::string>() == "OBSERVED";
          const auto depth = capacityObserved && values.contains("queue_depth") ?
            jsonUnsigned(values.at("queue_depth")) : std::nullopt;
          return depth.value_or(std::numeric_limits<std::uint64_t>::max());
        }();
        const auto waitMs = v4FallbackOffer == nullptr ? offer.estimatedWaitMs : [&] {
          const auto& values = v4FallbackOffer->at("values");
          const auto wait = values.contains("estimated_wait_ms") ?
            jsonNonnegativeNumber(values.at("estimated_wait_ms")) : std::nullopt;
          return wait.value_or(std::numeric_limits<double>::infinity());
        }();
        const auto rttMs = v4FallbackOffer == nullptr ? offer.rttMs :
          std::numeric_limits<double>::infinity();
        const auto negativeBandwidth = v4FallbackOffer == nullptr ? -offer.bandwidthMbps :
          std::numeric_limits<double>::infinity();
        choices.emplace_back(std::tuple_cat(reuse, std::make_tuple(queueDepth, waitMs,
          rttMs, negativeBandwidth, offer.provider, device, backend, offer.onnxCpuThreads)));
      }
  return choices;
}
using RoleReferences = std::vector<const NativeSelectionRoleV3*>;
RoleReferences roleReferences(const std::vector<NativeSelectionRoleV3>& roles)
{
  RoleReferences result;
  result.reserve(roles.size());
  for (const auto& role : roles) result.push_back(&role);
  return result;
}

/** Provider of every prepared role of a completed assignment, keyed by logical
 * role name; a sealed training plan names its edges by logical role. */
std::map<std::string, std::string>
assignedProvidersByLogicalRole(const std::map<std::string, std::set<std::uint64_t>>& ranks,
                               const RoleReferences& roles,
                               const std::map<std::string, std::string>& providerByRole)
{
  std::map<std::string, std::string> result;
  for (const auto* role : roles) {
    const auto rankSet = ranks.find(role->role);
    const auto key = rankSet == ranks.end() || rankSet->second.size() == 1 ?
      role->role : role->role + "#" + std::to_string(role->rank);
    const auto assigned = providerByRole.find(key);
    if (assigned != providerByRole.end())
      result.emplace(role->role, assigned->second);
  }
  return result;
}

/** Spec 294 reader permission: for every sealed edge the writer role's Provider
 * must authorize the Provider of every reader role in its signed
 * updateReceivers. Returns an empty string when the assignment is authorized. */
std::string
trainingUpdateReceiverViolation(const NativeOfferBindingContext& context,
                                const std::map<std::string, std::string>& providerByLogicalRole,
                                const std::vector<NativeAdmittedOfferV3>& offers)
{
  if (!context.trainingPlan)
    return {};
  for (const auto& edge : context.trainingPlan->edges) {
    if (edge.writers.size() != 1)
      continue;
    const auto writer = providerByLogicalRole.find(edge.writers.front());
    if (writer == providerByLogicalRole.end())
      continue;
    const auto admitted = std::find_if(offers.begin(), offers.end(), [&writer] (const auto& item) {
      return item.observation().provider == writer->second;
    });
    if (admitted == offers.end())
      return "training writer role " + edge.writers.front() +
        " has no admitted Provider " + writer->second;
    const auto& training = admitted->observation().training;
    if (!training)
      return "Provider " + writer->second + " publishes no training block for writer role " +
        edge.writers.front();
    for (const auto& reader : edge.readers) {
      const auto found = providerByLogicalRole.find(reader);
      if (found == providerByLogicalRole.end())
        continue;
      if (!contains(training->updateReceivers, found->second))
        return "Provider " + writer->second + " does not authorize reader role " + reader +
          " on Provider " + found->second + " for training edge " + edge.operationKind;
    }
  }
  return {};
}

std::map<std::string, std::set<std::uint64_t>> validateSnapshotReferences(
  const NativeOfferBindingContext& context, const std::string& ackClosedDigest,
  const RoleReferences& roles,
  const std::vector<NativeAdmittedOfferV3>& offers, std::uint64_t nowMs,
  const ExtensionControl* control)
{
  if (control) control->requireActive();
  if (roles.empty() || offers.empty() || context.requestId.empty() || !context.attempt ||
      context.serviceName.empty() || !digest(context.modelDigest) || !digest(context.graphDigest) ||
      !digest(ackClosedDigest) || context.deadlineMs <= nowMs)
    throw std::invalid_argument("incomplete V3 planning snapshot");
  std::map<std::string, std::set<std::uint64_t>> ranks;
  for (const auto* rolePointer : roles) {
    const auto& role = *rolePointer;
    if (control) control->requireActive();
    if (role.role.empty() || role.backend.empty() || !digest(role.artifactDigest) ||
        !digest(role.recipeDigest) || !digest(role.graphDigest) ||
        role.graphDigest != roles.front()->graphDigest ||
        !ranks[role.role].insert(role.rank).second)
      throw std::invalid_argument("invalid or duplicate V3 role/rank");
  }
  for (const auto& item : ranks) {
    if (control) control->requireActive();
    if (*item.second.begin() != 0 || *item.second.rbegin() != item.second.size() - 1)
      throw std::invalid_argument("incomplete V3 rank cover");
  }
  std::set<std::string> providers;
  for (const auto& admitted : offers) {
    if (control) control->requireActive();
    const auto& offer = admitted.observation();
    if (!offer.status || !providers.insert(offer.provider).second || offer.requestId != context.requestId ||
        offer.attempt != context.attempt || offer.service != context.serviceName ||
        offer.modelDigest != context.modelDigest ||
        (offer.graphDigest != context.graphDigest && offer.graphDigest != "sha256:" + std::string(64, '0')) ||
        offer.capturedAtMs > nowMs || offer.expiresAtMs <= nowMs || offer.expiresAtMs < context.deadlineMs)
      throw std::invalid_argument("invalid admitted offer planning binding");
  }
  return ranks;
}

std::map<std::string, std::set<std::uint64_t>> validateSnapshot(
  const NativeOfferBindingContext& context, const std::string& ackClosedDigest,
  const std::vector<NativeSelectionRoleV3>& roles,
  const std::vector<NativeAdmittedOfferV3>& offers, std::uint64_t nowMs,
  const ExtensionControl* control)
{
  return validateSnapshotReferences(context, ackClosedDigest, roleReferences(roles), offers, nowMs, control);
}
}

NativeFixedProviderPlacement::NativeFixedProviderPlacement(
  std::map<std::string, std::string> providerByRole,
  NativeStrategyIdentity identity)
  : m_providerByRole(std::move(providerByRole))
  , m_identity(std::move(identity))
{
  if (m_providerByRole.empty() ||
      std::any_of(m_providerByRole.begin(), m_providerByRole.end(), [] (const auto& item) {
        return item.first.empty() || item.second.empty();
      })) {
    throw std::invalid_argument("fixed placement provider map is incomplete");
  }
  std::ostringstream canonical;
  canonical << m_identity.name << '|' << m_identity.version << '|';
  for (const auto& item : m_providerByRole)
    canonical << item.first.size() << ':' << item.first << item.second.size() << ':' << item.second;
  m_identity.configurationDigest = nativePlanningDigest(canonical.str());
  m_identity.validate();
}

NativeStrategyIdentity
NativeFixedProviderPlacement::identity() const
{
  return m_identity;
}

template<typename Lookup>
static bool
providerRespectsPeerSeparation(const NativeOfferBindingContext& context, const std::string& role,
                                const std::string& provider, const Lookup& lookup)
{
  for (const auto& [first, second] : context.distinctProviderPairs) {
    if ((role == first && lookup(second) == provider) ||
        (role == second && lookup(first) == provider))
      return false;
  }
  return true;
}

NativeRolePlacementProposalV3
NativeFixedProviderPlacement::proposeRolesImpl(
  const NativeOfferBindingContext& context, const std::string& ackClosedDigest,
  const std::vector<NativeSelectionRoleV3>& roles,
  const std::vector<NativeAdmittedOfferV3>& offers, std::uint64_t nowMs,
  const ExtensionControl* control) const
{
  if (control) control->requireActive();
  const auto ranks = validateSnapshot(context, ackClosedDigest, roles, offers, nowMs, control);
  NativeRolePlacementProposalV3 result{
    context, ackClosedDigest, identity(), {}, {}, {}, std::nullopt, std::nullopt};
  auto ordered = roles;
  std::sort(ordered.begin(), ordered.end(), [] (const auto& left, const auto& right) {
    return std::tie(left.role, left.rank) < std::tie(right.role, right.rank);
  });
  for (auto role : ordered) {
    if (control) control->requireActive();
    const auto key = ranks.at(role.role).size() == 1
      ? role.role : role.role + "#" + std::to_string(role.rank);
    const auto fixed = m_providerByRole.find(key);
    if (fixed == m_providerByRole.end())
      throw NativeNoFeasiblePlacement("fixed placement has no Provider for role " + key);
    if (!providerRespectsPeerSeparation(context, key, fixed->second, [&] (const auto& peer) {
          const auto match = m_providerByRole.find(peer);
          return match == m_providerByRole.end() ? std::string{} : match->second;
        }))
      throw NativeNoFeasiblePlacement(context.trainingPlan ?
        "fixed placement puts training replicas of role " + key + " and its peer on the same "
        "Provider " + fixed->second :
        "fixed placement puts tensor peers on the same Provider");
    const auto admitted = std::find_if(offers.begin(), offers.end(), [&fixed] (const auto& item) {
      return item.observation().provider == fixed->second;
    });
    if (admitted == offers.end())
      throw NativeNoFeasiblePlacement("fixed placement Provider was not admitted: " + fixed->second);
    // Spec 294: the fixed Provider must authorize every training shard the role
    // must read; the fixed strategy validates and never reassigns.
    if (!trainingShardsAuthorized(role, admitted->observation()))
      throw NativeNoFeasiblePlacement("fixed placement Provider " + fixed->second +
        " does not authorize every training shard of role " + key);
    const auto choices = feasibleChoices(role, admitted->observation(),
      context, nowMs, control, nullptr, &context);
    if (choices.empty())
      throw NativeNoFeasiblePlacement("fixed placement Provider is not feasible for role " + key);
    const auto selected = *std::min_element(choices.begin(), choices.end());
    const auto device = std::get<9>(selected);
    role.selectedRole = key;
    role.backend = std::get<10>(selected);
    role.deviceSet = device == "cpu" ? std::vector<std::string>{}
                                      : std::vector<std::string>{device};
    validateNativeAssembly(role);
    if (!result.providerByRole.emplace(key, fixed->second).second)
      throw std::invalid_argument("fixed placement has duplicate role key " + key);
    result.offerDigestByProvider.emplace(fixed->second,
                                         admitted->observation().offerDigest);
    result.roles.push_back(std::move(role));
  }
  // Spec 294: the fixed assignment is complete here, so the sealed training
  // update receivers can be checked exactly. The strategy validates only.
  const auto receiverViolation = trainingUpdateReceiverViolation(context,
    assignedProvidersByLogicalRole(ranks, roleReferences(ordered), m_providerByRole), offers);
  if (!receiverViolation.empty())
    throw NativeNoFeasiblePlacement("fixed placement violates the sealed training update "
                                    "receivers: " + receiverViolation);
  // NativeRequestPlanner validates every strategy result at the injection
  // boundary.  Do not repeat that full canonical/feasibility walk here: the
  // fixed strategy has already validated each selected assembly while
  // constructing the result, and the planner's boundary check remains the
  // single fail-closed check for both built-in and custom strategies.
  if (control) control->requireActive();
  return result;
}

NativeRolePlacementProposalV3
NativeFixedProviderPlacement::proposeRoles(
  const NativeOfferBindingContext& context, const std::string& ackClosedDigest,
  const std::vector<NativeSelectionRoleV3>& roles,
  const std::vector<NativeAdmittedOfferV3>& offers, std::uint64_t nowMs,
  const ExtensionControl& control) const
{
  control.requireActive();
  return proposeRolesImpl(context, ackClosedDigest, roles, offers, nowMs, &control);
}

NativeRolePlacementProposalV3 NativePreSplitFirstPlacement::proposeRolesImpl(
  const NativeOfferBindingContext& context, const std::string& ackClosedDigest,
  const std::vector<NativeSelectionRoleV3>& roles,
  const std::vector<NativeAdmittedOfferV3>& offers, std::uint64_t nowMs,
  const ExtensionControl* control, const NativeJson* v4ProviderOffers) const
{
  if (control) control->requireActive();
  const auto ranks = validateSnapshot(context, ackClosedDigest, roles, offers, nowMs, control);
  std::map<std::string, const NativeJson*> v4OfferByProvider;
  const auto* rows = v4ProviderOffers ? v4ProviderOffers :
    boundProviderOffers(context, offers, nowMs);
  if (rows) {
    for (const auto& row : *rows)
      v4OfferByProvider.emplace(row.at("provider").get<std::string>(), &row);
  }
  NativeRolePlacementProposalV3 result{
    context, ackClosedDigest, identity(), {}, {}, {}, std::nullopt, std::nullopt};
  auto ordered = roles;
  std::sort(ordered.begin(), ordered.end(), [](const auto& a, const auto& b) {
    return std::tie(a.role, a.rank) < std::tie(b.role, b.rank);
  });
  std::set<std::string> used;
  std::set<std::pair<std::string, std::string>> usedDevices;
  std::map<std::pair<std::string, std::string>, std::uint64_t> reservedMemory;
  // Spec 236 D2: roles that share one Provider must fit its advertised host
  // budget together, not one at a time. Unknown budgets stay compatible.
  std::map<std::string, ProviderResourceUsage> resourceUsageByProvider;
  // Spec 294: a training replica plan needs every role on a distinct Provider
  // that authorizes the shards the role reads and the Providers of the roles
  // that read its updates. Roles are searched in increasing eligible-Provider
  // order, so a role whose shards only one Provider authorizes takes it and the
  // roles with alternatives yield; a Provider already taken displaces its owner
  // back into the search. Candidate order depends only on the cost tuple and
  // the Provider identity, never on offer arrival order.
  std::vector<const NativeSelectionRoleV3*> trainingRoles;
  for (const auto& role : ordered) {
    if (role.trainingBinding)
      trainingRoles.push_back(&role);
  }
  if (!trainingRoles.empty()) {
    struct TrainingCandidate
    {
      std::string provider;
      Cost choice;
    };
    std::map<std::string, std::vector<TrainingCandidate>> candidatesByKey;
    std::map<std::string, std::string> roleNameByKey;
    std::string trainingShortfall;
    for (const auto* rolePointer : trainingRoles) {
      const auto& role = *rolePointer;
      const auto key = ranks.at(role.role).size() == 1 ? role.role :
        role.role + "#" + std::to_string(role.rank);
      roleNameByKey.emplace(key, role.role);
      // Every replica owns its Provider alone, so the Provider budget is
      // checked against this role only; keep the best choice per Provider.
      std::map<std::string, Cost> bestByProvider;
      for (const auto& admitted : offers) {
        if (control) control->requireActive();
        const auto& offer = admitted.observation();
        const auto v4Offer = v4OfferByProvider.find(offer.provider);
        const auto* facts = v4Offer == v4OfferByProvider.end() ? nullptr : v4Offer->second;
        const auto eligible = feasibleChoices(role, offer, context, nowMs, control,
          v4ProviderOffers ? facts : nullptr);
        for (const auto& choice : eligible) {
          if (control) control->requireActive();
          const auto resident = residentSourceBytes(role, offer, std::get<9>(choice),
                                                    std::get<10>(choice), nowMs, roles.size());
          if (!ProviderResourceUsage{}.fits(role, std::get<10>(choice), facts,
                                            context.requireResourceEvidence, resident,
                                            offer.onnxCpuThreads, &trainingShortfall))
            continue;
          const auto found = bestByProvider.find(offer.provider);
          if (found == bestByProvider.end() || choice < found->second)
            bestByProvider[offer.provider] = choice;
        }
      }
      auto& candidates = candidatesByKey[key];
      for (const auto& [provider, choice] : bestByProvider)
        candidates.push_back({provider, choice});
      std::sort(candidates.begin(), candidates.end(),
        [] (const auto& left, const auto& right) { return left.choice < right.choice; });
    }
    std::vector<std::string> searchOrder;
    for (const auto& item : candidatesByKey)
      searchOrder.push_back(item.first);
    std::sort(searchOrder.begin(), searchOrder.end(), [&] (const auto& left, const auto& right) {
      return std::make_tuple(candidatesByKey.at(left).size(), left) <
             std::make_tuple(candidatesByKey.at(right).size(), right);
    });
    std::map<std::string, std::string> assignedByKey;
    std::map<std::string, std::string> ownerByProvider;
    std::map<std::string, std::string> providerByLogicalRole;
    const std::function<bool(std::size_t)> search = [&] (std::size_t index) -> bool {
      if (index == searchOrder.size())
        return true;
      const auto& key = searchOrder[index];
      const auto& roleName = roleNameByKey.at(key);
      for (const auto& candidate : candidatesByKey.at(key)) {
        if (control) control->requireActive();
        if (ownerByProvider.count(candidate.provider))
          continue;
        auto trial = providerByLogicalRole;
        trial[roleName] = candidate.provider;
        if (!trainingUpdateReceiverViolation(context, trial, offers).empty())
          continue;
        const auto previous = providerByLogicalRole.find(roleName);
        const std::optional<std::string> previousProvider =
          previous == providerByLogicalRole.end() ? std::nullopt :
            std::optional<std::string>(previous->second);
        assignedByKey[key] = candidate.provider;
        ownerByProvider[candidate.provider] = key;
        providerByLogicalRole = trial;
        if (search(index + 1))
          return true;
        assignedByKey.erase(key);
        ownerByProvider.erase(candidate.provider);
        if (previousProvider)
          providerByLogicalRole[roleName] = *previousProvider;
        else
          providerByLogicalRole.erase(roleName);
      }
      return false;
    };
    if (!search(0))
      throw NativeNoFeasiblePlacement("no distinct training Provider assignment authorizes every "
        "training shard and update receiver for " + std::to_string(searchOrder.size()) +
        " training replicas" + trainingShortfall);
    for (const auto* rolePointer : trainingRoles) {
      const auto& original = *rolePointer;
      const auto key = ranks.at(original.role).size() == 1 ? original.role :
        original.role + "#" + std::to_string(original.rank);
      const auto assigned = assignedByKey.find(key);
      if (assigned == assignedByKey.end())
        throw std::invalid_argument("selected Provider disappeared during placement");
      const auto& candidates = candidatesByKey.at(key);
      const auto candidate = std::find_if(candidates.begin(), candidates.end(),
        [&assigned] (const auto& item) { return item.provider == assigned->second; });
      const auto selected = std::find_if(offers.begin(), offers.end(),
        [&assigned] (const auto& item) {
          return item.observation().provider == assigned->second;
        });
      if (candidate == candidates.end() || selected == offers.end())
        throw std::invalid_argument("selected Provider disappeared during placement");
      const auto device = std::get<9>(candidate->choice);
      auto role = original;
      role.selectedRole = key;
      role.backend = std::get<10>(candidate->choice);
      role.deviceSet = device == "cpu" ? std::vector<std::string>{} :
        std::vector<std::string>{device};
      validateNativeAssembly(role);
      if (!result.providerByRole.emplace(key, assigned->second).second)
        throw std::invalid_argument("ambiguous V3 role assignment key");
      used.insert(assigned->second);
      resourceUsageByProvider[assigned->second].add(original, role.backend,
                                                    std::get<11>(candidate->choice));
      if (device != "cpu") {
        const auto memory = chargedDeviceMemoryMb(original, selected->observation(), device,
                                                  role.backend, nowMs, &context);
        if (memory != 0) {
          const auto reservationKey = std::make_pair(assigned->second, device);
          const auto reserved = reservedMemory.find(reservationKey);
          const auto alreadyReserved = reserved == reservedMemory.end() ? 0 : reserved->second;
          if (alreadyReserved > std::numeric_limits<std::uint64_t>::max() - memory)
            throw std::overflow_error("V3 Provider device reservation overflows uint64");
          reservedMemory[reservationKey] = alreadyReserved + memory;
        }
        usedDevices.insert(std::make_pair(assigned->second, device));
      }
      result.roles.push_back(std::move(role));
      result.offerDigestByProvider.emplace(assigned->second, selected->observation().offerDigest);
    }
  }
  for (auto role : ordered) {
    if (role.trainingBinding)
      continue;
    if (control) control->requireActive();
    const auto key = ranks.at(role.role).size() == 1 ? role.role : role.role + "#" + std::to_string(role.rank);
    const auto preferred = context.preferredProvidersByRole.find(key);
    std::vector<Cost> choices;
    std::vector<Cost> distinctChoices;
    std::vector<Cost> preferredChoices;
    std::string firstShortfall;
    const auto fitsReservation = [&](const Cost& choice) {
      const auto& provider = std::get<8>(choice);
      const auto& device = std::get<9>(choice);
      if (control) control->requireActive();
      if (device == "cpu") return true;
      auto offer = offers.end();
      for (auto it = offers.begin(); it != offers.end(); ++it) {
        if (control) control->requireActive();
        if (it->observation().provider == provider) { offer = it; break; }
      }
      if (offer == offers.end()) return false;
      auto resource = offer->observation().resources.end();
      for (auto it = offer->observation().resources.begin();
           it != offer->observation().resources.end(); ++it) {
        if (control) control->requireActive();
        if (it->device == device) { resource = it; break; }
      }
      if (resource == offer->observation().resources.end()) return false;
      const auto memory = chargedDeviceMemoryMb(role, offer->observation(), device,
                                                std::get<10>(choice), nowMs, &context);
      const auto key = std::make_pair(provider, device);
      const auto reserved = reservedMemory.find(key);
      const auto alreadyReserved = reserved == reservedMemory.end() ? 0 : reserved->second;
      return alreadyReserved <= resource->freeMemoryMb &&
        memory <= resource->freeMemoryMb - alreadyReserved;
    };
    for (const auto& admitted : offers) {
      if (control) control->requireActive();
      const auto& offer = admitted.observation();
      if (!providerRespectsPeerSeparation(context, key, offer.provider, [&] (const auto& peer) {
            const auto match = result.providerByRole.find(peer);
            return match == result.providerByRole.end() ? std::string{} : match->second;
          }))
        continue;
      const auto v4Offer = v4OfferByProvider.find(offer.provider);
      const auto* facts = v4Offer == v4OfferByProvider.end() ? nullptr : v4Offer->second;
      const auto usage = providerResourceUsage(resourceUsageByProvider, offer.provider);
      const auto eligible = feasibleChoices(role, offer, context,
        nowMs, control, v4ProviderOffers ? facts : nullptr);
      for (const auto& choice : eligible) {
        if (control) control->requireActive();
        const auto resident = residentSourceBytes(role, offer, std::get<9>(choice),
                                                  std::get<10>(choice), nowMs, roles.size());
        if (!usage.fits(role, std::get<10>(choice), facts, context.requireResourceEvidence,
                        resident, offer.onnxCpuThreads, &firstShortfall) ||
            !fitsReservation(choice))
          continue;
        const auto device = std::get<9>(choice);
        if (device != "cpu" && usedDevices.count(std::make_pair(offer.provider, device))) continue;
        choices.push_back(choice);
        if (preferred != context.preferredProvidersByRole.end() && offer.provider == preferred->second)
          preferredChoices.push_back(choice);
        if (!used.count(offer.provider)) distinctChoices.push_back(choice);
      }
    }
    // Prefer spreading roles across Providers when the topology permits it,
    // but allow a smaller deployment to co-locate roles on one admitted
    // Provider.  The per-role device/resource contract remains authoritative.
    // Conversation locality outranks spreading and immutable-model residency,
    // but only after current admission and device/resource feasibility checks.
    if (!preferredChoices.empty()) choices.swap(preferredChoices);
    else if (!distinctChoices.empty()) choices.swap(distinctChoices);
    if (choices.empty())
      throw NativeNoFeasiblePlacement("no feasible Provider for V3 role " + role.role +
                                      firstShortfall);
    const auto choice = *std::min_element(choices.begin(), choices.end());
    const auto provider = std::get<8>(choice), device = std::get<9>(choice);
    if (!result.providerByRole.emplace(key, provider).second)
      throw std::invalid_argument("ambiguous V3 role assignment key");
    used.insert(provider);
    resourceUsageByProvider[provider].add(role, std::get<10>(choice), std::get<11>(choice));
    role.selectedRole = key;
    role.backend = std::get<10>(choice);
    role.deviceSet = device == "cpu" ? std::vector<std::string>{} : std::vector<std::string>{device};
    validateNativeAssembly(role);
    auto selected = offers.end();
    for (auto it = offers.begin(); it != offers.end(); ++it) {
      if (control) control->requireActive();
      if (it->observation().provider == provider) { selected = it; break; }
    }
    if (selected == offers.end())
      throw std::invalid_argument("selected Provider disappeared during placement");
    if (device != "cpu") {
      const auto memory = chargedDeviceMemoryMb(role, selected->observation(), device,
                                                role.backend, nowMs, &context);
      if (memory != 0) {
        const auto reservationKey = std::make_pair(provider, device);
        const auto reserved = reservedMemory.find(reservationKey);
        const auto alreadyReserved = reserved == reservedMemory.end() ? 0 : reserved->second;
        if (alreadyReserved > std::numeric_limits<std::uint64_t>::max() - memory)
          throw std::overflow_error("V3 Provider device reservation overflows uint64");
        reservedMemory[reservationKey] = alreadyReserved + memory;
      }
      usedDevices.insert(std::make_pair(provider, device));
    }
    result.roles.push_back(std::move(role));
    result.offerDigestByProvider.emplace(provider, selected->observation().offerDigest);
  }
  return result;
}

NativeRolePlacementProposalV3 NativePreSplitFirstPlacement::proposeRoles(
  const NativeOfferBindingContext& context, const std::string& ackClosedDigest,
  const std::vector<NativeSelectionRoleV3>& roles,
  const std::vector<NativeAdmittedOfferV3>& offers, std::uint64_t nowMs) const
{
  return proposeRolesImpl(context, ackClosedDigest, roles, offers, nowMs, nullptr);
}

NativeRolePlacementProposalV3 NativePreSplitFirstPlacement::proposeRoles(
  const NativeOfferBindingContext& context, const std::string& ackClosedDigest,
  const std::vector<NativeSelectionRoleV3>& roles,
  const std::vector<NativeAdmittedOfferV3>& offers, std::uint64_t nowMs,
  const ExtensionControl& control) const
{
  control.requireActive();
  auto result = proposeRolesImpl(context, ackClosedDigest, roles, offers, nowMs, &control);
  control.requireActive();
  return result;
}

namespace {
void validateRolePlacementReferences(
  const NativeRolePlacementProposalV3& proposal,
  const RoleReferences& preparedRoles, const RoleReferences& chosenRoles,
  const std::vector<NativeAdmittedOfferV3>& offers, std::uint64_t nowMs, bool validateAssemblies)
{
  const auto ranks = validateSnapshotReferences(proposal.context, proposal.ackClosedDigest, preparedRoles, offers, nowMs, nullptr);
  proposal.strategy.validate();
  if (proposal.placementProbeIntent) {
    if (!chosenRoles.empty() || !proposal.providerByRole.empty() ||
        !proposal.offerDigestByProvider.empty() || proposal.placementDecisionV4)
      throw std::invalid_argument("V4 placement probe intent must not carry an assignment");
    return;
  }
  if (chosenRoles.size() != preparedRoles.size() || proposal.providerByRole.size() != preparedRoles.size())
    throw std::invalid_argument("V3 proposal role cover differs from prepared roles");
  for (const auto& [first, second] : proposal.context.distinctProviderPairs) {
    const auto a = proposal.providerByRole.find(first);
    const auto b = proposal.providerByRole.find(second);
    if (a == proposal.providerByRole.end() || b == proposal.providerByRole.end() ||
        a->second == b->second)
      throw std::invalid_argument(proposal.context.trainingPlan ?
        "training replicas of roles " + first + " and " + second +
          " must not share Provider " + (a == proposal.providerByRole.end() ? std::string{} :
                                          a->second) :
        "placement does not separate the required tensor peers");
  }
  std::set<std::string> seenRoles;
  std::set<std::pair<std::string, std::string>> usedDevices;
  std::map<std::pair<std::string, std::string>, std::uint64_t> reservedMemory;
  std::map<std::string, std::string> offerDigests;
  std::map<std::string, ProviderResourceUsage> usageByProvider;
  const auto* providerFacts = boundProviderOffers(proposal.context, offers, nowMs);
  for (const auto* rolePointer : chosenRoles) {
    const auto& role = *rolePointer;
    // Custom numeric facets retain the legacy assembly conversion checks.
    if (validateAssemblies || std::locale() != std::locale::classic()) validateNativeAssembly(role);
    const auto original = std::find_if(preparedRoles.begin(), preparedRoles.end(), [&](const auto& r) {
      return r->role == role.role && r->rank == role.rank;
    });
    if (original == preparedRoles.end()) throw std::invalid_argument("V3 proposal contains a foreign role");
    const auto key = ranks.at(role.role).size() == 1 ? role.role : role.role + "#" + std::to_string(role.rank);
    const auto assignment = proposal.providerByRole.find(key);
    if (role.selectedRole != key || !seenRoles.insert(key).second || assignment == proposal.providerByRole.end() ||
        assignment->second.empty()) throw std::invalid_argument("invalid V3 proposal assignment");
    const auto admitted = std::find_if(offers.begin(), offers.end(), [&](const auto& o) {
      return o.observation().provider == assignment->second;
    });
    if (admitted == offers.end()) throw std::invalid_argument("V3 proposal Provider was not admitted");
    // Spec 294: the assigned Provider must authorize every shard this training
    // role must read. Name the role and the Provider so the failure is exact.
    if (!trainingShardsAuthorized(**original, admitted->observation()))
      throw std::invalid_argument("training role " + (*original)->role + " is assigned to Provider " +
        assignment->second + ", which does not authorize every training shard the role must read");
    const auto choices = feasibleChoices(**original, admitted->observation(),
      proposal.context, nowMs, nullptr, nullptr, &proposal.context);
    const auto device = role.deviceSet.empty() ? "cpu" : role.deviceSet.front();
    if (device != "cpu" && !usedDevices.insert(std::make_pair(assignment->second, device)).second)
      throw std::invalid_argument("V3 proposal reuses an exclusive Provider device");
    if (std::none_of(choices.begin(), choices.end(), [&](const auto& choice) {
      return std::get<9>(choice) == device && std::get<10>(choice) == role.backend;
    })) throw std::invalid_argument("V3 proposal selected an infeasible device or backend");
    const NativeJson* facts = nullptr;
    if (providerFacts) {
      const auto found = std::find_if(providerFacts->begin(), providerFacts->end(),
        [&](const auto& row) {
          return row.at("provider") == assignment->second;
        });
      if (found != providerFacts->end()) facts = &*found;
    }
    auto& usage = usageByProvider[assignment->second];
    const auto resident = residentSourceBytes(**original, admitted->observation(), device,
                                              role.backend, nowMs, preparedRoles.size());
    if (!usage.fits(**original, role.backend, facts, proposal.context.requireResourceEvidence,
                    resident, admitted->observation().onnxCpuThreads)) {
      if (!usage.fitsNic(**original, facts))
        throw std::invalid_argument("placement exceeds Provider NIC capacity or lacks its offer");
      const auto requestedHost = detail::roleHostMemoryBytes(
        (*original)->maxSourceBytes, (*original)->maxAssembledBytes, role.backend,
        (*original)->requiredDeviceMemoryMb);
      const auto advertisedHost = facts
        ? detail::advertisedHostMemoryBytes(*facts) : std::nullopt;
      const auto advertisedDisk = facts
        ? detail::advertisedDiskBytes(*facts) : std::nullopt;
      const auto advertisedCpu = facts
        ? detail::advertisedCpuMillicores(*facts) : std::nullopt;
      logRuntimeEvidence(std::string("NDNSF_DI_V3_PLACEMENT_CAPACITY_FAIL requestId=") +
        proposal.context.requestId + " provider=" + assignment->second +
        " role=" + (*original)->role + " backend=" + role.backend +
        " requireEvidence=" + (proposal.context.requireResourceEvidence ? "1" : "0") +
        " usedHost=" + std::to_string(usage.hostBytes) +
        " requestedHost=" + std::to_string(requestedHost.value_or(0)) +
        " usedStaging=" + std::to_string(usage.stagingBytes) +
        " requestedStaging=" + std::to_string((*original)->maxAssembledBytes) +
        " usedCpu=" + std::to_string(usage.cpuMillicores) +
        " requestedCpu=" + std::to_string(detail::roleCpuMillicores(
          role.backend, admitted->observation().onnxCpuThreads)) +
        " advertisedHost=" + std::to_string(advertisedHost.value_or(0)) +
        " advertisedDisk=" + std::to_string(advertisedDisk.value_or(0)) +
        " advertisedCpu=" + std::to_string(advertisedCpu.value_or(0)) +
        " facts=" + (facts ? "1" : "0") +
        " snapshot=" + (proposal.context.placementObservationSnapshotDigest.empty() ? "0" : "1") +
        " fallback=" + proposal.context.placementObservationFallbackReason);
      throw std::invalid_argument("placement exceeds Provider host, staging or CPU capacity");
    }
    usage.add(**original, role.backend, admitted->observation().onnxCpuThreads);
    if (device != "cpu" && role.requiredDeviceMemoryMb != 0) {
      const auto resource = std::find_if(admitted->observation().resources.begin(),
        admitted->observation().resources.end(), [&](const auto& item) { return item.device == device; });
      const auto keyMemory = std::make_pair(assignment->second, device);
      const auto reserved = reservedMemory.find(keyMemory);
      const auto alreadyReserved = reserved == reservedMemory.end() ? 0 : reserved->second;
      const auto memory = chargedDeviceMemoryMb(**original, admitted->observation(),
                                               device, role.backend, nowMs, &proposal.context);
      if (resource == admitted->observation().resources.end() || alreadyReserved > resource->freeMemoryMb ||
          memory > resource->freeMemoryMb - alreadyReserved)
        throw std::invalid_argument("V3 proposal exceeds Provider device memory");
      if (alreadyReserved > std::numeric_limits<std::uint64_t>::max() - memory)
        throw std::overflow_error("V3 Provider device reservation overflows uint64");
      reservedMemory[keyMemory] = alreadyReserved + memory;
    }
    if (!samePreparedAssemblyMetadata(**original, role)) {
      auto expected = **original;
      expected.backend = role.backend; expected.deviceSet = role.deviceSet;
      const auto expectedAssembly = nativeAssemblyJson(expected);
      const auto proposedAssembly = nativeAssemblyJson(role);
      // Retain canonical comparison and its exceptions for differing values.
      if (expectedAssembly != proposedAssembly ||
          std::signbit(expected.postprocessConfidenceThreshold) !=
            std::signbit(role.postprocessConfidenceThreshold)) {
        if (nativeCanonicalJson(expectedAssembly) != nativeCanonicalJson(proposedAssembly))
          throw std::invalid_argument("V3 proposal modified prepared assembly metadata");
      }
    }
    offerDigests.emplace(assignment->second, admitted->observation().offerDigest);
  }
  // Spec 294: with the complete assignment known, every sealed training edge
  // must have its writer Provider authorizing the Providers of its readers.
  const auto receiverViolation = trainingUpdateReceiverViolation(proposal.context,
    assignedProvidersByLogicalRole(ranks, preparedRoles, proposal.providerByRole), offers);
  if (!receiverViolation.empty())
    throw std::invalid_argument("training placement violates the sealed update receivers: " +
                                receiverViolation);
  if (offerDigests != proposal.offerDigestByProvider)
    throw std::invalid_argument("V3 proposal offer identities differ from admitted observations");

  if (proposal.placementDecisionV4) {
    const auto& decision = *proposal.placementDecisionV4;
    if (!decision.is_object() ||
        decision.value("schema", std::string{}) != "ndnsf-placement-decision-v4" ||
        decision.value("policy_version", std::string{}) != "role-dag-beam-v1" ||
        !decision.contains("snapshot_digest") ||
        !decision.contains("status") || !decision.at("status").is_string() ||
        !decision.contains("fallback_reason") ||
        !decision.at("fallback_reason").is_string() ||
        !decision.contains("selected_assignments") ||
        !decision.at("selected_assignments").is_array())
      throw std::invalid_argument("V4 placement decision is incomplete");
    const auto& decisionSnapshot = decision.at("snapshot_digest");
    if ((!proposal.context.placementCandidateDigest.empty() ||
         decision.contains("candidate_digest")) &&
        (!decision.contains("candidate_digest") ||
         decision.at("candidate_digest") != proposal.context.placementCandidateDigest ||
         !digest(proposal.context.placementCandidateDigest)))
      throw std::invalid_argument("V4 decision is not bound to the placement candidate");
    if (proposal.context.placementObservationSnapshotDigest.empty()) {
      if (!decisionSnapshot.is_null() ||
          decision.at("status").get<std::string>() != "BASELINE_FALLBACK")
        throw std::invalid_argument("V4 fallback decision has an invalid snapshot binding");
    }
    else if (!decisionSnapshot.is_string() ||
             decisionSnapshot.get<std::string>() !=
               proposal.context.placementObservationSnapshotDigest) {
      throw std::invalid_argument("V4 decision is not bound to the admitted snapshot");
    }
    const auto status = decision.at("status").get<std::string>();
    const auto fallbackReason = decision.at("fallback_reason").get<std::string>();
    if ((status == "SCORED" && !fallbackReason.empty()) ||
        (status == "BASELINE_FALLBACK" && fallbackReason.empty()) ||
        (status != "SCORED" && status != "BASELINE_FALLBACK") ||
        decision.at("selected_assignments").size() != chosenRoles.size())
      throw std::invalid_argument("V4 decision status or assignment cover is invalid");
    std::set<std::string> decisionRoles;
    for (const auto& item : decision.at("selected_assignments")) {
      if (!item.is_object() || !item.contains("role_key") ||
          !item.at("role_key").is_string() || !item.contains("provider") ||
          !item.at("provider").is_string() || !item.contains("device") ||
          !item.at("device").is_string() || !item.contains("backend") ||
          !item.at("backend").is_string())
        throw std::invalid_argument("V4 decision assignment row is invalid");
      const auto key = item.at("role_key").get<std::string>();
      const auto assigned = proposal.providerByRole.find(key);
      const auto selectedRole = std::find_if(chosenRoles.begin(), chosenRoles.end(),
        [&key] (const auto& role) { return role->selectedRole == key; });
      const auto device = selectedRole == chosenRoles.end() ||
          (*selectedRole)->deviceSet.empty() ? std::string("cpu") :
          (*selectedRole)->deviceSet.front();
      if (!decisionRoles.insert(key).second || assigned == proposal.providerByRole.end() ||
          selectedRole == chosenRoles.end() ||
          item.at("provider").get<std::string>() != assigned->second ||
          item.at("device").get<std::string>() != device ||
          item.at("backend").get<std::string>() != (*selectedRole)->backend)
        throw std::invalid_argument("V4 decision assignment differs from proposal");
    }
  }
}

} // namespace

void validateNativeRolePlacement(const NativeRolePlacementProposalV3& proposal,
  const std::vector<NativeSelectionRoleV3>& preparedRoles,
  const std::vector<NativeAdmittedOfferV3>& offers, std::uint64_t nowMs)
{
  validateRolePlacementReferences(proposal, roleReferences(preparedRoles), roleReferences(proposal.roles),
    offers, nowMs, true);
}

void validateNativeRolePlacementWithFixedCore(const NativeRolePlacementProposalV3& proposal,
  const std::vector<NativeSelectionRoleV3>& preparedRoles, const NativeFixedPlacementCoreV1& fixed,
  const std::vector<NativeAdmittedOfferV3>& offers, std::uint64_t nowMs)
{
  bool structurallyKnown = proposal.roles.size() == fixed.roles().size();
  for (const auto& role : proposal.roles) {
    const auto found = fixed.roles().find(role.selectedRole);
    if (found == fixed.roles().end() || !digest(role.recipeDigest) || !digest(role.modelManifestDigest) ||
        role.materializedRole != found->second.materializedRole ||
        !nativeSelectionRoleContractsEqualExceptCertificatesV3(role, found->second, true, true)) {
      structurallyKnown = false;
      break;
    }
  }
  validateRolePlacementReferences(proposal, roleReferences(preparedRoles), roleReferences(proposal.roles),
    offers, nowMs, !structurallyKnown);
}

void validateNativePublishedRolePlacement(const NativeRolePlacementProposalV3& proposal,
  const NativeFixedPlacementCoreV1& fixed, const std::vector<NativeAdmittedOfferV3>& offers, std::uint64_t nowMs)
{
  RoleReferences published;
  published.reserve(proposal.roles.size());
  for (const auto& role : proposal.roles) published.push_back(&fixed.roles().at(role.selectedRole));
  validateRolePlacementReferences(proposal, published, published, offers, nowMs, false);
}

namespace {

constexpr const char* V4_POLICY_VERSION = "role-dag-beam-v1";

struct V4SearchBudgetDeadline {};

void requireV4SearchActive(const ExtensionControl* control)
{
  if (!control)
    return;
  if (control->cancelled && control->cancelled())
    throw std::runtime_error("cooperative extension cancelled");
  if (control->deadline != std::chrono::steady_clock::time_point{} &&
      std::chrono::steady_clock::now() >= control->deadline)
    throw V4SearchBudgetDeadline{};
}

std::optional<std::uint64_t> jsonUnsigned(const NativeJson& value)
{
  if (value.is_number_unsigned())
    return value.get<std::uint64_t>();
  if (value.is_number_integer()) {
    const auto number = value.get<std::int64_t>();
    if (number >= 0)
      return static_cast<std::uint64_t>(number);
  }
  return std::nullopt;
}

std::optional<double> jsonNonnegativeNumber(const NativeJson& value)
{
  if (!value.is_number())
    return std::nullopt;
  const auto number = value.get<double>();
  if (!std::isfinite(number) || number < 0.0)
    return std::nullopt;
  return number;
}

std::optional<double> jsonPositiveNumber(const NativeJson& value)
{
  const auto number = jsonNonnegativeNumber(value);
  return number && *number > 0.0 ? number : std::nullopt;
}

/** Default wire/payload expansion when no signed wire byte count is present. */
constexpr double V4_DEFAULT_WIRE_OVERHEAD_RATIO = 1.31;
/** Loss ratios above this cap are treated as this cap, so the retransmission
 * denominator `1 - p` stays positive and bounded in request-cost-v2. */
constexpr double V4_SEGMENT_LOSS_CAP = 0.9;
/** Expected retransmission attempts per lost segment (one timeout epoch). */
constexpr double V4_RETRANSMIT_COST_FACTOR = 1.0;
/** Floor for the per-loss retransmission backoff term. */
constexpr double V4_MIN_RETRANSMIT_RTT_MS = 1.0;
/** Tensor segment payload used when the offer does not advertise its own. */
constexpr std::uint64_t V4_DEFAULT_TENSOR_SEGMENT_PAYLOAD_BYTES = 7000;
/** Payload carried by one warmed probe train segment. */
constexpr std::uint64_t V4_PROBE_SEGMENT_PAYLOAD_BYTES = 4096;

struct V4MeasuredRate
{
  bool isPoint = false;
  double mbps = 0.0;
  std::string method;
  std::uint64_t capturedAtMs = 0;
  std::string sampleDigest;
  // request-cost-v2 network evidence, read from the same signed observation row.
  double wireOverheadRatio = V4_DEFAULT_WIRE_OVERHEAD_RATIO;
  double lossRatio = 0.0;
  std::optional<double> rttP90Ms;
  std::optional<double> rttJitterP90Ms;
  std::uint64_t wireBytes = 0;
  std::uint64_t payloadBytes = 0;
  std::uint64_t segmentCount = 0;
};

struct V4ProbeRttStats
{
  std::optional<double> p90Ms;
  std::optional<double> burstJitterP90Ms;
};

/** Nearest-rank P90 of the signed probe RTT samples, plus the burst-only P90
 * jitter spread when barrier-wait subtraction applies. Returns empty optionals
 * when the row carries no valid sample, so the caller falls back to observed RTT. */
V4ProbeRttStats v4ProbeRttStats(const NativeJson& row)
{
  V4ProbeRttStats stats;
  if (!row.contains("probe_rtt_ms") || !row.at("probe_rtt_ms").is_array())
    return stats;
  std::vector<double> values;
  for (const auto& item : row.at("probe_rtt_ms")) {
    const auto value = jsonPositiveNumber(item);
    if (value)
      values.push_back(*value);
  }
  if (values.empty())
    return stats;
  // In a barrier-released warmed train, raw probe_rtt_ms[i] for burst segments
  // includes waiting for the trigger Interest (last segment) to be sent. When
  // matching interest gaps are present and every burst RTT strictly exceeds its
  // trigger wait, subtract that wait and exclude the report segment's extra
  // signing work. Every remaining burst segment still shares the source's fixed
  // barrier validation latency, so burstJitterP90Ms = P90(adjusted) - min(adjusted)
  // cancels that bias while preserving real network jitter. Leave unrelated
  // synthetic fixtures untouched.
  bool barrierAdjusted = false;
  if (values.size() >= 2 && row.contains("probe_interest_gaps_ms") &&
      row.at("probe_interest_gaps_ms").is_array() &&
      row.at("probe_interest_gaps_ms").size() == values.size() - 1) {
    std::vector<double> gaps;
    gaps.reserve(values.size() - 1);
    bool gapsValid = true;
    for (const auto& item : row.at("probe_interest_gaps_ms")) {
      const auto value = jsonPositiveNumber(item);
      if (!value) {
        gapsValid = false;
        break;
      }
      gaps.push_back(*value);
    }
    if (gapsValid) {
      const std::size_t burstCount = values.size() - 1;
      std::vector<double> waitForTrigger(burstCount, 0.0);
      double suffix = 0.0;
      for (std::size_t i = burstCount; i-- > 0;) {
        suffix += gaps[i];
        waitForTrigger[i] = suffix;
      }
      bool allExceedWait = true;
      for (std::size_t i = 0; i < burstCount; ++i) {
        if (values[i] <= waitForTrigger[i]) {
          allExceedWait = false;
          break;
        }
      }
      if (allExceedWait) {
        std::vector<double> adjusted;
        adjusted.reserve(burstCount);
        for (std::size_t i = 0; i < burstCount; ++i)
          adjusted.push_back(values[i] - waitForTrigger[i]);
        values.swap(adjusted);
        barrierAdjusted = true;
      }
    }
  }
  std::sort(values.begin(), values.end());
  const auto rank = static_cast<std::size_t>(
    std::ceil(0.9 * static_cast<double>(values.size())));
  const double p90 = values[std::min(rank == 0 ? 0 : rank - 1, values.size() - 1)];
  stats.p90Ms = p90;
  if (barrierAdjusted)
    stats.burstJitterP90Ms = std::max(0.0, p90 - values.front());
  return stats;
}

/** Wire/payload expansion of one signed observation row. `wire_bytes` wins;
 * `sum(probe_data_wire_bytes)` is the C13 fallback; no wire evidence falls back
 * to the documented 1.31 prior. */
double v4WireOverheadRatio(const NativeJson& row)
{
  std::uint64_t wire = 0;
  if (row.contains("wire_bytes")) {
    const auto value = jsonUnsigned(row.at("wire_bytes"));
    if (value)
      wire = *value;
  }
  if (wire == 0 && row.contains("probe_data_wire_bytes") &&
      row.at("probe_data_wire_bytes").is_array()) {
    for (const auto& item : row.at("probe_data_wire_bytes")) {
      const auto value = jsonUnsigned(item);
      if (value && *value <= std::numeric_limits<std::uint64_t>::max() - wire)
        wire += *value;
    }
  }
  const auto payload = row.contains("payload_bytes") ?
    jsonUnsigned(row.at("payload_bytes")) : std::nullopt;
  if (wire == 0 || !payload || *payload == 0)
    return V4_DEFAULT_WIRE_OVERHEAD_RATIO;
  return std::max(1.0, static_cast<double>(wire) / static_cast<double>(*payload));
}

/** Loss ratio of one signed observation row: timeout plus NACK count over the
 * segments the sender transmitted. Bounded to the retransmission cap. */
double v4LossRatio(const NativeJson& row)
{
  const auto counter = [&](const char* field) -> std::uint64_t {
    return row.contains(field) ? jsonUnsigned(row.at(field)).value_or(0) : 0;
  };
  const auto lost = counter("timeout_count") + counter("nack_count");
  if (lost == 0)
    return 0.0;
  std::uint64_t segments = 0;
  for (const auto* field : {"probe_segments_sent", "received_segments"}) {
    if (!row.contains(field))
      continue;
    const auto value = jsonUnsigned(row.at(field));
    if (value && *value != 0) {
      segments = *value;
      break;
    }
  }
  if (segments == 0) {
    const auto payload = row.contains("payload_bytes") ?
      jsonUnsigned(row.at("payload_bytes")) : std::nullopt;
    if (payload && *payload != 0)
      segments = (*payload + V4_PROBE_SEGMENT_PAYLOAD_BYTES - 1) /
        V4_PROBE_SEGMENT_PAYLOAD_BYTES;
  }
  return std::clamp(static_cast<double>(lost) /
                      static_cast<double>(std::max<std::uint64_t>(1, segments)),
                    0.0, V4_SEGMENT_LOSS_CAP);
}

/** The signed payload/elapsed goodput of a non-measured observation row.
 * Mirrors the OfferV4 check that the published rate equals payload over elapsed. */
std::optional<double> v4RowSpanGoodput(const NativeJson& row)
{
  if (!row.contains("payload_bytes") || !row.contains("elapsed_ms") ||
      !row.contains("goodput_mbps"))
    return std::nullopt;
  const auto payload = jsonUnsigned(row.at("payload_bytes"));
  const auto elapsed = jsonPositiveNumber(row.at("elapsed_ms"));
  const auto goodput = jsonPositiveNumber(row.at("goodput_mbps"));
  if (!payload || *payload == 0 || !elapsed || !goodput)
    return std::nullopt;
  const auto expected = static_cast<double>(*payload) * 8.0 / (*elapsed * 1000.0);
  if (!std::isfinite(expected) ||
      std::abs(expected - *goodput) > std::max(1e-9, expected * 1e-6))
    return std::nullopt;
  return goodput;
}

/** Key used to pick the newest valid observation within one tier. */
bool v4NewerObservation(const V4MeasuredRate& candidate, const V4MeasuredRate& current)
{
  return candidate.capturedAtMs > current.capturedAtMs ||
    (candidate.capturedAtMs == current.capturedAtMs &&
     candidate.sampleDigest < current.sampleDigest);
}

std::optional<V4MeasuredRate> findV4MeasuredRate(
  const NativeJson& snapshot, const std::string& src, const std::string& dst,
  std::uint64_t nowMs, bool extended = false);

/** request-cost-v2 reachable three-tier sampling (C10).
 *
 * Tier 1 is the fully trusted packet-train rate and keeps the exact legacy
 * validation. Tier 2 is a complete, signature-valid ACTIVE_PROBE_GOODPUT whose
 * train rate is UNKNOWN under loss or jitter; it falls back to the verified
 * payload/elapsed goodput of the same row. Tier 3 is a fresh signed DATA_FETCH.
 * Every tier also extracts wire overhead, loss ratio and RTT P90 from that same
 * row for the additive transfer model. */
std::optional<V4MeasuredRate> findV4MeasuredRateV2(
  const NativeJson& snapshot, const std::string& src, const std::string& dst,
  std::uint64_t nowMs)
{
  if (!snapshot.contains("eligible_link_observations") ||
      !snapshot.at("eligible_link_observations").is_array())
    return std::nullopt;
  // Tier 1: reuse the legacy validator, then attach the row's network evidence.
  if (auto tier1 = findV4MeasuredRate(snapshot, src, dst, nowMs)) {
    for (const auto& entry : snapshot.at("eligible_link_observations")) {
      if (!entry.is_object() || !entry.contains("row") || !entry.at("row").is_object())
        continue;
      const auto& row = entry.at("row");
      if (row.value("kind", std::string{}) != "ACTIVE_PROBE_GOODPUT" ||
          row.value("src_peer", std::string{}) != src ||
          row.value("dst_peer", std::string{}) != dst ||
          row.value("source_digest", std::string{}) != tier1->sampleDigest)
        continue;
      tier1->wireOverheadRatio = v4WireOverheadRatio(row);
      tier1->lossRatio = v4LossRatio(row);
      const auto rttStats = v4ProbeRttStats(row);
      tier1->rttP90Ms = rttStats.p90Ms;
      tier1->rttJitterP90Ms = rttStats.burstJitterP90Ms;
      break;
    }
    return tier1;
  }
  std::optional<V4MeasuredRate> bestSpan;
  std::optional<V4MeasuredRate> bestFetch;
  for (const auto& entry : snapshot.at("eligible_link_observations")) {
    if (!entry.is_object() || !entry.contains("row") || !entry.at("row").is_object())
      continue;
    const auto& row = entry.at("row");
    const auto kind = row.value("kind", std::string{});
    if (kind != "ACTIVE_PROBE_GOODPUT" && kind != "DATA_FETCH")
      continue;
    if (row.value("src_peer", std::string{}) != src ||
        row.value("dst_peer", std::string{}) != dst ||
        row.value("direction_semantics", std::string{}) != "PAYLOAD_SOURCE_TO_RECEIVER")
      continue;
    if (!row.contains("captured_at_ms") || !row.contains("expires_at_ms")) {
      continue;
    }
    const auto captured = jsonUnsigned(row.at("captured_at_ms"));
    const auto expires = jsonUnsigned(row.at("expires_at_ms"));
    if (!captured || !expires || *captured == 0 || *captured > nowMs ||
        *expires <= nowMs || *captured >= *expires)
      continue;
    const auto digestValue = row.value("source_digest", std::string{});
    if (!digest(digestValue))
      continue;
    const auto spanRate = v4RowSpanGoodput(row);
    if (!spanRate)
      continue;
    V4MeasuredRate candidate;
    candidate.capturedAtMs = *captured;
    candidate.sampleDigest = digestValue;
    candidate.wireOverheadRatio = v4WireOverheadRatio(row);
    candidate.lossRatio = v4LossRatio(row);
    const auto rttStats = v4ProbeRttStats(row);
    candidate.rttP90Ms = rttStats.p90Ms;
    candidate.rttJitterP90Ms = rttStats.burstJitterP90Ms;
    if (kind == "ACTIVE_PROBE_GOODPUT") {
      // Tier 2: complete and signature-valid, but the train estimator returned
      // UNKNOWN; the verified span goodput is still a usable observation.
      if ((entry.value("source_kind", std::string{}) == "TARGETED_RESPONSE" &&
           row.value("probe_profile_validated", NativeJson(false)) != true) ||
          row.value("probe_rate_status", std::string{}) != "UNKNOWN" ||
          row.value("probe_complete", NativeJson(false)) != true ||
          jsonUnsigned(row.value("probe_segments_sent", NativeJson(nullptr))) !=
            std::optional<std::uint64_t>(ndn_service_framework::NETWORK_PROBE_WARMED_SEGMENTS) ||
          row.value("probe_signature_valid", NativeJson(false)) != true ||
          row.value("probe_source_timing_validated", NativeJson(false)) != true ||
          row.value("probe_profile_digest", NativeJson(nullptr)) !=
            ndn_service_framework::NETWORK_PROBE_TRAIN_PROFILE_DIGEST ||
          !row.value("probe_train_goodput_mbps", NativeJson(nullptr)).is_null())
        continue;
      candidate.mbps = *spanRate;
      candidate.method = "PROBE_SPAN_GOODPUT";
      if (!bestSpan || v4NewerObservation(candidate, *bestSpan))
        bestSpan = std::move(candidate);
    }
    else {
      candidate.mbps = *spanRate;
      candidate.method = "DATA_FETCH";
      candidate.isPoint = true;
      if (!bestFetch || v4NewerObservation(candidate, *bestFetch))
        bestFetch = std::move(candidate);
    }
  }
  if (bestSpan)
    return bestSpan;
  return bestFetch;
}

std::optional<V4MeasuredRate> findV4MeasuredRate(
  const NativeJson& snapshot, const std::string& src, const std::string& dst,
  std::uint64_t nowMs, bool extended)
{
  if (extended)
    return findV4MeasuredRateV2(snapshot, src, dst, nowMs);
  if (!snapshot.contains("eligible_link_observations") ||
      !snapshot.at("eligible_link_observations").is_array())
    return std::nullopt;
  for (const auto* wantedKind : {"ACTIVE_PROBE_GOODPUT"}) {
    std::optional<V4MeasuredRate> best;
    for (const auto& entry : snapshot.at("eligible_link_observations")) {
      if (!entry.is_object() || !entry.contains("row") || !entry.at("row").is_object())
        continue;
      const auto& row = entry.at("row");
      // Observation only: name why a row for this exact edge is unusable, so a
      // run can tell an absent observation from a rejected one. Bounded, and no
      // rate, decision or criterion changes.
      const bool edgeMatches = row.value("kind", std::string{}) == wantedKind &&
        row.value("src_peer", std::string{}) == src &&
        row.value("dst_peer", std::string{}) == dst;
      const auto note = [&] (const char* reason) {
        static std::size_t logged = 0;
        if (!edgeMatches || logged >= 8) return;
        ++logged;
        logRuntimeEvidence("NDNSF_DI_V4_RATE_ROW_REJECTED src=" + src + " dst=" + dst +
          " reason=" + reason);
      };
      if (!edgeMatches) continue;
      if (!row.contains("captured_at_ms") || !row.contains("expires_at_ms") ||
          !row.contains("probe_train_goodput_mbps") || !row.contains("payload_bytes") ||
          !row.contains("elapsed_ms")) {
        note("missing-required-field");
        continue;
      }
      const auto captured = jsonUnsigned(row.at("captured_at_ms"));
      const auto expires = jsonUnsigned(row.at("expires_at_ms"));
      const auto bytes = jsonUnsigned(row.at("payload_bytes"));
      const auto elapsed = jsonPositiveNumber(row.at("elapsed_ms"));
      const auto rate = jsonPositiveNumber(row.at("probe_train_goodput_mbps"));
      if (!captured || !expires || *captured == 0 || *captured > nowMs ||
          *expires <= nowMs || *captured >= *expires || !bytes || *bytes == 0 ||
          !elapsed || !rate) {
        note("stale-or-nonpositive-measurement");
        continue;
      }
      if (wantedKind == std::string("ACTIVE_PROBE_GOODPUT")) {
        if (!row.contains("probe_complete") || !row.at("probe_complete").is_boolean() ||
            !row.at("probe_complete").get<bool>() ||
            jsonUnsigned(row.value("probe_segments_sent", NativeJson(nullptr))) !=
              std::optional<std::uint64_t>(ndn_service_framework::NETWORK_PROBE_WARMED_SEGMENTS) ||
            !row.contains("probe_profile_digest") ||
            !row.at("probe_profile_digest").is_string() ||
            row.at("probe_profile_digest") != ndn_service_framework::NETWORK_PROBE_TRAIN_PROFILE_DIGEST ||
            row.value("probe_signature_valid", NativeJson(false)) != true ||
            row.value("probe_source_timing_validated", NativeJson(false)) != true ||
            (row.value("probe_rate_status", NativeJson(nullptr)) != "MEASURED_GOODPUT" &&
             row.value("probe_rate_status", NativeJson(nullptr)) != "CONSERVATIVE_BOUND")) {
          note("probe-validity-or-rate-status");
          continue;
        }
        const auto arrivals = row.value("probe_data_arrival_gaps_ms", NativeJson(nullptr));
        const auto source = row.value("probe_source_send_gaps_ms", NativeJson(nullptr));
        if (!arrivals.is_array() || arrivals.size() != ndn_service_framework::NETWORK_PROBE_WARMED_SEGMENTS - 1 ||
            !source.is_array() || source.size() != ndn_service_framework::NETWORK_PROBE_WARMED_SEGMENTS - 2) {
          note("probe-gap-array-shape");
          continue;
        }
        ndn_service_framework::NetworkProbeArrivalGaps arrivalValues{};
        ndn_service_framework::NetworkProbeSourceGaps sourceValues{};
        bool valid = true;
        for (std::size_t i = 0; i < arrivalValues.size(); ++i) {
          const auto value = jsonPositiveNumber(arrivals[i]);
          if (!value) { valid = false; break; }
          arrivalValues[i] = *value;
        }
        for (std::size_t i = 0; i < sourceValues.size() && valid; ++i) {
          const auto value = jsonNonnegativeNumber(source[i]);
          if (!value) { valid = false; break; }
          sourceValues[i] = *value;
        }
        if (!valid) {
          note("probe-gap-values");
          continue;
        }
        const auto rateStatus = row.value("probe_rate_status", std::string{});
        if (rateStatus == "CONSERVATIVE_BOUND") {
          // A rejected train's published rate is the conservative bound derived
          // from its span; it is never a measured goodput, and the estimator
          // rightly reports it as unknown. Verify it equals the bound.
          const auto bound = ndn_service_framework::conservativeWarmedNetworkProbeTrainRateBound(
            arrivalValues, sourceValues,
            ndn_service_framework::NETWORK_PROBE_WARMED_PAYLOAD_BYTES, true);
          if (bound <= 0.0 ||
              std::abs(*rate - bound) > std::max(1e-9, bound * 1e-6))
            continue;
        }
        else {
          const auto estimate = ndn_service_framework::estimateWarmedNetworkProbeTrainRate(
            arrivalValues, sourceValues,
            ndn_service_framework::NETWORK_PROBE_WARMED_PAYLOAD_BYTES, true);
          if (estimate.status != ndn_service_framework::NetworkProbeRateStatus::MeasuredGoodput ||
              std::abs(*rate - estimate.goodputMbps) > std::max(1e-9, estimate.goodputMbps * 1e-6))
            continue;
        }
      }
      const auto digestValue = row.value("source_digest", std::string{});
      if (!digest(digestValue))
        continue;
      V4MeasuredRate candidate;
      candidate.mbps = *rate;
      candidate.method = wantedKind;
      candidate.isPoint = row.value("probe_rate_status", NativeJson(nullptr)) == "MEASURED_GOODPUT";
      candidate.capturedAtMs = *captured;
      candidate.sampleDigest = digestValue;
      if (!best || candidate.capturedAtMs > best->capturedAtMs ||
          (candidate.capturedAtMs == best->capturedAtMs &&
           candidate.sampleDigest < best->sampleDigest))
        best = std::move(candidate);
    }
    if (best)
      return best;
  }
  return std::nullopt;
}

struct V4MeasuredRtt
{
  double milliseconds = 0.0;
  std::uint64_t capturedAtMs = 0;
  std::string sampleDigest;
};

std::optional<V4MeasuredRtt> findV4MeasuredRtt(
  const NativeJson& snapshot, const std::string& sourceProvider,
  const std::string& destinationProvider, std::uint64_t nowMs)
{
  if (!snapshot.contains("eligible_link_observations") ||
      !snapshot.at("eligible_link_observations").is_array() ||
      !snapshot.contains("provider_offers") ||
      !snapshot.at("provider_offers").is_array())
    return std::nullopt;

  std::map<std::string, std::string> bootByProvider;
  for (const auto& offer : snapshot.at("provider_offers")) {
    if (offer.is_object() && offer.contains("provider") &&
        offer.at("provider").is_string() && offer.contains("boot_epoch") &&
        offer.at("boot_epoch").is_string())
      bootByProvider.emplace(offer.at("provider").get<std::string>(),
                             offer.at("boot_epoch").get<std::string>());
  }
  const auto observerBoot = bootByProvider.find(destinationProvider);
  const auto targetBoot = bootByProvider.find(sourceProvider);
  if (observerBoot == bootByProvider.end() || targetBoot == bootByProvider.end())
    return std::nullopt;

  std::optional<V4MeasuredRtt> best;
  for (const auto& entry : snapshot.at("eligible_link_observations")) {
    if (!entry.is_object() ||
        entry.value("reported_by", std::string{}) != destinationProvider ||
        !entry.contains("row") || !entry.at("row").is_object())
      continue;
    const auto& row = entry.at("row");
    if (row.value("kind", std::string{}) != "ACTIVE_PROBE_RTT" ||
        row.value("src_peer", std::string{}) != destinationProvider ||
        row.value("dst_peer", std::string{}) != sourceProvider ||
        row.value("direction_semantics", std::string{}) !=
          "REQUESTER_RESPONDER_ROUND_TRIP" ||
        row.value("observer_peer", std::string{}) != destinationProvider ||
        row.value("observer_boot_epoch", std::string{}) != observerBoot->second ||
        row.value("src_boot_epoch", std::string{}) != observerBoot->second ||
        row.value("dst_boot_epoch", std::string{}) != targetBoot->second ||
        !row.contains("captured_at_ms") || !row.contains("expires_at_ms") ||
        !row.contains("rtt_ms"))
      continue;
    const auto captured = jsonUnsigned(row.at("captured_at_ms"));
    const auto expires = jsonUnsigned(row.at("expires_at_ms"));
    const auto rtt = jsonPositiveNumber(row.at("rtt_ms"));
    const auto sampleDigest = row.value("source_digest", std::string{});
    if (!captured || !expires || *captured == 0 || *captured > nowMs ||
        *expires <= nowMs || *captured >= *expires || !rtt ||
        !digest(sampleDigest))
      continue;
    V4MeasuredRtt candidate{*rtt, *captured, sampleDigest};
    if (!best || candidate.capturedAtMs > best->capturedAtMs ||
        (candidate.capturedAtMs == best->capturedAtMs &&
         candidate.sampleDigest < best->sampleDigest))
      best = std::move(candidate);
  }
  return best;
}

std::optional<double> requesterAckRttMs(
  const NativeJson& snapshot, const std::string& provider,
  const std::string& bootEpoch, std::uint64_t nowMs)
{
  if (!snapshot.contains("requester_provider_samples") ||
      !snapshot.at("requester_provider_samples").is_array())
    return std::nullopt;
  for (const auto& row : snapshot.at("requester_provider_samples")) {
    if (!row.is_object() || row.value("provider", std::string{}) != provider ||
        !row.contains("sample") || !row.at("sample").is_object())
      continue;
    const auto& sample = row.at("sample");
    if (sample.value("kind", std::string{}) != "ACK_RTT" ||
        sample.value("provider", std::string{}) != provider ||
        sample.value("peer_boot_epoch", std::string{}) != bootEpoch ||
        !sample.contains("observed_at_ms") || !sample.contains("rtt_ms"))
      continue;
    const auto captured = jsonUnsigned(sample.at("observed_at_ms"));
    const auto rtt = jsonPositiveNumber(sample.at("rtt_ms"));
    if (captured && *captured != 0 && *captured <= nowMs &&
        nowMs - *captured <= MAX_REQUESTER_SAMPLE_AGE_MS && rtt)
      return rtt;
  }
  return std::nullopt;
}

struct V4RoleChoice
{
  Cost v3Choice;
  std::string provider;
  std::string device;
  std::string backend;
};

using V4Assignment = std::map<std::string, V4RoleChoice>;

struct V4BeamState
{
  V4Assignment assignments;
  bool rankOnly = false;
  double prediction = 0;
  std::set<std::string> usedProviders;
  std::set<std::pair<std::string, std::string>> usedDevices;
  std::map<std::string, ProviderResourceUsage> resourceUsageByProvider;
};

struct V4RoleEdge
{
  std::string producerRole;
  std::string consumerRole;
  std::uint64_t bytes = 0;
  bool bytesKnown = false;
  std::string operationKind;
  std::optional<std::uint64_t> decodeBytes;
};

/** Per-role request-cost-v2 cost inputs resolved once in the evaluation loop. */
struct V4V2RoleCost
{
  const NativePlacementCalibration::Timing* timing = nullptr;
  NativePlacementCalibration::Compute compute;
  /** Calibrated preparation time of the observed residency tier. */
  double prepareMs = 0.0;
  /** Queue wait of this role, never amortized by expected turns. */
  double waitMs = 0.0;
  /** Calibrated thread count divided by the Provider's effective CPU quota
   * scale; one when calibration and Provider match unthrottled. */
  double cpuMultiplier = 1.0;
  double embeddingMs = 0.0;
  double headMs = 0.0;
  double tpSyncMs = 0.0;
  bool tensorParallel = false;
  double quotaScale = 1.0;
  std::uint64_t providerThreads = 1;
};

struct V4CostModel
{
  bool enabled = false;
  std::map<std::string, V4V2RoleCost> roles;
  std::uint64_t expectedTurns = 1;
};

struct V4AssignmentEvaluation
{
  bool scoreable = true;
  std::string reason;
  double controlPathMs = 0.0;
  double dataFlowCriticalPathMs = 0.0;
  const NativeStepSlotSpec* unpricedSlot = nullptr;
  double prepareMs = 0.0;
  double prefillMs = 0.0;
  double decodeMs = 0.0;
  double scoreMs = 0.0;
  // request-cost-v2 only: unamortized preparation and wait are reported
  // separately. `prepareMs` holds the unamortized Provider preparation.
  double providerPrepareMs = 0.0;
  double providerWaitMs = 0.0;
  std::uint64_t expectedTurns = 1;
  std::string waitSource;
  std::uint64_t queueDepthSum = 0;
  bool queueDepthComplete = true;
  std::size_t unknownWaitCount = 0;
  std::vector<std::pair<std::string, std::string>> missingGoodputEdges;
  std::vector<std::pair<std::string, std::string>> missingRttEdges;
  std::optional<double> peerRttMaxMs;
  std::vector<NativeJson> roleCosts;
  std::vector<NativeJson> edgeCosts;
};

void makeUnscoreable(V4AssignmentEvaluation& evaluation, const std::string& reason)
{
  evaluation.scoreable = false;
  if (evaluation.reason.empty())
    evaluation.reason = reason;
}

std::optional<std::uint64_t>
stepBundleBytes(const NativeStepSlotSpec& slot, std::uint64_t sequence,
                const NativePlacementCostInput& input)
{
  try {
    std::vector<std::int64_t> shape;
    for (const auto& dim : slot.shape) {
      if (const auto* fixed = std::get_if<std::int64_t>(&dim)) {
        if (*fixed <= 0) return std::nullopt;
        shape.push_back(*fixed);
      }
      else {
        const auto& variable = std::get<std::string>(dim);
        // Hybrid source ports keep ONNX dimension names. Only the current
        // input length is known here, never the total or past KV length.
        if (variable == "batch" || variable == "batch_size")
          shape.push_back(1);
        else if ((variable == "sequence" || variable == "sequence_length") &&
                 sequence > 0 && sequence <= INT64_MAX)
          shape.push_back(static_cast<std::int64_t>(sequence));
        else {
          const auto fact = input.elementsPerToken.find({slot.producerStepId, slot.producerSlotId});
          if (fact == input.elementsPerToken.end() || !sequence || !fact->second ||
              sequence > INT64_MAX / fact->second)
            return std::nullopt;
          // Only the payload uses cardinality. The bundle includes the true wire rank.
          shape = {static_cast<std::int64_t>(sequence * fact->second)};
          break;
        }
      }
    }
    const auto bytes = tensorStorageByteSize(tensorElementTypeFromName(slot.dtype), shape);
    return tensorBundleEncodedSize({{slot.producerSlotId.size(), slot.shape.size(), bytes}});
  }
  catch (const std::exception&) {
    return std::nullopt;
  }
}

struct V4StepInputRef
{
  std::size_t producerIndex = 0;
  std::string producerUnitId;
  std::optional<std::uint64_t> prefillBytes;
  std::optional<std::uint64_t> decodeBytes;
  const NativeStepSlotSpec* slot = nullptr;
};

struct V4ScheduledStep
{
  std::size_t stepIndex = 0;
  std::string unitId;
  std::vector<V4StepInputRef> inputs;
};

struct V4StepSchedule
{
  bool unresolved = false;
  std::size_t stepCount = 0;
  std::vector<V4ScheduledStep> steps;
};

V4StepSchedule
buildV4StepSchedule(const NativeExecutionPlan& plan, const NativePlacementCostInput& input)
{
  V4StepSchedule schedule;
  schedule.stepCount = plan.steps.size();
  if (schedule.stepCount == 0)
    return schedule;
  std::unordered_map<std::string, std::size_t> indexById;
  indexById.reserve(schedule.stepCount);
  for (std::size_t i = 0; i < schedule.stepCount; ++i)
    indexById.emplace(plan.steps[i].stepId, i);
  std::vector<std::vector<V4StepInputRef>> resolvedInputs(schedule.stepCount);
  std::vector<std::uint8_t> missingProducer(schedule.stepCount, 0);
  for (std::size_t i = 0; i < schedule.stepCount; ++i) {
    const auto& step = plan.steps[i];
    resolvedInputs[i].reserve(step.inputSlots.size());
    for (const auto& slot : step.inputSlots) {
      if (slot.producerStepId.empty())
        continue;
      const auto found = indexById.find(slot.producerStepId);
      if (found == indexById.end()) {
        missingProducer[i] = 1;
        continue;
      }
      const auto producerIndex = found->second;
      const auto& producerUnitId = plan.steps[producerIndex].unitId;
      V4StepInputRef ref;
      ref.producerIndex = producerIndex;
      ref.producerUnitId = producerUnitId;
      ref.slot = &slot;
      if (producerUnitId != step.unitId) {
        ref.prefillBytes = stepBundleBytes(slot, input.inputTokens, input);
        ref.decodeBytes = stepBundleBytes(slot, 1, input);
      }
      resolvedInputs[i].push_back(std::move(ref));
    }
  }
  std::vector<std::uint8_t> done(schedule.stepCount, 0);
  schedule.steps.reserve(schedule.stepCount);
  std::size_t scheduled = 0;
  while (scheduled < schedule.stepCount) {
    const auto before = scheduled;
    for (std::size_t i = 0; i < schedule.stepCount; ++i) {
      if (done[i] || missingProducer[i])
        continue;
      const bool ready = std::all_of(resolvedInputs[i].begin(), resolvedInputs[i].end(),
        [&](const V4StepInputRef& ref) { return done[ref.producerIndex] != 0; });
      if (!ready)
        continue;
      done[i] = 1;
      ++scheduled;
      schedule.steps.push_back(V4ScheduledStep{
        i, plan.steps[i].unitId, std::move(resolvedInputs[i])});
    }
    if (scheduled == before) {
      schedule.unresolved = true;
      break;
    }
  }
  return schedule;
}

struct V4TransferTiming
{
  double totalMs = 0.0;
  double serializationMs = 0.0;
};

/** Schedule one prefill and one representative decode over the actual step
 * dependencies. A generation has a barrier at the sampled token, so subsequent
 * equal-shape decode epochs can be charged arithmetically. */
template<typename Transfer>
void
estimateRequestCost(const NativePlacementCostInput& input, const V4BeamState& state,
                    const std::map<std::string, const NativeSelectionRoleV3*>& roles,
                    const std::vector<std::string>& order, const std::vector<V4RoleEdge>& edges,
                    const std::map<std::string, double>& preparation, Transfer transfer,
                    V4AssignmentEvaluation& result, const ExtensionControl* control,
                    const V4CostModel* costModel = nullptr,
                    const V4StepSchedule* stepSchedule = nullptr)
{
  const bool v2Cost = costModel && costModel->enabled &&
    costModel->roles.size() == order.size();
  if (!input.plan || !input.calibration || input.inputTokens == 0 ||
      input.generatedTokens == 0 || !roles.count(input.outputRole) ||
      input.tokenName.empty() || input.tokenConsumers.empty()) {
    makeUnscoreable(result, "GENERATION_CONTRACT_UNKNOWN");
    return;
  }
  const auto& profile = *input.calibration;
  if (profile.sourceDigest != input.sourceDigest || profile.precision != input.precision ||
      profile.quantization != input.quantization || input.inputTokens > profile.maxInputTokens ||
      input.inputTokens > profile.maxContextTokens ||
      input.generatedTokens > profile.maxContextTokens - input.inputTokens)
    makeUnscoreable(result, "CALIBRATION_OUT_OF_DOMAIN");

  const auto& plan = *input.plan;
  std::map<std::string, std::size_t> operations;
  for (const auto& step : plan.steps) {
    if (step.iterations != 1 || !roles.count(step.unitId)) {
      makeUnscoreable(result, "STEP_TEMPLATE_UNSUPPORTED");
      return;
    }
    ++operations[step.unitId];
  }
  std::map<std::string, std::pair<double, double>> compute;
  std::map<std::string, double> prepared;
  for (const auto& role : order) {
    const auto& choice = state.assignments.at(role);
    const auto& contract = *roles.at(role);
    const auto degree = plan.degreeForRole(role);
    if (v2Cost) {
      const auto v2Role = costModel->roles.find(role);
      if (v2Role == costModel->roles.end() || !v2Role->second.timing ||
          !profile.supportsBackend(choice.backend) ||
          contract.layerEnd <= contract.layerBegin) {
        makeUnscoreable(result, "COMPUTE_BUCKET_UNKNOWN");
        continue;
      }
      const auto& timing = *v2Role->second.timing;
      const auto layers = static_cast<double>(contract.layerEnd - contract.layerBegin);
      const auto multiplier = v2Role->second.cpuMultiplier;
      // Each executed step recomputes the layers that role owns, so the
      // per-step compute is the total divided across the step count. TP
      // barrier cost is charged once per executed step; degree-1 pipeline
      // roles have no barrier. Fixed embedding/head terms are added below.
      const double steps = static_cast<double>(std::max<std::size_t>(1, operations[role]));
      const double tpSync = degree > 1 ? timing.tpSyncMs * multiplier : 0.0;
      compute[role] = {v2Role->second.compute.prefillMsPerLayer * (layers / steps) * multiplier + tpSync,
                       v2Role->second.compute.decodeMsPerLayer * (layers / steps) * multiplier + tpSync};
      continue;
    }

    const auto timing = profile.byDegree.find(degree);
    if (timing == profile.byDegree.end() || choice.backend != profile.backend ||
        contract.layerEnd <= contract.layerBegin) {
      makeUnscoreable(result, "COMPUTE_BUCKET_UNKNOWN");
      continue;
    }
    const auto layers = static_cast<double>(contract.layerEnd - contract.layerBegin);
    const auto perStep = layers / std::max<std::size_t>(1, operations[role]);
    compute[role] = {timing->second.prefillMsPerLayer * perStep,
                     timing->second.decodeMsPerLayer * perStep};
    prepared[choice.provider] += preparation.at(role);
  }
  if (v2Cost && !order.empty()) {
    // embedding runs once per prefill on every role of the first stage; head
    // runs once per prefill and once per decode token on every role of the last
    // stage (both ranks of a TP stage execute their shard). Both are scaled by
    // the Provider CPU quota multiplier. Without a stage layout, first and last
    // role stand in for the two stages.
    std::map<std::string, std::size_t> stageOfRole;
    for (std::size_t stage = 0; stage < plan.stageLayout.size(); ++stage)
      for (const auto& unit : plan.stageLayout[stage].unitRoleIds)
        stageOfRole.emplace(unit, stage);
    const std::optional<std::size_t> lastStage = plan.stageLayout.empty() ?
      std::nullopt : std::optional<std::size_t>(plan.stageLayout.size() - 1);
    const auto addFixed = [&](const std::string& role, bool firstStage, bool lastStageRole) {
      const auto v2Role = costModel->roles.find(role);
      if (v2Role == costModel->roles.end() || !v2Role->second.timing)
        return;
      const double multiplier = v2Role->second.cpuMultiplier;
      const double embedding = firstStage ? v2Role->second.embeddingMs : 0.0;
      const double head = lastStageRole ? v2Role->second.headMs : 0.0;
      compute[role].first += (embedding + head) * multiplier;
      compute[role].second += head * multiplier;
    };
    for (const auto& role : order) {
      if (lastStage) {
        const auto found = stageOfRole.find(role);
        if (found == stageOfRole.end())
          continue;
        addFixed(role, found->second == 0, found->second == *lastStage);
      }
      else {
        addFixed(role, role == order.front(), role == order.back());
      }
    }
  }

  const auto epoch = [&](bool decode) {
    const auto sequence = decode ? std::uint64_t{1} : input.inputTokens;
    std::map<std::string, double> ready, busy, sending, receiving;
    double end = 0.0;
    // A link observation measures the consumer pulling Data from the source.
    // Full-duplex NICs serialize wire transmission (T_ser) while overlapping
    // propagation/round-trip latency across concurrent peer transfers.
    const auto deliver = [&](const std::string& source, const std::string& target,
                             double produced, std::optional<std::uint64_t> bytes) {
      const auto& from = state.assignments.at(source).provider;
      const auto& to = state.assignments.at(target).provider;
      if (from == to) return produced;
      const auto repetitions = decode ? input.generatedTokens - 1 : 1;
      const auto timing = transfer(source, target, bytes, repetitions);
      const double ser = std::min(timing.totalMs, std::max(0.0, timing.serializationMs));
      const double latency = timing.totalMs - ser;
      const double txStart = std::max(produced, sending[from]);
      sending[from] = txStart + ser;
      const double arrival = std::max(txStart + latency, receiving[to]) + ser;
      receiving[to] = arrival;
      return arrival;
    };
    if (decode) {
      const auto bytes = tensorBundleEncodedSize({{input.tokenName.size(), 2, 8}});
      for (const auto& consumer : input.tokenConsumers) {
        if (!roles.count(consumer)) {
          makeUnscoreable(result, "FEEDBACK_ROLE_UNKNOWN");
          return 0.0;
        }
        const auto feedback = deliver(input.outputRole, consumer, 0.0, bytes);
        auto& when = busy[state.assignments.at(consumer).provider];
        when = std::max(when, feedback);
      }
    }
    const auto finish = [&](const std::string& key, const std::string& role, double after) {
      const auto& provider = state.assignments.at(role).provider;
      auto& available = busy[provider];
      available = std::max(available, after) +
                  (decode ? compute[role].second : compute[role].first);
      ready[key] = available;
      end = std::max(end, available);
    };
    if (plan.steps.empty()) {
      for (const auto& key : order) {
        double after = 0.0;
        for (const auto& edge : edges) {
          if (edge.consumerRole != key) continue;
          std::optional<std::uint64_t> bytes;
          if (decode)
            bytes = edge.decodeBytes;
          else if (edge.bytesKnown)
            bytes = edge.bytes;
          const auto upstream = ready.find(edge.producerRole);
          if (upstream == ready.end()) {
            makeUnscoreable(result, "UNORDERED_PIPELINE");
            return 0.0;
          }
          after = std::max(after, deliver(edge.producerRole, key, upstream->second, bytes));
        }
        finish(key, key, after);
      }
      return end;
    }
    if (!plan.steps.empty() && stepSchedule != nullptr) {
      if (stepSchedule->unresolved) {
        makeUnscoreable(result, "STEP_DEPENDENCY_UNRESOLVED");
        return 0.0;
      }
      std::vector<double> readyByIdx(stepSchedule->stepCount, 0.0);
      for (const auto& step : stepSchedule->steps) {
        requireV4SearchActive(control);
        double after = 0.0;
        for (const auto& ref : step.inputs) {
          std::optional<std::uint64_t> bytes;
          if (ref.producerUnitId != step.unitId) {
            bytes = decode ? ref.decodeBytes : ref.prefillBytes;
            if (!bytes && !result.unpricedSlot)
              result.unpricedSlot = ref.slot;
          }
          after = std::max(after, deliver(ref.producerUnitId, step.unitId,
                                          readyByIdx[ref.producerIndex], bytes));
        }
        const auto& provider = state.assignments.at(step.unitId).provider;
        auto& available = busy[provider];
        available = std::max(available, after) +
                    (decode ? compute[step.unitId].second : compute[step.unitId].first);
        readyByIdx[step.stepIndex] = available;
        end = std::max(end, available);
      }
      return end;
    }
    std::map<std::string, std::string> owners;
    for (const auto& step : plan.steps)
      owners.emplace(step.stepId, step.unitId);
    while (ready.size() < plan.steps.size()) {
      requireV4SearchActive(control);
      const auto before = ready.size();
      for (const auto& step : plan.steps) {
        if (ready.count(step.stepId) ||
            std::any_of(step.inputSlots.begin(), step.inputSlots.end(), [&](const auto& slot) {
              return !slot.producerStepId.empty() && !ready.count(slot.producerStepId);
            }))
          continue;
        double after = 0.0;
        for (const auto& slot : step.inputSlots) {
          if (slot.producerStepId.empty()) continue;
          const auto& source = owners.at(slot.producerStepId);
          std::optional<std::uint64_t> bytes;
          if (source != step.unitId) {
            bytes = stepBundleBytes(slot, sequence, input);
            if (!bytes && !result.unpricedSlot)
              result.unpricedSlot = &slot;
          }
          const auto received = deliver(source, step.unitId, ready.at(slot.producerStepId), bytes);
          after = std::max(after, received);
        }
        finish(step.stepId, step.unitId, after);
      }
      if (ready.size() == before) {
        makeUnscoreable(result, "STEP_DEPENDENCY_UNRESOLVED");
        return 0.0;
      }
    }
    return end;
  };
  double prepareMs = 0;
  double waitMs = 0;
  if (v2Cost) {
    // Per Provider, preparation and wait are sequential across the roles it
    // hosts; the assignment's critical path takes the slowest Provider. Only
    // preparation is amortized by expected turns; wait is never diluted.
    std::map<std::string, double> prepareByProvider, waitByProvider;
    for (const auto& role : order) {
      const auto row = costModel->roles.find(role);
      if (row == costModel->roles.end() || !row->second.timing) {
        makeUnscoreable(result, "COMPUTE_BUCKET_UNKNOWN");
        continue;
      }
      const auto& provider = state.assignments.at(role).provider;
      prepareByProvider[provider] += row->second.prepareMs;
      waitByProvider[provider] += row->second.waitMs;
    }
    for (const auto& [provider, value] : prepareByProvider)
      prepareMs = std::max(prepareMs, value);
    for (const auto& [provider, value] : waitByProvider)
      waitMs = std::max(waitMs, value);
    result.providerPrepareMs = prepareMs;
    result.providerWaitMs = waitMs;
    result.expectedTurns = std::max<std::uint64_t>(1, input.expectedTurns);
    result.prepareMs = prepareMs;
    result.prefillMs = epoch(false);
    result.decodeMs = input.generatedTokens > 1 ? epoch(true) : 0.0;
    const double amortized = prepareMs / static_cast<double>(result.expectedTurns);
    result.dataFlowCriticalPathMs = amortized + waitMs + result.prefillMs +
      result.decodeMs * (input.generatedTokens - 1) + profile.resultMs;
    result.scoreMs = result.controlPathMs + result.dataFlowCriticalPathMs;
    if (!std::isfinite(result.scoreMs) || result.scoreMs < 0 ||
        !std::isfinite(result.dataFlowCriticalPathMs))
      makeUnscoreable(result, "PLACEMENT_SCORE_OVERFLOW");
    return;
  }
  for (const auto& item : prepared)
    prepareMs = std::max(prepareMs, item.second);
  result.prepareMs = prepareMs;
  result.prefillMs = epoch(false);
  result.decodeMs = input.generatedTokens > 1 ? epoch(true) : 0.0;
  result.dataFlowCriticalPathMs = prepareMs + result.prefillMs +
    result.decodeMs * (input.generatedTokens - 1) + profile.resultMs;
  result.scoreMs = result.controlPathMs + result.dataFlowCriticalPathMs;
  if (!std::isfinite(result.scoreMs) || result.scoreMs < 0)
    makeUnscoreable(result, "PLACEMENT_SCORE_OVERFLOW");
}

std::optional<double>
residencyPreparationMs(const NativeJson& providerOffer, const NativeSelectionRoleV3& role,
                       const V4RoleChoice& choice, const std::string& manifest,
                       bool& exactLoaded, RoleResidencyTier* tier = nullptr,
                       std::optional<std::uint64_t>* missingBytes = nullptr)
{
  exactLoaded = false;
  if (tier)
    *tier = RoleResidencyTier::COLD;
  const auto& values = providerOffer.at("values");
  if (!values.contains("residency") || !values.at("residency").is_array())
    return std::nullopt;
  const auto expectedDevices = choice.device == "cpu" ?
    std::vector<std::string>{} : std::vector<std::string>{choice.device};
  // A portable cold offer may precede a hit on the chosen concrete backend.
  const NativeJson* best = nullptr;
  for (const auto& row : values.at("residency")) {
    if (!row.is_object() || row.value("artifact_digest", std::string{}) != role.artifactDigest ||
        row.value("role", std::string{}) != role.role ||
        row.value("rank", std::uint64_t{std::numeric_limits<std::uint64_t>::max()}) != role.rank ||
        row.value("model_manifest_digest", std::string{}) != manifest ||
        row.value("graph_digest", std::string{}) != role.graphDigest ||
        !(row.value("backend", std::string{}) == choice.backend ||
          row.value("backend", std::string{}) + "-cpu" == choice.backend ||
          row.value("backend", std::string{}) + "-cuda" == choice.backend) ||
        row.value("protection_epoch", std::string{}) != role.protectionEpoch ||
        !row.contains("device_set") || !row.at("device_set").is_array())
      continue;
    std::vector<std::string> devices;
    for (const auto& device : row.at("device_set")) {
      if (!device.is_string()) return std::nullopt;
      devices.push_back(device.get<std::string>());
    }
    const auto state = row.value("state", std::string{});
    const bool acquirable = state == "ABSENT_ACQUIRABLE" && row.value("acquirable", false);
    // The absence of a portable artifact is not tied to an execution device.
    if (devices != expectedDevices && !(acquirable && devices.empty()))
      continue;
    if (state == "EXACT_LOADED") {
      exactLoaded = true;
      if (tier)
        *tier = RoleResidencyTier::EXACT_LOADED;
      return 0.0;
    }
    if (state == "ASSEMBLED" || (!best && (acquirable || state == "CANONICAL_ONLY" ||
                                          state == "KNOWN_MISS")))
      best = &row;
  }
  if (!best)
    return std::nullopt;
  const auto load = best->contains("estimated_load_ms") ?
    jsonNonnegativeNumber(best->at("estimated_load_ms")) : std::nullopt;
  if (best->at("state") == "ASSEMBLED") {
    if (tier)
      *tier = RoleResidencyTier::ASSEMBLED;
    return load;
  }
  // A complete source still needs cold assembly. Keep source availability
  // independent of runner/recipe residency and of measured Repo rates.
  if (missingBytes && best->at("state") == "CANONICAL_ONLY" &&
      best->contains("missing_verified_bytes") && best->at("missing_verified_bytes") == 0)
    *missingBytes = 0;
  if (missingBytes && best->at("state") == "ABSENT_ACQUIRABLE" &&
      best->contains("missing_verified_bytes"))
    *missingBytes = jsonUnsigned(best->at("missing_verified_bytes"));
  const auto assembly = best->contains("estimated_assembly_ms") ?
    jsonNonnegativeNumber(best->at("estimated_assembly_ms")) : std::nullopt;
  if (!assembly || !load)
    return std::nullopt;
  const auto sum = *assembly + *load;
  return std::isfinite(sum) ? std::optional<double>(sum) : std::nullopt;
}

NativeJson assignmentRows(const V4BeamState& state,
                          const std::vector<NativeSelectionRoleV3>& orderedRoles,
                          const std::map<std::string, std::string>& keyByLogicalRole,
                          const V4AssignmentEvaluation* evaluation)
{
  auto rows = NativeJson::array();
  for (const auto& role : orderedRoles) {
    const auto key = keyByLogicalRole.at(role.role + "#" + std::to_string(role.rank));
    const auto selected = state.assignments.find(key);
    if (selected == state.assignments.end())
      continue;
    NativeJson row{{"role_key", key}, {"provider", selected->second.provider},
      {"device", selected->second.device}, {"backend", selected->second.backend}};
    if (evaluation) {
      const auto cost = std::find_if(evaluation->roleCosts.begin(), evaluation->roleCosts.end(),
        [&key] (const auto& item) { return item.value("role_key", std::string{}) == key; });
      if (cost != evaluation->roleCosts.end()) {
        row["preparation_ms"] = cost->at("preparation_ms");
        row["queue_wait_ms"] = cost->at("queue_wait_ms");
        row["queue_depth"] = cost->at("queue_depth");
        // request-cost-v2 role details (three-state preparation, wait source,
        // CPU scale and cold-capacity charges) are copied for decisions that
        // carry them; legacy decisions do not have these keys to copy.
        for (const auto* field : {"prepare_ms", "wait_ms", "wait_source", "residency_tier",
                                  "effective_cpu_scale", "cpu_time_multiplier",
                                  "calibrated_threads", "threads", "charged_host_bytes",
                                  "charged_staging_bytes", "compute_observed_at_ms",
                                  "prefill_ms_per_layer", "decode_ms_per_layer"}) {
          if (cost->contains(field))
            row[field] = cost->at(field);
        }
      }
    }
    rows.push_back(std::move(row));
  }
  return rows;
}

NativeJson makeV4Decision(
  const std::string& snapshotDigest, const std::string& status,
  const std::string& fallbackReason, std::size_t beamWidth,
  std::size_t maxStates, std::size_t statesExamined,
  const NativeJson& selectedAssignments,
  const V4AssignmentEvaluation* evaluation,
  const NativeJson& trainEstimates, const std::string& scoreMode)
{
  const auto nullable = [] (const std::optional<double>& value) -> NativeJson {
    return value ? NativeJson(*value) : NativeJson(nullptr);
  };
  NativeJson decision{
    {"schema", "ndnsf-placement-decision-v4"},
    {"policy_version", V4_POLICY_VERSION},
    {"score_mode", scoreMode},
    {"score_is_end_to_end_latency", false},
    {"snapshot_digest", snapshotDigest.empty() ? NativeJson(nullptr) : NativeJson(snapshotDigest)},
    {"status", status}, {"fallback_reason", fallbackReason},
    {"beam_width", beamWidth}, {"max_assignment_states", maxStates},
    {"states_examined", statesExamined},
    {"control_path_ms", evaluation ? nullable(evaluation->controlPathMs) : NativeJson(nullptr)},
    {"data_flow_critical_path_ms", evaluation ? nullable(evaluation->dataFlowCriticalPathMs) : NativeJson(nullptr)},
    {"score_ms", evaluation ? nullable(evaluation->scoreMs) : NativeJson(nullptr)},
    {"queue_depth_sum", evaluation && evaluation->queueDepthComplete
      ? NativeJson(evaluation->queueDepthSum) : NativeJson(nullptr)},
    {"unknown_wait_count", evaluation ? NativeJson(evaluation->unknownWaitCount) : NativeJson(nullptr)},
    {"selected_assignments", selectedAssignments},
    {"edge_costs", evaluation ? NativeJson(evaluation->edgeCosts) : NativeJson::array()},
    {"probe_train_estimates", trainEstimates}};
  if (scoreMode == "request-cost-v2" && evaluation) {
    // request-cost-v2 splits preparation from wait and reports the three-state
    // preparation, CPU scale and cold-capacity charges. Legacy modes emit none
    // of these keys, keeping their decision JSON unchanged.
    const double amortized = evaluation->expectedTurns == 0 ? evaluation->providerPrepareMs :
      evaluation->providerPrepareMs / static_cast<double>(evaluation->expectedTurns);
    decision["prepare_ms"] = nullable(evaluation->providerPrepareMs);
    decision["provider_prepare_ms"] = nullable(evaluation->providerPrepareMs);
    decision["wait_ms"] = nullable(evaluation->providerWaitMs);
    decision["provider_wait_ms"] = nullable(evaluation->providerWaitMs);
    decision["expected_turns"] = evaluation->expectedTurns;
    decision["amortized_prepare_ms"] = amortized;
    decision["prefill_ms"] = nullable(evaluation->prefillMs);
    decision["decode_ms"] = nullable(evaluation->decodeMs);
    decision["wait_source"] = evaluation->waitSource.empty() ?
      NativeJson(nullptr) : NativeJson(evaluation->waitSource);
    decision["role_costs"] = NativeJson(evaluation->roleCosts);
  }
  return decision;
}

NativeJson v4ProbeTrainEstimates(const NativeJson& snapshot)
{
  auto result = NativeJson::array();
  if (!snapshot.contains("eligible_link_observations") ||
      !snapshot.at("eligible_link_observations").is_array())
    return result;
  for (const auto& entry : snapshot.at("eligible_link_observations")) {
    if (!entry.is_object() || !entry.contains("row") || !entry.at("row").is_object())
      continue;
    const auto& row = entry.at("row");
    if (row.value("kind", std::string{}) != "ACTIVE_PROBE_GOODPUT")
      continue;
    ndn_service_framework::NetworkProbeRateEstimate estimate;
    estimate.reason = "PROBE_PROFILE_INVALID";
    const bool trusted = row.value("probe_complete", NativeJson(false)) == true &&
      jsonUnsigned(row.value("probe_segments_sent", NativeJson(nullptr))) ==
        std::optional<std::uint64_t>(ndn_service_framework::NETWORK_PROBE_WARMED_SEGMENTS) &&
      row.value("probe_signature_valid", NativeJson(false)) == true &&
      row.value("probe_source_timing_validated", NativeJson(false)) == true &&
      row.value("probe_profile_digest", NativeJson(nullptr)) ==
        ndn_service_framework::NETWORK_PROBE_TRAIN_PROFILE_DIGEST;
    if (trusted && row.contains("probe_data_arrival_gaps_ms") &&
        row.at("probe_data_arrival_gaps_ms").is_array() &&
        row.at("probe_data_arrival_gaps_ms").size() == ndn_service_framework::NETWORK_PROBE_WARMED_SEGMENTS - 1 &&
        row.contains("probe_source_send_gaps_ms") &&
        row.at("probe_source_send_gaps_ms").is_array() &&
        row.at("probe_source_send_gaps_ms").size() == ndn_service_framework::NETWORK_PROBE_WARMED_SEGMENTS - 2) {
      ndn_service_framework::NetworkProbeArrivalGaps arrivals{};
      ndn_service_framework::NetworkProbeSourceGaps sends{};
      bool valid = true;
      for (std::size_t i = 0; i < arrivals.size(); ++i) {
        const auto arrival = jsonPositiveNumber(row.at("probe_data_arrival_gaps_ms")[i]);
        if (!arrival) { valid = false; break; }
        arrivals[i] = *arrival;
      }
      for (std::size_t i = 0; i < sends.size() && valid; ++i) {
        const auto send = jsonNonnegativeNumber(row.at("probe_source_send_gaps_ms")[i]);
        if (!send) { valid = false; break; }
        sends[i] = *send;
      }
      if (valid)
        estimate = ndn_service_framework::estimateWarmedNetworkProbeTrainRate(
          arrivals, sends, ndn_service_framework::NETWORK_PROBE_WARMED_PAYLOAD_BYTES, true);
      else
        estimate.reason = "INVALID_GAP";
    }
    const bool measured = estimate.status ==
      ndn_service_framework::NetworkProbeRateStatus::MeasuredGoodput;
    result.push_back(NativeJson{
      {"src_peer", row.value("src_peer", std::string{})},
      {"dst_peer", row.value("dst_peer", std::string{})},
      {"sample_digest", row.value("source_digest", std::string{})},
      {"status", measured ? "MEASURED_GOODPUT" : "UNKNOWN"}, {"reason", estimate.reason},
      {"goodput_mbps", measured ? NativeJson(estimate.goodputMbps) : NativeJson(nullptr)},
      {"source_timing_validated", row.value("probe_source_timing_validated", NativeJson(false))},
      {"capacity_status", "UNKNOWN"}});
  }
  return result;
}

} // namespace

NativePlacementProbeIntentV1
bindJointPlacementLinks(NativeJointSplitPlacementRequest& request,
                        const NativeOfferBindingContext& context, std::uint64_t nowMs,
                        bool collectUnpriced,
                        const std::vector<NativePlacementProbeEdgeV1>& preferred)
{
  using Bundle = detail::PlacementProbeBundle;
  std::set<Bundle::Edge> rates, rtts;
  for (const auto& row : context.allowedGoodputEdges)
    rates.emplace(row.at("src_provider"), row.at("dst_provider"));
  for (const auto& row : context.allowedRttPairs)
    rtts.emplace(row.at("dst_provider"), row.at("src_provider"));

  const auto& snapshot = context.placementObservationSnapshot;
  // Match the final V4 control term before retaining only one Single candidate.
  // With partial samples, leave the comparison to V4 instead of rewarding a missing RTT.
  if (snapshot.contains("provider_offers") && snapshot.at("provider_offers").is_array()) {
    std::map<std::string, double> control;
    for (const auto& offer : snapshot.at("provider_offers")) {
      const auto name = offer.value("provider", std::string{});
      const auto boot = offer.value("boot_epoch", std::string{});
      if (!boot.empty()) {
        if (const auto rtt = requesterAckRttMs(snapshot, name, boot, nowMs))
          control.emplace(name, *rtt);
      }
    }
    const bool complete = std::all_of(request.providers.begin(), request.providers.end(),
      [&](const auto& p) { return control.count(p.provider) != 0; });
    for (auto& p : request.providers)
      p.rttMs = complete ? control.at(p.provider) : 0.0;
  }
  Bundle selected;
  request.edges.clear();
  if (request.generatedTokens == 0)
    throw std::invalid_argument("joint placement probe needs a positive token count");
  // When a full mesh exceeds the budget, make low-wait, fast peers neighbors.
  // Price just one unsharded layer here: no split or network cost is known yet.
  std::vector<std::pair<double, std::string>> peers;
  for (const auto& p : request.providers) {
    if (collectUnpriced) {
      if (p.acceptsRoles) peers.emplace_back(0.0, p.provider);
      continue;
    }
    if (!request.layerProfile.mayFitRole(p))
      continue;
    const auto wait = p.estimatedWaitMs.value_or(detail::calibratedQueueWait(
      p.prefillMsPerLayer, p.decodeMsPerLayer, request.generatedTokens,
      p.queueDepth, p.workerCount));
    const double cost = wait + p.prefillMsPerLayer +
                        p.decodeMsPerLayer * static_cast<double>(request.generatedTokens - 1);
    if (!std::isfinite(cost) || wait < 0)
      throw std::invalid_argument("invalid joint placement probe cost");
    peers.emplace_back(cost, p.provider);
  }
  std::sort(peers.begin(), peers.end());
  // Reserve space for known dependencies before filling the normal ring.
  // The roster, pair permissions and per-round limit apply to both groups.
  std::vector<Bundle> remaining;
  // A 4-node ring fits the 16-item
  // rate + RTT budget. Both directions are needed for token feedback.
  for (std::size_t offset = 1; offset <= peers.size() / 2; ++offset) {
    for (std::size_t i = 0; i < peers.size(); ++i) {
      const auto j = (i + offset) % peers.size();
      if (offset * 2 == peers.size() && j < i) continue;
      Bundle pair;
      bool permitted = true;
      const auto& a = peers[i].second;
      const auto& b = peers[j].second;
      for (const auto& edge : {Bundle::Edge{a, b}, Bundle::Edge{b, a}}) {
        const auto& [from, to] = edge;
        const auto rate = findV4MeasuredRate(snapshot, from, to, nowMs, true);
        const auto rtt = findV4MeasuredRtt(snapshot, from, to, nowMs);
        if (rate && rtt) {
          auto& link = request.edges[edge];
          link.measured = true;
          link.bandwidthMbps = rate->mbps;
          const auto reciprocalRtt = rate->rttJitterP90Ms
            ? findV4MeasuredRtt(snapshot, to, from, nowMs)
            : std::nullopt;
          const double baseRttMs = reciprocalRtt
            ? std::min(rtt->milliseconds, reciprocalRtt->milliseconds)
            : rtt->milliseconds;
          const double effectiveRttP90 = rate->rttJitterP90Ms
            ? (baseRttMs + *rate->rttJitterP90Ms)
            : rate->rttP90Ms.value_or(0.0);
          link.rttMs = rate->rttJitterP90Ms
            ? effectiveRttP90
            : std::max(rtt->milliseconds, effectiveRttP90);
          link.lossRatio = rate->lossRatio;
          link.wireOverheadRatio = rate->wireOverheadRatio;
        }
        if (!rate) {
          permitted &= rates.count(edge) != 0;
          pair.rates.insert(edge);
        }
        if (!rtt) {
          permitted &= rtts.count(edge) != 0;
          pair.rtts.insert(edge);
        }
      }
      if (!permitted || context.placementProbeRoundCompleted ||
          (pair.rates.empty() && pair.rtts.empty()))
        continue;
      if (preferred.empty() || std::any_of(preferred.begin(), preferred.end(),
          [&](const auto& edge) {
            return (edge.sourceProvider == a && edge.destinationProvider == b) ||
                   (edge.sourceProvider == b && edge.destinationProvider == a);
          }))
        selected.include(pair);
      else
        remaining.push_back(std::move(pair));
    }
  }
  for (const auto& pair : remaining)
    selected.include(pair);
  return selected.intent();
}

NativePlacementProbeIntentV1
sampledDependencyProbes(const NativeExecutionPlan& plan, const NativeProviderAssignment& assignment,
                        const NativeOfferBindingContext& context, std::uint64_t nowMs,
                        bool roundAvailable, NativeJson& paths)
{
  using Bundle = detail::PlacementProbeBundle;
  const auto& snapshot = context.placementObservationSnapshot;
  std::set<Bundle::Edge> required;
  for (const auto& dependency : plan.dependencies) {
    for (const auto& producer : dependency.producers) {
      const auto& source = assignment.providerByRole.at(producer);
      for (const auto& consumer : dependency.consumers) {
        const auto& destination = assignment.providerByRole.at(consumer);
        if (source != destination)
          required.emplace(source, destination);
      }
    }
  }
  const auto allowed = [](const auto& edges, const auto& src, const auto& dst) {
    return std::any_of(edges.begin(), edges.end(), [&](const auto& row) {
      return row.at("src_provider") == src && row.at("dst_provider") == dst;
    });
  };
  Bundle selected;
  paths = NativeJson::array();
  for (const auto& edge : required) {
    const auto& [src, dst] = edge;
    // A conservative bound can inform placement, but still lacks a measured point.
    const auto sample = findV4MeasuredRate(snapshot, src, dst, nowMs, true);
    const bool rate = sample && sample->isPoint;
    const bool rtt = bool(findV4MeasuredRtt(snapshot, src, dst, nowMs));
    const char* status = "COVERED";
    if (!rate || !rtt) {
      Bundle missing;
      if (!rate) missing.rates.insert(edge);
      if (!rtt) missing.rtts.insert(edge);
      if ((!rate && !allowed(context.allowedGoodputEdges, src, dst)) ||
          (!rtt && !allowed(context.allowedRttPairs, dst, src)))
        status = "OUT_OF_SCOPE";
      else if (!roundAvailable || !selected.include(missing))
        status = "BUDGET";
      else
        status = "REQUESTED";
    }
    paths.push_back({{"src", src}, {"dst", dst}, {"had_rtt", rtt}, {"had_rate", rate},
                     {"status", status}});
  }
  return selected.intent();
}

NativeChirpBandwidthEstimateV4 estimateNativeChirpBandwidthV4(
  const std::array<double, 3>& interestSendGapsMs,
  const std::array<double, 3>& dataArrivalGapsMs,
  const std::array<std::uint64_t, 4>& dataWireBytes,
  const bool complete, const bool signatureValid)
{
  NativeChirpBandwidthEstimateV4 result;
  if (!complete || !signatureValid) {
    result.reason = "INCOMPLETE_OR_INVALID_SIGNATURE";
    return result;
  }
  double lower = 0.0;
  for (std::size_t i = 0; i < interestSendGapsMs.size(); ++i) {
    const auto send = interestSendGapsMs[i];
    const auto arrival = dataArrivalGapsMs[i];
    const auto conservativeWireBytes = std::min(dataWireBytes[i], dataWireBytes[i + 1]);
    if (!std::isfinite(send) || !std::isfinite(arrival) || send <= 0.0 ||
        arrival <= 0.0 || conservativeWireBytes == 0) {
      result.reason = "INVALID_GAP_OR_WIRE_SIZE";
      return result;
    }
    const auto toleranceMs = std::max(0.5, send * 0.25);
    if (arrival > send + toleranceMs) {
      // The current wire carries no target-side send timestamp, so response
      // processing/signing jitter cannot be separated from path queueing.
      result.reason = "PROVIDER_DELAY_AMBIGUOUS";
      return result;
    }
    const auto rate = static_cast<double>(conservativeWireBytes) * 8.0 /
                      (send * 1000.0);
    if (!std::isfinite(rate) || rate <= 0.0) {
      result.reason = "INVALID_OFFERED_RATE";
      return result;
    }
    lower = std::max(lower, rate);
  }
  result.status = "LOWER_BOUND_ONLY";
  result.reason = "NO_OBSERVED_GAP_EXPANSION";
  result.lowerMbps = lower;
  return result;
}

NativePlacementWeights
NativePlacementWeights::parse(const std::string& wire, const std::string& expectedDigest,
                              const std::string& mode, const std::string& calibrationDigest,
                              bool shadow)
{
  if (wire.empty() || wire.size() > 65536 || nativePlanningDigest(wire) != expectedDigest)
    throw std::invalid_argument("placement weights size or digest mismatch");
  const auto value = nativeParseJson(wire, 6);
  static const std::vector<std::string> NAMES{
    "input_tokens", "generated_tokens", "roles", "control_ms", "prepare_ms",
    "prefill_ms", "decode_ms", "peer_rtt_ms", "missing_link"};
  const auto validDigest = [](const std::string& digest) {
    return digest.size() == 71 && digest.compare(0, 7, "sha256:") == 0 &&
           digest.find_first_not_of("0123456789abcdef", 7) == std::string::npos;
  };
  if (value.size() != 8 || value.at("schema") != "ndnsf-di-placement-linear-v1" ||
      (mode != "learned-cost" && mode != "linear-rank") || value.at("mode") != mode ||
      !validDigest(calibrationDigest) || value.at("calibration_digest") != calibrationDigest ||
      !validDigest(value.at("training_digest").get<std::string>()) ||
      !value.at("features").is_array() || value.at("features").size() != NAMES.size())
    throw std::invalid_argument("placement weights schema or provenance mismatch");
  const auto number = [](const NativeJson& field) {
    if (!field.is_number() || !std::isfinite(field.get<double>()))
      throw std::invalid_argument("invalid linear placement parameter");
    return field.get<double>();
  };
  NativePlacementWeights result;
  result.digest = expectedDigest;
  result.calibrationDigest = calibrationDigest;
  result.mode = mode;
  result.shadow = shadow;
  result.intercept = number(value.at("intercept"));
  result.minimumLogRatio = number(value.at("minimum_log_ratio"));
  result.maximumLogRatio = number(value.at("maximum_log_ratio"));
  if (result.minimumLogRatio > result.maximumLogRatio ||
      std::exp(result.minimumLogRatio) == 0 || !std::isfinite(std::exp(result.maximumLogRatio)))
    throw std::invalid_argument("invalid placement multiplier limits");
  for (const auto& row : value.at("features")) {
    if (row.size() != 6 || row.at("name") != NAMES[result.features.size()])
      throw std::invalid_argument("unexpected placement feature");
    Feature feature{number(row.at("mean")), number(row.at("scale")), number(row.at("min")),
                    number(row.at("max")), number(row.at("weight"))};
    if (feature.scale <= 0 || feature.minimum > feature.maximum)
      throw std::invalid_argument("invalid placement feature domain");
    result.features.push_back(feature);
  }
  return result;
}

std::optional<double>
predictPlacementValue(const NativePlacementWeights& weights, const std::vector<double>& input)
{
  if (input.size() != weights.features.size())
    return std::nullopt;
  double score = weights.intercept;
  for (std::size_t i = 0; i < input.size(); ++i) {
    const auto& feature = weights.features[i];
    if (!std::isfinite(input[i]) || input[i] < feature.minimum || input[i] > feature.maximum)
      return std::nullopt;
    score += feature.coefficient * ((input[i] - feature.mean) / feature.scale);
  }
  if (!std::isfinite(score))
    return std::nullopt;
  if (weights.mode == "learned-cost")
    return std::exp(std::clamp(score, weights.minimumLogRatio, weights.maximumLogRatio));
  return score;
}

NativePlacementCalibration::Compute
NativePlacementCalibration::Timing::computeFor(const std::string& provider,
                                               std::uint64_t providerThreads,
                                               std::uint64_t inputTokens,
                                               std::uint64_t generatedTokens,
                                               std::uint64_t atMs,
                                               const NativeJson* offer,
                                               const std::string& device) const
{
  if (threads == providerThreads && !providerCompute.empty()) {
    const auto it = providerCompute.find({provider, inputTokens, generatedTokens});
    if (it != providerCompute.end() && it->second.observedAtMs <= atMs &&
        atMs < it->second.expiresAtMs)
      return it->second;
  }
  Compute base{prefillMsPerLayer, decodeMsPerLayer};
  if (!offer || benchmarkSuite.empty() || !atMs || threads != providerThreads ||
      offer->value("provider", std::string{}) != provider ||
      offer->value("captured_at_ms", 0ULL) > atMs || offer->value("expires_at_ms", 0ULL) <= atMs ||
      !offer->contains("values") || !offer->at("values").contains("compute_benchmark_v1"))
    return base;
  for (const auto& row : offer->at("values").at("compute_benchmark_v1")) {
    if (row.at("device") != device || row.at("threads") != threads ||
        row.at("suite_digest") != benchmarkSuite || row.at("measured_at_ms") > atMs ||
        row.at("expires_at_ms") <= atMs)
      continue;
    const auto ratio = row.at("score_ms").get<double>() / referenceScoreMs;
    const auto prefill = std::pow(ratio, prefillExponent);
    const auto decode = std::pow(ratio, decodeExponent);
    if (!(prefill > 0 && decode > 0) || !std::isfinite(prefill * prefillMsPerLayer) ||
        !std::isfinite(decode * decodeMsPerLayer))
      return base;
    return {prefillMsPerLayer * prefill, decodeMsPerLayer * decode, 0, 0,
            prefill, decode, true};
  }
  return base;
}

const NativePlacementCalibration::Timing*
NativePlacementCalibration::timingFor(std::uint64_t degree, std::uint64_t threads) const
{
  if (const auto exact = byDegreeAndThreads.find({degree, threads});
      exact != byDegreeAndThreads.end())
    return &exact->second;
  // A Provider with more threads than any calibrated bucket falls back to the
  // one-thread bucket of the same degree, keeping the pair's calibrated baseline.
  if (const auto single = byDegreeAndThreads.find({degree, 1});
      single != byDegreeAndThreads.end())
    return &single->second;
  if (const auto legacy = byDegree.find(degree); legacy != byDegree.end())
    return &legacy->second;
  return nullptr;
}

const NativePlacementCalibration::Timing*
NativePlacementCalibration::timingFor(std::string_view concreteBackend,
                                      std::uint64_t degree, std::uint64_t threads) const
{
  const auto backendIt = byBackendDegreeAndThreads.find(std::string(concreteBackend));
  if (backendIt != byBackendDegreeAndThreads.end()) {
    const auto& table = backendIt->second;
    if (const auto exact = table.find({degree, threads}); exact != table.end())
      return &exact->second;
    if (const auto single = table.find({degree, 1}); single != table.end())
      return &single->second;
    return nullptr;
  }
  // Legacy fallback only when no multi-backend map was populated for this backend.
  if (byBackendDegreeAndThreads.empty() && concreteBackend == backend)
    return timingFor(degree, threads);
  return nullptr;
}

bool
NativePlacementCalibration::supportsBackend(std::string_view concreteBackend) const
{
  if (concreteBackend == "onnxruntime")
    return !byBackendDegreeAndThreads.empty() || !byDegreeAndThreads.empty() || !byDegree.empty();
  if (byBackendDegreeAndThreads.count(std::string(concreteBackend)) != 0)
    return true;
  return byBackendDegreeAndThreads.empty() && concreteBackend == backend;
}

NativePlacementCalibration
NativePlacementCalibration::parse(const NativeJson& value)
{
  const auto positive = [](const NativeJson& field) {
    if (!field.is_number_unsigned() || field == 0)
      throw std::invalid_argument("invalid placement calibration bound");
    return field.get<std::uint64_t>();
  };
  const auto time = [](const NativeJson& field) {
    const auto number = jsonNonnegativeNumber(field);
    if (!number || *number > 3600000)
      throw std::invalid_argument("invalid placement calibration duration");
    return *number;
  };
  const auto parseV2Rows = [&](const NativeJson& rows, const std::string& rowBackend,
                               std::uint64_t totalLayers, std::uint64_t maxInputTokens,
                               std::uint64_t maxContextTokens, bool allowHeteroCompute,
                               std::size_t& measuredCount,
                               std::map<std::pair<std::uint64_t, std::uint64_t>, Timing>& out) {
    if (!rows.is_array() || rows.empty() || rows.size() > 1024)
      throw std::invalid_argument("invalid placement calibration schema");
    for (const auto& row : rows) {
      if (!row.is_object())
        throw std::invalid_argument("invalid or duplicate placement calibration row");
      static const std::set<std::string> required{"degree", "threads", "samples", "cold_ms",
        "assembled_ms", "warm_ms", "prefill_ms_per_layer", "decode_ms_per_layer"};
      static const std::set<std::string> optional{
        "embedding_ms", "head_ms", "tp_sync_ms", "pipeline_cold_ms", "provider_compute",
        "benchmark_reference_v1"};
      if (row.size() < required.size() || row.size() > required.size() + optional.size())
        throw std::invalid_argument("invalid or duplicate placement calibration row");
      for (auto it = row.begin(); it != row.end(); ++it)
        if (!required.count(it.key()) && !optional.count(it.key()))
          throw std::invalid_argument("invalid or duplicate placement calibration row");
      for (const auto& key : required)
        if (!row.contains(key))
          throw std::invalid_argument("invalid or duplicate placement calibration row");
      const auto degree = positive(row.at("degree"));
      const auto threads = positive(row.at("threads"));
      positive(row.at("samples"));
      if (threads > 4096 || degree > 1024)
        throw std::invalid_argument("invalid or duplicate placement calibration row");
      Timing timing;
      timing.coldMs = time(row.at("cold_ms"));
      timing.assembledMs = time(row.at("assembled_ms"));
      timing.warmMs = time(row.at("warm_ms"));
      timing.prefillMsPerLayer = time(row.at("prefill_ms_per_layer"));
      timing.decodeMsPerLayer = time(row.at("decode_ms_per_layer"));
      timing.threads = threads;
      if (row.contains("benchmark_reference_v1")) {
        const auto& ref = row.at("benchmark_reference_v1");
        if (!ref.is_object() || ref.size() != 4 ||
            (rowBackend != "onnxruntime-cpu" && rowBackend != "onnxruntime-cuda") ||
            !ref.contains("suite_digest") || !ref.at("suite_digest").is_string() ||
            !digest(ref.at("suite_digest").get<std::string>()) || !ref.contains("score_ms") ||
            !ref.contains("prefill_beta") || !ref.contains("decode_beta"))
          throw std::invalid_argument("invalid compute benchmark reference");
        timing.benchmarkSuite = ref.at("suite_digest").get<std::string>();
        timing.referenceScoreMs = time(ref.at("score_ms"));
        timing.prefillExponent = time(ref.at("prefill_beta"));
        timing.decodeExponent = time(ref.at("decode_beta"));
        if (!(timing.referenceScoreMs > 0 && timing.referenceScoreMs <= 15000))
          throw std::invalid_argument("invalid compute benchmark reference duration");
      }
      if (row.contains("provider_compute")) {
        const auto& samples = row.at("provider_compute");
        const bool backendAllowed = allowHeteroCompute
          ? (rowBackend == "onnxruntime-cpu" || rowBackend == "onnxruntime-cuda")
          : (degree == 1 && rowBackend == "onnxruntime-cpu");
        if (!backendAllowed || !samples.is_array() ||
            samples.empty() || samples.size() > 256 - measuredCount)
          throw std::invalid_argument("invalid provider compute measurements");
        measuredCount += samples.size();
        for (const auto& sample : samples) {
          if (!sample.is_object() || sample.size() != 7 ||
              !sample.contains("provider") || !sample.at("provider").is_string() ||
              !sample.contains("input_tokens") || !sample.contains("generated_tokens") ||
              !sample.contains("observed_at_ms") || !sample.contains("expires_at_ms") ||
              !sample.contains("prefill_ms_per_layer") || !sample.contains("decode_ms_per_layer"))
            throw std::invalid_argument("invalid provider compute sample");
          const auto provider = sample.at("provider").get<std::string>();
          const auto input = positive(sample.at("input_tokens"));
          const auto generated = positive(sample.at("generated_tokens"));
          Compute compute{time(sample.at("prefill_ms_per_layer")),
                          time(sample.at("decode_ms_per_layer")),
                          positive(sample.at("observed_at_ms")), positive(sample.at("expires_at_ms"))};
          if (provider.size() < 2 || provider.size() > 1024 || provider.front() != '/' ||
              input > maxInputTokens || generated < 2 ||
              generated > maxContextTokens - input ||
              compute.prefillMsPerLayer <= 0 || compute.decodeMsPerLayer <= 0 ||
              compute.expiresAtMs <= compute.observedAtMs ||
              compute.expiresAtMs - compute.observedAtMs > 86400000 ||
              !timing.providerCompute.emplace(std::make_tuple(provider, input, generated),
                                              compute).second)
            throw std::invalid_argument("invalid or duplicate provider compute sample");
        }
      }
      if (row.contains("pipeline_cold_ms")) {
        const auto& samples = row.at("pipeline_cold_ms");
        if (degree != 1 || !samples.is_array() || samples.empty() || samples.size() > 64)
          throw std::invalid_argument("invalid pipeline cold measurements");
        for (const auto& sample : samples) {
          if (!sample.is_array() || sample.size() != 3 || !sample.at(0).is_number_unsigned())
            throw std::invalid_argument("invalid pipeline cold measurement");
          const auto begin = sample.at(0).get<std::uint64_t>();
          const auto end = positive(sample.at(1));
          const auto ms = time(sample.at(2));
          if (begin >= end || end > totalLayers || end - begin == totalLayers ||
              ms <= 0 || !timing.pipelineColdMs.emplace(std::make_pair(begin, end), ms).second)
            throw std::invalid_argument("invalid or duplicate pipeline cold range");
        }
      }
      timing.embeddingMs = row.contains("embedding_ms") ? time(row.at("embedding_ms")) : 0.0;
      timing.headMs = row.contains("head_ms") ? time(row.at("head_ms")) : 0.0;
      timing.tpSyncMs = row.contains("tp_sync_ms") ? time(row.at("tp_sync_ms")) : 0.0;
      if (timing.prefillMsPerLayer <= 0 || timing.decodeMsPerLayer <= 0 ||
          !out.emplace(std::make_pair(degree, threads), timing).second)
        throw std::invalid_argument("invalid or duplicate placement calibration row");
    }
  };
  if (!value.is_object() || !value.contains("schema") || !value.at("schema").is_string())
    throw std::invalid_argument("invalid placement calibration schema");
  const auto schema = value.at("schema").get<std::string>();
  if (schema == "ndnsf-di-hetero-calibration-v1") {
    static const std::set<std::string> keys{"schema", "unit", "source_digest", "precision",
      "quantization", "max_input_tokens", "max_context_tokens", "result_ms",
      "total_layers", "backends"};
    if (value.size() != keys.size())
      throw std::invalid_argument("invalid placement calibration schema");
    for (auto it = value.begin(); it != value.end(); ++it)
      if (!keys.count(it.key()))
        throw std::invalid_argument("invalid placement calibration schema");
    for (const auto& key : keys)
      if (!value.contains(key))
        throw std::invalid_argument("invalid placement calibration schema");
    if (value.at("unit") != "ms" || !value.at("backends").is_object() ||
        value.at("backends").empty())
      throw std::invalid_argument("invalid placement calibration schema");
    for (const auto* key : {"source_digest", "precision", "quantization"}) {
      if (!value.at(key).is_string())
        throw std::invalid_argument("invalid placement calibration domain");
    }
    NativePlacementCalibration profile;
    profile.schema = schema;
    profile.sourceDigest = value.at("source_digest").get<std::string>();
    profile.precision = value.at("precision").get<std::string>();
    profile.quantization = value.at("quantization").get<std::string>();
    profile.maxInputTokens = positive(value.at("max_input_tokens"));
    profile.maxContextTokens = positive(value.at("max_context_tokens"));
    profile.resultMs = time(value.at("result_ms"));
    profile.totalLayers = positive(value.at("total_layers"));
    if (profile.precision.empty() || profile.quantization.empty() ||
        profile.sourceDigest.size() != 71 || profile.sourceDigest.compare(0, 7, "sha256:") != 0 ||
        profile.sourceDigest.find_first_not_of("0123456789abcdef", 7) != std::string::npos ||
        profile.maxInputTokens >= profile.maxContextTokens ||
        profile.totalLayers > 4096 || profile.resultMs > 3600000)
      throw std::invalid_argument("invalid placement calibration domain");
    std::size_t measuredCount = 0;
    for (auto it = value.at("backends").begin(); it != value.at("backends").end(); ++it) {
      const auto& bKey = it.key();
      const auto& bObj = it.value();
      if ((bKey != "onnxruntime-cpu" && bKey != "onnxruntime-cuda") || !bObj.is_object() ||
          bObj.size() != 2 || !bObj.contains("device") || !bObj.at("device").is_string() ||
          !bObj.contains("rows"))
        throw std::invalid_argument("invalid placement calibration backend");
      const auto deviceLabel = bObj.at("device").get<std::string>();
      if (deviceLabel.empty())
        throw std::invalid_argument("invalid placement calibration backend");
      if (profile.cpu.empty())
        profile.cpu = deviceLabel;
      std::map<std::pair<std::uint64_t, std::uint64_t>, Timing> table;
      parseV2Rows(bObj.at("rows"), bKey, profile.totalLayers, profile.maxInputTokens,
                  profile.maxContextTokens, true, measuredCount, table);
      profile.byBackendDegreeAndThreads.emplace(bKey, std::move(table));
    }
    if (profile.byBackendDegreeAndThreads.size() == 1) {
      profile.backend = profile.byBackendDegreeAndThreads.begin()->first;
      profile.byDegreeAndThreads = profile.byBackendDegreeAndThreads.begin()->second;
    }
    else {
      profile.backend = "onnxruntime";
      const auto cpuIt = profile.byBackendDegreeAndThreads.find("onnxruntime-cpu");
      if (cpuIt != profile.byBackendDegreeAndThreads.end())
        profile.byDegreeAndThreads = cpuIt->second;
    }
    for (const auto& [key, timing] : profile.byDegreeAndThreads)
      if (key.second == 1)
        profile.byDegree.emplace(key.first, timing);
    return profile;
  }
  if (schema != "ndnsf-di-cpu-calibration-v1" && schema != "ndnsf-di-cpu-calibration-v2")
    throw std::invalid_argument("invalid placement calibration schema");
  const bool v2 = schema == "ndnsf-di-cpu-calibration-v2";
  if (v2) {
    static const std::set<std::string> keys{"schema", "unit", "source_digest", "precision",
      "quantization", "backend", "cpu", "max_input_tokens", "max_context_tokens",
      "result_ms", "total_layers", "rows"};
    if (value.size() != keys.size())
      throw std::invalid_argument("invalid placement calibration schema");
    for (auto it = value.begin(); it != value.end(); ++it)
      if (!keys.count(it.key()))
        throw std::invalid_argument("invalid placement calibration schema");
    for (const auto& key : keys)
      if (!value.contains(key))
        throw std::invalid_argument("invalid placement calibration schema");
  }
  else if (value.size() != 12 || !value.contains("threads") ||
           !value.at("threads").is_number_unsigned() || value.at("threads") != 1) {
    throw std::invalid_argument("invalid placement calibration schema");
  }
  if (value.at("unit") != "ms" || !value.at("rows").is_array() ||
      value.at("rows").empty() || value.at("rows").size() > 1024)
    throw std::invalid_argument("invalid placement calibration schema");
  for (const auto* key : {"source_digest", "precision", "quantization", "backend", "cpu"}) {
    if (!value.contains(key) || !value.at(key).is_string())
      throw std::invalid_argument("invalid placement calibration domain");
  }
  NativePlacementCalibration profile;
  profile.schema = schema;
  profile.sourceDigest = value.at("source_digest").get<std::string>();
  profile.precision = value.at("precision").get<std::string>();
  profile.quantization = value.at("quantization").get<std::string>();
  profile.backend = value.at("backend").get<std::string>();
  profile.cpu = value.at("cpu").get<std::string>();
  profile.maxInputTokens = positive(value.at("max_input_tokens"));
  profile.maxContextTokens = positive(value.at("max_context_tokens"));
  profile.resultMs = time(value.at("result_ms"));
  if (v2)
    profile.totalLayers = positive(value.at("total_layers"));
  if (profile.cpu.empty() || profile.precision.empty() || profile.quantization.empty() ||
      profile.sourceDigest.size() != 71 || profile.sourceDigest.compare(0, 7, "sha256:") != 0 ||
      profile.sourceDigest.find_first_not_of("0123456789abcdef", 7) != std::string::npos ||
      (profile.backend != "onnxruntime-cpu" && profile.backend != "onnxruntime") ||
      profile.maxInputTokens >= profile.maxContextTokens ||
      (v2 && (profile.totalLayers > 4096 || profile.resultMs > 3600000)))
    throw std::invalid_argument("invalid placement calibration domain");
  std::size_t measuredCount = 0;
  if (v2) {
    parseV2Rows(value.at("rows"), profile.backend, profile.totalLayers,
                profile.maxInputTokens, profile.maxContextTokens, false,
                measuredCount, profile.byDegreeAndThreads);
    profile.byDegree.clear();
    for (const auto& [key, timing] : profile.byDegreeAndThreads)
      if (key.second == 1)
        profile.byDegree.emplace(key.first, timing);
    profile.byBackendDegreeAndThreads.emplace(profile.backend, profile.byDegreeAndThreads);
    return profile;
  }
  for (const auto& row : value.at("rows")) {
    if (!row.is_object() || row.size() != 6 || !row.contains("degree") ||
        !row.contains("samples") || !row.contains("cold_ms") || !row.contains("warm_ms") ||
        !row.contains("prefill_ms_per_layer") || !row.contains("decode_ms_per_layer"))
      throw std::invalid_argument("invalid or duplicate placement calibration row");
    const auto degree = positive(row.at("degree"));
    positive(row.at("samples"));
    Timing timing;
    timing.coldMs = time(row.at("cold_ms"));
    timing.warmMs = time(row.at("warm_ms"));
    timing.prefillMsPerLayer = time(row.at("prefill_ms_per_layer"));
    timing.decodeMsPerLayer = time(row.at("decode_ms_per_layer"));
    timing.assembledMs = timing.coldMs;
    if (degree > 1024 || timing.prefillMsPerLayer <= 0 || timing.decodeMsPerLayer <= 0 ||
        !profile.byDegree.emplace(degree, timing).second)
      throw std::invalid_argument("invalid or duplicate placement calibration row");
  }
  std::map<std::pair<std::uint64_t, std::uint64_t>, Timing> v1Table;
  for (const auto& [degree, timing] : profile.byDegree)
    v1Table.emplace(std::make_pair(degree, std::uint64_t{1}), timing);
  profile.byBackendDegreeAndThreads.emplace(profile.backend, std::move(v1Table));
  return profile;
}

NativeObservationAwarePlacementV4::NativeObservationAwarePlacementV4(
  const std::size_t beamWidth, const std::size_t maxAssignmentStates,
  std::string scoreMode)
  : NativeObservationAwarePlacementV4(beamWidth, maxAssignmentStates, std::move(scoreMode), {})
{
}

NativeObservationAwarePlacementV4::NativeObservationAwarePlacementV4(
  std::size_t beamWidth, std::size_t maxAssignmentStates, std::string scoreMode,
  std::shared_ptr<const NativePlacementWeights> weights, NativePlacementAdvisorMode advisor)
  : m_beamWidth(beamWidth)
  , m_maxAssignmentStates(maxAssignmentStates)
  , m_scoreMode(std::move(scoreMode))
  , m_weights(std::move(weights))
  , m_advisor(advisor)
{
  if (advisor != NativePlacementAdvisorMode::Off &&
      m_scoreMode != "request-cost" && m_scoreMode != "request-cost-v2" &&
      m_scoreMode != "preparation-and-network")
    throw std::invalid_argument("placement advice requires analytical scoring");
  if (m_weights) {
    if ((m_scoreMode != "linear-rank" && m_scoreMode != "learned-cost") ||
        m_weights->mode != m_scoreMode || m_weights->features.size() != 9)
      throw std::invalid_argument("V4 placement weights mismatch");
  }
  else if (m_scoreMode != "network-only" && m_scoreMode != "preparation-and-network" &&
      m_scoreMode != "request-cost" && m_scoreMode != "request-cost-v2")
    throw std::invalid_argument("V4 placement score mode is unsupported");
  if (m_beamWidth == 0 || m_beamWidth > 256 || m_maxAssignmentStates == 0 ||
      m_maxAssignmentStates > 65536)
    throw std::invalid_argument("V4 placement search bounds are invalid");
}

NativeStrategyIdentity NativeObservationAwarePlacementV4::identity() const
{
  NativeStrategyIdentity result{"native-observation-aware-v4", "1", {}, true};
  NativeJson configuration{
    {"policy_version", V4_POLICY_VERSION}, {"beam_width", m_beamWidth},
    {"peer_rtt_preference", "minimum-complete-maximum"},
    {"max_assignment_states", m_maxAssignmentStates}, {"score_mode", m_scoreMode}};
  if (m_weights) {
    configuration["weights"] = m_weights->digest;
    configuration["features"] = "ndnsf-di-placement-linear-v1";
    configuration["calibration"] = m_weights->calibrationDigest;
    configuration["shadow"] = m_weights->shadow;
  }
  if (m_advisor != NativePlacementAdvisorMode::Off) {
    result.deterministic = m_advisor != NativePlacementAdvisorMode::Online;
    configuration["advisor"] = {{"provider", "open-design"}, {"model", "deepseek-v4.1-flash"},
      {"mode", result.deterministic ? "shadow" : "online"}, {"template", "v1"},
      {"timeout_ms", 1500}};
  }
  result.configurationDigest = nativePlanningDigest(nativeCanonicalJson(configuration));
  result.validate();
  return result;
}

NativeRolePlacementProposalV3 NativeObservationAwarePlacementV4::proposeRoles(
  const NativeOfferBindingContext& context, const std::string& ackClosedDigest,
  const std::vector<NativeSelectionRoleV3>& roles,
  const std::vector<NativeAdmittedOfferV3>& offers, const std::uint64_t nowMs) const
{
  return proposeRolesImpl(context, ackClosedDigest, roles, offers, nowMs, nullptr);
}

NativeRolePlacementProposalV3 NativeObservationAwarePlacementV4::proposeRoles(
  const NativeOfferBindingContext& context, const std::string& ackClosedDigest,
  const std::vector<NativeSelectionRoleV3>& roles,
  const std::vector<NativeAdmittedOfferV3>& offers, const std::uint64_t nowMs,
  const ExtensionControl& control) const
{
  return proposeRolesImpl(context, ackClosedDigest, roles, offers, nowMs, &control);
}

NativeRolePlacementProposalV3 NativeObservationAwarePlacementV4::proposeRolesImpl(
  const NativeOfferBindingContext& context, const std::string& ackClosedDigest,
  const std::vector<NativeSelectionRoleV3>& roles,
  const std::vector<NativeAdmittedOfferV3>& offers, const std::uint64_t nowMs,
  const ExtensionControl* control) const
{
  const auto policy = identity();
  const NativeJson* v4FallbackProviderOffers = nullptr;
  const auto baseline = [&](const std::string& reason, std::size_t examined,
                            const NativeJson& chirps) {
    if (control && !control->allowPlacementBudgetFallback &&
        (reason == "POLICY_BUDGET_EXHAUSTED" || reason == "MAX_ASSIGNMENT_STATES"))
      throw NativeNoFeasiblePlacement(reason);
    NativePreSplitFirstPlacement fallback;
    auto result = control && reason != "POLICY_BUDGET_EXHAUSTED" ?
      fallback.proposeRolesImpl(context, ackClosedDigest, roles, offers, nowMs,
                                 control, v4FallbackProviderOffers) :
      fallback.proposeRolesImpl(context, ackClosedDigest, roles, offers, nowMs,
                                 nullptr, v4FallbackProviderOffers);
    result.strategy = policy;
    V4BeamState state;
    std::map<std::string, std::string> keyByLogicalRole;
    std::map<std::string, std::set<std::uint64_t>> rankSets;
    for (const auto& role : roles) rankSets[role.role].insert(role.rank);
    for (const auto& role : result.roles) {
      const auto key = rankSets.at(role.role).size() == 1 ? role.role :
        role.role + "#" + std::to_string(role.rank);
      keyByLogicalRole.emplace(role.role + "#" + std::to_string(role.rank), key);
      const auto provider = result.providerByRole.at(key);
      const auto device = role.deviceSet.empty() ? "cpu" : role.deviceSet.front();
      state.assignments.emplace(key, V4RoleChoice{Cost{}, provider, device, role.backend});
    }
    result.placementDecisionV4 = makeV4Decision(
      context.placementObservationSnapshotDigest, "BASELINE_FALLBACK", reason,
      m_beamWidth, m_maxAssignmentStates, examined,
      assignmentRows(state, result.roles, keyByLogicalRole, nullptr), nullptr, chirps,
      m_scoreMode);
    if (!context.placementCandidateDigest.empty())
      (*result.placementDecisionV4)["candidate_digest"] = context.placementCandidateDigest;
    return result;
  };

  const auto emptyChirps = NativeJson::array();
  NativeJson chirps = emptyChirps;
  std::size_t statesExamined = 0;
  const auto searchStarted = std::chrono::steady_clock::now();
  try {
  requireV4SearchActive(control);
  (void)validateSnapshot(context, ackClosedDigest, roles, offers, nowMs, nullptr);
  if (!context.placementObservationFallbackReason.empty())
    return baseline(context.placementObservationFallbackReason, 0, emptyChirps);
  if (context.placementObservationSnapshotDigest.empty() ||
      context.placementObservationSnapshot.is_null())
    return baseline("SNAPSHOT_UNAVAILABLE", 0, emptyChirps);

  const auto& snapshot = context.placementObservationSnapshot;
  if (!snapshot.is_object() ||
      nativePlanningDigest(nativePlacementObservationCanonicalJson(
        snapshot, context.preparedPlanningTemplate.get())) !=
        context.placementObservationSnapshotDigest ||
      snapshot.value("schema", std::string{}) !=
        "ndnsf-placement-observation-snapshot-v4" ||
      snapshot.value("request_id", std::string{}) != context.requestId ||
      snapshot.value("attempt", std::uint64_t{0}) != context.attempt ||
      snapshot.value("requester_identity", std::string{}) != context.requesterIdentity ||
      snapshot.value("ack_closed_digest", std::string{}) != ackClosedDigest ||
      snapshot.value("graph_digest", std::string{}) != context.graphDigest)
    throw std::invalid_argument("V4 placement snapshot does not match the request binding");
  const auto snapshotExpiry = snapshot.value("expires_at_ms", std::uint64_t{0});
  if (snapshotExpiry <= nowMs)
    return baseline("SNAPSHOT_STALE", 0, v4ProbeTrainEstimates(snapshot));

  v4FallbackProviderOffers = boundProviderOffers(context, offers, nowMs);
  chirps = v4ProbeTrainEstimates(snapshot);
  const auto ranks = validateSnapshot(context, ackClosedDigest, roles, offers, nowMs, nullptr);
  const NativeJson* candidateGraph = nullptr;
  if (snapshot.contains("prepared_role_graph") &&
      snapshot.at("prepared_role_graph").is_array()) {
    for (const auto& candidate : snapshot.at("prepared_role_graph")) {
      if (!context.placementCandidateDigest.empty() &&
          (!candidate.is_object() ||
           candidate.value("candidate_digest", std::string{}) != context.placementCandidateDigest ||
           candidate.value("graph_digest", std::string{}) != context.graphDigest))
        continue;
      if (candidate.is_object() && candidate.contains("roles") &&
          candidate.at("roles").is_array() && candidate.at("roles").size() == roles.size() &&
          std::equal(roles.begin(), roles.end(), candidate.at("roles").begin(),
            [](const auto& role, const auto& value) { return nativeAssemblyJsonMatches(role, value); })) {
        if (candidateGraph)
          return baseline("PREPARED_ROLE_GRAPH_AMBIGUOUS", 0, chirps);
        candidateGraph = &candidate;
      }
    }
  }
  if (!candidateGraph)
    return baseline("PREPARED_ROLE_GRAPH_MISSING", 0, chirps);

  std::map<std::string, std::vector<std::string>> roleKeysByStage;
  std::map<std::string, std::string> keyByLogicalRole;
  auto roleOrder = roles;
  std::sort(roleOrder.begin(), roleOrder.end(), [] (const auto& left, const auto& right) {
    return std::tie(left.role, left.rank) < std::tie(right.role, right.rank);
  });
  for (const auto& role : roleOrder) {
    const auto key = ranks.at(role.role).size() == 1 ? role.role :
      role.role + "#" + std::to_string(role.rank);
    roleKeysByStage[role.role].push_back(key);
    keyByLogicalRole.emplace(role.role + "#" + std::to_string(role.rank), key);
  }
  if (!candidateGraph->contains("stage_order") ||
      !candidateGraph->at("stage_order").is_array())
    return baseline("ROLE_DAG_MISSING", 0, chirps);
  std::vector<std::string> orderedRoleKeys;
  std::set<std::string> seenStages;
  for (const auto& stage : candidateGraph->at("stage_order")) {
    if (!stage.is_string())
      return baseline("ROLE_DAG_INVALID", 0, chirps);
    const auto stageName = stage.get<std::string>();
    const auto found = roleKeysByStage.find(stageName);
    if (found == roleKeysByStage.end() || !seenStages.insert(stageName).second)
      return baseline("ROLE_DAG_ROLE_COVER_MISMATCH", 0, chirps);
    orderedRoleKeys.insert(orderedRoleKeys.end(), found->second.begin(), found->second.end());
  }
  if (orderedRoleKeys.size() != roles.size())
    return baseline("ROLE_DAG_ROLE_COVER_MISMATCH", 0, chirps);
  std::map<std::string, std::size_t> roleOrderIndex;
  for (std::size_t i = 0; i < orderedRoleKeys.size(); ++i)
    roleOrderIndex.emplace(orderedRoleKeys[i], i);
  const auto expandDependencyEndpoint = [&] (const std::string& endpoint) {
    const auto exactRole = keyByLogicalRole.find(endpoint);
    if (exactRole != keyByLogicalRole.end())
      return std::vector<std::string>{exactRole->second};
    const auto stage = roleKeysByStage.find(endpoint);
    return stage == roleKeysByStage.end() ? std::vector<std::string>{} : stage->second;
  };

  std::vector<V4RoleEdge> edges;
  std::vector<V4RoleEdge> feedbackEdges;
  if (!candidateGraph->contains("dependencies") ||
      !candidateGraph->at("dependencies").is_array())
    return baseline("ROLE_DAG_DEPENDENCIES_MISSING", 0, chirps);
  for (const auto& dependency : candidateGraph->at("dependencies")) {
    requireV4SearchActive(control);
    if (!dependency.is_object() ||
        !dependency.contains("producer_role") || !dependency.at("producer_role").is_string() ||
        !dependency.contains("consumer_role") || !dependency.at("consumer_role").is_string())
      return baseline("ROLE_DAG_DEPENDENCY_INVALID", 0, chirps);
    const auto producer = dependency.at("producer_role").get<std::string>();
    const auto consumer = dependency.at("consumer_role").get<std::string>();
    const auto producers = expandDependencyEndpoint(producer);
    const auto consumers = expandDependencyEndpoint(consumer);
    if (producers.empty() || consumers.empty())
      return baseline("ROLE_DAG_ENDPOINT_UNMAPPED", 0, chirps);
    const auto estimatedBytes = dependency.contains("estimated_bytes") ?
      jsonUnsigned(dependency.at("estimated_bytes")) : std::nullopt;
    const auto operation = dependency.value("operation_kind", std::string{});
    // A step-bound dependency belongs to the sealed token-local step DAG. Two
    // tensor-parallel units legitimately exchange partials in both directions,
    // so their coarse role order is not a topological order and must not be
    // judged as one. The step template's own acyclicity is validated where the
    // plan is sealed and parsed.
    const bool stepBound = dependency.contains("producer_step_id") &&
      dependency.at("producer_step_id").is_string() &&
      !dependency.at("producer_step_id").get<std::string>().empty();
    for (const auto& producerKey : producers) {
      for (const auto& consumerKey : consumers) {
        if (!stepBound && operation != "TOKEN_FEEDBACK" &&
            roleOrderIndex.at(producerKey) >= roleOrderIndex.at(consumerKey))
          return baseline("ROLE_DAG_NOT_TOPOLOGICAL", statesExamined, chirps);
        V4RoleEdge edge{producerKey, consumerKey,
          estimatedBytes.value_or(0), estimatedBytes.has_value(), operation,
          dependency.contains("decode_estimated_bytes")
            ? jsonUnsigned(dependency.at("decode_estimated_bytes")) : estimatedBytes};
        if (operation == "TOKEN_FEEDBACK")
          feedbackEdges.push_back(std::move(edge));
        else
          edges.push_back(std::move(edge));
      }
    }
  }

  std::map<std::string, const NativeJson*> offerV4ByProvider;
  std::map<std::string, double> nicLimitMbpsByProvider;
  if (!v4FallbackProviderOffers)
    return baseline("PROVIDER_ROSTER_MISMATCH", 0, chirps);
  const NativeJson::json_pointer nicLimitPath("/values/resources/limits/nic_bytes_per_second");
  for (const auto& offer : *v4FallbackProviderOffers) {
    const auto provider = offer.at("provider").get<std::string>();
    offerV4ByProvider.emplace(provider, &offer);
    if (offer.contains(nicLimitPath)) {
      const auto capacity = jsonUnsigned(offer.at(nicLimitPath));
      if (capacity && *capacity != 0)
        nicLimitMbpsByProvider.emplace(provider, static_cast<double>(*capacity) / 125000.0);
    }
  }

  std::map<std::string, const NativeSelectionRoleV3*> roleByKey;
  std::map<std::string, std::optional<double>> ackRttByProvider;
  for (const auto& role : roleOrder) {
    const auto key = keyByLogicalRole.at(role.role + "#" + std::to_string(role.rank));
    roleByKey.emplace(key, &role);
  }

  // request-cost-v2 is a strictly additive scoring mode. Legacy modes never
  // read these values, so their numeric output stays byte-identical.
  const bool v2Cost = m_scoreMode == "request-cost-v2";
  const auto repoRates = nativeRepoReadRates(context, nowMs);
  std::map<std::string, std::uint64_t> threadsByProvider;
  if (v2Cost) {
    for (const auto& admitted : offers)
      threadsByProvider.emplace(admitted.observation().provider,
                                admitted.observation().onnxCpuThreads);
  }
  const bool requestCost = m_weights || m_scoreMode == "request-cost" || v2Cost;
  std::optional<V4StepSchedule> stepSchedule;
  if (requestCost && control && control->costInput && control->costInput->plan &&
      !control->costInput->plan->steps.empty()) {
    stepSchedule = buildV4StepSchedule(*control->costInput->plan, *control->costInput);
  }
  const auto evaluate = [&](const V4BeamState& state, bool complete) {
    V4AssignmentEvaluation result;
    const auto assigned = [&state] (const std::string& key) {
      return state.assignments.find(key) != state.assignments.end();
    };
    // The consumer sends the NDN Interest to the producer. Never treat
    // missing observations as zero or substitute the Requester ACK RTT.
    const auto observeRtt = [&](const std::string& src, const std::string& dst) {
      const auto sample = findV4MeasuredRtt(snapshot, src, dst, nowMs);
      if (sample)
        result.peerRttMaxMs = std::max(result.peerRttMaxMs.value_or(0.0), sample->milliseconds);
      else
        result.missingRttEdges.emplace_back(src, dst);
      return sample;
    };
    std::set<std::string> distinctProviders;
    for (const auto& assignment : state.assignments)
      distinctProviders.insert(assignment.second.provider);
    for (const auto& provider : distinctProviders) {
      const auto offerIt = offerV4ByProvider.find(provider);
      if (offerIt == offerV4ByProvider.end()) {
        makeUnscoreable(result, "PROVIDER_ROSTER_MISMATCH");
        continue;
      }
      const auto& offer = *offerIt->second;
      const auto boot = offer.value("boot_epoch", std::string{});
      auto rtt = requesterAckRttMs(snapshot, provider, boot, nowMs);
      if (!rtt) {
        makeUnscoreable(result, "ACK_RTT_UNKNOWN");
      }
      else {
        result.controlPathMs = std::max(result.controlPathMs, *rtt);
      }
      if (offer.contains("values") && offer.at("values").is_object()) {
        const auto& values = offer.at("values");
        if (values.contains("queue_depth")) {
          const auto depth = jsonUnsigned(values.at("queue_depth"));
          if (depth && *depth <= std::numeric_limits<std::uint64_t>::max() -
              result.queueDepthSum)
            result.queueDepthSum += *depth;
          else
            result.queueDepthComplete = false;
        }
        else {
          result.queueDepthComplete = false;
        }
      }
    }

    std::map<std::string, double> nodeCostMs;
    V4CostModel costModel;
    costModel.enabled = v2Cost;
    for (const auto& key : orderedRoleKeys) {
      if (!assigned(key))
        continue;
      const auto& role = *roleByKey.at(key);
      const auto& choice = state.assignments.at(key);
      const auto offerIt = offerV4ByProvider.find(choice.provider);
      if (offerIt == offerV4ByProvider.end()) {
        makeUnscoreable(result, "PROVIDER_ROSTER_MISMATCH");
        continue;
      }
      const auto& values = offerIt->second->at("values");
      bool exactLoaded = false;
      auto residencyTier = RoleResidencyTier::COLD;
      const auto& manifest = context.residencyManifestDigest.empty() ?
        role.modelManifestDigest : context.residencyManifestDigest;
      std::optional<std::uint64_t> missingBytes;
      const auto prep = residencyPreparationMs(*offerIt->second, role, choice, manifest,
                                               exactLoaded, &residencyTier, &missingBytes);
      std::optional<double> acquisitionMs;
      if (missingBytes && *missingBytes == 0)
        acquisitionMs = 0.0;
      else if (missingBytes && repoRates.count(choice.provider))
        acquisitionMs = repoRates.at(choice.provider).estimateMs(*missingBytes);
      if (!prep && m_scoreMode == "preparation-and-network")
        makeUnscoreable(result, "PREPARATION_COST_UNKNOWN");
      std::optional<std::uint64_t> observedQueueDepth;
      if (values.contains("queue_depth"))
        observedQueueDepth = jsonUnsigned(values.at("queue_depth"));
      std::uint64_t workerCount = 1;
      if (values.contains("capacity") && values.at("capacity").is_object() &&
          values.at("capacity").contains("worker_count")) {
        const auto count = jsonUnsigned(values.at("capacity").at("worker_count"));
        if (count && *count != 0)
          workerCount = *count;
      }
      // T_wait priority: estimated_wait_ms, then estimated_wait_bound_ms, then
      // (request-cost-v2 only) the deterministic calibrated queue bound.
      double waitMs = 0.0;
      NativeJson waitValue(nullptr);
      std::string waitSource;
      if (values.contains("estimated_wait_ms")) {
        if (const auto observedWait = jsonNonnegativeNumber(values.at("estimated_wait_ms"))) {
          waitMs = *observedWait;
          waitValue = *observedWait;
          waitSource = "offer_estimated_wait_ms";
        }
      }
      if (waitValue.is_null() && values.contains("estimated_wait_bound_ms")) {
        if (const auto bound = jsonNonnegativeNumber(values.at("estimated_wait_bound_ms"))) {
          waitMs = *bound;
          waitValue = *bound;
          waitSource = "estimated_wait_bound_ms";
        }
      }
      if (v2Cost && waitValue.is_null()) {
        if (observedQueueDepth && *observedQueueDepth == 0) {
          // An observed empty queue has no wait; this is not an unknown bound.
          waitMs = 0.0;
          waitValue = 0.0;
          waitSource = "empty_queue";
        }
      }
      // Only the wait value is reported per role; a zero empty-queue wait keeps
      // its own source there without overriding a real bound at assignment level.
      // Network-only compares one consistent objective across all candidates.
      // Report preparation/wait observations, but exclude them from the score;
      // an unavailable preparation observation remains null in roleCosts.
      auto localCost = m_scoreMode == "network-only" ? 0.0 : prep.value_or(0.0) + waitMs;
      V4V2RoleCost v2Role;
      bool v2RoleValid = false;
      const NativePlacementCalibration::Timing* v2Timing = nullptr;
      if (requestCost && control && control->costInput && control->costInput->calibration &&
          control->costInput->plan) {
        const auto& profile = *control->costInput->calibration;
        const auto degree = control->costInput->plan->degreeForRole(key);
        if (v2Cost) {
          const bool isCudaChoice = choice.backend == "onnxruntime-cuda";
          const auto threadsIt = threadsByProvider.find(choice.provider);
          const std::uint64_t providerThreads = isCudaChoice ? 1 :
            (threadsIt == threadsByProvider.end() ? 1 : threadsIt->second);
          v2Timing = profile.timingFor(choice.backend, degree, providerThreads);
          if (!v2Timing || !profile.supportsBackend(choice.backend)) {
            // A missing multi-thread bucket falls back to the one-thread bucket
            // inside the same backend only; unknown degree/backend fails closed.
            makeUnscoreable(result, "COMPUTE_BUCKET_UNKNOWN");
          }
          else {
            double quotaScale = 1.0;
            bool quotaValid = true;
            if (!isCudaChoice) {
              // s_quota(p) = min(t_p, m_p / 1000) * (1 - alpha * rho_p). The
              // calibrated bucket was measured at `timing.threads` threads, so
              // the wall-time multiplier is timing.threads / s_quota.
              std::uint64_t millicores = providerThreads * 1000;
              quotaValid = providerThreads != 0 && providerThreads <= 4096;
              const NativeJson::json_pointer cpuPath(
                "/values/resources/limits/cpu_millicores");
              if (quotaValid && offerIt->second->contains(cpuPath)) {
                const auto value = jsonUnsigned(offerIt->second->at(cpuPath));
                if (!value || *value == 0)
                  quotaValid = false;
                else
                  millicores = *value;
              }
              double throttled = 0.0;
              const NativeJson::json_pointer throttlePath(
                "/values/resources/cpu_throttled_ratio");
              if (quotaValid && offerIt->second->contains(throttlePath)) {
                const auto& value = offerIt->second->at(throttlePath);
                if (!value.is_number() || !std::isfinite(value.get<double>()) ||
                    value.get<double>() < 0.0 || value.get<double>() > 1.0)
                  quotaValid = false;
                else
                  throttled = value.get<double>();
              }
              quotaScale = 0.0;
              if (quotaValid) {
                try {
                  quotaScale = detail::effectiveCpuQuotaScale(providerThreads, millicores,
                                                               throttled);
                }
                catch (const std::exception&) {
                  quotaScale = 0.0;
                }
              }
            }
            if (!quotaValid || !(quotaScale > 0.0) || !std::isfinite(quotaScale)) {
              makeUnscoreable(result, "CPU_QUOTA_UNKNOWN");
            }
            else {
              double tierPrepare = residencyTier == RoleResidencyTier::EXACT_LOADED ?
                v2Timing->warmMs : residencyTier == RoleResidencyTier::ASSEMBLED ?
                v2Timing->assembledMs : v2Timing->coldMs;
              if (residencyTier == RoleResidencyTier::COLD && providerThreads == v2Timing->threads) {
                const auto fit = v2Timing->pipelineColdMs.find({role.layerBegin, role.layerEnd});
                if (fit != v2Timing->pipelineColdMs.end())
                  tierPrepare = fit->second;
              }
              v2Role.timing = v2Timing;
              v2Role.compute = v2Timing->computeFor(
                choice.provider, providerThreads, control->costInput->inputTokens,
                control->costInput->generatedTokens, snapshot.value("captured_at_ms", 0ULL),
                offerIt->second, choice.device);
              v2Role.prepareMs = tierPrepare + acquisitionMs.value_or(0.0);
              v2Role.cpuMultiplier = isCudaChoice ? 1.0 :
                static_cast<double>(v2Timing->threads) / quotaScale;
              v2Role.embeddingMs = v2Timing->embeddingMs;
              v2Role.headMs = v2Timing->headMs;
              v2Role.tpSyncMs = v2Timing->tpSyncMs;
              v2Role.tensorParallel = degree > 1;
              v2Role.quotaScale = quotaScale;
              v2Role.providerThreads = providerThreads;
              v2RoleValid = std::isfinite(v2Role.cpuMultiplier) && v2Role.cpuMultiplier > 0.0;
              if (!v2RoleValid) {
                makeUnscoreable(result, "CPU_QUOTA_UNKNOWN");
                v2Role.cpuMultiplier = 1.0;
              }
              if (waitValue.is_null() && observedQueueDepth &&
                  role.layerEnd > role.layerBegin && control->costInput->generatedTokens > 0) {
                const double scaled = (role.layerEnd - role.layerBegin) * v2Role.cpuMultiplier;
                const double bound = detail::calibratedQueueWait(
                  scaled * v2Role.compute.prefillMsPerLayer, scaled * v2Role.compute.decodeMsPerLayer,
                  control->costInput->generatedTokens, *observedQueueDepth, workerCount);
                if (std::isfinite(bound)) {
                  waitMs = bound;
                  waitValue = bound;
                  waitSource = "calibrated_queue_bound";
                }
              }
              v2Role.waitMs = waitMs;
              localCost = tierPrepare + waitMs;
            }
          }
        }
        else if (const auto bucket = profile.byDegree.find(degree);
                 bucket != profile.byDegree.end()) {
          // Legacy modes keep the v1 three-state pricing: only an exact loaded
          // session is warm; assembled and cold both use cold_ms.
          localCost = waitMs + (exactLoaded ? bucket->second.warmMs : bucket->second.coldMs);
        }
        if (waitValue.is_null() && (!values.contains("queue_depth") ||
            values.at("queue_depth") != 0))
          makeUnscoreable(result, "QUEUE_WAIT_UNKNOWN");
      }
      if (waitValue.is_null()) {
        ++result.unknownWaitCount;
      }
      else if (waitSource == "calibrated_queue_bound") {
        // A calibrated bound dominates the zero-wait observation of an idle
        // role for the assignment-level wait source.
        result.waitSource = waitSource;
      }
      else if (result.waitSource.empty() && waitSource != "empty_queue") {
        result.waitSource = waitSource;
      }
      if (!std::isfinite(localCost))
        makeUnscoreable(result, "NODE_COST_OVERFLOW");
      nodeCostMs.emplace(key, std::isfinite(localCost) ? localCost : 0.0);
      if (v2Cost)
        costModel.roles.emplace(key, v2Role);
      NativeJson queueDepth(nullptr);
      if (values.contains("queue_depth")) {
        const auto depth = jsonUnsigned(values.at("queue_depth"));
        if (depth) queueDepth = *depth;
      }
      NativeJson costRow{
        {"role_key", key}, {"provider", choice.provider},
        {"preparation_ms", prep ? NativeJson(*prep) : NativeJson(nullptr)},
        {"queue_wait_ms", waitValue}, {"queue_depth", queueDepth}};
      if (v2Cost) {
        const auto charge = ProviderResourceUsage::roleCharge(role, choice.backend);
        const auto threadCount = threadsByProvider.find(choice.provider);
        costRow["prepare_ms"] = v2RoleValid || v2Timing ? NativeJson(v2Role.prepareMs)
                                                        : NativeJson(nullptr);
        if (missingBytes) {
          costRow["missing_verified_bytes"] = *missingBytes;
          costRow["repo_read_ms"] = acquisitionMs ? NativeJson(*acquisitionMs) : NativeJson(nullptr);
          costRow["repo_rate_source"] = *missingBytes == 0 ? "LOCAL" :
            acquisitionMs ? "DATA_FETCH" : "UNKNOWN";
        }
        costRow["wait_ms"] = waitValue;
        costRow["wait_source"] = waitSource.empty() ? NativeJson(nullptr)
                                                    : NativeJson(waitSource);
        costRow["residency_tier"] = residencyTier == RoleResidencyTier::EXACT_LOADED ?
          "EXACT_LOADED" : residencyTier == RoleResidencyTier::ASSEMBLED ?
          "ASSEMBLED" : "COLD";
        costRow["effective_cpu_scale"] = v2Role.providerThreads != 0 ?
          NativeJson(v2Role.quotaScale) : NativeJson(nullptr);
        costRow["cpu_time_multiplier"] = NativeJson(v2Role.cpuMultiplier);
        if (v2Role.compute.fromBenchmark) {
          costRow["compute_source"] = "ACK_MEASURED";
          costRow["prefill_multiplier"] = v2Role.compute.prefillMultiplier;
          costRow["decode_multiplier"] = v2Role.compute.decodeMultiplier;
          costRow["base_prefill_ms_per_layer"] = v2Timing->prefillMsPerLayer;
          costRow["base_decode_ms_per_layer"] = v2Timing->decodeMsPerLayer;
        }
        if (v2Role.compute.observedAtMs || v2Role.compute.fromBenchmark) {
          costRow["compute_observed_at_ms"] = v2Role.compute.observedAtMs;
          costRow["prefill_ms_per_layer"] = v2Role.compute.prefillMsPerLayer;
          costRow["decode_ms_per_layer"] = v2Role.compute.decodeMsPerLayer;
        }
        costRow["calibrated_threads"] = v2Timing ? NativeJson(v2Timing->threads)
                                                 : NativeJson(nullptr);
        costRow["threads"] = threadCount == threadsByProvider.end() ?
          NativeJson(1U) : NativeJson(threadCount->second);
        costRow["charged_host_bytes"] = charge ? NativeJson(charge->first) : NativeJson(nullptr);
        costRow["charged_staging_bytes"] = charge ? NativeJson(charge->second)
                                                  : NativeJson(nullptr);
      }
      result.roleCosts.push_back(std::move(costRow));
    }

    if (complete && requestCost) {
      if (!control || !control->costInput) {
        makeUnscoreable(result, "GENERATION_CONTRACT_UNKNOWN");
        return result;
      }
      const auto& input = *control->costInput;
      // One sample per direction, even when hundreds of steps use that link.
      struct Link
      {
        double rate = 0;
        double rtt = 0;
        std::size_t index = 0;
        double wireOverheadRatio = V4_DEFAULT_WIRE_OVERHEAD_RATIO;
        double lossRatio = 0.0;
        double rttTilde = 0.0;
        double segmentPayload = static_cast<double>(V4_DEFAULT_TENSOR_SEGMENT_PAYLOAD_BYTES);
        std::uint64_t totalBytes = 0;
        double totalTransferMs = 0.0;
      };
      std::map<std::pair<std::string, std::string>, Link> links;
      // Segment payload of the destination Provider, when its admitted offer
      // carries one; the request-cost-v2 retransmission count uses it.
      const auto segmentPayloadFor = [&](const std::string& provider) -> std::uint64_t {
        if (!snapshot.contains("provider_offers") ||
            !snapshot.at("provider_offers").is_array())
          return V4_DEFAULT_TENSOR_SEGMENT_PAYLOAD_BYTES;
        for (const auto& offer : snapshot.at("provider_offers")) {
          if (!offer.is_object() || offer.value("provider", std::string{}) != provider ||
              !offer.contains("tensor_segment_payload_bytes"))
            continue;
          const auto value = jsonUnsigned(offer.at("tensor_segment_payload_bytes"));
          if (value && *value != 0)
            return *value;
        }
        return V4_DEFAULT_TENSOR_SEGMENT_PAYLOAD_BYTES;
      };
      const auto transfer = [&](const std::string& source, const std::string& target,
                                std::optional<std::uint64_t> bytes, std::uint64_t repetitions) {
        const auto& from = state.assignments.at(source).provider;
        const auto& to = state.assignments.at(target).provider;
        auto [it, inserted] = links.try_emplace({from, to});
        auto& link = it->second;
        if (inserted) {
          const auto rate = findV4MeasuredRate(snapshot, from, to, nowMs, v2Cost);
          const auto rtt = observeRtt(from, to);
          if (!rate) {
            result.missingGoodputEdges.emplace_back(from, to);
            makeUnscoreable(result, "TRANSFER_RATE_UNKNOWN");
          }
          if (!rtt) makeUnscoreable(result, "TRANSFER_RTT_UNKNOWN");
          if (rate && rtt) {
            link.rate = rate->mbps;
            for (const auto* peer : {&from, &to}) {
              const auto cap = nicLimitMbpsByProvider.find(*peer);
              if (cap != nicLimitMbpsByProvider.end())
                link.rate = std::min(link.rate, cap->second);
            }
            link.rtt = rtt->milliseconds;
            link.index = result.edgeCosts.size();
            link.wireOverheadRatio = rate->wireOverheadRatio;
            link.lossRatio = rate->lossRatio;
            const auto reciprocalRtt = (v2Cost && rate->rttJitterP90Ms)
              ? findV4MeasuredRtt(snapshot, to, from, nowMs)
              : std::nullopt;
            const double baseRtt = reciprocalRtt
              ? std::min(link.rtt, reciprocalRtt->milliseconds)
              : link.rtt;
            const std::optional<double> effectiveRttP90 = rate->rttJitterP90Ms
              ? std::optional<double>(baseRtt + *rate->rttJitterP90Ms)
              : rate->rttP90Ms;
            link.rttTilde = effectiveRttP90.value_or(link.rtt);
            const auto segPayloadBytes = segmentPayloadFor(to);
            link.segmentPayload = static_cast<double>(segPayloadBytes);
            NativeJson edgeRow{
              {"src_peer", from}, {"dst_peer", to}, {"producer_role", source},
              {"consumer_role", target}, {"sample_digest", rate->sampleDigest},
              {"goodput_mbps", rate->mbps}, {"estimated_transfer_rate_mbps", link.rate},
              {"rate_method", rate->method}, {"round_trip_ms", link.rtt},
              {"round_trip_digest", rtt->sampleDigest}, {"estimated_bytes", 0U},
              {"transfer_ms", 0.0}};
            if (v2Cost) {
              edgeRow["rate_source"] = rate->method;
              edgeRow["wire_overhead_ratio"] = rate->wireOverheadRatio;
              edgeRow["loss_ratio"] = rate->lossRatio;
              edgeRow["rtt_p90_ms"] = effectiveRttP90
                ? NativeJson(*effectiveRttP90) : NativeJson(nullptr);
              edgeRow["retransmit_segment_payload_bytes"] = segPayloadBytes;
            }
            result.edgeCosts.push_back(std::move(edgeRow));
          }
        }
        if (!bytes || !*bytes)
          makeUnscoreable(result, "TRANSFER_BYTES_UNKNOWN");
        if (!bytes || !*bytes || link.rate <= 0) return V4TransferTiming{0.0, 0.0};
        double serMs = 8.0 * *bytes / (1000.0 * link.rate);
        double ms = std::max(link.rtt, serMs);
        if (v2Cost) {
          // Additive transfer model (contract §5.3):
          // T_tx = RTT~ + 8*B*eta/(1000*R)
          //      + N_seg(B*eta) * p/(1-min(p,0.5)) * beta_retx * max(RTT~, tau_min)
          const double tauMin = std::max(link.rttTilde, V4_MIN_RETRANSMIT_RTT_MS);
          const double wireBytes = static_cast<double>(*bytes) * link.wireOverheadRatio;
          serMs = 8.0 * wireBytes / (1000.0 * link.rate);
          const double segments = std::ceil(wireBytes / std::max(1.0, link.segmentPayload));
          const double boundedLoss = std::min(std::max(0.0, link.lossRatio), 0.5);
          const double retransmit = segments * boundedLoss / (1.0 - boundedLoss) *
            V4_RETRANSMIT_COST_FACTOR * tauMin;
          ms = link.rttTilde + serMs + retransmit;
        }
        const auto cumulative = link.totalTransferMs + ms * repetitions;
        if (repetitions > (UINT64_MAX - link.totalBytes) / *bytes || !std::isfinite(cumulative)) {
          makeUnscoreable(result, "TRANSFER_COST_OVERFLOW");
          return V4TransferTiming{0.0, 0.0};
        }
        link.totalBytes += *bytes * repetitions;
        link.totalTransferMs = cumulative;
        return V4TransferTiming{ms, std::min(ms, serMs)};
      };
      estimateRequestCost(input, state, roleByKey, orderedRoleKeys, edges, nodeCostMs,
                          transfer, result, control, &costModel,
                          stepSchedule ? &*stepSchedule : nullptr);
      for (const auto& [key, link] : links) {
        if (link.rate <= 0)
          continue;
        auto& row = result.edgeCosts.at(link.index);
        row["estimated_bytes"] = link.totalBytes;
        row["transfer_ms"] = link.totalTransferMs;
      }
      if (!result.missingRttEdges.empty())
        result.peerRttMaxMs.reset();
      return result;
    }

    std::map<std::string, double> finishAt;
    for (const auto& key : orderedRoleKeys) {
      if (!assigned(key))
        continue;
      double predecessorFinish = 0.0;
      for (const auto& edge : edges) {
        if (edge.consumerRole != key || !assigned(edge.producerRole))
          continue;
        const auto& src = state.assignments.at(edge.producerRole).provider;
        const auto& dst = state.assignments.at(edge.consumerRole).provider;
        double transferMs = 0.0;
        NativeJson edgeCost;
        if (complete) {
          edgeCost = NativeJson{{"producer_role", edge.producerRole},
            {"consumer_role", edge.consumerRole}, {"src_peer", src}, {"dst_peer", dst},
            {"estimated_bytes", edge.bytesKnown ? NativeJson(edge.bytes) : NativeJson(nullptr)}};
        }
        if (src != dst) {
          const auto measuredRate = findV4MeasuredRate(snapshot, src, dst, nowMs);
          const auto measuredRtt = !edge.bytesKnown || edge.bytes != 0 ?
            observeRtt(src, dst) : std::nullopt;
          if (!edge.bytesKnown) {
            if (!measuredRate)
              result.missingGoodputEdges.emplace_back(src, dst);
            makeUnscoreable(result, "TRANSFER_BYTES_UNKNOWN");
            continue;
          }
          if (edge.bytes != 0) {
            if (!measuredRate) {
              result.missingGoodputEdges.emplace_back(src, dst);
              makeUnscoreable(result, "TRANSFER_RATE_UNKNOWN");
              continue;
            }
            // Apply each endpoint's configured ceiling to the cost estimate.
            // Only an admitted directed sample supplies path goodput.
            double rateMbps = measuredRate->mbps;
            for (const auto* peer : {&src, &dst}) {
              const auto limit = nicLimitMbpsByProvider.find(*peer);
              if (limit != nicLimitMbpsByProvider.end()) {
                rateMbps = std::min(rateMbps, limit->second);
              }
            }
            const long double transfer = static_cast<long double>(edge.bytes) * 8.0L /
              (static_cast<long double>(rateMbps) * 1000000.0L) * 1000.0L;
            if (!std::isfinite(static_cast<double>(transfer)) || transfer < 0.0L ||
                transfer > std::numeric_limits<double>::max()) {
              makeUnscoreable(result, "TRANSFER_COST_OVERFLOW");
              continue;
            }
            transferMs = static_cast<double>(transfer);
            if (measuredRate->method == "ACTIVE_PROBE_GOODPUT" && measuredRtt)
              transferMs = std::max(transferMs, measuredRtt->milliseconds);
            if (complete) {
              edgeCost["rate_method"] = measuredRate->method;
              edgeCost["goodput_mbps"] = measuredRate->mbps;
              edgeCost["estimated_transfer_rate_mbps"] = rateMbps;
              edgeCost["sample_digest"] = measuredRate->sampleDigest;
              edgeCost["round_trip_ms"] = measuredRtt
                ? NativeJson(measuredRtt->milliseconds) : NativeJson(nullptr);
              edgeCost["round_trip_digest"] = measuredRtt
                ? NativeJson(measuredRtt->sampleDigest) : NativeJson(nullptr);
            }
          }
          else if (complete) {
            edgeCost["rate_method"] = "KNOWN_ZERO_BYTES";
            edgeCost["goodput_mbps"] = nullptr;
            edgeCost["sample_digest"] = nullptr;
            edgeCost["round_trip_ms"] = nullptr;
            edgeCost["round_trip_digest"] = nullptr;
          }
        }
        else if (complete) {
          edgeCost["rate_method"] = "LOCAL";
          edgeCost["goodput_mbps"] = nullptr;
          edgeCost["sample_digest"] = nullptr;
        }
        if (complete) {
          edgeCost["transfer_ms"] = transferMs;
          result.edgeCosts.push_back(std::move(edgeCost));
        }
        const auto upstream = finishAt.find(edge.producerRole);
        if (upstream != finishAt.end())
          predecessorFinish = std::max(predecessorFinish, upstream->second + transferMs);
      }
      const auto node = nodeCostMs.find(key);
      const auto local = node == nodeCostMs.end() ? 0.0 : node->second;
      finishAt[key] = predecessorFinish + local;
      result.dataFlowCriticalPathMs = std::max(result.dataFlowCriticalPathMs,
                                               finishAt[key]);
    }

    if (complete) {
      for (const auto& edge : feedbackEdges) {
        if (!assigned(edge.producerRole) || !assigned(edge.consumerRole))
          continue;
        const auto& src = state.assignments.at(edge.producerRole).provider;
        const auto& dst = state.assignments.at(edge.consumerRole).provider;
        if (src != dst) {
          observeRtt(src, dst);
          makeUnscoreable(result, "REPEATED_FEEDBACK_TRANSFER_UNMODELED");
        }
      }
      if (state.assignments.size() != orderedRoleKeys.size())
        makeUnscoreable(result, "PARTIAL_ASSIGNMENT");
    }
    if (!result.missingRttEdges.empty())
      result.peerRttMaxMs.reset();
    if (m_advisor != NativePlacementAdvisorMode::Off && control &&
        control->costInput && control->costInput->calibration &&
        control->costInput->plan && result.scoreable) {
      // The network-aware objective does not rank by calibrated compute time,
      // but the advisor still needs the analytical timing as its input.
      const auto& profile = *control->costInput->calibration;
      const auto& costPlan = *control->costInput->plan;
      std::map<std::string, std::size_t> operations;
      for (const auto& step : costPlan.steps)
        if (step.iterations == 1) ++operations[step.unitId];
      double prefill = 0.0;
      double decode = 0.0;
      bool completeTiming = true;
      for (const auto& key : orderedRoleKeys) {
        if (!assigned(key)) continue;
        const auto& role = *roleByKey.at(key);
        if (v2Cost) {
          const auto v2Role = costModel.roles.find(key);
          if (v2Role == costModel.roles.end() || !v2Role->second.timing ||
              state.assignments.at(key).backend != profile.backend ||
              role.layerEnd <= role.layerBegin) {
            completeTiming = false;
            break;
          }
          const auto& timing = *v2Role->second.timing;
          const auto layers = static_cast<double>(role.layerEnd - role.layerBegin);
          const auto multiplier = v2Role->second.cpuMultiplier;
          const double steps = static_cast<double>(std::max<std::size_t>(1, operations[key]));
          const double tpSync = costPlan.degreeForRole(key) > 1 ?
            timing.tpSyncMs * steps * multiplier : 0.0;
          prefill += v2Role->second.compute.prefillMsPerLayer * layers * multiplier + tpSync;
          decode += v2Role->second.compute.decodeMsPerLayer * layers * multiplier + tpSync;
          continue;
        }
        const auto timing = profile.byDegree.find(costPlan.degreeForRole(key));
        if (timing == profile.byDegree.end() ||
            state.assignments.at(key).backend != profile.backend ||
            role.layerEnd <= role.layerBegin) {
          completeTiming = false;
          break;
        }
        const auto layers = static_cast<double>(role.layerEnd - role.layerBegin);
        const auto perStep = layers / std::max<std::size_t>(1, operations[key]);
        prefill += timing->second.prefillMsPerLayer * perStep;
        decode += timing->second.decodeMsPerLayer * perStep;
      }
      if (completeTiming && std::isfinite(prefill) && std::isfinite(decode)) {
        result.prefillMs = prefill;
        result.decodeMs = decode;
        double prepare = 0.0;
        for (const auto& row : result.roleCosts) {
          if (row.contains("preparation_ms") && row.at("preparation_ms").is_number())
            prepare = std::max(prepare, row.at("preparation_ms").get<double>());
        }
        result.prepareMs = v2Cost ? result.providerPrepareMs : prepare;
      }
    }
    result.scoreMs = result.controlPathMs + result.dataFlowCriticalPathMs;
    if (!std::isfinite(result.scoreMs))
      makeUnscoreable(result, "PLACEMENT_SCORE_OVERFLOW");
    return result;
  };

  const auto stateLexical = [](const V4BeamState& state) {
    std::vector<std::string> result;
    for (const auto& item : state.assignments)
      result.push_back(item.first + "|" + item.second.provider + "|" +
                       item.second.device + "|" + item.second.backend);
    return result;
  };

  const auto* costInput = control ? control->costInput : nullptr;
  const bool ranking = m_scoreMode == "linear-rank";
  bool useModel = m_weights && costInput && costInput->prediction;
  std::chrono::nanoseconds predictionTime{0};
  const auto features = [&](const V4AssignmentEvaluation& value, std::size_t count) {
    return std::vector<double>{
      double(costInput->inputTokens), double(costInput->generatedTokens), double(count),
      value.controlPathMs, value.prepareMs, value.prefillMs, value.decodeMs,
      value.peerRttMaxMs.value_or(0), double(!value.missingGoodputEdges.empty() ||
                                            !value.missingRttEdges.empty())};
  };
  const auto predict = [&](const V4AssignmentEvaluation& value, std::size_t count) {
    const auto start = std::chrono::steady_clock::now();
    const auto score = predictPlacementValue(*m_weights, features(value, count));
    predictionTime += std::chrono::steady_clock::now() - start;
    if (!score)
      useModel = false;
    return score.value_or(0);
  };

  bool truncated = false;
  const bool enumerateAll = requestCost && control && control->costInput &&
                            control->costInput->visit;
  std::vector<V4BeamState> beam(1);
  statesExamined = 1;
  for (const auto& roleKey : orderedRoleKeys) {
    requireV4SearchActive(control);
    const auto& role = *roleByKey.at(roleKey);
    std::vector<V4BeamState> next;
    for (const auto& state : beam) {
      requireV4SearchActive(control);
      std::vector<Cost> choices;
      std::vector<Cost> preferredChoices;
      std::vector<Cost> distinctChoices;
      const auto preferred = context.preferredProvidersByRole.find(roleKey);
      for (const auto& admitted : offers) {
        requireV4SearchActive(control);
        const auto& offer = admitted.observation();
        if (!providerRespectsPeerSeparation(context, roleKey, offer.provider, [&] (const auto& peer) {
              const auto match = state.assignments.find(peer);
              return match == state.assignments.end() ? std::string{} : match->second.provider;
            }))
          continue;
        const auto* facts = offerV4ByProvider.at(offer.provider);
        const auto usage = providerResourceUsage(state.resourceUsageByProvider, offer.provider);
        const auto feasible = feasibleChoices(role, offer,
          context, nowMs, nullptr);
        for (const auto& choice : feasible) {
          const auto resident = residentSourceBytes(role, offer, std::get<9>(choice),
                                                    std::get<10>(choice), nowMs,
                                                    orderedRoleKeys.size());
          if (!usage.fits(role, std::get<10>(choice), facts, context.requireResourceEvidence,
                          resident, offer.onnxCpuThreads))
            continue;
          const auto& device = std::get<9>(choice);
          if (device != "cpu" && state.usedDevices.count(
                std::make_pair(offer.provider, device)) != 0)
            continue;
          choices.push_back(choice);
          if (preferred != context.preferredProvidersByRole.end() &&
              offer.provider == preferred->second)
            preferredChoices.push_back(choice);
          if (state.usedProviders.count(offer.provider) == 0)
            distinctChoices.push_back(choice);
        }
      }
      if (!requestCost) {
        if (!preferredChoices.empty()) choices.swap(preferredChoices);
        else if (!distinctChoices.empty()) choices.swap(distinctChoices);
      }
      std::sort(choices.begin(), choices.end(), [] (const auto& left, const auto& right) {
        return std::tie(std::get<8>(left), std::get<9>(left), std::get<10>(left)) <
               std::tie(std::get<8>(right), std::get<9>(right), std::get<10>(right));
      });
      for (const auto& choice : choices) {
        requireV4SearchActive(control);
        if (statesExamined >= m_maxAssignmentStates)
          return baseline("MAX_ASSIGNMENT_STATES", statesExamined, chirps);
        ++statesExamined;
        V4BeamState child = state;
        const auto provider = std::get<8>(choice);
        const auto device = std::get<9>(choice);
        const auto backend = std::get<10>(choice);
        child.assignments.emplace(roleKey,
          V4RoleChoice{choice, provider, device, backend});
        child.usedProviders.insert(provider);
        child.resourceUsageByProvider[provider].add(role, backend, std::get<11>(choice));
        if (device != "cpu") child.usedDevices.insert({provider, device});
        next.push_back(std::move(child));
      }
    }
    if (next.empty())
      return baseline("NO_COMPLETE_FEASIBLE_ASSIGNMENT", statesExamined, chirps);
    const auto beforeRank = !ranking ? next.end() : std::stable_partition(next.begin(), next.end(),
      [](const auto& state) { return !state.rankOnly; });
    const auto baselineCount = static_cast<size_t>(beforeRank - next.begin());
    if (!enumerateAll && (!requestCost || baselineCount > m_beamWidth)) {
      using PartialKey = std::tuple<
        bool, double, bool, std::optional<double>, std::size_t, int, double,
        std::vector<std::string>>;
      std::vector<std::pair<PartialKey, std::size_t>> keyed;
      keyed.reserve(baselineCount);
      for (std::size_t i = 0; i < baselineCount; ++i) {
        requireV4SearchActive(control);
        const auto eval = evaluate(next[i], false);
        keyed.emplace_back(
          PartialKey(!eval.scoreable, eval.scoreMs, !eval.peerRttMaxMs, eval.peerRttMaxMs,
                     eval.unknownWaitCount, eval.queueDepthComplete ? 0 : 1,
                     eval.queueDepthSum, stateLexical(next[i])),
          i);
      }
      std::stable_sort(keyed.begin(), keyed.end(),
        [](const auto& left, const auto& right) { return left.first < right.first; });
      std::vector<V4BeamState> reordered;
      reordered.reserve(baselineCount);
      for (const auto& entry : keyed)
        reordered.push_back(std::move(next[entry.second]));
      for (std::size_t i = 0; i < baselineCount; ++i)
        next[i] = std::move(reordered[i]);
    }
    if (!enumerateAll && (baselineCount > m_beamWidth || beforeRank != next.end())) {
      truncated = true;
      const auto retained = std::min(baselineCount, m_beamWidth);
      auto extra = next.begin() + retained;
      if (ranking && useModel) {
        for (auto i = extra; i != next.end() && useModel; ++i) {
          requireV4SearchActive(control);
          i->rankOnly = true;
          i->prediction = predict(evaluate(*i, false), i->assignments.size());
        }
        if (useModel) {
          std::stable_sort(extra, next.end(), [](const auto& a, const auto& b) {
            return a.prediction < b.prediction;
          });
          extra += std::min<std::ptrdiff_t>(4, next.end() - extra);
        }
      }
      next.erase(extra, next.end());
    }
    beam = std::move(next);
  }

  struct Finalist
  {
    double prediction;
    const V4BeamState* state;
    V4AssignmentEvaluation evaluation;
  };
  std::vector<Finalist> finalists;
  std::optional<V4BeamState> bestState;
  std::optional<V4AssignmentEvaluation> bestEvaluation;
  using DirectedEdge = std::pair<std::string, std::string>;
  std::map<DirectedEdge, double> optimisticScoreByMissingEdge;
  using Bundle = detail::PlacementProbeBundle;
  std::vector<std::pair<double, Bundle>> bundles;
  std::vector<std::pair<double, Bundle>> oversizedBundles;
  std::set<DirectedEdge> missingRates;
  std::set<DirectedEdge> missingRtts;
  const bool mayProbe = !context.placementProbeRoundCompleted &&
    (!context.allowedGoodputEdges.empty() || !context.allowedRttPairs.empty());
  std::string firstUnscoreableReason;
  // Observation only: the decision reports the first unscoreable reason, which
  // need not be the reason a fully covered assignment failed. Record the first
  // few unscoreable states with their assignment so a run can tell which
  // condition blocked them. Nothing here changes a decision or a criterion.
  std::map<std::string, std::size_t> unscoreableReasonCounts;
  std::size_t unscoreableLogged = 0;
  for (const auto& state : beam) {
    requireV4SearchActive(control);
    const auto current = evaluate(state, true);
    if (enumerateAll) {
      std::map<std::string, std::string> assignment;
      for (const auto& [key, choice] : state.assignments)
        assignment.emplace(key, choice.provider);
      control->costInput->visit(assignment, current.scoreable ?
        std::optional<double>(current.scoreMs) : std::nullopt);
    }
    // Offline labels come from independent fixed executions. Keep the native
    // alternatives together under one authenticated snapshot, never in IPC.
    if (m_advisor == NativePlacementAdvisorMode::Shadow && costInput && current.scoreable &&
        !truncated && beam.size() <= 32 && isRuntimeEvidenceEnabled()) {
      NativeJson mapping = NativeJson::object();
      for (const auto& [key, choice] : state.assignments) {
        const auto& role = *roleByKey.at(key);
        mapping[key] = {{"provider", choice.provider}, {"backend", choice.backend},
                        {"artifact", role.artifactDigest}, {"begin", role.layerBegin},
                        {"end", role.layerEnd}};
      }
      const NativeJson row{{"snapshot", context.placementObservationSnapshotDigest},
                           {"candidate", context.placementCandidateDigest},
                           {"mapping", std::move(mapping)}, {"predicted_ms", current.scoreMs},
                           {"features", features(current, state.assignments.size())}};
      logRuntimeEvidence("NDNSF_DI_PLACEMENT_ALTERNATIVE requestId=" + context.requestId +
        " row=" + nativeCanonicalJson(row));
    }
    if (current.scoreable && useModel) {
      const auto value = predict(current, state.assignments.size());
      const auto score = ranking ? current.scoreMs : current.scoreMs * value;
      if (!std::isfinite(score))
        useModel = false;
      if (useModel) {
        auto evaluation = current;
        evaluation.scoreMs = score;
        finalists.push_back({ranking ? value : score, &state, std::move(evaluation)});
        std::stable_sort(finalists.begin(), finalists.end(), [](const auto& a, const auto& b) {
          return a.prediction < b.prediction;
        });
        if (finalists.size() > (ranking ? 4U : 1U))
          finalists.pop_back();
      }
    }
    if (state.rankOnly)
      continue;
    if (mayProbe && requestCost) {
      const auto count = current.missingGoodputEdges.size() + current.missingRttEdges.size();
      if (count > 0 && count <= Bundle::LIMIT) {
        bundles.emplace_back(current.scoreMs, Bundle{
          {current.missingGoodputEdges.begin(), current.missingGoodputEdges.end()},
          {current.missingRttEdges.begin(), current.missingRttEdges.end()}});
      }
      else if (count > Bundle::LIMIT) {
        oversizedBundles.emplace_back(current.scoreMs, Bundle{
          {current.missingGoodputEdges.begin(), current.missingGoodputEdges.end()},
          {current.missingRttEdges.begin(), current.missingRttEdges.end()}});
      }
    }
    else if (mayProbe) {
      const auto collect = [&](const auto& edges, auto& missing) {
        for (const auto& edge : edges) {
          missing.insert(edge);
          auto best = optimisticScoreByMissingEdge.try_emplace(edge, current.scoreMs).first;
          best->second = std::min(best->second, current.scoreMs);
        }
      };
      collect(current.missingGoodputEdges, missingRates);
      collect(current.missingRttEdges, missingRtts);
    }
    if (!current.scoreable) {
      if (firstUnscoreableReason.empty()) firstUnscoreableReason = current.reason;
      ++unscoreableReasonCounts[current.reason];
      if (unscoreableLogged < 8) {
        ++unscoreableLogged;
        std::string mapping;
        for (const auto& item : state.assignments) {
          if (!mapping.empty()) mapping += ",";
          mapping += item.first + "=" + item.second.provider;
        }
        logRuntimeEvidence("NDNSF_DI_V4_UNSCOREABLE_STATE requestId=" + context.requestId +
          " reason=" + current.reason + " mapping=" + mapping +
          " missing_goodput=" + std::to_string(current.missingGoodputEdges.size()) +
          " missing_rtt=" + std::to_string(current.missingRttEdges.size()));
      }
      if (!current.peerRttMaxMs) continue;
    }
    // A complete cost wins. For ties and unpriced layouts compare the slowest
    // measured peer, then retain the existing deterministic queue/name order.
    const auto rank = [&](const auto& evaluation, const auto& assignment) {
      return std::make_tuple(!evaluation.scoreable, evaluation.scoreable ? evaluation.scoreMs : 0.0,
        !evaluation.peerRttMaxMs, evaluation.peerRttMaxMs, evaluation.unknownWaitCount,
        !evaluation.queueDepthComplete, evaluation.queueDepthSum, stateLexical(assignment));
    };
    if (!bestEvaluation || rank(current, state) < rank(*bestEvaluation, *bestState)) {
      bestState = state;
      bestEvaluation = current;
    }
  }

  // Measure competitive feasible assignments in one bounded round. An
  // optimistic score treats missing transfer time as zero. Probing only the
  // first such assignment would leave its alternatives unscorable.
  if (!bundles.empty() || !oversizedBundles.empty() || !optimisticScoreByMissingEdge.empty()) {
    std::set<DirectedEdge> allowedGoodputEdges;
    std::set<DirectedEdge> allowedRttPairs;
    for (const auto& edge : context.allowedGoodputEdges) {
      if (edge.is_object() && edge.contains("src_provider") &&
          edge.at("src_provider").is_string() && edge.contains("dst_provider") &&
          edge.at("dst_provider").is_string()) {
        allowedGoodputEdges.emplace(edge.at("src_provider").get<std::string>(),
                                    edge.at("dst_provider").get<std::string>());
      }
    }
    for (const auto& pair : context.allowedRttPairs) {
      if (pair.is_object() && pair.contains("src_provider") &&
          pair.at("src_provider").is_string() && pair.contains("dst_provider") &&
          pair.at("dst_provider").is_string()) {
        allowedRttPairs.emplace(pair.at("src_provider").get<std::string>(),
                                pair.at("dst_provider").get<std::string>());
      }
    }
    std::vector<std::pair<double, DirectedEdge>> orderedEdges;
    for (const auto& [edge, score] : optimisticScoreByMissingEdge) {
      if (!bestEvaluation || !bestEvaluation->scoreable || score <= bestEvaluation->scoreMs)
        orderedEdges.emplace_back(score, edge);
    }
    std::sort(orderedEdges.begin(), orderedEdges.end());

    Bundle selected;
    // A partial bundle cannot price an assignment. Never spend the entire
    // budget on rates and leave all competitive paths without RTT.
    std::stable_sort(bundles.begin(), bundles.end(), [](const auto& a, const auto& b) {
      return a.first < b.first;
    });
    for (const auto& [score, bundle] : bundles) {
      requireV4SearchActive(control);
      if (bestEvaluation && bestEvaluation->scoreable && score > bestEvaluation->scoreMs)
        break;
      const auto allowed = [&](const auto& edge) {
        return allowedRttPairs.count({edge.second, edge.first});
      };
      if (std::includes(allowedGoodputEdges.begin(), allowedGoodputEdges.end(),
                        bundle.rates.begin(), bundle.rates.end()) &&
          std::all_of(bundle.rtts.begin(), bundle.rtts.end(), allowed))
        selected.include(bundle);
    }
    if (selected.rates.empty() && selected.rtts.empty() && !oversizedBundles.empty()) {
      std::stable_sort(oversizedBundles.begin(), oversizedBundles.end(),
        [](const auto& a, const auto& b) { return a.first < b.first; });
      const auto allowedRtt = [&](const auto& edge) {
        return allowedRttPairs.count({edge.second, edge.first}) != 0;
      };
      for (const auto& [score, bundle] : oversizedBundles) {
        requireV4SearchActive(control);
        if (bestEvaluation && bestEvaluation->scoreable && score > bestEvaluation->scoreMs)
          break;
        if (!std::includes(allowedGoodputEdges.begin(), allowedGoodputEdges.end(),
                           bundle.rates.begin(), bundle.rates.end()) ||
            !std::all_of(bundle.rtts.begin(), bundle.rtts.end(), allowedRtt))
          continue;
        for (const auto& edge : bundle.rates) {
          requireV4SearchActive(control);
          Bundle step;
          step.rates.insert(edge);
          if (bundle.rtts.count(edge))
            step.rtts.insert(edge);
          if (!selected.include(step)) {
            if (step.rtts.empty() || !selected.include(Bundle{{edge}, {}}))
              break;
          }
        }
        for (const auto& edge : bundle.rtts) {
          if (selected.rtts.count(edge))
            continue;
          requireV4SearchActive(control);
          if (!selected.include(Bundle{{}, {edge}}))
            break;
        }
        if (!selected.rates.empty() || !selected.rtts.empty())
          break;
      }
    }
    // The legacy policy can price individual links with rate alone.
    for (const bool rtt : {false, true}) {
      for (const auto& item : orderedEdges) {
        if (selected.rates.size() + selected.rtts.size() >= Bundle::LIMIT)
          break;
        requireV4SearchActive(control);
        const auto& edge = item.second;
        const auto pair = rtt ? DirectedEdge{edge.second, edge.first} : edge;
        if ((rtt ? missingRtts : missingRates).count(edge) &&
            (rtt ? allowedRttPairs : allowedGoodputEdges).count(pair))
          (rtt ? selected.rtts : selected.rates).insert(edge);
      }
    }
    if (!selected.rates.empty() || !selected.rtts.empty()) {
      auto intent = selected.intent();
      NativeRolePlacementProposalV3 deferred{
        context, ackClosedDigest, policy, {}, {}, {}, std::nullopt, std::nullopt};
      deferred.placementProbeIntent = std::move(intent);
      return deferred;
    }
  }

  if (!bestState || !bestEvaluation) {
    const auto reason = firstUnscoreableReason.empty() ?
      "NO_COMPLETE_SCORED_ASSIGNMENT" : firstUnscoreableReason;
    std::string counts;
    for (const auto& item : unscoreableReasonCounts) {
      if (!counts.empty()) counts += ",";
      counts += item.first + "=" + std::to_string(item.second);
    }
    logRuntimeEvidence("NDNSF_DI_V4_UNSCOREABLE_SUMMARY requestId=" + context.requestId +
      " states=" + std::to_string(statesExamined) + " reasons=" + counts);
    return baseline(reason, statesExamined, chirps);
  }

  const auto materialize = [&](const V4BeamState& state, const V4AssignmentEvaluation& evaluation,
                               const std::string& mode) {
    NativeRolePlacementProposalV3 result{
      context, ackClosedDigest, policy, {}, {}, {}, std::nullopt, std::nullopt};
    for (const auto& roleKey : orderedRoleKeys) {
      requireV4SearchActive(control);
      const auto& choice = state.assignments.at(roleKey);
      auto role = *roleByKey.at(roleKey);
      role.selectedRole = roleKey;
      role.backend = choice.backend;
      role.deviceSet = choice.device == "cpu" ?
        std::vector<std::string>{} : std::vector<std::string>{choice.device};
      validateNativeAssembly(role);
      result.roles.push_back(std::move(role));
      result.providerByRole.emplace(roleKey, choice.provider);
      const auto admitted = std::find_if(offers.begin(), offers.end(),
        [&choice] (const auto& item) { return item.observation().provider == choice.provider; });
      if (admitted == offers.end())
        throw std::invalid_argument("V4 selected Provider disappeared during placement");
      result.offerDigestByProvider.emplace(choice.provider,
        admitted->observation().offerDigest);
    }
    // Spec 294: the complete assignment exists here, so the sealed training
    // update receivers can be checked exactly.
    const auto receiverViolation = trainingUpdateReceiverViolation(context,
      assignedProvidersByLogicalRole(ranks, roleReferences(roleOrder), result.providerByRole),
      offers);
    if (!receiverViolation.empty())
      throw NativeNoFeasiblePlacement("V4 training placement violates the sealed update "
                                      "receivers: " + receiverViolation);
    result.placementDecisionV4 = makeV4Decision(
      context.placementObservationSnapshotDigest,
      evaluation.scoreable ? "SCORED" : "BASELINE_FALLBACK",
      evaluation.scoreable ? "" : evaluation.reason, m_beamWidth,
      m_maxAssignmentStates, statesExamined,
      assignmentRows(state, roleOrder, keyByLogicalRole, &evaluation),
      evaluation.scoreable ? &evaluation : nullptr, chirps, mode);
    if (m_advisor != NativePlacementAdvisorMode::Off && evaluation.scoreable) {
      auto& decision = *result.placementDecisionV4;
      decision["truncated"] = truncated;
      decision["prepare_ms"] = evaluation.prepareMs;
      decision["prefill_ms"] = evaluation.prefillMs;
      decision["decode_ms"] = evaluation.decodeMs;
    }
    if (evaluation.peerRttMaxMs)
      (*result.placementDecisionV4)["peer_rtt_max_ms"] = *evaluation.peerRttMaxMs;
    if (!context.placementCandidateDigest.empty())
      (*result.placementDecisionV4)["candidate_digest"] = context.placementCandidateDigest;
    return result;
  };
  auto result = materialize(*bestState, *bestEvaluation, m_weights ? "request-cost" : m_scoreMode);
  if (m_weights && costInput && costInput->prediction && bestEvaluation->scoreable) {
    if (useModel) {
      const V4BeamState* winner = &*bestState;
      auto price = *bestEvaluation;
      for (const auto& entry : finalists) {
        if (!ranking || entry.evaluation.scoreMs < price.scoreMs) {
          winner = entry.state;
          price = entry.evaluation;
        }
      }
      costInput->prediction->shadow = m_weights->shadow;
      costInput->prediction->proposal = materialize(*winner, price, m_scoreMode);
    }
    logRuntimeEvidence("NDNSF_DI_PLACEMENT_PREDICTION requestId=" + context.requestId +
      " mode=" + m_scoreMode + " weights=" + m_weights->digest +
      " shadow=" + (m_weights->shadow ? "1" : "0") +
      " status=" + (useModel ? "PREDICTED" : "OUT_OF_DOMAIN") +
      " finalists=" + std::to_string(finalists.size()) +
      " predictionNs=" + std::to_string(predictionTime.count()));
  }
  if (requestCost) {
    if (const auto* slot = bestEvaluation->unpricedSlot) {
      auto dims = NativeJson::array();
      for (const auto& dim : slot->shape)
        std::visit([&](const auto& value) { dims.push_back(value); }, dim);
      logRuntimeEvidence("NDNSF_DI_UNPRICED_SLOT requestId=" + context.requestId +
        " metadata=" + nativeCanonicalJson(NativeJson{{"shape", dims}, {"dtype", slot->dtype},
          {"name_bytes", slot->producerSlotId.size()}}).substr(0, 256));
    }
    logRuntimeEvidence("NDNSF_DI_REQUEST_COST requestId=" + context.requestId +
      " attempt=" + std::to_string(context.attempt) +
      " candidate=" + context.placementCandidateDigest +
      " search=" + (truncated ? "beam" : "exact") +
      " completed=" + std::to_string(beam.size()) +
      " status=" + (bestEvaluation->scoreable ? "SCORED" : bestEvaluation->reason) +
      " prepareMs=" + std::to_string(bestEvaluation->prepareMs) +
      " prefillMs=" + std::to_string(bestEvaluation->prefillMs) +
      " decodeMs=" + std::to_string(bestEvaluation->decodeMs) +
      " tokens=" + std::to_string(control && control->costInput ?
        control->costInput->generatedTokens : 0));
  }
  requireV4SearchActive(control);
  return result;
  }
  catch (const V4SearchBudgetDeadline&) {
    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - searchStarted).count();
    const auto requestBudgetMs = context.deadlineMs > nowMs ?
      context.deadlineMs - nowMs : 0;
    if (elapsedMs < 0 || static_cast<std::uint64_t>(elapsedMs) >= requestBudgetMs)
      throw std::runtime_error("native placement request deadline exceeded");
    return baseline("POLICY_BUDGET_EXHAUSTED", statesExamined, chirps);
  }
}
} // namespace ndnsf::di
