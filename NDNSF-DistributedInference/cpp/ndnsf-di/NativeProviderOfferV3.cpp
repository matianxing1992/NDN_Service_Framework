#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderOfferV3.hpp"

#include <iostream>
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestEnvelope.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-gguf-folder.hpp"
#include "request-work-statistics.hpp"

#include <boost/scope_exit.hpp>

#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <iomanip>
#include <openssl/sha.h>
#include <set>
#include <sstream>
#include <stdexcept>

namespace ndnsf::di {
namespace {

constexpr const char* PLACEMENT_PROFILE = "DI_PLACEMENT_V3";
constexpr const char* PLACEMENT_PROFILE_V4 = "DI_PLACEMENT_V4";
constexpr std::uint64_t MAX_GPU_RESOURCE_AGE_MS = 2000;
constexpr const char* UNBOUND_GRAPH_DIGEST =
  "sha256:0000000000000000000000000000000000000000000000000000000000000000";

bool
isDigest(const std::string& value)
{
  return value.size() == 71 && value.rfind("sha256:", 0) == 0 &&
         std::all_of(value.begin() + 7, value.end(), [] (unsigned char ch) {
           return std::isxdigit(ch) != 0;
         });
}

std::string
escapeJson(const std::string& value)
{
  std::ostringstream output;
  for (const auto ch : value) {
    const auto byte = static_cast<unsigned char>(ch);
    switch (ch) {
      case '"': output << "\\\""; break;
      case '\\': output << "\\\\"; break;
      case '\b': output << "\\b"; break;
      case '\f': output << "\\f"; break;
      case '\n': output << "\\n"; break;
      case '\r': output << "\\r"; break;
      case '\t': output << "\\t"; break;
      default:
        if (byte < 0x20) {
          output << "\\u00" << std::hex << std::setw(2) << std::setfill('0')
                 << static_cast<unsigned>(byte) << std::dec;
        }
        else {
          output << ch;
        }
    }
  }
  return output.str();
}

std::string
quote(const std::string& value)
{
  return "\"" + escapeJson(value) + "\"";
}

std::string
stringArray(const std::vector<std::string>& values)
{
  std::ostringstream output;
  output << '[';
  for (std::size_t i = 0; i < values.size(); ++i) {
    if (i != 0) {
      output << ',';
    }
    output << quote(values[i]);
  }
  output << ']';
  return output.str();
}

std::string
sha256Digest(const std::string& value)
{
  std::array<unsigned char, SHA256_DIGEST_LENGTH> bytes{};
  SHA256(reinterpret_cast<const unsigned char*>(value.data()), value.size(), bytes.data());
  std::ostringstream output;
  output << "sha256:" << std::hex << std::setfill('0');
  for (const auto byte : bytes) {
    output << std::setw(2) << static_cast<unsigned>(byte);
  }
  return output.str();
}

void
validateConfig(const NativeProviderOfferV3Config& config)
{
  const bool preparesSelectedRoles = std::find(config.capabilities.begin(),
    config.capabilities.end(), NATIVE_SELECTION_ROLE_PREPARATION_V1) !=
    config.capabilities.end();
  if (config.provider.empty() || config.service.empty() || config.bootEpoch.empty() ||
      !isDigest(config.signerKeyId) || config.acceptedRoles.empty() != preparesSelectedRoles ||
      (preparesSelectedRoles && !config.canProvision) ||
      config.backends.empty() || !config.signDigest) {
    throw std::invalid_argument("invalid native V3 Provider offer configuration");
  }
  for (const auto* values : {&config.acceptedRoles, &config.backends, &config.devices,
                             &config.capabilities}) {
    if (std::set<std::string>(values->begin(), values->end()).size() != values->size() ||
        std::any_of(values->begin(), values->end(), [] (const std::string& value) {
          return value.empty();
        })) {
      throw std::invalid_argument("native V3 Provider offer contains invalid list values");
    }
  }
  if (!config.trainingPermissions.empty() && !config.acceptedRoles.empty())
    throw std::invalid_argument("training permissions require prepared training roles");
  std::set<std::string> grants;
  for (const auto& grant : config.trainingPermissions) {
    grant.validate();
    if (!grants.insert(grant.canonicalJson()).second)
      throw std::invalid_argument("native V3 Provider offer repeats a training permission");
  }
}

NativeProviderOfferV3Decision
reject(const std::string& reason)
{
  NativeProviderOfferV3Decision result;
  result.message = reason;
  return result;
}

std::string
canonicalTopology(const NativeProviderOfferV3Config& config)
{
  const bool cuda = std::any_of(config.devices.begin(), config.devices.end(),
    [] (const std::string& device) { return device.rfind("cuda:", 0) == 0; });
  return nativeCanonicalJson(NativeJson{{"backend", cuda ? "cuda" : "cpu"},
    {"devices", config.devices}, {"provider", config.provider}, {"topology_digest", ""}});
}

std::string
canonicalResidentDeviceMemory(const NativeProviderOfferV3Config& config,
                              const std::vector<NativeDeviceResourceObservationV3>& resources,
                              const std::string& graphDigest, const std::string& modelContentDigest,
                              const std::string& topology, std::uint64_t nowMs,
                              std::uint64_t deadlineMs)
{
  const bool graphBound = graphDigest != UNBOUND_GRAPH_DIGEST;
  auto rows = NativeJson::array();
  const bool coldCapability = std::find(config.capabilities.begin(), config.capabilities.end(),
    NATIVE_GGUF_RESIDENT_DEVICE_MEMORY_V1) != config.capabilities.end();
  const bool warmCapability = std::find(config.capabilities.begin(), config.capabilities.end(),
    NATIVE_GGUF_RESIDENT_WARM_DEVICE_MEMORY_V1) != config.capabilities.end();
  if ((!graphBound && !isDigest(modelContentDigest)) || !config.observeResidentDeviceMemory ||
      (!coldCapability && !warmCapability))
    return "[]";
  const auto topologyDigest = sha256Digest(topology);
  const auto observations = config.observeResidentDeviceMemory();
  if (observations.size() > config.acceptedRoles.size())
    return "[]";
  for (const auto& row : observations) {
    const bool cold = row.residentDeviceMemoryMb != 0;
    const bool warm = row.residentWarmDeviceMemoryMb != 0;
    // One scoped proof carries either its claimed cold allocation or the warm
    // headroom for the next request, never both and never neither.
    if (cold == warm || (cold && !coldCapability) || (warm && !warmCapability) ||
        (warm && row.backend != GGUF_STRATA_CUDA_BACKEND))
      continue;
    if (row.runtimeGeneration == 0 ||
        row.deviceSet.size() != 1 || !isDigest(row.modelManifestDigest) ||
        !isDigest(row.graphDigest) || row.protectionEpoch.empty() ||
        (graphBound ? row.graphDigest != graphDigest :
                      row.modelManifestDigest != modelContentDigest) ||
        !isDigest(row.artifactDigest) || !isDigest(row.artifactProfileDigest) ||
        !isDigest(row.assemblySpecDigest) ||
        std::find(config.acceptedRoles.begin(), config.acceptedRoles.end(), row.role) ==
          config.acceptedRoles.end() ||
        std::find(config.backends.begin(), config.backends.end(), row.backend) ==
          config.backends.end())
      continue;
    const auto device = std::find_if(resources.begin(), resources.end(), [&] (const auto& sample) {
      return sample.device == row.deviceSet.front();
    });
    if (device == resources.end() || device->freeMemoryMb > device->totalMemoryMb)
      continue;
    if (cold && row.residentDeviceMemoryMb > device->totalMemoryMb - device->freeMemoryMb)
      continue;
    // Warm proof states free headroom, so it is bounded by observed free memory
    // rather than by physical usage.
    if (warm && row.residentWarmDeviceMemoryMb > device->freeMemoryMb)
      continue;
    const auto instance = config.bootEpoch + ":" + std::to_string(row.runtimeGeneration);
    const auto identity = nativeCanonicalJson(NativeJson{
      {"artifact", row.artifactDigest}, {"instance", instance}, {"role", row.role},
      {"rank", row.rank}, {"recipe", row.assemblySpecDigest}});
    NativeJson proof{
      {"artifact_digest", row.artifactDigest}, {"role", row.role}, {"rank", row.rank},
      {"tier", "GPU"}, {"device_set", row.deviceSet}, {"boot_epoch", config.bootEpoch},
      {"process_epoch", config.bootEpoch}, {"topology_digest", topologyDigest},
      {"captured_at_ms", nowMs}, {"expires_at_ms", deadlineMs},
      {"proof_digest", ""}, {"missing_verified_bytes", 0},
      {"estimated_assembly_ms", 0.0}, {"estimated_load_ms", 0.0},
      {"residency_class", "LOADED_RUNTIME"}, {"identity_digest", sha256Digest(identity)},
      {"assembly_spec_digest", row.assemblySpecDigest},
      {"model_manifest_digest", row.modelManifestDigest},
      {"artifact_profile_digest", row.artifactProfileDigest}, {"graph_digest", row.graphDigest},
      {"backend", row.backend}, {"protection_epoch", row.protectionEpoch},
      {"runtime_generation", row.runtimeGeneration}, {"fencing_token", instance}};
    proof[warm ? "resident_warm_device_memory_mb" : "resident_device_memory_mb"] =
      warm ? row.residentWarmDeviceMemoryMb : row.residentDeviceMemoryMb;
    if (warm && row.residentHostPrivateBytes != 0)
      proof["resident_host_private_bytes"] = row.residentHostPrivateBytes;
    rows.push_back(std::move(proof));
  }
  return nativeCanonicalJson(rows);
}

std::string
canonicalOffer(const NativeProviderOfferV3Config& config,
               const std::vector<NativeDeviceResourceObservationV3>& resources,
               const std::string& topology,
               const std::string& residency,
               const std::string& requestId,
               std::uint64_t attempt,
               const std::string& modelDigest,
               const std::string& graphDigest,
               std::uint64_t capturedAtMs,
               std::uint64_t expiresAtMs,
               const std::string& tensorRecipientV1,
               const std::optional<NativeTrainingOfferBlockV1>& training,
               const std::optional<std::string>& signature)
{
  std::ostringstream output;
  output << "{\"accepted_roles\":" << stringArray(config.acceptedRoles)
         << ",\"ack_reservation\":false"
         << ",\"attempt\":" << attempt
         << ",\"backends\":" << stringArray(config.backends)
         << ",\"bandwidth_mbps\":0.0"
         << ",\"boot_epoch\":" << quote(config.bootEpoch)
         << ",\"can_provision\":" << (config.canProvision ? "true" : "false")
         << (config.capabilities.empty() ? "" :
             ",\"capabilities\":" + stringArray(config.capabilities))
         << ",\"captured_at_ms\":" << capturedAtMs
         << ",\"estimated_wait_ms\":0.0"
         << ",\"execution_disposition\":\"ACCEPT_WITH_PREPARATION\""
         << ",\"expires_at_ms\":" << expiresAtMs
         << ",\"graph_digest\":" << quote(graphDigest)
         << ",\"has_model\":" << (config.hasModel ? "true" : "false")
         << ",\"model_digest\":" << quote(modelDigest);
  if (config.onnxCpuThreads != 1)
    output << ",\"onnx_cpu_threads\":" << config.onnxCpuThreads;
  output << ",\"preparation_accepted\":true"
         << ",\"provider\":" << quote(config.provider)
         << ",\"queue_depth\":0"
         << ",\"request_id\":" << quote(requestId)
         << ",\"residency\":" << residency
         << ",\"resources\":[";
  for (std::size_t i = 0; i < resources.size(); ++i) {
    const auto& resource = resources[i];
    if (i != 0) output << ',';
    output << "{\"active_requests\":" << resource.activeRequests
           << ",\"captured_at_ms\":" << resource.capturedAtMs
           << ",\"device\":" << quote(resource.device)
           << ",\"free_memory_mb\":" << resource.freeMemoryMb
           << ",\"resource_sequence\":" << resource.resourceSequence
           << ",\"topology_digest\":" << quote(resource.topologyDigest)
           << ",\"total_memory_mb\":" << resource.totalMemoryMb << '}';
  }
  output << ']'
         << ",\"rtt_ms\":0.0"
         << ",\"schema\":\"DI_PLACEMENT_V3\""
         << ",\"schema_version\":3"
         << ",\"service\":" << quote(config.service);
  if (signature) {
    output << ",\"signature\":" << quote(*signature);
  }
  output << ",\"signer_key_id\":" << quote(config.signerKeyId)
         << ",\"status\":true";
  if (!tensorRecipientV1.empty()) {
    output << ",\"tensor_recipient_v1\":" << quote(tensorRecipientV1);
    if (config.tensorRetentionBytes)
      output << ",\"tensor_retention_bytes\":" << config.tensorRetentionBytes;
  }
  output << ",\"topology\":" << topology;
  if (training)
    output << ",\"training\":" << training->canonicalJson();
  output << '}';
  return output.str();
}

} // namespace

std::optional<NativeProviderOfferV3Decision>
issueNativeProviderOfferV3(const std::vector<std::uint8_t>& requestPayload,
                           const NativeProviderOfferV3Config& config,
                           std::uint64_t nowMs,
                           const std::string& tensorRecipientV1)
{
  const auto work = config.workObserver ? makeNativeWorkStatistics() : nullptr;
  std::string observedRequestId;
  BOOST_SCOPE_EXIT_ALL(&) {
    if (work) {
      try {
        config.workObserver(observedRequestId, work->snapshot());
      }
      catch (...) {
        // Observations cannot change offer admission or replace its failure.
      }
    }
  };
  NativeWorkScope offerWork(work, "ack-offer", NativeWorkKind::UNCLASSIFIED);
  NativeWorkScope parseWork(work, "ack-offer-parse", NativeWorkKind::LOCAL);
  validateConfig(config);
  const std::string wire(requestPayload.begin(), requestPayload.end());
  std::optional<NativeJson> request;
  try {
    request = parseNativeRequestOffer(wire);
  }
  catch (const std::exception&) {
    return reject("DI_V3_REQUEST_REJECTED");
  }
  if (!request) return std::nullopt;
  boost::property_tree::ptree root;
  try {
    std::istringstream input(wire);
    boost::property_tree::read_json(input, root);
  }
  catch (const boost::property_tree::json_parser::json_parser_error&) {
    return std::nullopt;
  }
  const auto task = root.get_child_optional("task");
  const auto placement = root.get<std::string>("placementProfile", "");
  const auto taskPlacement = task
    ? task->get<std::string>("placement_profile",
                             task->get<std::string>("placementProfile", ""))
    : std::string{};
  // A V4 opt-in still needs the unchanged V3 offer for whole-request fallback.
  if (placement != PLACEMENT_PROFILE && placement != PLACEMENT_PROFILE_V4 &&
      taskPlacement != PLACEMENT_PROFILE && taskPlacement != PLACEMENT_PROFILE_V4) {
    return std::nullopt;
  }

  const auto requestId = root.get<std::string>("request_id", "");
  if (work) observedRequestId = requestId;
  const auto service = root.get<std::string>("service", "");
  const auto modelDigest = root.get<std::string>("model_identity_hash", "");
  const auto attempt = root.get<std::uint64_t>("attempt", 0);
  const auto deadlineMs = root.get<std::uint64_t>("plan_deadline_ms", 0);
  if (requestId.empty() || service != config.service || !isDigest(modelDigest) ||
      attempt == 0 || deadlineMs == 0) {
    return reject("DI_V3_REQUEST_REJECTED");
  }
  if (deadlineMs <= nowMs) {
    return reject("DI_V3_REQUEST_EXPIRED");
  }
  auto graphDigest = root.get<std::string>("graphDigest", root.get<std::string>("graph_digest", ""));
  if (graphDigest.empty() && task) {
    graphDigest = task->get<std::string>("graph_digest", "");
  }
  if (!isDigest(graphDigest)) {
    graphDigest = UNBOUND_GRAPH_DIGEST;
  }

  std::optional<NativeTrainingOfferBlockV1> trainingBlock;
  if (request->contains("training")) {
    NativeTrainingDiscoveryV1 discovery;
    const auto& schema = request->at("schema").get_ref<const std::string&>();
    if (schema.rfind("ndnsf-di-request-envelope-", 0) == 0) {
      const auto binding = NativeTrainingRequestBinding::fromCanonicalJson(
        nativeCanonicalJson(request->at("training")));
      discovery = nativeTrainingDiscoveryFor(binding);
    }
    else {
      discovery = NativeTrainingDiscoveryV1::fromCanonicalJson(
        nativeCanonicalJson(request->at("training")));
    }
    std::string trainingMismatch;
    trainingBlock = nativeTrainingOfferBlockFor(config.trainingPermissions,
      discovery.requesterIdentity, discovery, &trainingMismatch);
    if (!trainingBlock) {
      // The rejection itself stays opaque on the wire; record which granted
      // fact disagreed so a deployment can be diagnosed without guessing.
      std::cerr << "NDNSF_DI_NATIVE_PROVIDER_TRAINING_NOT_AUTHORIZED requester="
                << discovery.requesterIdentity << " program=" << discovery.programDigest
                << " source=" << discovery.trainingSourceDigest
                << " graph=" << discovery.trainingGraphDigest
                << " firstMismatch=" << trainingMismatch << std::endl;
      return reject("DI_TRAINING_NOT_AUTHORIZED");
    }
    const auto hasCapability = [&config] (const char* capability) {
      return std::find(config.capabilities.begin(), config.capabilities.end(), capability) !=
        config.capabilities.end();
    };
    if (!hasCapability(NATIVE_TRAINING_CAPABILITY_V1) ||
        !hasCapability("tensor-ecdsa-manifest-v1"))
      return reject("DI_TRAINING_CAPABILITY_MISSING");
  }

  std::vector<NativeDeviceResourceObservationV3> resources;
  parseWork.finish();
  const bool gpu = std::any_of(config.devices.begin(), config.devices.end(),
    [] (const std::string& device) { return device.rfind("cuda:", 0) == 0; }) ||
    std::any_of(config.backends.begin(), config.backends.end(),
    [] (const std::string& backend) { return backend.find("cuda") != std::string::npos; });
  if (gpu) {
    NativeWorkScope resourceWork(work, "ack-device-resource", NativeWorkKind::UNCLASSIFIED);
    try {
      if (!config.observeResources || config.devices.empty())
        return reject("DI_V3_GPU_RESOURCE_UNAVAILABLE");
      {
        NativeWorkScope callbackWork(work, "ack-resource-callback", NativeWorkKind::UNCLASSIFIED);
        resources = config.observeResources(nowMs, work);
      }
      NativeWorkScope validationWork(work, "ack-resource-validate", NativeWorkKind::LOCAL);
      std::set<std::string> seen;
      for (const auto& resource : resources) {
        if (resource.device.rfind("cuda:", 0) != 0 ||
            std::find(config.devices.begin(), config.devices.end(), resource.device) ==
              config.devices.end() || !seen.insert(resource.device).second ||
            resource.totalMemoryMb == 0 || resource.freeMemoryMb > resource.totalMemoryMb ||
            resource.resourceSequence == 0 || resource.capturedAtMs == 0 ||
            resource.capturedAtMs > nowMs ||
            nowMs - resource.capturedAtMs > MAX_GPU_RESOURCE_AGE_MS)
          return reject("DI_V3_GPU_RESOURCE_UNAVAILABLE");
      }
      if (seen.size() != config.devices.size())
        return reject("DI_V3_GPU_RESOURCE_UNAVAILABLE");
    }
    catch (const std::exception&) {
      return reject("DI_V3_GPU_RESOURCE_UNAVAILABLE");
    }
  }
  const auto topology = canonicalTopology(config);
  const auto modelContentDigest = root.get<std::string>("model.content_digest", "");
  const auto residency = canonicalResidentDeviceMemory(
    config, resources, graphDigest, modelContentDigest, topology, nowMs, deadlineMs);
  const auto unsignedOffer = canonicalOffer(
    config, resources, topology, residency, requestId, attempt, modelDigest, graphDigest,
    nowMs, deadlineMs, tensorRecipientV1, trainingBlock, std::nullopt);
  NativeWorkScope signingWork(work, "ack-offer-sign", NativeWorkKind::UNCLASSIFIED);
  const auto signature = config.signDigest(sha256Digest(unsignedOffer));
  signingWork.finish();
  if (signature.empty()) {
    throw std::runtime_error("native V3 Provider offer signer returned no signature");
  }
  NativeProviderOfferV3Decision result;
  result.status = true;
  result.message = "DI_PLACEMENT_V3_OFFER";
  result.payload = canonicalOffer(
    config, resources, topology, residency, requestId, attempt, modelDigest, graphDigest,
    nowMs, deadlineMs, tensorRecipientV1, trainingBlock, signature);
  result.pendingStateTtlMs = deadlineMs - nowMs;
  if (work) {
    work->addCount("ack.v3OfferRepresentationBytes", result.payload.size());
    work->addCount("ack.successfulV3Offers", 1);
  }
  return result;
}

} // namespace ndnsf::di
