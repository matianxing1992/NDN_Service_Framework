#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalArtifactPublisher.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/prepared-onnx-metadata.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/RuntimeTiming.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeSelectionJsonValues.hpp"
#include "ndn-service-framework/ProducerDataNaming.hpp"
#include "ndn-service-framework/ProtectedBlobManifest.hpp"
#include "ndn-service-framework/ServiceUser.hpp"

#include <algorithm>
#include <condition_variable>
#include <cfenv>
#include <cstdlib>
#include <future>
#include <ndn-cxx/name.hpp>
#include <limits>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <thread>

namespace ndnsf::di {
struct NativeCanonicalArtifactPublisher::CacheState
{
  struct SharedControl
  {
    std::atomic<bool> cancelled{false};
    // Commit the cache entry and shared promise under the same mutex.
    std::atomic<bool> committed{false};
    std::atomic<std::size_t> participants{1};
  };
  struct InFlight
  {
    std::shared_future<NativeArtifactBinding> future;
    std::shared_ptr<SharedControl> control;
  };
  struct PreparedInFlight
  {
    std::shared_future<NativePreparedCanonicalPublication> future;
    std::shared_ptr<SharedControl> control;
  };
  struct PreparedEntry
  {
    NativePreparedCanonicalPublication receipt;
    std::vector<std::weak_ptr<void>> leases;
    explicit PreparedEntry(const NativePreparedCanonicalPublication& value) : receipt(value)
    {
      for (const auto& lease : receipt.servingLeases) leases.emplace_back(lease);
      receipt.servingLeases.clear();
    }
    std::optional<NativePreparedCanonicalPublication> acquire() const
    {
      auto result = receipt;
      for (const auto& weak : leases) {
        auto lease = weak.lock();
        if (!lease) return std::nullopt;
        result.servingLeases.push_back(std::move(lease));
      }
      return result;
    }
    bool expired() const
    {
      for (const auto& lease : leases) if (lease.expired()) return true;
      return false;
    }
  };
  struct CompletedInput
  {
    std::string key, modelIdentity, sourceDigest, initializerDigest, graphDigest, candidateDigest;
    std::vector<NativeSelectionRoleV3> roles;
    bool matches(const NativeInspectedModel& model, const NativeSplitCandidate& candidate,
                 const std::vector<NativeSelectionRoleV3>& currentRoles,
                 const std::string& identity) const
    {
      return modelIdentity == identity && sourceDigest == model.canonicalSourceDigest &&
        initializerDigest == model.canonicalInitializerObjectDigest &&
        graphDigest == model.canonicalGraphDigest && candidateDigest == candidate.candidateDigest &&
        roles.size() == currentRoles.size() &&
        std::equal(roles.begin(), roles.end(), currentRoles.begin(),
          [](const auto& left, const auto& right) { return nativeSelectionRoleContractsEqualV3(left, right); });
    }
  };
  mutable std::mutex mutex;
  std::map<std::string, NativeArtifactBinding> completed;
  std::map<std::string, InFlight> inFlight;
  std::map<std::string, PreparedEntry> prepared;
  std::map<std::string, PreparedInFlight> preparedInFlight;
  // One bounded lookup hint, never a publication pin or authorization proof.
  std::shared_ptr<const CompletedInput> lastCompletedInput;
  std::atomic<std::size_t> sourceVerifications{0}, publicationCalls{0}, cacheHits{0}, sharedWaiters{0};
};

std::string nativeCanonicalPublicationIdentity(const NativeJson& catalog)
{
  auto publicationCatalog = catalog;
  publicationCatalog.erase("request_transfer_profiles");
  return nativePlanningDigest(nativeCanonicalJson(publicationCatalog));
}

namespace {
bool publicationTimingEnabled()
{
  const char* value = std::getenv("NDNSF_DI_RUNTIME_TIMING");
  if (value == nullptr) return false;
  const std::string text(value);
  return !(text.empty() || text == "0" || text == "false" ||
           text == "FALSE" || text == "no" || text == "NO");
}

void logPublicationPhase(const std::string& requestId, const char* phase,
                         const std::chrono::steady_clock::time_point started)
{
  try {
    if (!publicationTimingEnabled()) return;
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now() - started).count();
    std::ostringstream record;
    record << "NDNSF_DI_NATIVE_PUBLICATION_PHASE requestId=" << requestId
           << " phase=" << phase << " duration_us=" << elapsed;
    logRuntimeEvidence(record.str());
  }
  catch (...) { /* Diagnostics must never change publication behavior. */ }
}

template<typename Work>
auto onCoreIo(const std::shared_ptr<ndn_service_framework::ServiceUser>& user, Work work,
              const NativeRequestControl* control = nullptr)
  -> decltype(work())
{
  if (control) control->requireActive();
  if (user->isOnIoThread()) return work();
  auto task = std::make_shared<std::packaged_task<decltype(work())()>>(std::move(work));
  auto result = task->get_future();
  user->postToIo([task] { (*task)(); });
  if (control) {
    while (result.wait_until(std::min(control->deadline,
             std::chrono::steady_clock::now() + std::chrono::milliseconds(10))) !=
           std::future_status::ready) {
      control->requireActive();
    }
    control->requireActive();
  }
  return result.get();
}

void
awaitPublicationBootstrap(
  const std::function<bool(const NativeRequestControl&)>& ready,
  const std::function<bool()>& isOnIoThread, const NativeRequestControl& control)
{
  if (!ready) return;
  for (;;) {
    control.requireActive();
    if (ready(control)) {
      control.requireActive();
      return;
    }
    if (isOnIoThread())
      throw std::logic_error("DI_NATIVE_PUBLICATION_BOOTSTRAP_ON_IO_THREAD");
    control.requireActive();
    std::this_thread::sleep_until(std::min(control.deadline,
      std::chrono::steady_clock::now() + std::chrono::milliseconds(20)));
  }
}

bool digest(const std::string& value)
{
  return value.size() == 71 && value.compare(0, 7, "sha256:") == 0 &&
    std::all_of(value.begin() + 7, value.end(), [](char c) {
      return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

ndn_service_framework::PublishedContentName publicationContentName(
  const NativeInspectedModel& model, const std::string& label)
{
  using ndn_service_framework::ContentDataKind;
  ndn_service_framework::PublishedContentName value;
  ndn_service_framework::makeNamingLabelComponent(model.descriptor.modelName);
  if (!digest(model.descriptor.contentDigest))
    throw std::invalid_argument("invalid model content identity");
  const auto& adapter = model.descriptor.adapterId;
  const auto facts = nativeModelPathFacts(model.descriptor,
    adapter == "qwen" || adapter == "llama" ? adapter : std::string{}, std::string{});
  const auto setFacts = [&value, &facts] {
    value.modelFamily = facts.family;
    value.modelSize = facts.size;
    value.quantization = facts.quantization;
    value.sourceRevisionLabel = facts.revisionLabel;
  };
  // Every row below now carries N4 coordinates, so the model facts that bind the object identity are always set.
  value.modelName = model.descriptor.modelName;
  value.modelIdentity = model.descriptor.modelDigest().substr(7);
  if (label == "di-material-manifest" || label == "di-material-receipt" ||
      label.compare(0, 19, "di-material-bundle-") == 0) {
    // N4 material rows: the bundle number is the actual pack index this publication produced.
    setFacts();
    value.label = label;
    if (label == "di-material-manifest") {
      value.kind = ContentDataKind::Material;
      value.semanticRole = ndn_service_framework::ContentSemanticRole::MaterialManifest;
    }
    else if (label == "di-material-receipt") {
      value.kind = ContentDataKind::ModelFile;
      value.semanticRole = ndn_service_framework::ContentSemanticRole::AssemblyReceipt;
    }
    else {
      value.kind = ContentDataKind::Material;
      value.semanticRole = ndn_service_framework::ContentSemanticRole::MaterialBundle;
      const auto suffix = label.substr(std::string("di-material-bundle-").size());
      if (suffix.empty() || !std::all_of(suffix.begin(), suffix.end(),
                                         [](char c) { return c >= '0' && c <= '9'; }))
        throw std::invalid_argument("material bundle label lacks a pack number");
      value.bundleIndex = std::strtoull(suffix.c_str(), nullptr, 10);
    }
  }
  else {
    value.modelName = model.descriptor.modelName;
    value.modelIdentity = model.descriptor.modelDigest().substr(7);
    setFacts();
    if (label == "di-canonical-source") {
      value.kind = ContentDataKind::ModelFile; value.label = "canonical-source";
      value.semanticRole = ndn_service_framework::ContentSemanticRole::SourceGraph;
    }
    else if (label == "di-canonical-initializer") {
      value.kind = ContentDataKind::Initializer; value.label = "initializers";
      value.semanticRole = ndn_service_framework::ContentSemanticRole::Initializers;
    }
    else if (label == "di-canonical-root") {
      value.kind = ContentDataKind::ModelFile; value.label = "manifest.json";
      value.semanticRole = ndn_service_framework::ContentSemanticRole::ModelManifest;
    }
    else if (label == "di-prepared-metadata") {
      value.kind = ContentDataKind::ModelFile; value.label = "prepared-metadata.json";
      value.semanticRole = ndn_service_framework::ContentSemanticRole::PreparedMetadata;
    }
    else throw std::invalid_argument("unknown canonical publication payload role");
  }
  value.encode();
  return value;
}

ndn::Name publicationManifestSuffix(const std::string& label,
                                    const std::vector<std::uint8_t>& bytes,
                                    const ndn_service_framework::PublishedContentName& contentName)
{
  if (label == "di-material-manifest") return ndn::Name("/NDNSF-DI/material")
    .append(ndn_service_framework::makeNamingLabelComponent(contentName.label)).append("MANIFEST");
  if (label == "di-material-receipt") return ndn::Name("/NDNSF-DI/receipt/assembly")
    .append(ndn_service_framework::makeNamingLabelComponent(contentName.label));
  if (label != "di-canonical-root") return {};
  const auto root = NativeJson::parse(bytes.begin(), bytes.end());
  const auto identity = root.at("modelSemanticIdentityDigest").get<std::string>();
  if (!digest(identity) || identity.substr(7) != contentName.modelIdentity ||
      root.at("modelName").get<std::string>() != contentName.modelName)
    throw std::invalid_argument("model publication semantic identity mismatch");
  return ndn::Name("/NDNSF-DI/model")
    .append(ndn_service_framework::makeNamingLabelComponent(contentName.modelName))
    .append(ndn_service_framework::makeNamingDigestComponent(identity.substr(7)))
    .append("MANIFEST");
}

std::optional<ndn_service_framework::LargeDataPublishOptions::LegacyName>
legacyPublicationName(const std::string& label, const std::vector<std::uint8_t>& bytes,
                      const ndn_service_framework::PublishedContentName& current,
                      bool hasPublicationCatalog)
{
  using namespace ndn_service_framework;
  LargeDataPublishOptions::LegacyName legacy;
  if (current.semanticRole == ContentSemanticRole::ModelManifest) {
    legacy.contentName.kind = current.kind;
    legacy.contentName.label = current.label;
    legacy.contentName.modelName = current.modelName;
    legacy.contentName.modelIdentity = current.modelIdentity;
  }
  else {
    if (!hasPublicationCatalog) return std::nullopt;
    const char* prefix;
    switch (current.semanticRole) {
      case ContentSemanticRole::MaterialManifest: prefix = "material-manifest-"; break;
      case ContentSemanticRole::MaterialBundle: prefix = "material-bundle-"; break;
      case ContentSemanticRole::AssemblyReceipt: prefix = "assembly-receipt-"; break;
      default: return std::nullopt;
    }
    legacy.contentName.kind = ContentDataKind::Material;
    legacy.contentName.label = std::string(prefix) + current.modelName;
  }
  legacy.manifestSuffix = publicationManifestSuffix(label, bytes, legacy.contentName);
  try {
    ProtectedBlobManifest::validateSuffix(legacy.manifestSuffix);
  }
  catch (const std::invalid_argument&) {
    // A label rejected by the historical alias rules could not use that alias.
    return std::nullopt;
  }
  return legacy;
}

bool publicationScopeMatches(const std::string& scope, const std::string& service)
{
  try {
    return ndn::Name(scope) == ndn::Name("/SERVICE").append(ndn::Name(service));
  }
  catch (const std::exception&) { return false; }
}

bool receiptToken(const std::string& value, std::size_t maxBytes, bool payloadId)
{
  if (value.empty() || value.size() > maxBytes)
    return false;
  return std::all_of(value.begin(), value.end(), [payloadId](const char c) {
    const auto byte = static_cast<unsigned char>(c);
    if (byte < 0x21 || byte > 0x7e || c == '"' || c == '\\')
      return false;
    if (!payloadId)
      return true;
    return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
      (byte >= '0' && byte <= '9') || c == '-' || c == '_' || c == '.' || c == '~';
  });
}

std::string durablePublicationIdentity(const std::string& service,
                                       const std::string& catalogIdentity,
                                       const std::string& label,
                                       const std::vector<std::uint8_t>& bytes)
{
  const auto contentDigest = nativePlanningDigest(bytes.data(), bytes.size());
  return nativePlanningDigest(nativeCanonicalJson(NativeJson{
    {"schema", "ndnsf-di-durable-large-publication-v1"},
    {"service", service},
    {"catalogIdentity", catalogIdentity},
    {"label", label},
    {"contentDigest", contentDigest},
    {"bytes", bytes.size()}}));
}

struct PublicationJob
{
  std::mutex mutex;
  std::condition_variable condition;
  std::function<NativeUncachedPublication()> work;
  NativeUncachedPublication result;
  std::function<void(const NativeUncachedPublication&)> rollback;
  std::exception_ptr error;
  bool done = false;
  bool abandoned = false;
};

struct PreparedPublicationJob
{
  std::mutex mutex;
  std::condition_variable condition;
  std::function<NativePreparedCanonicalPublication()> work;
  std::function<void(const NativePreparedCanonicalPublication&)> rollback;
  NativePreparedCanonicalPublication result;
  std::exception_ptr error;
  bool done = false;
  bool abandoned = false;
};
}

ndn_service_framework::LargeDataPublishResult
nativeProtectedObjectFromReference(const NativeJson& reference)
{
  if (!reference.is_object() || reference.size() != 11 ||
      nativeCanonicalJson(reference).size() > 16U * 1024U ||
      reference.value("schema", std::string{}) != "ndnsf-di-protected-object-ref-v1" ||
      !reference.at("plaintextBytes").is_number_unsigned())
    throw std::invalid_argument("DI_PROTECTED_OBJECT_REFERENCE_INVALID");
  ndn_service_framework::LargeDataPublishResult result;
  result.dataPrefix = ndn::Name(reference.at("dataPrefix").get<std::string>());
  result.encryptedDataName = result.dataPrefix;
  result.manifestName = ndn::Name(reference.at("manifestName").get<std::string>());
  const auto plaintextBytes = reference.at("plaintextBytes").get<std::uint64_t>();
  if (plaintextBytes > std::numeric_limits<std::size_t>::max())
    throw std::invalid_argument("DI_PROTECTED_OBJECT_REFERENCE_INVALID");
  result.plaintextSize = static_cast<std::size_t>(plaintextBytes);
  result.contentDigest = reference.at("contentDigest").get<std::string>();
  result.manifestDigest = reference.at("manifestDigest").get<std::string>();
  result.ciphertextManifestDigest = result.manifestDigest;
  result.authorizationScope = reference.at("authorizationScope").get<std::string>();
  result.protectionEpoch = reference.at("protectionEpoch").get<std::string>();
  result.publicationIdentity = reference.at("publicationIdentity").get<std::string>();
  result.keyReferenceId = reference.at("keyReferenceId").get<std::string>();
  result.keyReferenceVersion = reference.at("keyReferenceVersion").get<std::string>();
  if (result.dataPrefix.empty() || result.manifestName.empty() || result.plaintextSize == 0 ||
      result.dataPrefix.wireEncode().size() > 1024 ||
      result.manifestName.wireEncode().size() > 1024 ||
      result.dataPrefix.toUri(ndn::name::UriFormat::CANONICAL) !=
        reference.at("dataPrefix").get<std::string>() ||
      result.manifestName.toUri(ndn::name::UriFormat::CANONICAL) !=
        reference.at("manifestName").get<std::string>() ||
      !digest(result.contentDigest) || !digest(result.manifestDigest) ||
      !digest(result.publicationIdentity) || !digest(result.keyReferenceId) ||
      result.authorizationScope.empty() || result.authorizationScope.size() > 1024 ||
      result.keyReferenceVersion != "v1" || result.protectionEpoch.size() != 16 ||
      !std::all_of(result.protectionEpoch.begin(), result.protectionEpoch.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
      }))
    throw std::invalid_argument("DI_PROTECTED_OBJECT_REFERENCE_INVALID");
  result.servingLocator = result.dataPrefix.toUri(ndn::name::UriFormat::CANONICAL);
  result.encrypted = true;
  result.success = true;
  result.fileBacked = true;
  return result;
}

NativeJson
nativeProtectedObjectReference(const ndn_service_framework::LargeDataPublishResult& object)
{
  if (!object.success || !object.encrypted || object.encryptedDataName != object.dataPrefix ||
      ndn::Name(object.servingLocator) != object.dataPrefix ||
      object.ciphertextManifestDigest != object.manifestDigest)
    throw std::invalid_argument("DI_PROTECTED_OBJECT_REFERENCE_INVALID");
  NativeJson result{{"schema", "ndnsf-di-protected-object-ref-v1"},
    {"dataPrefix", object.dataPrefix.toUri(ndn::name::UriFormat::CANONICAL)},
    {"manifestName", object.manifestName.toUri(ndn::name::UriFormat::CANONICAL)},
    {"plaintextBytes", static_cast<std::uint64_t>(object.plaintextSize)},
    {"contentDigest", object.contentDigest}, {"manifestDigest", object.manifestDigest},
    {"authorizationScope", object.authorizationScope}, {"protectionEpoch", object.protectionEpoch},
    {"publicationIdentity", object.publicationIdentity}, {"keyReferenceId", object.keyReferenceId},
    {"keyReferenceVersion", object.keyReferenceVersion}};
  (void)nativeProtectedObjectFromReference(result);
  return result;
}

void NativePreparedCanonicalPublication::validate() const
{
  const auto validName = [](const std::string& value) {
    try {
      return !value.empty() && value.front() == '/' && !ndn::Name(value).empty() &&
        ndn::Name(value).toUri(ndn::name::UriFormat::CANONICAL) == value;
    }
    catch (...) {
      return false;
    }
  };
  const bool hasMaterial = !materialManifestDataName.empty() ||
    !materialManifestDigest.empty() || !materialPayloadIds.empty() ||
    !materialDataNames.empty() || !materialDigests.empty();
  std::set<std::string> missingNames;
  for (const auto& name : missingDataNames) {
    if (!validName(name) || !missingNames.insert(name).second)
      throw std::invalid_argument("native prepared missing object identity is invalid");
  }
  if ((!sourceDataName.empty() && !validName(sourceDataName)) || !validName(rootDataName) ||
      (!materialManifestDataName.empty() && !validName(materialManifestDataName)) ||
      (!materialReceiptDataName.empty() && !validName(materialReceiptDataName)) ||
      (!initializerDataName.empty() && !validName(initializerDataName)) ||
      std::any_of(layerDataNames.begin(), layerDataNames.end(),
                  [&validName](const auto& value) { return !validName(value); }) ||
      layerDataNames.size() != layerManifestDigests.size() ||
      materialDataNames.size() != materialDigests.size() ||
      std::any_of(materialDataNames.begin(), materialDataNames.end(),
                  [&validName](const auto& value) { return !validName(value); }) ||
      std::any_of(materialDigests.begin(), materialDigests.end(),
                  [](const auto& value) { return !digest(value); }) ||
      (!materialManifestDataName.empty() && !digest(materialManifestDigest)) ||
      (!materialManifestDataName.empty() && materialManifestBytes == 0) ||
      (!materialReceiptDataName.empty() && !digest(materialReceiptDigest)) ||
      (!materialReceiptDataName.empty() && materialReceiptBytes == 0) ||
      std::any_of(layerManifestDigests.begin(), layerManifestDigests.end(),
                  [](const auto& value) { return !digest(value); }) ||
      canonicalManifestJson.empty() || !digest(manifestDigest) ||
      (!artifactProfileDigest.empty() && !digest(artifactProfileDigest)) ||
      // The authenticated material index is published as a separate receipt;
      // the business root remains within the inline authority transport cap.
      canonicalManifestJson.size() > 4 * 1024 ||
      nativePlanningDigest(canonicalManifestJson) != manifestDigest)
    throw std::invalid_argument("native prepared canonical publication is incomplete");
  if (!preparedMetadataJson.empty()) {
    if (preparedMetadataJson.size() > NATIVE_PREPARED_METADATA_MAX_BYTES)
      throw std::invalid_argument("native prepared metadata exceeds publication bound");
    try {
      const auto metadata = nativeParseJson(preparedMetadataJson);
      if (!metadata.is_object() ||
          nativeCanonicalJson(metadata) != preparedMetadataJson)
        throw std::invalid_argument("native prepared metadata is invalid");
      // Value validation has no operation owner; publication/recovery also
      // validate under their live control before using these facts.
      const NativeAssemblyControl metadataControl{
        std::chrono::steady_clock::time_point::max(), [] {}, 0,
        NATIVE_PREPARED_METADATA_MAX_BYTES};
      validateNativePreparedMetadataVersion(metadata, metadataControl);
    }
    catch (...) {
      throw std::invalid_argument("native prepared metadata is invalid");
    }
  }
  const bool hasPreparedMetadataReference = !preparedMetadataDataName.empty() ||
    !preparedMetadataDigest.empty() || preparedMetadataBytes != 0;
  if (hasPreparedMetadataReference) {
    if (!validName(preparedMetadataDataName) || !digest(preparedMetadataDigest) ||
        preparedMetadataBytes == 0 ||
        preparedMetadataBytes > NATIVE_PREPARED_METADATA_MAX_BYTES ||
        (!preparedMetadataJson.empty() &&
         (preparedMetadataBytes != preparedMetadataJson.size() ||
          preparedMetadataDigest != nativePlanningDigest(preparedMetadataJson))))
      throw std::invalid_argument("native prepared metadata reference is invalid");
  }

  if (!hasMaterial && sourceDataName.empty())
    throw std::invalid_argument("native prepared source receipt is incomplete");
  if (hasMaterial && (materialManifestDataName.empty() || materialPayloadIds.empty() ||
      materialPayloadIds.size() != materialDataNames.size() ||
      materialDataNames.size() != materialDigests.size()))
    throw std::invalid_argument("native prepared material receipt is incomplete");
  if (!hasMaterial && (!materialManifestDataName.empty() || !materialManifestDigest.empty() ||
      materialManifestBytes != 0 ||
      !materialReceiptDataName.empty() || !materialReceiptDigest.empty() || materialReceiptBytes != 0 ||
      !materialPayloadIds.empty() || !materialDataNames.empty() || !materialDigests.empty()))
    throw std::invalid_argument("native prepared material receipt is inconsistent");
  if (hasMaterial) {
    std::set<std::string> payloadIds;
    for (const auto& payloadId : materialPayloadIds)
      if (payloadId.empty() || !payloadIds.insert(payloadId).second)
        throw std::invalid_argument("native prepared material payload identity is invalid");
    try {
      const auto root = nativeParseJson(canonicalManifestJson);
      const auto& metadata = root.at("metadata");
      if (metadata.at("materialManifestDataName").get<std::string>() != materialManifestDataName ||
          metadata.at("materialManifestDigest").get<std::string>() != materialManifestDigest ||
          metadata.at("materialManifestBytes").get<std::uint64_t>() != materialManifestBytes)
        throw std::invalid_argument("native prepared material manifest receipt differs from root");
      const bool hasReceipt = metadata.contains("materialReceiptDataName") ||
        metadata.contains("materialReceiptDigest") || metadata.contains("materialReceiptBytes");
      if (hasReceipt &&
          (!metadata.contains("materialReceiptDataName") ||
           !metadata.contains("materialReceiptDigest") ||
           !metadata.contains("materialReceiptBytes") ||
           metadata.at("materialReceiptDataName").get<std::string>() != materialReceiptDataName ||
           metadata.at("materialReceiptDigest").get<std::string>() != materialReceiptDigest ||
           metadata.at("materialReceiptBytes").get<std::uint64_t>() != materialReceiptBytes))
        throw std::invalid_argument("native prepared material receipt differs from root");
      if (!hasReceipt && !metadata.contains("materialObjects"))
        throw std::invalid_argument("native prepared material object receipt is missing");
      if (hasReceipt)
        return;
      const auto& objects = metadata.at("materialObjects");
      if (!objects.is_array() || objects.size() != materialPayloadIds.size())
        throw std::invalid_argument("native prepared material object list is incomplete");
      std::set<std::string> materialNames;
      std::map<std::string, std::pair<std::string, std::uint64_t>> bundleIdentities;
      std::map<std::string, bool> bundleKinds;
      for (std::size_t i = 0; i < objects.size(); ++i) {
        if (objects.at(i).at("payloadId").get<std::string>() != materialPayloadIds[i] ||
            objects.at(i).at("dataName").get<std::string>() != materialDataNames[i] ||
            objects.at(i).at("digest").get<std::string>() != materialDigests[i])
          throw std::invalid_argument("native prepared material object receipt differs from root");
        const auto& object = objects.at(i);
        const auto dataName = object.at("dataName").get<std::string>();
        const bool hasBundle = object.contains("bundleDigest") ||
          object.contains("bundleBytes") || object.contains("bundleOffset");
        if (!materialNames.insert(dataName).second && !hasBundle)
          throw std::invalid_argument("native prepared material object names are ambiguous");
        if (hasBundle) {
          const auto bundleDigest = object.value("bundleDigest", std::string{});
          const auto bundleBytes = object.value("bundleBytes", std::uint64_t{0});
        const auto bundleOffset = object.value("bundleOffset", std::uint64_t{0});
        const auto payloadBytes = object.value("bytes", std::uint64_t{0});
        if (!object.contains("bundleDigest") || !object.contains("bundleBytes") ||
              !object.contains("bundleOffset") || !digest(bundleDigest) || bundleBytes == 0 ||
              bundleBytes > NativeCanonicalMaterialPublicationMaxBytes || payloadBytes == 0 ||
              bundleOffset > bundleBytes || payloadBytes > bundleBytes - bundleOffset)
            throw std::invalid_argument("native prepared material bundle receipt is invalid");
          const auto identity = bundleIdentities.emplace(
            dataName, std::make_pair(bundleDigest, bundleBytes));
          if (!identity.second && identity.first->second !=
              std::make_pair(bundleDigest, bundleBytes))
            throw std::invalid_argument("native prepared material bundle identity differs");
        }
        const auto kind = bundleKinds.find(dataName);
        if (kind != bundleKinds.end() && kind->second != hasBundle)
          throw std::invalid_argument("native prepared material bundle kind differs");
        bundleKinds[dataName] = hasBundle;
      }
    }
    catch (const std::invalid_argument&) {
      throw;
    }
    catch (...) {
      throw std::invalid_argument("native prepared material root metadata is invalid");
    }
  }
}

bool
nativeModelPublicationAllowsManifests(std::uint64_t plaintextBytes)
{
  constexpr std::uint64_t ENVELOPE_ALLOWANCE = 64ULL << 10;
  constexpr std::uint64_t RECEIVE_BOUND = 1ULL << 30;
  return plaintextBytes <= RECEIVE_BOUND - ENVELOPE_ALLOWANCE;
}

ndn_service_framework::LargeDataPublishOptions
nativeModelPublicationOptions(const ndn_service_framework::PublishedContentName& contentName,
                              bool segmentManifests)
{
  ndn_service_framework::LargeDataPublishOptions options;
  // The manifest path is a bounded transient-lease feature; durable and
  // owner-recoverable publication stay on the legacy packet-set path until
  // ServiceUser accepts manifests there.
  options.requireSegmentManifests = segmentManifests;
  options.contentName = contentName;
  return options;
}

NativeCanonicalArtifactPublisher::NativeCanonicalArtifactPublisher(
  std::shared_ptr<ndn_service_framework::ServiceUser> user, std::string serviceName,
  NativeCanonicalPublicationOptions options, SourcePort source)
  : NativeCanonicalArtifactPublisher(Transport{
      [user](auto work) { if (!user) throw std::invalid_argument("missing Core publication owner");
                         user->postToIo(std::move(work)); },
      [user] { return user && user->isOnIoThread(); },
      [user, serviceName] {
        return onCoreIo(user, [user, serviceName] { return user->prepareServiceRequest(serviceName); });
      },
      [user](const auto& request, const auto& bytes, const auto& label,
             const auto& contentName, const auto& control) {
        auto publishOptions = nativeModelPublicationOptions(
          contentName, nativeModelPublicationAllowsManifests(bytes.size()));
        if (!contentName.hasSemanticCoordinates())
          publishOptions.manifestSuffix = publicationManifestSuffix(label, bytes, contentName);
        if (!user->isOnIoThread())
          return user->publishEncryptedLargeDataFromWorker(
            request, bytes, label, ndn::DEFAULT_FRESHNESS_PERIOD, publishOptions,
            [control] { control.requireActive(); });
        return user->publishEncryptedLargeData(
          request, bytes, label, ndn::DEFAULT_FRESHNESS_PERIOD, true, publishOptions,
          [control] { control.requireActive(); });
      },
      [user](const auto& publications) {
        if (user)
          onCoreIo(user, [&] { user->abortLargeDataPublications(publications); });
      }, true, NativeCanonicalMaterialReceiptDataNameMaxBytes,
      [user, hasPublicationCatalog = digest(options.publicationIdentityDigest)]
      (const auto& request, const auto& bytes, const auto& label,
             const auto& publicationIdentity, const auto& contentName, const auto& control) {
        auto publishOptions = nativeModelPublicationOptions(contentName, false);
        if (!contentName.hasSemanticCoordinates())
          publishOptions.manifestSuffix = publicationManifestSuffix(label, bytes, contentName);
        if (!user->supportsDurableEncryptedLargeData()) {
          if (!user->isOnIoThread())
            return user->publishEncryptedLargeDataFromWorker(
              request, bytes, label, ndn::DEFAULT_FRESHNESS_PERIOD, publishOptions,
              [control] { control.requireActive(); });
          return user->publishEncryptedLargeData(
            request, bytes, label, ndn::DEFAULT_FRESHNESS_PERIOD, true, publishOptions,
            [control] { control.requireActive(); });
        }
        publishOptions.retention = ndn_service_framework::EncryptedLargeDataRetention::Durable;
        publishOptions.publicationIdentity = publicationIdentity;
        publishOptions.legacyName = legacyPublicationName(label, bytes, contentName,
                                                        hasPublicationCatalog);
        if (user->isOnIoThread())
          throw std::logic_error("owner-recoverable model publication requires a worker");
        return user->publishOwnerRecoverableLargeDataFromWorker(
          request, bytes, label, ndn::DEFAULT_FRESHNESS_PERIOD, publishOptions,
          control.deadline, [control] { control.requireActive(); });
      },
      [user, serviceName](const NativeRequestControl& control) {
        return onCoreIo(user,
          [weak = std::weak_ptr<ndn_service_framework::ServiceUser>(user),
           serviceName, control] {
            control.requireActive();
            const auto owner = weak.lock();
            return owner && owner->isRequestBootstrapReady(ndn::Name(serviceName));
          }, &control);
      }, user && user->supportsDurableEncryptedLargeData(),
      [user, serviceName](const NativeInspectedModel& model, const std::string& wire,
                         const NativeRequestControl& control) {
        if (user->isOnIoThread())
          throw std::logic_error("current root control publication requires a worker");
        awaitPublicationBootstrap([user, serviceName](const NativeRequestControl& current) {
          return onCoreIo(user, [user, serviceName] {
            return user->isRequestBootstrapReady(ndn::Name(serviceName));
          }, &current);
        }, [user] { return user->isOnIoThread(); }, control);
        const auto request = onCoreIo(user, [user, serviceName] {
          return user->prepareServiceRequest(serviceName);
        }, &control);
        const auto useId = nativePlanningDigest(nativeCanonicalJson(NativeJson{
          {"schema", "ndnsf-di-current-root-control-v1"},
          {"service", serviceName},
          {"requestId", control.requestId},
          {"attempt", control.attempt},
          {"rootDigest", nativePlanningDigest(wire)}}));
        ndn_service_framework::LargeDataPublishOptions options;
        // The authorization manifest is a model-publication object too; keep the
        // manifest-first default within the same transient receive bound.
        options.requireSegmentManifests = nativeModelPublicationAllowsManifests(wire.size());
        // The invocation retains a serving lease. Only model objects outlive that lease.
        options.contentName = publicationContentName(model, "di-canonical-root");
        options.contentName->kind = ndn_service_framework::ContentDataKind::Assignment;
        options.contentName->semanticRole =
          ndn_service_framework::ContentSemanticRole::AuthorizationManifest;
        options.contentName->label = "authorization-manifest.json";
        options.contentName->useId = useId.substr(7);
        return user->publishEncryptedLargeDataFromWorker(request,
          std::vector<std::uint8_t>(wire.begin(), wire.end()), "di-current-root-control",
          ndn::DEFAULT_FRESHNESS_PERIOD, options, [control] { control.requireActive(); });
      }}, serviceName,
      options, std::move(source))
{
  if (!user) throw std::invalid_argument("missing Core publication owner");
}

NativeCanonicalArtifactPublisher::NativeCanonicalArtifactPublisher(Transport transport,
  std::string serviceName, NativeCanonicalPublicationOptions options, SourcePort source)
  : m_transport(std::move(transport)), m_serviceName(std::move(serviceName)),
    m_options(std::move(options)), m_source(std::move(source)), m_cache(std::make_shared<CacheState>())
{
  if (!m_source || !m_transport.post || !m_transport.isOnIoThread || !m_transport.begin ||
      !m_transport.publish || m_serviceName.empty() || m_serviceName.front() != '/' ||
      m_options.artifactRoot.empty() || m_options.artifactRoot.front() != '/' ||
      ndn::Name(m_serviceName).empty() || ndn::Name(m_options.artifactRoot).empty() ||
      (!m_options.packageManifestDigest.empty() && !digest(m_options.packageManifestDigest)) ||
      (!m_options.artifactProfileDigest.empty() && !digest(m_options.artifactProfileDigest)) ||
      (m_transport.ownerRecoverable && !m_transport.durablePublish) ||
      std::any_of(m_options.layerManifestDigests.begin(), m_options.layerManifestDigests.end(),
                  [](const auto& value) { return !digest(value); }) ||
      m_transport.maxPublishedDataNameBytes == 0 ||
      m_transport.maxPublishedDataNameBytes > NativeCanonicalMaterialReceiptDataNameMaxBytes)
    throw std::invalid_argument("native canonical publication configuration is incomplete");
  m_serviceName = ndn::Name(m_serviceName).toUri(ndn::name::UriFormat::CANONICAL);
  m_options.artifactRoot = ndn::Name(m_options.artifactRoot).toUri();
}

NativeRequestPreparation::ArtifactPort NativeCanonicalArtifactPublisher::artifactPort() const
{
  return [owner = *this](const auto& model, const auto& candidate, const auto& roles, const auto& control) {
    return owner(model, candidate, roles, control);
  };
}

std::string NativeCanonicalArtifactPublisher::prepareKey(
  const NativeInspectedModel& model) const
{
  model.validate();
  return nativePlanningDigest(nativeCanonicalJson(NativeJson{
    {"schema", "ndnsf-di-prepared-publication-v1"},
    {"service", m_serviceName}, {"artifactRoot", m_options.artifactRoot},
    {"packageManifestDigest", m_options.packageManifestDigest},
    {"artifactProfileDigest", m_options.artifactProfileDigest},
    {"modelIdentity", model.descriptor.canonicalJson()},
    {"canonicalSourceName", model.canonicalSourceName},
    {"sourceDigest", model.canonicalSourceDigest},
    {"sourceBytes", model.canonicalSourceBytes},
    {"initializerDigest", model.canonicalInitializerObjectDigest},
    {"initializerBytes", model.canonicalInitializerBytes},
    {"canonicalInitializerDigest", model.canonicalInitializerDigest},
    {"graphDigest", model.canonicalGraphDigest}}));
}

void NativeCanonicalArtifactPublisher::abortPreparedPublication(
  const NativePreparedCanonicalPublication& publication) const noexcept
{
  if (!m_transport.abort)
    return;
  try {
    std::vector<ndn_service_framework::LargeDataPublishResult> publications;
    const auto addData = [&publication](ndn_service_framework::LargeDataPublishResult& result) {
      result.fileBacked = !publication.servingLeases.empty();
      result.rollbackDataNames = publication.rollbackDataNames;
      if (!publication.sourceDataName.empty())
        result.rollbackDataNames.push_back(publication.sourceDataName);
      if (!publication.initializerDataName.empty())
        result.rollbackDataNames.push_back(publication.initializerDataName);
    };
    if (!publication.rollbackKeyReferences.empty()) {
      for (const auto& reference : publication.rollbackKeyReferences) {
        ndn_service_framework::LargeDataPublishResult result;
        result.success = true;
        result.encryptedDataName = ndn::Name(publication.rootDataName);
        addData(result);
        result.rollbackKeyId = reference.keyId;
        result.rollbackServiceName = reference.serviceName;
        publications.push_back(std::move(result));
      }
    }
    else {
      // Receipts made by an older publisher have no key-reference metadata;
      // still remove every locally published object once.
      ndn_service_framework::LargeDataPublishResult result;
      result.success = true;
      result.encryptedDataName = ndn::Name(publication.rootDataName);
      addData(result);
      publications.push_back(std::move(result));
    }
    m_transport.abort(publications);
  }
  catch (...) {}
}

void NativeCanonicalArtifactPublisher::abortPublishedResults(
  const std::vector<ndn_service_framework::LargeDataPublishResult>& publications) const noexcept
{
  if (!m_transport.abort || publications.empty())
    return;
  try { m_transport.abort(publications); }
  catch (...) {}
}

NativePreparedCanonicalPublication NativeCanonicalArtifactPublisher::prepare(
  const NativeInspectedModel& model, const NativeRequestControl& control) const
{
  control.requireActive();
  if (!m_cache)
    throw std::runtime_error("DI_NATIVE_PUBLICATION_CACHE_UNAVAILABLE");
  if (m_transport.isOnIoThread())
    throw std::runtime_error("DI_NATIVE_PUBLICATION_IO_WAIT_FORBIDDEN");
  model.validate();
  const auto key = prepareKey(model);
  std::shared_ptr<std::promise<NativePreparedCanonicalPublication>> promise;
  std::shared_future<NativePreparedCanonicalPublication> future;
  std::shared_ptr<CacheState::SharedControl> sharedControl;
  bool owner = false;
  {
    std::lock_guard<std::mutex> lock(m_cache->mutex);
    const auto completed = m_cache->prepared.find(key);
    if (completed != m_cache->prepared.end()) {
      if (auto receipt = completed->second.acquire()) {
        m_cache->cacheHits.fetch_add(1, std::memory_order_relaxed);
        return std::move(*receipt);
      }
      m_cache->prepared.erase(completed);
    }
    const auto pending = m_cache->preparedInFlight.find(key);
    if (pending != m_cache->preparedInFlight.end()) {
      future = pending->second.future;
      sharedControl = pending->second.control;
      sharedControl->participants.fetch_add(1, std::memory_order_acq_rel);
      m_cache->sharedWaiters.fetch_add(1, std::memory_order_relaxed);
    }
    else {
      promise = std::make_shared<std::promise<NativePreparedCanonicalPublication>>();
      future = promise->get_future().share();
      sharedControl = std::make_shared<CacheState::SharedControl>();
      m_cache->preparedInFlight.emplace(key, CacheState::PreparedInFlight{future, sharedControl});
      owner = true;
    }
  }
  const auto release = [cache = m_cache, sharedControl] {
    if (!cache || !sharedControl)
      return;
    // Serialize the last-participant cancellation fence with the worker's
    // cancelled check and cache insertion.  Without this mutex, the worker
    // could observe "not cancelled" just before the final owner decrements
    // participants, then publish a receipt after every waiter has left.
    std::lock_guard<std::mutex> lock(cache->mutex);
    if (sharedControl->participants.fetch_sub(1, std::memory_order_acq_rel) == 1 &&
        !sharedControl->committed.load(std::memory_order_acquire))
      sharedControl->cancelled.store(true, std::memory_order_release);
  };
  if (!owner) {
    try {
      while (future.wait_for(std::chrono::milliseconds(10)) != std::future_status::ready)
        control.requireActive();
      control.requireActive();
      auto result = future.get();
      release();
      return result;
    }
    catch (...) {
      release();
      throw;
    }
  }
  auto publicationControl = control;
  publicationControl.cancelled = [sharedControl] {
    return sharedControl->cancelled.load(std::memory_order_acquire);
  };
  std::thread worker;
  struct JoinWorker
  {
    std::thread& worker;
    ~JoinWorker() { if (worker.joinable()) worker.join(); }
  } joinWorker{worker};
  try {
    worker = std::thread([owner = *this, model, key, promise, sharedControl,
                          publicationControl] () mutable {
      try {
        auto result = owner.prepareUncached(model, publicationControl);
        bool discarded = false;
        bool cached = false;
        try {
          std::lock_guard<std::mutex> lock(owner.m_cache->mutex);
          owner.m_cache->preparedInFlight.erase(key);
          if (sharedControl->cancelled.load(std::memory_order_acquire))
            discarded = true;
          else {
            for (auto entry = owner.m_cache->prepared.begin();
                 entry != owner.m_cache->prepared.end();) {
              if (entry->second.expired()) entry = owner.m_cache->prepared.erase(entry);
              else ++entry;
            }
            const auto [it, inserted] = owner.m_cache->prepared.emplace(
              key, CacheState::PreparedEntry(result));
            if (!inserted)
              throw std::runtime_error("duplicate prepared publication cache key");
            (void)it;
            cached = true;
            sharedControl->committed.store(true, std::memory_order_release);
            // Keep the terminal handoff under the same mutex as the cache
            // insertion. A late owner cancellation can therefore only observe
            // a committed receipt or the discard path, never an untracked one.
            promise->set_value(result);
          }
        }
        catch (...) {
          if (cached) {
            std::lock_guard<std::mutex> lock(owner.m_cache->mutex);
            owner.m_cache->prepared.erase(key);
            sharedControl->committed.store(false, std::memory_order_release);
          }
          // The cache insertion or promise handoff failed after Core objects
          // were published. Remove the complete publication before exposing
          // the failure to waiters.
          if (!discarded)
            owner.abortPreparedPublication(result);
          throw;
        }
        if (discarded) {
          owner.abortPreparedPublication(result);
          throw std::runtime_error("DI_NATIVE_PREPARATION_CANCELLED");
        }
      }
      catch (...) {
        const auto error = std::current_exception();
        {
          std::lock_guard<std::mutex> lock(owner.m_cache->mutex);
          owner.m_cache->preparedInFlight.erase(key);
        }
        try { promise->set_exception(error); }
        catch (const std::future_error&) {}
      }
    });
    // The originating prepare retains its Runtime preparation ticket until
    // this worker settles, including cancellation and I/O cleanup. Other
    // shared waiters may leave early without destroying the external Face.
  }
  catch (...) {
    const auto error = std::current_exception();
    if (worker.joinable()) worker.join();
    {
      std::lock_guard<std::mutex> lock(m_cache->mutex);
      m_cache->preparedInFlight.erase(key);
    }
    try { promise->set_exception(error); }
    catch (const std::future_error&) {}
    release();
    throw;
  }
  for (;;) {
    if (future.wait_for(std::chrono::milliseconds(10)) == std::future_status::ready) {
      try {
        auto result = future.get();
        release();
        return result;
      }
      catch (...) {
        release();
        throw;
      }
    }
    try { control.requireActive(); }
    catch (...) {
      release();
      throw;
    }
  }
}

NativeArtifactBinding NativeCanonicalArtifactPublisher::bindPrepared(
  const NativeInspectedModel& model, const NativeSplitCandidate& candidate,
  const std::vector<NativeSelectionRoleV3>& roles,
  const NativePreparedCanonicalPublication& publication,
  const NativeRequestControl& control) const
{
  return bindPreparedImpl(model, candidate, roles, publication, control, true);
}

NativeArtifactBinding NativeCanonicalArtifactPublisher::bindPreparedAfterValidation(
  const NativeInspectedModel& model, const NativeSplitCandidate& candidate,
  const std::vector<NativeSelectionRoleV3>& roles,
  const NativePreparedCanonicalPublication& publication,
  const NativeRequestControl& control) const
{
  return bindPreparedImpl(model, candidate, roles, publication, control, false);
}


NativeArtifactBinding NativeCanonicalArtifactPublisher::bindPreparedImpl(
  const NativeInspectedModel& model, const NativeSplitCandidate& candidate,
  const std::vector<NativeSelectionRoleV3>& roles,
  const NativePreparedCanonicalPublication& publication,
  const NativeRequestControl& control, const bool validatePublication) const
{
  control.requireActive();
  const auto validationStarted = std::chrono::steady_clock::now();
  NativeRequestPreparation::validateRoles(model, candidate, roles);
  if (roles.empty())
    throw std::invalid_argument("native prepared publication requires selected roles");
  logPublicationPhase(control.requestId, "bind_prepared_validation", validationStarted);
  const auto manifestStarted = std::chrono::steady_clock::now();
  if (validatePublication)
    publication.validate();
  const auto root = NativeJson::parse(publication.canonicalManifestJson);
  const auto& metadata = root.at("metadata");
  const auto cacheNamespace = metadata.value("cacheCompatibilityNamespace", NativeJson{});
  if (!publication.artifactPrefetchRequired &&
      (!cacheNamespace.is_string() || !digest(cacheNamespace.get<std::string>())))
    throw std::invalid_argument("native compatibility publication identity is incomplete");
  const bool materialBacked = metadata.value("materialBacked", false) ||
    metadata.contains("materialManifestDataName");
  const auto sourceName = metadata.value("canonicalSourceDataName", NativeJson{});
  if (root.value("modelIdentityDigest", NativeJson{}) != model.descriptor.contentDigest ||
      root.value("modelSemanticIdentityDigest", NativeJson{}) != model.descriptor.modelDigest() ||
      root.value("modelName", NativeJson{}) != model.descriptor.modelName ||
      metadata.value("canonicalSourceDigest", NativeJson{}) != model.canonicalSourceDigest ||
      metadata.value("canonicalSourceBytes", NativeJson{}) != model.canonicalSourceBytes ||
      ((!materialBacked && (!sourceName.is_string() || sourceName.get<std::string>().empty())) ||
       (sourceName.is_string() && sourceName.get<std::string>() != publication.sourceDataName)) ||
      publication.rootDataName.empty() ||
      root.value("artifactProfileDigest", NativeJson{}) != publication.artifactProfileDigest ||
      (!m_options.packageManifestDigest.empty() &&
      metadata.value("packageManifestDigest", NativeJson{}) != m_options.packageManifestDigest))
      throw std::invalid_argument("native prepared publication differs from inspected source");
  logPublicationPhase(control.requestId, "bind_prepared_manifest", manifestStarted);
  auto binding = NativeArtifactBinding{};
  binding.artifactPrefetchRequired = publication.artifactPrefetchRequired;
  binding.canonicalManifestJson = publication.canonicalManifestJson;
  binding.manifestDigest = publication.manifestDigest;
  binding.recipeDigest = roles.front().recipeDigest;
  binding.ownerRecoverableObjects = publication.ownerRecoverableObjects;
  auto rootDataName = publication.rootDataName;
  if (m_transport.publishRootControl && publication.ownerRecoverableObjects) {
    const auto currentRoot = m_transport.publishRootControl(model, publication.canonicalManifestJson, control);
    if (!currentRoot.success || !currentRoot.servingLease ||
        currentRoot.contentDigest != publication.manifestDigest ||
        currentRoot.plaintextSize != publication.canonicalManifestJson.size() ||
        currentRoot.manifestName.empty())
      throw std::runtime_error("DI_CURRENT_ROOT_CONTROL_PUBLICATION_INVALID");
    rootDataName = currentRoot.manifestName.toUri(ndn::name::UriFormat::CANONICAL);
    binding.servingLeases.push_back(currentRoot.servingLease);
  }
  for (const auto& role : roles) {
    if (role.artifactProfileDigest != publication.artifactProfileDigest)
      throw std::invalid_argument("native prepared publication profile differs from role");
    auto stable = ndn::Name(m_options.artifactRoot).append(candidate.candidateDigest.substr(7));
    stable.append("manifest").append(binding.manifestDigest.substr(7));
    stable.append(ndn::Name(role.role));
    const auto degree = candidate.tensorDegreesByRole.find(role.role);
    if (degree != candidate.tensorDegreesByRole.end() && degree->second > 1)
      stable.append("rank").appendNumber(role.rank);
    // Without Core prefetch there is no alias-cache entry for the stable name.
    // Bind the authenticated assignment to the original root instead.
    binding.artifactNameByRole.emplace(role.selectedRole,
      publication.artifactPrefetchRequired ? stable.toUri() : rootDataName);
    binding.sourceByRole.emplace(role.selectedRole, rootDataName);
    binding.artifactDigestByRole.emplace(role.selectedRole, role.artifactDigest);
  }
  const auto certificateStarted = std::chrono::steady_clock::now();
  // validateRoles above checked this model/candidate in this same section.
  // Receipt/root/name checks introduce no callbacks or input mutation.
  // Keep role and complete publication checks while reusing that validation.
  NativeRequestPreparation::bindPublishedRolesForCheckedCandidate(
    model, candidate, roles, binding);
  logPublicationPhase(control.requestId, "bind_prepared_certificate", certificateStarted);
  return binding;
}

NativeCanonicalArtifactPublisher::Stats NativeCanonicalArtifactPublisher::stats() const noexcept
{
  if (!m_cache)
    return {};
  return {m_cache->sourceVerifications.load(std::memory_order_relaxed),
          m_cache->publicationCalls.load(std::memory_order_relaxed),
          m_cache->cacheHits.load(std::memory_order_relaxed),
          m_cache->sharedWaiters.load(std::memory_order_relaxed)};
}

std::string NativeCanonicalArtifactPublisher::cacheKey(
  const NativeInspectedModel& model, const NativeSplitCandidate& candidate,
  const std::vector<NativeSelectionRoleV3>& roles) const
{
  NativeJson roleList = NativeJson::array();
  for (const auto& role : roles) {
    auto value = nativeAssemblyJson(role);
    value["selectedRole"] = role.selectedRole;
    roleList.push_back(std::move(value));
  }
  const NativeJson key{{"schema", "ndnsf-di-publication-cache-v1"},
    {"service", m_serviceName}, {"artifactRoot", m_options.artifactRoot},
    {"packageManifestDigest", m_options.packageManifestDigest},
    {"modelIdentity", model.descriptor.canonicalJson()},
    {"sourceDigest", model.canonicalSourceDigest},
    {"initializerDigest", model.canonicalInitializerObjectDigest},
    {"graphDigest", model.canonicalGraphDigest},
    {"candidateDigest", candidate.candidateDigest}, {"roles", std::move(roleList)}};
  return nativePlanningDigest(nativeCanonicalJson(key));
}

NativeArtifactBinding NativeCanonicalArtifactPublisher::operator()(const NativeInspectedModel& model,
  const NativeSplitCandidate& candidate, const std::vector<NativeSelectionRoleV3>& roles,
  const NativeRequestControl& control) const
{
  control.requireActive();
  if (!m_cache)
    throw std::runtime_error("DI_NATIVE_PUBLICATION_CACHE_UNAVAILABLE");
  // The public operator blocks for the shared result.  Reject an I/O-thread
  // caller before creating a worker; otherwise the worker's postToIo task
  // would wait behind this thread's future wait and deadlock the Core loop.
  if (m_transport.isOnIoThread())
    throw std::runtime_error("DI_NATIVE_PUBLICATION_IO_WAIT_FORBIDDEN");
  model.validate();
  NativeRequestPreparation::validateRoles(model, candidate, roles);
  const auto modelIdentity = model.descriptor.canonicalJson();
  if (std::fegetround() == FE_TONEAREST && std::locale() == std::locale::classic()) {
    std::optional<NativeArtifactBinding> hit;
    {
      std::lock_guard<std::mutex> lock(m_cache->mutex);
      const auto& memo = m_cache->lastCompletedInput;
      if (memo && memo->matches(model, candidate, roles, modelIdentity)) {
        const auto found = m_cache->completed.find(memo->key);
        if (found != m_cache->completed.end()) hit = found->second;
      }
    }
    if (hit) {
      control.requireActive();
      m_cache->cacheHits.fetch_add(1, std::memory_order_relaxed);
      return std::move(*hit);
    }
  }
  const auto key = cacheKey(model, candidate, roles);
  std::shared_ptr<std::promise<NativeArtifactBinding>> promise;
  std::shared_future<NativeArtifactBinding> future;
  std::shared_ptr<CacheState::SharedControl> sharedControl;
  bool owner = false;
  {
    std::lock_guard<std::mutex> lock(m_cache->mutex);
    const auto completed = m_cache->completed.find(key);
    if (completed != m_cache->completed.end()) {
      m_cache->cacheHits.fetch_add(1, std::memory_order_relaxed);
      return completed->second;
    }
    const auto pending = m_cache->inFlight.find(key);
    if (pending != m_cache->inFlight.end()) {
      future = pending->second.future;
      sharedControl = pending->second.control;
      sharedControl->participants.fetch_add(1, std::memory_order_acq_rel);
      m_cache->sharedWaiters.fetch_add(1, std::memory_order_relaxed);
    }
    else {
      promise = std::make_shared<std::promise<NativeArtifactBinding>>();
      future = promise->get_future().share();
      sharedControl = std::make_shared<CacheState::SharedControl>();
      m_cache->inFlight.emplace(key, CacheState::InFlight{future, sharedControl});
      owner = true;
    }
  }
  const auto release = [cache = m_cache, sharedControl] {
    if (!cache || !sharedControl)
      return;
    std::lock_guard<std::mutex> lock(cache->mutex);
    if (sharedControl->participants.fetch_sub(1, std::memory_order_acq_rel) == 1 &&
        !sharedControl->committed.load(std::memory_order_acquire))
      sharedControl->cancelled.store(true, std::memory_order_release);
  };
  if (!owner) {
    try {
      while (future.wait_for(std::chrono::milliseconds(10)) != std::future_status::ready)
        control.requireActive();
      control.requireActive();
      auto result = future.get();
      release();
      return result;
    }
    catch (...) {
      release();
      throw;
    }
  }
  // Run the shared publication independently from the creator's blocking
  // caller.  This lets a cancelled creator leave the job alive for another
  // waiter, while a cancellation after the last participant sets the shared
  // fence and causes the worker to abort between bounded phases.
  auto publicationControl = control;
  publicationControl.cancelled = [sharedControl] {
    return sharedControl->cancelled.load(std::memory_order_acquire);
  };
  std::thread worker;
  try {
    // Freeze before callbacks. A source/transport extension may mutate its
    // isolated worker arguments; those must not become a key lookup proof.
    auto memo = std::make_shared<const CacheState::CompletedInput>(CacheState::CompletedInput{
      key, modelIdentity, model.canonicalSourceDigest, model.canonicalInitializerObjectDigest,
      model.canonicalGraphDigest, candidate.candidateDigest, roles});
    worker = std::thread([owner = *this, model, candidate, roles, key, promise, sharedControl,
                        publicationControl, memo = std::move(memo)] () mutable {
      try {
        auto result = owner.publishUncached(model, candidate, roles, publicationControl);
        bool discarded = false;
        bool cached = false;
        try {
          std::lock_guard<std::mutex> lock(owner.m_cache->mutex);
          owner.m_cache->inFlight.erase(key);
          if (sharedControl->cancelled.load(std::memory_order_acquire))
            discarded = true;
          else {
            const auto [it, inserted] = owner.m_cache->completed.emplace(key, result.binding);
            if (!inserted)
              throw std::runtime_error("duplicate completed publication cache key");
            (void)it;
            cached = true;
            sharedControl->committed.store(true, std::memory_order_release);
            promise->set_value(result.binding);
            owner.m_cache->lastCompletedInput = std::move(memo);
          }
        }
        catch (...) {
          if (cached) {
            std::lock_guard<std::mutex> lock(owner.m_cache->mutex);
            owner.m_cache->completed.erase(key);
            if (owner.m_cache->lastCompletedInput && owner.m_cache->lastCompletedInput->key == key)
              owner.m_cache->lastCompletedInput.reset();
            sharedControl->committed.store(false, std::memory_order_release);
          }
          if (!discarded)
            owner.abortPublishedResults(result.publications);
          throw;
        }
        if (discarded) {
          owner.abortPublishedResults(result.publications);
          throw std::runtime_error("DI_NATIVE_PUBLICATION_CANCELLED");
        }
      }
      catch (...) {
        const auto error = std::current_exception();
        {
          std::lock_guard<std::mutex> lock(owner.m_cache->mutex);
          owner.m_cache->inFlight.erase(key);
        }
        try { promise->set_exception(error); }
        catch (const std::future_error&) {}
      }
    });
    worker.detach();
  }
  catch (...) {
    const auto error = std::current_exception();
    if (worker.joinable())
      worker.join();
    {
      std::lock_guard<std::mutex> lock(m_cache->mutex);
      m_cache->inFlight.erase(key);
    }
    try { promise->set_exception(error); }
    catch (const std::future_error&) {}
    release();
    throw;
  }
  for (;;) {
    if (future.wait_for(std::chrono::milliseconds(10)) == std::future_status::ready) {
      try {
        auto result = future.get();
        release();
        return result;
      }
      catch (...) {
        release();
        throw;
      }
    }
    try {
      control.requireActive();
    }
    catch (...) {
      release();
      throw;
    }
  }
}

NativePreparedCanonicalPublication NativeCanonicalArtifactPublisher::prepareUncached(
  const NativeInspectedModel& model, const NativeRequestControl& control) const
{
  control.requireActive();
  if (m_transport.isOnIoThread())
    throw std::runtime_error("DI_NATIVE_PUBLICATION_IO_WAIT_FORBIDDEN");
  model.validate();
  const auto source = m_source(model, control);
  m_cache->sourceVerifications.fetch_add(1, std::memory_order_relaxed);
  control.requireActive();
  const bool materialBacked = source && static_cast<bool>(source->materialManifest);
  if (source && source->preparedMetadataJson.size() > NATIVE_PREPARED_METADATA_MAX_BYTES)
    throw std::invalid_argument("native prepared metadata exceeds publication bound");
  if (source && source->initializerRangeSource && !source->initializerBytes && !materialBacked)
    throw std::invalid_argument("range-only prepared source requires a material manifest");
  const NativeAssemblyControl sourceControl{
    control.deadline, [&control] { control.requireActive(); },
    std::max(model.canonicalSourceBytes, model.canonicalInitializerBytes),
    m_options.maxPublicationBytes};
  if (source && !source->preparedMetadataJson.empty())
    validateNativePreparedMetadataVersion(nativeParseJson(source->preparedMetadataJson), sourceControl);
  if (!source || (!materialBacked && source->modelBytes.empty()) ||
      (!materialBacked && (source->modelBytes.size() != model.canonicalSourceBytes ||
       nativePlanningDigest(source->modelBytes.data(), source->modelBytes.size()) !=
         model.canonicalSourceDigest ||
       (source->initializerBytes || source->initializerRangeSource) !=
         (model.canonicalInitializerBytes != 0) ||
       ((source->initializerBytes || source->initializerRangeSource) &&
        (nativeCanonicalInitializerByteSize(*source) != model.canonicalInitializerBytes ||
         nativeCanonicalInitializerDigest(*source, sourceControl) !=
           model.canonicalInitializerObjectDigest)))))
    throw std::invalid_argument("native prepared publication source differs from inspection");
  if (source->materialManifest) {
    source->materialManifest->validate([&] { control.requireActive(); });
    if (!source->modelBytes.empty()) {
      const auto sourceLimit = std::max(model.canonicalSourceBytes,
                                        model.canonicalInitializerBytes);
      const NativeAssemblyControl materialControl{
        control.deadline, [&control] { control.requireActive(); }, sourceLimit,
        m_options.maxPublicationBytes != 0 ? m_options.maxPublicationBytes
                                           : std::numeric_limits<std::uint64_t>::max()};
      validateNativeCanonicalMaterialManifest(*source, *source->materialManifest, materialControl);
    }
    if (source->materialManifest->sourceDigest != model.canonicalSourceDigest ||
        source->materialManifest->graphDigest != model.canonicalGraphDigest ||
        (!model.canonicalInitializerDigest.empty() &&
         source->materialManifest->initializerDigest != model.canonicalInitializerDigest))
      throw std::invalid_argument("native prepared publication material differs from inspection");
  }

  auto state = std::make_shared<PreparedPublicationJob>();
  state->rollback = [owner = *this](const auto& publication) {
    owner.abortPreparedPublication(publication);
  };
  state->work = [transport = m_transport, service = m_serviceName, options = m_options,
                 source, model, control, cache = m_cache,
                 weak = std::weak_ptr<PreparedPublicationJob>(state)] {
    const auto active = [&] {
      control.requireActive();
      const auto current = weak.lock();
      if (!current) throw std::runtime_error("DI_NATIVE_PUBLICATION_ABANDONED");
      std::lock_guard<std::mutex> lock(current->mutex);
      if (current->abandoned) throw std::runtime_error("DI_NATIVE_PUBLICATION_ABANDONED");
    };
    std::vector<ndn_service_framework::LargeDataPublishResult> publishedResults;
    std::uint64_t publishedBytes = 0;
    const auto materialManifest = source->materialManifest;
    const bool materialBacked = static_cast<bool>(materialManifest);
    const auto materialManifestJson = materialManifest
      ? materialManifest->canonicalJson() : std::string{};
    // A Qwen graph can contain thousands of small node payloads. Publishing
    // every payload as an independently encrypted object makes prepare spend
    // most of its deadline in per-object envelope work. The actual bundle is
    // built and published one at a time below, so the publisher never holds a
    // second copy of the complete material set. A single oversized payload is
    // rejected explicitly; it must receive a versioned chunk representation
    // before it can enter this bounded publication protocol.
    if (materialBacked) {
      for (const auto& payload : materialManifest->payloads) {
        active();
        if (payload.empty())
          throw std::runtime_error("DI_NATIVE_PUBLICATION_MATERIAL_PAYLOAD_EMPTY");
        if (payload.byteSize() > NativeCanonicalMaterialBundleMaxBytes)
          throw std::runtime_error("DI_NATIVE_PUBLICATION_MATERIAL_PAYLOAD_TOO_LARGE");
        if (!receiptToken(payload.payloadId, NativeCanonicalMaterialReceiptPayloadIdMaxBytes, true))
          throw std::runtime_error("DI_NATIVE_PUBLICATION_MATERIAL_RECEIPT_TOO_LARGE");
      }
    }
    // Root names are allocated by the protected transport, so reserve a
    // bounded framing allowance before any object is published. This keeps a
    // declared publication budget atomic instead of discovering exhaustion
    // after a prefix of the receipt is already visible.
    std::uint64_t rootBudget = 16U * 1024U * 1024U;
    if (transport.ownerRecoverable && !source->preparedMetadataJson.empty()) {
      std::uint64_t objectCount = materialBacked ? 2 : 1;
      std::uint64_t bundleBytes = 0;
      if (!materialBacked && source->initializerBytes) ++objectCount;
      if (materialBacked) {
        for (const auto& payload : materialManifest->payloads) {
          if (bundleBytes != 0 && payload.byteSize() >
              NativeCanonicalMaterialPublicationMaxBytes - bundleBytes) {
            ++objectCount;
            bundleBytes = 0;
          }
          bundleBytes += payload.byteSize();
        }
        if (bundleBytes != 0) ++objectCount;
      }
      constexpr std::uint64_t referenceBudget = 16U * 1024U;
      const auto metadataLimit = NATIVE_PREPARED_METADATA_MAX_BYTES;
      const auto sourceMetadataBytes = source->preparedMetadataJson.size();
      if (sourceMetadataBytes > metadataLimit ||
          objectCount > (metadataLimit - sourceMetadataBytes) / referenceBudget)
        throw std::runtime_error("DI_NATIVE_PUBLICATION_MATERIAL_LIMIT");
      const auto metadataBudget = sourceMetadataBytes + objectCount * referenceBudget;
      rootBudget = std::max(rootBudget, metadataBudget + (4U << 10));
    }
    std::uint64_t knownPublicationBytes = materialBacked ? 0 : source->modelBytes.size();
    if (!materialBacked && source->initializerBytes) {
      if (knownPublicationBytes > std::numeric_limits<std::uint64_t>::max() -
          source->initializerBytes->size())
        throw std::runtime_error("DI_NATIVE_PUBLICATION_MATERIAL_LIMIT");
      knownPublicationBytes += source->initializerBytes->size();
    }
    if (materialBacked) {
      for (const auto& payload : materialManifest->payloads) {
        if (knownPublicationBytes > std::numeric_limits<std::uint64_t>::max() -
            payload.byteSize())
          throw std::runtime_error("DI_NATIVE_PUBLICATION_MATERIAL_LIMIT");
        knownPublicationBytes += payload.byteSize();
      }
      if (knownPublicationBytes > std::numeric_limits<std::uint64_t>::max() -
          materialManifestJson.size())
        throw std::runtime_error("DI_NATIVE_PUBLICATION_MATERIAL_LIMIT");
      knownPublicationBytes += materialManifestJson.size();
      // The receipt contains one authenticated index record per payload.  Its
      // conservative bound is part of the preflight reservation, so a
      // configured maxPublicationBytes failure cannot publish a material
      // prefix and discover the receipt cost only at the end.
      if (materialManifest->payloads.size() >
          (std::numeric_limits<std::uint64_t>::max() -
           NativeCanonicalMaterialReceiptEnvelopeMaxBytes) /
            NativeCanonicalMaterialReceiptRecordMaxBytes)
        throw std::runtime_error("DI_NATIVE_PUBLICATION_MATERIAL_LIMIT");
      const auto receiptBudget = NativeCanonicalMaterialReceiptEnvelopeMaxBytes +
        static_cast<std::uint64_t>(materialManifest->payloads.size()) *
          NativeCanonicalMaterialReceiptRecordMaxBytes;
      if (knownPublicationBytes > std::numeric_limits<std::uint64_t>::max() - receiptBudget)
        throw std::runtime_error("DI_NATIVE_PUBLICATION_MATERIAL_LIMIT");
      knownPublicationBytes += receiptBudget;
    }
    if (knownPublicationBytes > std::numeric_limits<std::uint64_t>::max() - rootBudget ||
        (options.maxPublicationBytes != 0 &&
         knownPublicationBytes + rootBudget > options.maxPublicationBytes))
      throw std::runtime_error("DI_NATIVE_PUBLICATION_MATERIAL_LIMIT");
    publishedResults.reserve(source->initializerBytes ? 3 : 2);
    try {
      active();
      awaitPublicationBootstrap(transport.bootstrapReady, transport.isOnIoThread, control);
      const auto request = transport.begin();
      if (request.requestId.empty() || request.serviceName != ndn::Name(service))
        throw std::runtime_error("DI_NATIVE_PUBLICATION_REQUEST_MISMATCH");
      const auto publish = [&](const std::vector<std::uint8_t>& bytes, const std::string& label) {
        active();
        const auto publicationLimit = options.maxPublicationBytes != 0
          ? options.maxPublicationBytes : std::numeric_limits<std::uint64_t>::max();
        if (bytes.size() > publicationLimit -
            std::min<std::uint64_t>(publishedBytes, publicationLimit))
          throw std::runtime_error("DI_NATIVE_PUBLICATION_MATERIAL_LIMIT");
        publishedBytes += bytes.size();
        cache->publicationCalls.fetch_add(1, std::memory_order_relaxed);
        const auto catalogIdentity = options.publicationIdentityDigest.empty()
          ? model.canonicalSourceDigest : options.publicationIdentityDigest;
        const auto contentName = publicationContentName(model, label);
        const auto transportStarted = std::chrono::steady_clock::now();
        auto result = transport.durablePublish
          ? transport.durablePublish(request, bytes, label,
              durablePublicationIdentity(service, catalogIdentity, label, bytes), contentName, control)
          : transport.publish(request, bytes, label, contentName, control);
        logPublicationPhase(control.requestId, "core_publish", transportStarted);
        if (!result.success)
          throw std::runtime_error("DI_NATIVE_ENCRYPTED_PUBLICATION_FAILED: " + result.errorMessage);
        publishedResults.push_back(std::move(result));
        const auto& published = publishedResults.back();
        if (!published.encrypted || published.encryptedDataName.empty() ||
            published.encryptedDataName.get(-1).isSegment() || published.objectId.empty() ||
            published.plaintextSize != bytes.size() ||
            published.contentDigest != nativePlanningDigest(bytes.data(), bytes.size()) ||
            !digest(published.manifestDigest) || !publicationScopeMatches(published.authorizationScope, service) ||
            published.protectionEpoch.empty())
          throw std::runtime_error("DI_NATIVE_ENCRYPTED_PUBLICATION_INVALID");
        const auto name = (published.manifestName.empty() ? published.encryptedDataName :
                          published.manifestName).toUri(ndn::name::UriFormat::CANONICAL);
        if (!receiptToken(name, transport.maxPublishedDataNameBytes, false))
          throw std::runtime_error("DI_NATIVE_PUBLICATION_MATERIAL_RECEIPT_TOO_LARGE");
        active();
        return name;
      };
      NativePreparedCanonicalPublication result;
      result.preparedMetadataJson = source->preparedMetadataJson;
      NativeJson metadata{{"canonicalSourceBytes", model.canonicalSourceBytes},
        {"canonicalSourceDigest", model.canonicalSourceDigest}};
      if (!materialBacked) {
        result.sourceDataName = publish(source->modelBytes, "di-canonical-source");
        metadata["canonicalSourceDataName"] = result.sourceDataName;
      }
      if (model.canonicalInitializerBytes != 0) {
        metadata["canonicalInitializerBytes"] = model.canonicalInitializerBytes;
        metadata["canonicalInitializerObjectDigest"] = model.canonicalInitializerObjectDigest;
        if (!materialBacked && source->initializerBytes) {
          result.initializerDataName = publish(*source->initializerBytes, "di-canonical-initializer");
          metadata["canonicalInitializerDataName"] = result.initializerDataName;
        }
      }
      NativeJson materialObjects = NativeJson::array();
      if (materialManifest) {
        metadata["materialBacked"] = true;
        struct PendingMaterialPayload {
          std::size_t index = 0;
          std::size_t offset = 0;
        };
        std::vector<std::uint8_t> bundle;
        std::vector<PendingMaterialPayload> pending;
        std::vector<NativeJson> materialObjectRecords(materialManifest->payloads.size());
        result.materialPayloadIds.resize(materialManifest->payloads.size());
        result.materialDataNames.resize(materialManifest->payloads.size());
        result.materialDigests.resize(materialManifest->payloads.size());
        std::size_t bundleIndex = 0;
        const auto flushBundle = [&] {
          if (bundle.empty())
            return;
          active();
          const auto dataName = publish(bundle,
            "di-material-bundle-" + std::to_string(bundleIndex++));
          const auto bundleDigest = nativePlanningDigest(bundle.data(), bundle.size());
          const auto bundleBytes = static_cast<std::uint64_t>(bundle.size());
          for (const auto& item : pending) {
            const auto& payload = materialManifest->payloads.at(item.index);
            result.materialPayloadIds.at(item.index) = payload.payloadId;
            result.materialDataNames.at(item.index) = dataName;
            result.materialDigests.at(item.index) = payload.digest;
            materialObjectRecords.at(item.index) =
              {{"payloadId", payload.payloadId},
               {"dataName", dataName},
               {"digest", payload.digest},
               {"bytes", payload.byteSize()},
               {"bundleDigest", bundleDigest},
               {"bundleBytes", bundleBytes},
               {"bundleOffset", item.offset}};
          }
          bundle.clear();
          pending.clear();
        };
        for (std::size_t index = 0; index < materialManifest->payloads.size(); ++index) {
          active();
          const auto& payload = materialManifest->payloads.at(index);
          if (!bundle.empty() && payload.byteSize() >
              NativeCanonicalMaterialPublicationMaxBytes - bundle.size())
            flushBundle();
          const auto offset = bundle.size();
          const auto payloadReadStarted = std::chrono::steady_clock::now();
          const auto payloadBytes = payload.copyBytes();
          logPublicationPhase(control.requestId, "material_read", payloadReadStarted);
          if (payloadBytes.size() != payload.byteSize())
            throw std::runtime_error("DI_NATIVE_PUBLICATION_MATERIAL_RANGE_SIZE");
          if (nativePlanningDigest(payloadBytes.data(), payloadBytes.size()) != payload.digest)
            throw std::runtime_error("DI_NATIVE_PUBLICATION_MATERIAL_DIGEST_MISMATCH");
          bundle.insert(bundle.end(), payloadBytes.begin(), payloadBytes.end());
          pending.push_back({index, offset});
        }
        flushBundle();
        for (auto& record : materialObjectRecords)
          materialObjects.push_back(std::move(record));
        const std::vector<std::uint8_t> manifestBytes(
          materialManifestJson.begin(), materialManifestJson.end());
        result.materialManifestDataName = publish(manifestBytes, "di-material-manifest");
        result.materialManifestDigest = nativePlanningDigest(manifestBytes.data(), manifestBytes.size());
        result.materialManifestBytes = manifestBytes.size();
        metadata["materialManifestDataName"] = result.materialManifestDataName;
        metadata["materialManifestDigest"] = result.materialManifestDigest;
        metadata["materialManifestBytes"] = result.materialManifestBytes;
        metadata["materialIdentityDigest"] = materialManifest->manifestDigest;
        const auto materialReceipt = nativeCanonicalJson(NativeJson{
          {"graphDigest", materialManifest->graphDigest},
          {"materialIdentityDigest", materialManifest->manifestDigest},
          {"materialManifestDigest", result.materialManifestDigest},
          {"materialObjects", std::move(materialObjects)},
          {"schema", "ndnsf-di-canonical-material-receipt-v1"},
          {"sourceDigest", materialManifest->sourceDigest}});
        const std::vector<std::uint8_t> receiptBytes(materialReceipt.begin(), materialReceipt.end());
        if (receiptBytes.size() > NativeCanonicalMaterialReceiptEnvelopeMaxBytes +
            static_cast<std::uint64_t>(materialManifest->payloads.size()) *
              NativeCanonicalMaterialReceiptRecordMaxBytes)
          throw std::runtime_error("DI_NATIVE_PUBLICATION_MATERIAL_LIMIT");
        result.materialReceiptDataName = publish(receiptBytes, "di-material-receipt");
        result.materialReceiptDigest = nativePlanningDigest(receiptBytes.data(), receiptBytes.size());
        result.materialReceiptBytes = receiptBytes.size();
        metadata["materialReceiptDataName"] = result.materialReceiptDataName;
        metadata["materialReceiptDigest"] = result.materialReceiptDigest;
        metadata["materialReceiptBytes"] = result.materialReceiptBytes;
      }
      if (!options.packageManifestDigest.empty())
        metadata["packageManifestDigest"] = options.packageManifestDigest;
      if (transport.ownerRecoverable && !source->preparedMetadataJson.empty()) {
        auto preparedMetadata = nativeParseJson(source->preparedMetadataJson);
        NativeJson objects = NativeJson::array();
        for (const auto& published : publishedResults)
          objects.push_back(nativeProtectedObjectReference(published));
        preparedMetadata["protectedObjects"] = std::move(objects);
        result.preparedMetadataJson = nativeCanonicalJson(preparedMetadata);
        if (result.preparedMetadataJson.size() > NATIVE_PREPARED_METADATA_MAX_BYTES)
          throw std::runtime_error("DI_NATIVE_PUBLICATION_MATERIAL_LIMIT");
        const std::vector<std::uint8_t> bytes(result.preparedMetadataJson.begin(),
                                               result.preparedMetadataJson.end());
        result.preparedMetadataDataName = publish(bytes, "di-prepared-metadata");
        result.preparedMetadataDigest = nativePlanningDigest(result.preparedMetadataJson);
        result.preparedMetadataBytes = bytes.size();
        metadata["preparedMetadataDataName"] = result.preparedMetadataDataName;
        metadata["preparedMetadataDigest"] = result.preparedMetadataDigest;
        metadata["preparedMetadataBytes"] = result.preparedMetadataBytes;
      }
      NativeJson root{{"schema", "ndnsf-di-canonical-model-manifest-v1"}, {"state", "ACTIVE"},
        {"artifactProfileDigest", options.artifactProfileDigest},
        {"modelIdentityDigest", model.descriptor.contentDigest},
        {"modelSemanticIdentityDigest", model.descriptor.modelDigest()},
        {"modelName", model.descriptor.modelName}, {"metadata", metadata}};
      if (transport.ownerRecoverable)
        root["publicationIdentityDigest"] = options.publicationIdentityDigest.empty()
          ? model.canonicalSourceDigest : options.publicationIdentityDigest;
      if (!options.layerManifestDigests.empty()) root["layerManifestDigests"] = options.layerManifestDigests;
      result.canonicalManifestJson = nativeCanonicalJson(root);
      result.manifestDigest = nativePlanningDigest(result.canonicalManifestJson);
      result.artifactProfileDigest = options.artifactProfileDigest;
      const std::vector<std::uint8_t> rootBytes(result.canonicalManifestJson.begin(),
                                                 result.canonicalManifestJson.end());
      result.rootDataName = publish(rootBytes, "di-canonical-root");
      for (const auto& published : publishedResults) {
        if (published.servingLease)
          result.servingLeases.push_back(published.servingLease);
        result.rollbackDataNames.insert(result.rollbackDataNames.end(),
                                        published.rollbackDataNames.begin(),
                                        published.rollbackDataNames.end());
        if (!published.rollbackKeyId.empty()) {
          result.rollbackKeyReferences.push_back(
            NativePublicationKeyReference{published.rollbackKeyId,
                                          published.rollbackServiceName});
        }
        if (result.rollbackKeyId.empty() && !published.rollbackKeyId.empty()) {
          result.rollbackKeyId = published.rollbackKeyId;
          result.rollbackServiceName = published.rollbackServiceName;
        }
      }
      result.publishedBytes = publishedBytes;
      result.validate();
      if (transport.ownerRecoverable) {
        result.rollbackOwned = false;
        auto references = std::make_shared<std::vector<ndn_service_framework::LargeDataPublishResult>>();
        references->reserve(publishedResults.size());
        for (const auto& published : publishedResults) {
          auto reference = published;
          reference.servingLease.reset();
          reference.rollbackDataNames.clear();
          reference.rollbackKeyId.clear();
          reference.rollbackServiceName.clear();
          references->push_back(std::move(reference));
        }
        result.ownerRecoverableObjects = std::move(references);
      }
      return result;
    }
    catch (...) {
      if (transport.abort && !publishedResults.empty()) {
        try { transport.abort(publishedResults); }
        catch (...) {}
      }
      throw;
    }
  };
  const auto complete = [state] {
    std::function<NativePreparedCanonicalPublication()> work;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->abandoned) return;
      work = std::move(state->work);
    }
    NativePreparedCanonicalPublication result;
    std::exception_ptr error;
    try { result = work(); }
    catch (...) { error = std::current_exception(); }
    bool abandoned = false;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      abandoned = state->abandoned;
      if (!abandoned) {
        state->result = std::move(result); state->error = error; state->done = true;
      }
    }
    if (abandoned) {
      // The worker may finish publishing just as the waiting caller marks the
      // job abandoned.  The result has no consumer in that interleaving, so
      // roll it back explicitly instead of dropping the receipt.
      if (!error && !result.rootDataName.empty())
        state->rollback(result);
      return;
    }
    state->condition.notify_one();
  };
  if (m_transport.prepareOnWorker) complete();
  else m_transport.post(complete);
  try {
    for (;;) {
      control.requireActive();
      std::unique_lock<std::mutex> lock(state->mutex);
      if (state->done) {
        if (state->error) std::rethrow_exception(state->error);
        return std::move(state->result);
      }
      state->condition.wait_until(lock, std::min(control.deadline,
        std::chrono::steady_clock::now() + std::chrono::milliseconds(10)));
    }
  }
  catch (...) {
    std::optional<NativePreparedCanonicalPublication> completed;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->done && !state->error && !state->result.rootDataName.empty()) {
        completed = std::move(state->result);
        state->result = {};
      }
      else if (!state->done) {
        state->abandoned = true;
        state->work = {};
        state->result = {};
      }
    }
    if (completed)
      state->rollback(*completed);
    throw;
  }
}

NativeUncachedPublication NativeCanonicalArtifactPublisher::publishUncached(
  const NativeInspectedModel& model, const NativeSplitCandidate& candidate,
  const std::vector<NativeSelectionRoleV3>& roles, const NativeRequestControl& control) const
{
  control.requireActive();
  if (m_transport.isOnIoThread())
    throw std::runtime_error("DI_NATIVE_PUBLICATION_IO_WAIT_FORBIDDEN");
  NativeRequestPreparation::validateRoles(model, candidate, roles);
  if (roles.empty() || (!m_options.packageManifestDigest.empty() &&
                       m_options.packageManifestDigest != model.modelManifestDigest))
    throw std::invalid_argument("native publication package or role contract differs from inspection");
  const auto onnx = std::find_if(roles.begin(), roles.end(), [](const auto& role) {
    return role.mergeKind != "NATIVE_POSTPROCESS";
  });
  if (onnx == roles.end())
    throw std::invalid_argument("native canonical publication requires an ONNX source role");
  std::uint64_t sourceLimit = onnx->maxSourceBytes;
  std::uint64_t assemblyLimit = onnx->maxAssembledBytes;
  for (const auto& role : roles) {
    validateNativeAssembly(role);
    const auto explicitDegree = candidate.tensorDegreesByRole.find(role.role);
    const auto degree = explicitDegree == candidate.tensorDegreesByRole.end()
      ? 1 : explicitDegree->second;
    const auto key = degree == 1 ? role.role : role.role + "#" + std::to_string(role.rank);
    if (role.selectedRole != key || role.artifactProfileDigest != roles.front().artifactProfileDigest)
      throw std::invalid_argument("native publication role alias or profile is inconsistent");
    if (role.mergeKind != "NATIVE_POSTPROCESS") {
      sourceLimit = std::min(sourceLimit, role.maxSourceBytes);
      assemblyLimit = std::min(assemblyLimit, role.maxAssembledBytes);
    }
  }
  const auto source = m_source(model, control);
  m_cache->sourceVerifications.fetch_add(1, std::memory_order_relaxed);
  control.requireActive();
  if (!source || source->modelBytes.empty() || source->modelBytes.size() != model.canonicalSourceBytes ||
      source->modelBytes.size() > sourceLimit ||
      nativePlanningDigest(source->modelBytes.data(), source->modelBytes.size()) != model.canonicalSourceDigest ||
      source->initializerBytes.has_value() != (model.canonicalInitializerBytes != 0))
    throw std::invalid_argument("native publication source bytes differ from inspection");
  if (source->initializerBytes &&
      (source->initializerBytes->size() != model.canonicalInitializerBytes ||
       source->initializerBytes->size() > sourceLimit ||
       nativePlanningDigest(source->initializerBytes->data(), source->initializerBytes->size()) !=
         model.canonicalInitializerObjectDigest))
    throw std::invalid_argument("native publication initializer bytes differ from inspection");
  const auto identity = canonicalOnnxSourceIdentity(*source,
    {control.deadline, [&control] { control.requireActive(); }, sourceLimit, assemblyLimit});
  for (const auto& role : roles) {
    if (identity.graphDigest != role.graphDigest ||
        (role.mergeKind != "NATIVE_POSTPROCESS" && identity.initializerDigest != role.canonicalInitializerDigest))
      throw std::invalid_argument("native publication canonical graph or initializer identity differs from recipe");
  }
  control.requireActive();
  auto state = std::make_shared<PublicationJob>();
  state->rollback = [owner = *this](const auto& publication) {
    owner.abortPublishedResults(publication.publications);
  };
  // Everything used by I/O work is owned. No stack reference, Face, or Python
  // callback crosses the asynchronous boundary. A pending job can release source
  // storage on cancellation even when the Core event loop is not running.
  state->work = [transport = m_transport, service = m_serviceName, options = m_options,
                 source, model, candidate, roles, control, cache = m_cache,
                 weak = std::weak_ptr<PublicationJob>(state)] {
    const auto active = [&] {
      control.requireActive();
      const auto current = weak.lock();
      if (!current) throw std::runtime_error("DI_NATIVE_PUBLICATION_ABANDONED");
      std::lock_guard<std::mutex> lock(current->mutex);
      if (current->abandoned) throw std::runtime_error("DI_NATIVE_PUBLICATION_ABANDONED");
    };
    std::vector<ndn_service_framework::LargeDataPublishResult> publishedResults;
    std::uint64_t publishedBytes = 0;
    publishedResults.reserve(source->initializerBytes ? 3 : 2);
    try {
      active();
      awaitPublicationBootstrap(transport.bootstrapReady, transport.isOnIoThread, control);
      const auto request = transport.begin();
      if (request.requestId.empty() || request.serviceName != ndn::Name(service))
        throw std::runtime_error("DI_NATIVE_PUBLICATION_REQUEST_MISMATCH");
      const auto publish = [&](const std::vector<std::uint8_t>& bytes, const std::string& label) {
        active();
        const auto publicationLimit = options.maxPublicationBytes != 0
          ? options.maxPublicationBytes : std::numeric_limits<std::uint64_t>::max();
        if (bytes.size() > publicationLimit -
            std::min<std::uint64_t>(publishedBytes, publicationLimit))
          throw std::runtime_error("DI_NATIVE_PUBLICATION_MATERIAL_LIMIT");
        publishedBytes += bytes.size();
        cache->publicationCalls.fetch_add(1, std::memory_order_relaxed);
        const auto catalogIdentity = options.publicationIdentityDigest.empty()
          ? model.canonicalSourceDigest : options.publicationIdentityDigest;
        const auto contentName = publicationContentName(model, label);
        auto result = transport.durablePublish
          ? transport.durablePublish(request, bytes, label,
              durablePublicationIdentity(service, catalogIdentity, label, bytes), contentName, control)
          : transport.publish(request, bytes, label, contentName, control);
        // Capture the result before the second cancellation check.  If the
        // owner cancels in that exact window, the returned object still has a
        // complete rollback record.
        publishedResults.push_back(std::move(result));
        const auto& published = publishedResults.back();
        active();
        if (!published.success)
          throw std::runtime_error("DI_NATIVE_ENCRYPTED_PUBLICATION_FAILED: " + published.errorMessage);
        if (!published.encrypted || published.encryptedDataName.empty() ||
            published.encryptedDataName.get(-1).isSegment() || published.objectId.empty() ||
            published.plaintextSize != bytes.size() ||
            published.contentDigest != nativePlanningDigest(bytes.data(), bytes.size()) ||
            !digest(published.manifestDigest) || !publicationScopeMatches(published.authorizationScope, service) ||
            published.protectionEpoch.empty())
          throw std::runtime_error("DI_NATIVE_ENCRYPTED_PUBLICATION_INVALID");
        return (published.manifestName.empty() ? published.encryptedDataName :
                published.manifestName).toUri(ndn::name::UriFormat::CANONICAL);
      };
    const auto sourceName = publish(source->modelBytes, "di-canonical-source");
    NativeJson metadata{{"canonicalSourceBytes", model.canonicalSourceBytes},
      {"canonicalSourceDataName", sourceName}, {"canonicalSourceDigest", model.canonicalSourceDigest}};
    if (source->initializerBytes) {
      metadata["canonicalInitializerDataName"] = publish(*source->initializerBytes, "di-canonical-initializer");
      metadata["canonicalInitializerBytes"] = model.canonicalInitializerBytes;
      metadata["canonicalInitializerObjectDigest"] = model.canonicalInitializerObjectDigest;
    }
    if (!options.packageManifestDigest.empty()) metadata["packageManifestDigest"] = options.packageManifestDigest;
    NativeJson root{{"schema", "ndnsf-di-canonical-model-manifest-v1"}, {"state", "ACTIVE"},
      {"artifactProfileDigest", roles.front().artifactProfileDigest},
      {"modelIdentityDigest", model.descriptor.contentDigest}, {"modelName", model.descriptor.modelName},
      {"modelSemanticIdentityDigest", model.descriptor.modelDigest()},
      {"metadata", metadata}};
    if (!options.layerManifestDigests.empty()) root["layerManifestDigests"] = options.layerManifestDigests;
    NativeArtifactBinding binding;
    binding.canonicalManifestJson = nativeCanonicalJson(root);
    binding.manifestDigest = nativePlanningDigest(binding.canonicalManifestJson);
    binding.recipeDigest = roles.front().recipeDigest;
    const std::vector<std::uint8_t> rootBytes(binding.canonicalManifestJson.begin(), binding.canonicalManifestJson.end());
    const auto rootName = publish(rootBytes, "di-canonical-root");
    for (const auto& role : roles) {
      // The canonical root contains request-scoped source publication names.
      // Include its digest in the stable assignment identity so a later
      // request cannot reuse a Provider's cached artifact under the same
      // candidate/role name while referring to a different root.
      auto stable = ndn::Name(options.artifactRoot).append(candidate.candidateDigest.substr(7));
      stable.append("manifest").append(binding.manifestDigest.substr(7));
      stable.append(ndn::Name(role.role));
      const auto degree = candidate.tensorDegreesByRole.find(role.role);
      if (degree != candidate.tensorDegreesByRole.end() && degree->second > 1)
        stable.append("rank").appendNumber(role.rank);
      binding.artifactNameByRole.emplace(role.selectedRole, stable.toUri());
      binding.sourceByRole.emplace(role.selectedRole, rootName);
      binding.artifactDigestByRole.emplace(role.selectedRole, role.artifactDigest);
    }
    NativeRequestPreparation::bindPublishedRoles(model, candidate, roles, binding);
      active();
      return NativeUncachedPublication{std::move(binding), std::move(publishedResults)};
    }
    catch (...) {
      if (transport.abort && !publishedResults.empty()) {
        try { transport.abort(publishedResults); }
        catch (...) {}
      }
      throw;
    }
  };
  m_transport.post([state] {
    std::function<NativeUncachedPublication()> work;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->abandoned) return;
      work = std::move(state->work);
    }
    NativeUncachedPublication result;
    std::exception_ptr error;
    try { result = work(); } catch (...) { error = std::current_exception(); }
    bool abandoned = false;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->abandoned) {
        abandoned = true;
      }
      else {
        state->result = std::move(result); state->error = error; state->done = true;
      }
    }
    if (abandoned) {
      if (!error)
        state->rollback(result);
      return;
    }
    state->condition.notify_one();
  });
  try {
    for (;;) {
      control.requireActive();
      std::unique_lock<std::mutex> lock(state->mutex);
      if (state->done) {
        if (state->error) std::rethrow_exception(state->error);
        return std::move(state->result);
      }
      state->condition.wait_until(lock, std::min(control.deadline,
        std::chrono::steady_clock::now() + std::chrono::milliseconds(10)));
    }
  }
  catch (...) {
    std::optional<NativeUncachedPublication> completed;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->done && !state->error && !state->result.publications.empty()) {
        completed = std::move(state->result);
        state->result = {};
      }
      else if (!state->done) {
        state->abandoned = true; state->work = {}; state->result = {};
      }
    }
    if (completed)
      state->rollback(*completed);
    throw;
  }
}
}
