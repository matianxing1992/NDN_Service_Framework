#ifndef NDNSF_DISTRIBUTED_REPO_SOURCE_PROVIDER_HPP
#define NDNSF_DISTRIBUTED_REPO_SOURCE_PROVIDER_HPP

#include "ndnsf-distributed-repo/RepoCore.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalArtifactPublisher.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/Runtime.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"

#include <ndn-cxx/name.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iomanip>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <openssl/evp.h>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace ndnsf_distributed_repo {

/**
 * RepoCore-backed Runtime source owner. The object owns the Repo authority,
 * performs manifest-first lookup, ingests a missing canonical object at the
 * prepare boundary, and returns verified bytes. RepoCore itself remains
 * independent of DI Runtime; this adapter is the application integration
 * point.
 */
class RepoSourceProvider final : public ndnsf::di::RepositorySourceProvider,
                                 public ndnsf::di::RepositoryArtifactPublisher
{
  class RangeSource final : public ndnsf::di::NativeCanonicalByteRangeSource
  {
  public:
    RangeSource(std::shared_ptr<RepoCore> repo, RepoObjectManifest manifest)
      : m_repo(std::move(repo)), m_manifest(std::move(manifest))
    {
      if (!m_repo || m_manifest.objectName.empty() || m_manifest.size == 0)
        throw std::invalid_argument("Repo source range identity is incomplete");
    }

    std::uint64_t size() const noexcept override { return m_manifest.size; }

    std::vector<std::uint8_t> read(std::uint64_t offset,
                                   std::uint64_t length) const override
    {
      if (offset > size() || length > size() - offset ||
          length > ndnsf::di::NativeCanonicalMaterialBundleMaxBytes)
        throw std::out_of_range("Repo source range exceeds bounded window");
      if (length == 0)
        return {};
      const auto current = m_repo->getManifest(m_manifest.objectName);
      if (current.objectName != m_manifest.objectName ||
          current.sha256 != m_manifest.sha256 || current.size != m_manifest.size ||
          current.generation != m_manifest.generation ||
          current.operationId != m_manifest.operationId)
        throw std::runtime_error("Repo source publication identity changed");
      return m_repo->getRange(m_manifest.objectName, {offset, length});
    }

  private:
    std::shared_ptr<RepoCore> m_repo;
    RepoObjectManifest m_manifest;
  };

public:
  using Fallback = ndnsf::di::RepositorySourceProvider::Fallback;

  struct Stats
  {
    std::size_t lookups = 0;
    std::size_t missIngests = 0;
    std::size_t publicationCalls = 0;
    std::size_t publicationHits = 0;
  };

  struct MaterialSelectionResult
  {
    std::shared_ptr<ndnsf::di::NativeCanonicalSource::MaterialManifest> manifest;
    std::vector<ndnsf::di::NativeCanonicalSource::MaterialPayload> payloads;
    std::uint64_t bytesRead = 0;
  };

  explicit RepoSourceProvider(std::shared_ptr<RepoCore> repo, Fallback fallback = {})
    : m_repo(std::move(repo)), m_fallback(std::move(fallback))
  {
    if (!m_repo)
      throw std::invalid_argument("RepoSourceProvider requires RepoCore");
  }

  std::optional<ndnsf::di::NativePreparedCanonicalPublication> lookupPrepared(
    const ndnsf::di::RepositoryPreparedLookupRequest& request) const override
  {
    if (std::chrono::steady_clock::now() >= request.deadline)
      throw ndnsf::di::RepositorySourceError(
        ndnsf::di::RepositorySourceError::Kind::Timeout,
        "repository prepared lookup deadline expired");
    if (request.modelKey.empty() || request.serviceName.empty() ||
        request.catalogConfigurationJson.empty())
      throw ndnsf::di::RepositorySourceError(
        ndnsf::di::RepositorySourceError::Kind::Unavailable,
        "repository prepared lookup identity is incomplete");

    const auto catalog = ndnsf::di::nativeParseJson(request.catalogConfigurationJson);
    const auto model = ndnsf::di::NativeModelDescriptor::fromCanonicalJson(
      ndnsf::di::nativeCanonicalJson(catalog.at("model")));
    const auto& source = catalog.at("source");
    const auto& recipe = catalog.at("recipe");
    const auto& publication = catalog.at("publication");
    const auto artifactRoot = publication.at("artifact_root").get<std::string>();
    const auto identity = ndnsf::di::nativeCanonicalPublicationIdentity(catalog);
    const auto root = canonicalName(artifactRoot + "/prepared/" + identity.substr(7));
    const auto rootName = canonicalName(root + "/manifest");
    // Publish commits the root and its dependency objects under the same Repo
    // publication lock.  Lookup must take that lock as well, otherwise a
    // concurrent reader can observe a root before the referenced objects are
    // committed and incorrectly classify a valid publication as corrupt.
    auto repoPublicationLock = m_repo->acquirePublicationLock();
    rejectLegacyPreparedKeys(root, request.deadline);
    if (!m_repo->has(rootName))
      return std::nullopt;

    const auto reject = [] (const std::string& reason = {}) {
      throw ndnsf::di::RepositorySourceError(
        ndnsf::di::RepositorySourceError::Kind::Unavailable,
        "repository prepared receipt is corrupt or conflicts with the requested catalog" +
          (reason.empty() ? std::string{} : ": " + reason));
    };
    std::vector<std::string> missingDataNames;
    std::set<std::string> missingDataSet;
    const auto checkObject = [&] (const std::string& name, const std::string& digest,
                                  std::uint64_t bytes) {
      if (name.empty() || digest.size() != 71 || digest.compare(0, 7, "sha256:") != 0)
        reject("object identity is incomplete");
      if (!m_repo->has(name)) {
        if (missingDataSet.insert(name).second)
          missingDataNames.push_back(name);
        return false;
      }
      const auto manifest = m_repo->getManifest(name);
      if (manifest.objectName != name || manifest.sha256 != digest.substr(7) ||
          manifest.size != bytes)
        reject("object manifest differs from the receipt");

      // The sidecar is only an authenticated description of the payload; it
      // is not proof that the payload file still contains the described bytes.
      // Verify the content in bounded ranges before allowing a reference-only
      // preparation hit.  Do not call RepoCore::get here: source and layer
      // objects may be much larger than the vector compatibility threshold.
      auto hashContext = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>(
        EVP_MD_CTX_new(), EVP_MD_CTX_free);
      if (!hashContext || EVP_DigestInit_ex(hashContext.get(), EVP_sha256(), nullptr) != 1)
        reject("object payload digest initialization failed");
      constexpr std::uint64_t kReadWindow = 1U << 20;
      for (std::uint64_t offset = 0; offset < manifest.size;) {
        if (std::chrono::steady_clock::now() >= request.deadline)
          throw ndnsf::di::RepositorySourceError(
            ndnsf::di::RepositorySourceError::Kind::Timeout,
            "repository prepared lookup payload digest deadline expired");
        const auto length = std::min(kReadWindow, manifest.size - offset);
        const auto part = m_repo->getRange(name, {offset, length});
        if (part.size() != length ||
            EVP_DigestUpdate(hashContext.get(), part.data(), part.size()) != 1)
          reject("object payload range or digest update failed");
        offset += length;
      }
      std::array<unsigned char, EVP_MAX_MD_SIZE> actualBytes{};
      unsigned actualSize = 0;
      if (EVP_DigestFinal_ex(hashContext.get(), actualBytes.data(), &actualSize) != 1)
        reject("object payload digest finalization failed");
      std::ostringstream actualDigest;
      actualDigest << std::hex << std::setfill('0');
      for (unsigned i = 0; i < actualSize; ++i)
        actualDigest << std::setw(2) << static_cast<unsigned int>(actualBytes[i]);
      if (actualDigest.str() != manifest.sha256)
        reject("object payload differs from its manifest");

      // A concurrent replacement must not be mistaken for the object just
      // hashed.  Normal publication serializes through the same lock, while
      // this recheck also protects the lookup against a lower-level writer.
      const auto current = m_repo->getManifest(name);
      if (current.objectName != manifest.objectName || current.sha256 != manifest.sha256 ||
          current.size != manifest.size || current.generation != manifest.generation ||
          current.operationId != manifest.operationId)
        reject("object manifest changed during verification");
      return true;
    };

    const auto rootManifest = m_repo->getManifest(rootName);
    const auto rootBytes = m_repo->get(rootName);
    const auto manifestJson = std::string(rootBytes.begin(), rootBytes.end());
    if (rootManifest.size != manifestJson.size() ||
        "sha256:" + rootManifest.sha256 != ndnsf::di::nativePlanningDigest(manifestJson))
      reject("root manifest digest or size is invalid");
    if (request.maxPublicationBytes != 0 && rootBytes.size() > request.maxPublicationBytes)
      reject("root publication exceeds the lookup bound");

    ndnsf::di::NativeJson rootJson;
    try {
      rootJson = ndnsf::di::nativeParseJson(manifestJson);
      const auto& metadata = rootJson.at("metadata");
      const auto expectedSourceBytes = source.value(
        "bytes", metadata.value("canonicalSourceBytes", std::uint64_t{0}));
      const auto expectedInitializerBytes = source.value(
        "initializer_bytes", metadata.value("canonicalInitializerBytes", std::uint64_t{0}));
      const auto expectedInitializerName = source.value("initializer_digest", std::string{}).empty()
        ? std::string{} : canonicalName(root + "/initializer");
      if (rootJson.value("schema", std::string{}) !=
            "ndnsf-di-canonical-model-manifest-v1")
        reject("root schema differs from the requested catalog");
      if (rootJson.value("state", std::string{}) != "ACTIVE")
        reject("root state is not ACTIVE");
      if (rootJson.value("publicationIdentityDigest", std::string{}) != identity)
        reject("root publication identity differs from the requested catalog");
      if (rootJson.value("artifactProfileDigest", std::string{}) !=
            recipe.at("artifact_profile_digest").get<std::string>())
        reject("root artifact profile differs from the requested catalog");
      if (rootJson.value("modelIdentityDigest", std::string{}) != model.contentDigest)
        reject("root model identity differs from the requested catalog");
      if (rootJson.value("modelName", std::string{}) != model.modelName)
        reject("root model name differs from the requested catalog");
      if (metadata.value("modelKey", std::string{}) != request.modelKey)
        reject("root model key differs from the requested catalog");
      if (metadata.value("serviceName", std::string{}) != request.serviceName)
        reject("root service name differs from the requested catalog");
      if (metadata.value("canonicalSourceDataName", std::string{}) !=
          canonicalName(root + "/source"))
        reject("root canonical source name differs from the requested catalog");
      if (metadata.value("canonicalSourceDigest", std::string{}) != source.at("digest").get<std::string>())
        reject("root canonical source digest differs from the requested catalog");
      if (metadata.value("canonicalSourceBytes", std::uint64_t{0}) != expectedSourceBytes)
        reject("root canonical source size differs from the requested catalog");
      if (metadata.value("canonicalInitializerDataName", std::string{}) != expectedInitializerName)
        reject("root initializer name differs from the requested catalog");
      if (metadata.value("canonicalInitializerObjectDigest", std::string{}) !=
            source.value("initializer_digest", std::string{}))
        reject("root initializer digest differs from the requested catalog");
      if (metadata.value("canonicalGraphDigest", std::string{}) !=
            source.at("canonical_graph_digest").get<std::string>())
        reject("root graph digest differs from the requested catalog");
      if (metadata.value("packageManifestDigest", std::string{}) !=
            publication.value("package_manifest_digest",
                             source.at("model_manifest_digest").get<std::string>()))
        reject("root package manifest differs from the requested catalog");
      // Legacy roots have no reference-only native catalog metadata. Return
      // their validated receipt for the existing source-backed path; the
      // preparation owner only takes the complete-hit restore branch when
      // current metadata is present. A malformed current metadata object is
      // a repository error, not a cold miss.
      std::optional<ndnsf::di::NativeJson> preparedMetadata;
      std::string preparedMetadataDataName;
      std::string preparedMetadataDigest;
      std::uint64_t preparedMetadataBytes = 0;
      if (metadata.contains("preparedMetadata")) {
        preparedMetadata = metadata.at("preparedMetadata");
        if (!preparedMetadata->is_object())
          reject("prepared metadata is not an object");
        if (preparedMetadata->value("schema", std::string{}) !=
              "ndnsf-di-prepared-metadata-v1")
          return std::nullopt;
      }
      const bool hasPreparedMetadataReference = metadata.contains("preparedMetadataDataName") ||
        metadata.contains("preparedMetadataDigest") || metadata.contains("preparedMetadataBytes");
      if (hasPreparedMetadataReference) {
        if (preparedMetadata.has_value())
          reject("prepared metadata has both inline and external forms");
        preparedMetadataDataName = metadata.value("preparedMetadataDataName", std::string{});
        preparedMetadataDigest = metadata.value("preparedMetadataDigest", std::string{});
        preparedMetadataBytes = metadata.value("preparedMetadataBytes", std::uint64_t{0});
        if (preparedMetadataDataName.empty() || preparedMetadataDigest.empty() || preparedMetadataBytes == 0 ||
            preparedMetadataBytes > ndnsf::di::NATIVE_PREPARED_METADATA_MAX_BYTES)
          reject("prepared metadata reference is incomplete");
        if (checkObject(preparedMetadataDataName, preparedMetadataDigest, preparedMetadataBytes)) {
          std::vector<std::uint8_t> metadataBytes;
          metadataBytes.reserve(static_cast<std::size_t>(preparedMetadataBytes));
          for (std::uint64_t offset = 0; offset < preparedMetadataBytes;) {
            if (std::chrono::steady_clock::now() >= request.deadline)
              throw ndnsf::di::RepositorySourceError(
                ndnsf::di::RepositorySourceError::Kind::Timeout,
                "repository prepared metadata read deadline expired");
            const auto length = std::min<std::uint64_t>(1U << 20, preparedMetadataBytes - offset);
            const auto part = m_repo->getRange(preparedMetadataDataName, {offset, length});
            if (part.size() != length)
              reject("prepared metadata range is incomplete");
            metadataBytes.insert(metadataBytes.end(), part.begin(), part.end());
            offset += length;
          }
          const std::string metadataWire(metadataBytes.begin(), metadataBytes.end());
          if (metadataWire.size() != preparedMetadataBytes ||
              ndnsf::di::nativePlanningDigest(metadataWire) != preparedMetadataDigest)
            reject("prepared metadata digest or size is invalid");
          const auto value = ndnsf::di::nativeParseJson(metadataWire);
          if (!value.is_object() || value.value("schema", std::string{}) !=
                "ndnsf-di-prepared-metadata-v1" ||
              ndnsf::di::nativeCanonicalJson(value) != metadataWire)
            reject("prepared metadata object is invalid");
          preparedMetadata = value;
        }
      }

      (void)checkObject(canonicalName(root + "/source"),
                        source.at("digest").get<std::string>(), expectedSourceBytes);
      if (!expectedInitializerName.empty())
        (void)checkObject(expectedInitializerName, source.at("initializer_digest").get<std::string>(),
                          expectedInitializerBytes);

      const auto layerDigests = rootJson.value("layerManifestDigests",
                                                std::vector<std::string>{});
      if (layerDigests != publication.value("layer_manifest_digests",
                                             std::vector<std::string>{}))
        reject("layer manifest list differs from the root receipt");
      const auto layerReferences = rootJson.value("layerReferences", ndnsf::di::NativeJson::array());
      if (layerReferences.size() != layerDigests.size())
        reject("layer reference count differs from the root receipt");
      std::vector<std::string> layerNames;
      for (std::size_t i = 0; i < layerReferences.size(); ++i) {
        const auto& item = layerReferences.at(i);
        const auto name = item.value("dataName", std::string{});
        if (item.value("digest", std::string{}) != layerDigests[i] || name.empty())
          reject("layer reference differs from the root receipt");
        (void)checkObject(name, layerDigests[i], item.value("bytes", std::uint64_t{0}));
        layerNames.push_back(name);
      }

      ndnsf::di::NativePreparedCanonicalPublication receipt;
      receipt.sourceDataName = canonicalName(root + "/source");
      receipt.initializerDataName = expectedInitializerName;
      receipt.rootDataName = rootName;
      receipt.canonicalManifestJson = manifestJson;
      if (preparedMetadata)
        receipt.preparedMetadataJson = ndnsf::di::nativeCanonicalJson(*preparedMetadata);
      receipt.preparedMetadataDataName = preparedMetadataDataName;
      receipt.preparedMetadataDigest = preparedMetadataDigest;
      receipt.preparedMetadataBytes = preparedMetadataBytes;
      receipt.manifestDigest = ndnsf::di::nativePlanningDigest(manifestJson);
      receipt.artifactProfileDigest = rootJson.at("artifactProfileDigest").get<std::string>();
      receipt.layerDataNames = std::move(layerNames);
      receipt.layerManifestDigests = layerDigests;
      receipt.rollbackOwned = false;

      const auto materialName = metadata.value("materialManifestDataName", std::string{});
      if (!materialName.empty()) {
        const auto materialDigest = metadata.at("materialManifestDigest").get<std::string>();
        const auto materialBytes = metadata.at("materialManifestBytes").get<std::uint64_t>();
        receipt.materialManifestDataName = materialName;
        receipt.materialManifestDigest = materialDigest;
        receipt.materialManifestBytes = materialBytes;
        const bool materialManifestPresent = checkObject(materialName, materialDigest, materialBytes);
        if (materialManifestPresent) {
          const auto materialWire = m_repo->get(materialName);
          auto material = ndnsf::di::parseNativeCanonicalMaterialManifest(materialWire);
          if (material->manifestDigest != metadata.value("materialIdentityDigest", std::string{}) ||
              material->sourceDigest != source.at("digest").get<std::string>() ||
              material->graphDigest != source.at("canonical_graph_digest").get<std::string>())
            reject("material manifest identity differs from the source");
          receipt.materialManifest = std::move(material);
        }
        const auto materialReceiptName = metadata.value("materialReceiptDataName", std::string{});
        const auto materialReceiptDigest = metadata.value("materialReceiptDigest", std::string{});
        const auto materialReceiptBytes = metadata.value("materialReceiptBytes", std::uint64_t{0});
        const bool hasMaterialReceipt = metadata.contains("materialReceiptDataName") ||
          metadata.contains("materialReceiptDigest") || metadata.contains("materialReceiptBytes");
        if (hasMaterialReceipt &&
            (materialReceiptName.empty() || materialReceiptDigest.empty() || materialReceiptBytes == 0))
          reject("material receipt fields are incomplete");
        if (hasMaterialReceipt) {
          (void)checkObject(materialReceiptName, materialReceiptDigest, materialReceiptBytes);
          receipt.materialReceiptDataName = materialReceiptName;
          receipt.materialReceiptDigest = materialReceiptDigest;
          receipt.materialReceiptBytes = materialReceiptBytes;
        }
        const auto objects = metadata.value("materialObjects", ndnsf::di::NativeJson::array());
        if (!objects.is_array())
          reject("material payload list is not an array");
        std::set<std::string> expectedPayloadIds;
        if (receipt.materialManifest) {
          for (const auto& reference : receipt.materialManifest->references) {
            expectedPayloadIds.insert(reference.payloadId);
            expectedPayloadIds.insert(reference.chunkPayloadIds.begin(), reference.chunkPayloadIds.end());
          }
        }
        std::set<std::string> seenPayloadIds;
        for (const auto& object : objects) {
          const auto payloadId = object.value("payloadId", std::string{});
          const auto name = object.value("dataName", std::string{});
          const auto digest = object.value("digest", std::string{});
          const auto bytes = object.value("bytes", std::uint64_t{0});
          if (payloadId.empty() || !seenPayloadIds.insert(payloadId).second ||
              (receipt.materialManifest && !expectedPayloadIds.count(payloadId)))
            reject("material payload reference is invalid or duplicated");
          (void)checkObject(name, digest, bytes);
          receipt.materialPayloadIds.push_back(payloadId);
          receipt.materialDataNames.push_back(name);
          receipt.materialDigests.push_back(digest);
        }
        if (receipt.materialManifest) {
          if (seenPayloadIds != expectedPayloadIds)
            reject("material payload references are incomplete");
        }
      }
      receipt.missingDataNames = std::move(missingDataNames);
      receipt.validate();
      return receipt;
    }
    catch (const ndnsf::di::RepositorySourceError&) {
      throw;
    }
    catch (const std::exception& error) {
      throw ndnsf::di::RepositorySourceError(
        ndnsf::di::RepositorySourceError::Kind::Unavailable,
        std::string("repository prepared receipt is invalid: ") + error.what());
    }
    catch (...) {
      reject();
    }
    return std::nullopt;
  }

  ndnsf::di::NativeCanonicalSource load(
    const ndnsf::di::RepositorySourceRequest& request,
    const Fallback& fallback) const override
  {
    const auto& sourceFallback = m_fallback ? m_fallback : fallback;
    if (std::chrono::steady_clock::now() >= request.deadline)
      throw ndnsf::di::RepositorySourceError(
        ndnsf::di::RepositorySourceError::Kind::Timeout,
        "repository source deadline expired");
    const auto root = ndnsf::di::nativeParseJson(request.catalogConfigurationJson);
    const auto& source = root.at("source");
    const auto objectName = source.at("data_name").get<std::string>();
    const auto expectedDigest = source.at("digest").get<std::string>();
    if (objectName.empty() || expectedDigest.empty())
      throw ndnsf::di::RepositorySourceError(
        ndnsf::di::RepositorySourceError::Kind::Unavailable,
        "repository source identity is incomplete");
    const auto initializerName = source.value(
      "initializer_data_name", objectName + "/initializer");
    const auto initializerDigest = source.value("initializer_digest", std::string{});
    const auto sourceSize = source.value("bytes", std::uint64_t{0});
    const auto initializerSize = source.value("initializer_bytes", std::uint64_t{0});
    const auto requireDeadline = [&] {
      if (std::chrono::steady_clock::now() >= request.deadline)
        throw ndnsf::di::RepositorySourceError(
          ndnsf::di::RepositorySourceError::Kind::Timeout,
          "repository source deadline expired");
    };
    const ndnsf::di::NativeAssemblyControl sourceControl{
      request.deadline, requireDeadline, request.maxSourceBytes, request.maxSourceBytes};
    const auto validateInitializer = [&] (const ndnsf::di::NativeCanonicalSource& value) {
      try {
        const auto bytes = ndnsf::di::nativeCanonicalInitializerByteSize(value);
        if (initializerDigest.empty() || bytes == 0 || bytes > request.maxSourceBytes ||
            (initializerSize != 0 && bytes != initializerSize) ||
            ndnsf::di::nativeCanonicalInitializerDigest(value, sourceControl) != initializerDigest)
          throw ndnsf::di::RepositorySourceError(
            ndnsf::di::RepositorySourceError::Kind::Unavailable,
            "fallback initializer does not match pinned digest or size");
        return bytes;
      }
      catch (...) {
        requireDeadline();
        throw;
      }
    };
    ++m_lookups;

    const auto readObject = [&] (const std::string& name,
                                 const std::string& digest,
                                 std::uint64_t expectedSize) {
      const auto manifest = m_repo->getManifest(name);
      if ((!digest.empty() && "sha256:" + manifest.sha256 != digest) ||
          (expectedSize != 0 && manifest.size != expectedSize) ||
          manifest.size > request.maxSourceBytes)
        throw ndnsf::di::RepositorySourceError(
          ndnsf::di::RepositorySourceError::Kind::Unavailable,
          "repository manifest does not match pinned source");
      std::vector<std::uint8_t> bytes;
      bytes.reserve(static_cast<std::size_t>(manifest.size));
      constexpr std::uint64_t kReadWindow = 1U << 20;
      for (std::uint64_t offset = 0; offset < manifest.size;) {
        if (std::chrono::steady_clock::now() >= request.deadline)
          throw ndnsf::di::RepositorySourceError(
            ndnsf::di::RepositorySourceError::Kind::Timeout,
            "repository source range read deadline expired");
        const auto length = std::min(kReadWindow, manifest.size - offset);
        auto part = m_repo->getRange(name, {offset, length});
        if (part.size() != length)
          throw ndnsf::di::RepositorySourceError(
            ndnsf::di::RepositorySourceError::Kind::Unavailable,
            "repository range read returned an unexpected size");
        bytes.insert(bytes.end(), part.begin(), part.end());
        offset += length;
      }
      if (bytes.size() != manifest.size ||
          ndnsf::di::nativePlanningDigest(bytes.data(), bytes.size()) != digest)
        throw ndnsf::di::RepositorySourceError(
          ndnsf::di::RepositorySourceError::Kind::Unavailable,
          "repository payload digest or size differs from manifest");
      return bytes;
    };

    const auto makeManifest = [&] (const std::string& name,
                                   const std::vector<std::uint8_t>& bytes,
                                   const std::string& objectType) {
      RepoObjectManifest manifest;
      manifest.objectName = name;
      manifest.objectType = objectType;
      manifest.sha256 = sha256Hex(bytes);
      manifest.size = bytes.size();
      manifest.segmentCount = 1;
      manifest.generation = 0;
      return manifest;
    };
    const auto ingestRanges = [&] (const RepoObjectManifest& manifest, const auto& read) {
      constexpr std::uint64_t kWriteWindow = 1U << 20;
      try {
        for (std::uint64_t offset = 0; offset < manifest.size;) {
          requireDeadline();
          const auto length = std::min(kWriteWindow, manifest.size - offset);
          const auto part = read(offset, length);
          if (part.size() != length)
            throw std::runtime_error("repository source ingest range is incomplete");
          m_repo->putRange(manifest, {offset, length}, part);
          offset += length;
        }
        requireDeadline();
        m_repo->commitRanges(manifest);
      }
      catch (...) {
        try { m_repo->abortRanges(manifest.objectName); }
        catch (...) {}
        requireDeadline();
        throw;
      }
    };
    const auto ingestObject = [&] (const std::string& name,
                                   const std::vector<std::uint8_t>& bytes,
                                   const std::string& objectType) {
      ingestRanges(makeManifest(name, bytes, objectType), [&] (auto offset, auto length) {
        return std::vector<std::uint8_t>(bytes.begin() + offset, bytes.begin() + offset + length);
      });
    };

    ndnsf::di::NativeCanonicalSource sourceValue;
    bool sourceLoadedFromFallback = false;
    if (m_repo->has(objectName)) {
      sourceValue.modelBytes = readObject(objectName, expectedDigest, sourceSize);
    }
    else {
      if (!sourceFallback)
        throw ndnsf::di::RepositorySourceError(
          ndnsf::di::RepositorySourceError::Kind::Unavailable,
          "repository source is absent and no fallback is configured");
      ++m_missIngests;
      sourceLoadedFromFallback = true;
      sourceValue = sourceFallback(request);
      if (sourceValue.modelBytes.empty() ||
          sourceValue.modelBytes.size() > request.maxSourceBytes ||
          (sourceSize != 0 && sourceValue.modelBytes.size() != sourceSize) ||
          ndnsf::di::nativePlanningDigest(sourceValue.modelBytes.data(),
                                           sourceValue.modelBytes.size()) != expectedDigest)
        throw ndnsf::di::RepositorySourceError(
          ndnsf::di::RepositorySourceError::Kind::Unavailable,
          "fallback source does not match pinned digest or size");
      if (!initializerDigest.empty() || sourceValue.initializerBytes ||
          sourceValue.initializerRangeSource)
        (void)validateInitializer(sourceValue);
      // Validate all fallback material before either object is persisted. If a
      // later range write fails, RepoCore aborts only the staging reservation;
      // a successfully committed canonical object is safe durable material
      // for the next idempotent prepare and is never advertised as READY here.
      ingestObject(objectName, sourceValue.modelBytes, "canonical-model-source");
      sourceValue.modelBytes = readObject(objectName, expectedDigest,
                                          sourceValue.modelBytes.size());
    }

    if (!initializerDigest.empty()) {
      if (!m_repo->has(initializerName)) {
        std::optional<ndnsf::di::NativeCanonicalSource> fallbackInitializer;
        const auto* initializer = &sourceValue;
        // Keep the first validated owner instead of copying its model or weights.
        if (!sourceLoadedFromFallback) {
          if (!sourceFallback)
            throw ndnsf::di::RepositorySourceError(
              ndnsf::di::RepositorySourceError::Kind::Unavailable,
              "repository initializer is absent and no fallback is configured");
          fallbackInitializer.emplace(sourceFallback(request));
          initializer = &*fallbackInitializer;
        }
        RepoObjectManifest manifest;
        manifest.objectName = initializerName;
        manifest.objectType = "canonical-initializer";
        manifest.sha256 = initializerDigest.substr(7);
        manifest.size = validateInitializer(*initializer);
        manifest.segmentCount = 1;
        ingestRanges(manifest, [&] (auto offset, auto length) {
          return ndnsf::di::readNativeCanonicalInitializerRange(
            *initializer, offset, length, sourceControl);
        });
      }
      const auto manifest = m_repo->getManifest(initializerName);
      if (manifest.sha256 != initializerDigest.substr(7) || manifest.size == 0 ||
          manifest.size > request.maxSourceBytes ||
          (initializerSize != 0 && manifest.size != initializerSize))
        throw ndnsf::di::RepositorySourceError(
          ndnsf::di::RepositorySourceError::Kind::Unavailable,
          "repository initializer manifest differs from pinned source");
      sourceValue.initializerBytes.reset();
      sourceValue.initializerRangeSource = std::make_shared<RangeSource>(
        m_repo, manifest);
      (void)validateInitializer(sourceValue);
    }
    return sourceValue;
  }

  ndnsf::di::NativePreparedCanonicalPublication publish(
    const std::string& modelKey,
    const std::string& serviceName,
    const ndnsf::di::NativeInspectedModel& model,
    const ndnsf::di::NativeCanonicalSource& source,
    const ndnsf::di::NativeCanonicalPublicationOptions& options,
    const ndnsf::di::NativeRequestControl& control) const override
  {
    control.requireActive();
    auto repoPublicationLock = m_repo->acquirePublicationLock();
    std::lock_guard<std::mutex> publicationLock(m_publicationMutex);
    if (modelKey.empty() || serviceName.empty() || source.modelBytes.empty())
      throw ndnsf::di::RepositorySourceError(
        ndnsf::di::RepositorySourceError::Kind::Unavailable,
        "repository artifact publication identity is incomplete");
    const ndnsf::di::NativeAssemblyControl sourceControl{
      control.deadline, [&control] { control.requireActive(); },
      std::max(model.canonicalSourceBytes, model.canonicalInitializerBytes),
      options.maxPublicationBytes != 0 ? options.maxPublicationBytes
                                       : std::numeric_limits<std::uint64_t>::max()};
    const auto initializerSize = ndnsf::di::nativeCanonicalInitializerByteSize(source);
    const bool hasInitializer = initializerSize != 0;
    if (source.modelBytes.size() != model.canonicalSourceBytes ||
        ndnsf::di::nativePlanningDigest(source.modelBytes.data(), source.modelBytes.size()) !=
          model.canonicalSourceDigest ||
        initializerSize != model.canonicalInitializerBytes ||
        (hasInitializer && ndnsf::di::nativeCanonicalInitializerDigest(source, sourceControl) !=
          model.canonicalInitializerObjectDigest))
      throw ndnsf::di::RepositorySourceError(
        ndnsf::di::RepositorySourceError::Kind::Unavailable,
        "repository artifact source differs from inspected identity");
    if (source.materialManifest) {
      ndnsf::di::validateNativeCanonicalMaterialManifest(
        source, *source.materialManifest, ndnsf::di::NativeAssemblyControl{
          control.deadline, [&control] { control.requireActive(); },
          std::max(model.canonicalSourceBytes, model.canonicalInitializerBytes),
          options.maxPublicationBytes != 0 ? options.maxPublicationBytes
                                           : std::numeric_limits<std::uint64_t>::max()});
      if (source.materialManifest->sourceDigest != model.canonicalSourceDigest ||
          source.materialManifest->graphDigest != model.canonicalGraphDigest ||
          (!model.canonicalInitializerDigest.empty() &&
           source.materialManifest->initializerDigest != model.canonicalInitializerDigest))
        throw ndnsf::di::RepositorySourceError(
          ndnsf::di::RepositorySourceError::Kind::Unavailable,
          "repository material manifest differs from inspected identity");
    }
    if (options.layerManifestDigests.size() != source.layerPayloads.size())
      throw ndnsf::di::RepositorySourceError(
        ndnsf::di::RepositorySourceError::Kind::Unavailable,
        "repository layer manifest and payload counts differ");

    std::set<std::uint64_t> stages;
    std::uint64_t previousEnd = 0;
    for (std::size_t i = 0; i < source.layerPayloads.size(); ++i) {
      const auto& layer = source.layerPayloads[i];
      if (layer.bytes.empty() || layer.layerBegin >= layer.layerEnd ||
          !stages.insert(layer.stageIndex).second ||
          (i != 0 && layer.layerBegin != previousEnd) ||
          layer.digest != options.layerManifestDigests[i] ||
          ndnsf::di::nativePlanningDigest(layer.bytes.data(), layer.bytes.size()) != layer.digest)
        throw ndnsf::di::RepositorySourceError(
          ndnsf::di::RepositorySourceError::Kind::Unavailable,
          "repository layer payload identity is invalid");
      previousEnd = layer.layerEnd;
    }

    const auto publicationIdentity = options.publicationIdentityDigest.empty()
      ? model.canonicalSourceDigest : options.publicationIdentityDigest;
    if (publicationIdentity.size() != 71 || publicationIdentity.compare(0, 7, "sha256:") != 0)
      throw ndnsf::di::RepositorySourceError(
        ndnsf::di::RepositorySourceError::Kind::Unavailable,
        "repository publication identity digest is invalid");
    const auto suffix = publicationIdentity.substr(7);
    const auto root = canonicalName(options.artifactRoot + "/prepared/" + suffix);
    rejectLegacyPreparedKeys(root, control.deadline);
    control.requireActive();
    const auto sourceName = canonicalName(root + "/source");
    const auto initializerName = canonicalName(root + "/initializer");
    const auto rootName = canonicalName(root + "/manifest");
    const auto preparedMetadataName = canonicalName(root + "/prepared-metadata");
    ndnsf::di::NativeJson preparedMetadata = ndnsf::di::NativeJson::object();
    const auto preparedMetadataDigest = source.preparedMetadataJson.empty()
      ? std::string{} : ndnsf::di::nativePlanningDigest(source.preparedMetadataJson);
    const auto preparedMetadataBytes = static_cast<std::uint64_t>(source.preparedMetadataJson.size());
    if (preparedMetadataBytes > ndnsf::di::NATIVE_PREPARED_METADATA_MAX_BYTES)
      throw ndnsf::di::RepositorySourceError(
        ndnsf::di::RepositorySourceError::Kind::Unavailable,
        "repository prepared metadata exceeds publication bound");
    if (!source.preparedMetadataJson.empty()) {
      preparedMetadata = ndnsf::di::nativeParseJson(source.preparedMetadataJson);
      if (!preparedMetadata.is_object() ||
          preparedMetadata.value("schema", std::string{}) !=
            "ndnsf-di-prepared-metadata-v1")
        throw ndnsf::di::RepositorySourceError(
          ndnsf::di::RepositorySourceError::Kind::Unavailable,
          "repository prepared metadata schema is unsupported");
    }
    const auto materialManifestName = canonicalName(root + "/material-manifest");
    std::vector<std::string> materialPayloadIds;
    std::vector<std::string> materialNames;
    std::vector<std::string> materialDigests;
    if (source.materialManifest) {
      materialPayloadIds.reserve(source.materialManifest->payloads.size());
      materialNames.reserve(source.materialManifest->payloads.size());
      materialDigests.reserve(source.materialManifest->payloads.size());
      for (const auto& payload : source.materialManifest->payloads) {
        materialPayloadIds.push_back(payload.payloadId);
        materialNames.push_back(canonicalName(root + "/materials/" + payload.payloadId));
        materialDigests.push_back(payload.digest);
      }
    }
    const auto checkPublicationBudget = [&] (std::uint64_t rootBytes) {
      if (options.maxPublicationBytes == 0)
        return;
      std::uint64_t total = rootBytes;
      const auto add = [&] (std::uint64_t bytes) {
        if (bytes > options.maxPublicationBytes - std::min(total, options.maxPublicationBytes))
          throw ndnsf::di::RepositorySourceError(
            ndnsf::di::RepositorySourceError::Kind::Unavailable,
            "repository publication exceeds the configured material budget");
        total += bytes;
      };
      add(source.modelBytes.size());
      if (hasInitializer) add(initializerSize);
      for (const auto& layer : source.layerPayloads) add(layer.bytes.size());
      if (source.materialManifest) {
        for (const auto& payload : source.materialManifest->payloads) add(payload.byteSize());
        add(source.materialManifest->canonicalJson().size());
      }
      if (!source.preparedMetadataJson.empty())
        add(source.preparedMetadataJson.size());
    };
    ++m_publicationCalls;

    const auto makeReceipt = [&] (const std::string& manifestJson) {
      ndnsf::di::NativePreparedCanonicalPublication receipt;
      receipt.sourceDataName = sourceName;
      receipt.initializerDataName = hasInitializer ? initializerName : std::string{};
      receipt.rootDataName = rootName;
      receipt.materialManifestDataName = source.materialManifest ? materialManifestName : std::string{};
      receipt.materialManifestDigest = source.materialManifest
        ? ndnsf::di::nativePlanningDigest(source.materialManifest->canonicalJson()) : std::string{};
      receipt.materialManifestBytes = source.materialManifest
        ? source.materialManifest->canonicalJson().size() : 0;
      receipt.materialPayloadIds = materialPayloadIds;
      receipt.materialDataNames = materialNames;
      receipt.materialDigests = materialDigests;
      receipt.canonicalManifestJson = manifestJson;
      receipt.preparedMetadataJson = source.preparedMetadataJson;
      receipt.preparedMetadataDataName = source.preparedMetadataJson.empty()
        ? std::string{} : preparedMetadataName;
      receipt.preparedMetadataDigest = preparedMetadataDigest;
      receipt.preparedMetadataBytes = preparedMetadataBytes;
      receipt.manifestDigest = ndnsf::di::nativePlanningDigest(manifestJson);
      receipt.artifactProfileDigest = options.artifactProfileDigest;
      receipt.layerManifestDigests = options.layerManifestDigests;
      for (const auto& layer : source.layerPayloads) {
        const auto layerName = canonicalName(root + "/layers/" +
          std::to_string(layer.stageIndex) + "-" + std::to_string(layer.layerBegin) + "-" +
          std::to_string(layer.layerEnd));
        receipt.layerDataNames.push_back(layerName);
      }
      receipt.rollbackOwned = false;
      receipt.rollbackDataNames = {sourceName};
      if (hasInitializer)
        receipt.rollbackDataNames.push_back(initializerName);
      receipt.rollbackDataNames.insert(receipt.rollbackDataNames.end(),
                                       receipt.layerDataNames.begin(), receipt.layerDataNames.end());
      receipt.rollbackDataNames.insert(receipt.rollbackDataNames.end(),
                                       receipt.materialDataNames.begin(), receipt.materialDataNames.end());
      if (!receipt.materialManifestDataName.empty())
        receipt.rollbackDataNames.push_back(receipt.materialManifestDataName);
      if (!receipt.preparedMetadataDataName.empty())
        receipt.rollbackDataNames.push_back(receipt.preparedMetadataDataName);
      receipt.rollbackDataNames.push_back(rootName);
      receipt.validate();
      return receipt;
    };

    if (m_repo->has(rootName)) {
      const auto rootBytes = m_repo->get(rootName);
      const auto manifestJson = std::string(rootBytes.begin(), rootBytes.end());
      checkPublicationBudget(manifestJson.size());
      const auto rejectConflict = [] {
        throw ndnsf::di::RepositorySourceError(
          ndnsf::di::RepositorySourceError::Kind::Unavailable,
          "repository prepared artifact identity conflicts with the requested model");
      };
      bool complete = true;
      try {
        const auto rootJson = ndnsf::di::nativeParseJson(manifestJson);
        const auto metadata = rootJson.at("metadata");
        const auto layerDigests = rootJson.value(
          "layerManifestDigests", std::vector<std::string>{});
        if (rootJson.value("schema", std::string{}) !=
              "ndnsf-di-canonical-model-manifest-v1" ||
            rootJson.value("state", std::string{}) != "ACTIVE" ||
            rootJson.value("artifactProfileDigest", std::string{}) !=
              options.artifactProfileDigest ||
            rootJson.value("publicationIdentityDigest", std::string{}) !=
              publicationIdentity ||
            rootJson.value("modelIdentityDigest", std::string{}) !=
              model.descriptor.contentDigest ||
            rootJson.value("modelName", std::string{}) != model.descriptor.modelName ||
            metadata.value("modelKey", std::string{}) != modelKey ||
            metadata.value("serviceName", std::string{}) != serviceName ||
            metadata.value("canonicalSourceDataName", std::string{}) != sourceName ||
            metadata.value("canonicalSourceDigest", std::string{}) !=
              model.canonicalSourceDigest ||
            metadata.value("canonicalSourceBytes", std::uint64_t{0}) !=
              model.canonicalSourceBytes ||
            metadata.value("canonicalInitializerDataName", std::string{}) !=
              (hasInitializer ? initializerName : std::string{}) ||
            metadata.value("canonicalInitializerObjectDigest", std::string{}) !=
              model.canonicalInitializerObjectDigest ||
            metadata.value("canonicalInitializerBytes", std::uint64_t{0}) !=
              model.canonicalInitializerBytes ||
            metadata.value("canonicalGraphDigest", std::string{}) !=
              model.canonicalGraphDigest ||
            metadata.value("materialManifestDataName", std::string{}) !=
              (source.materialManifest ? materialManifestName : std::string{}) ||
            metadata.value("materialManifestDigest", std::string{}) !=
              (source.materialManifest
                 ? ndnsf::di::nativePlanningDigest(source.materialManifest->canonicalJson())
                 : std::string{}) ||
            metadata.value("materialManifestBytes", std::uint64_t{0}) !=
              (source.materialManifest ? source.materialManifest->canonicalJson().size() : 0) ||
            metadata.value("materialObjects", ndnsf::di::NativeJson::array()).size() !=
              materialPayloadIds.size() ||
            metadata.value("packageManifestDigest", std::string{}) !=
              options.packageManifestDigest ||
            metadata.value("preparedMetadataDataName", std::string{}) !=
              (source.preparedMetadataJson.empty() ? std::string{} : preparedMetadataName) ||
            metadata.value("preparedMetadataDigest", std::string{}) != preparedMetadataDigest ||
            metadata.value("preparedMetadataBytes", std::uint64_t{0}) != preparedMetadataBytes ||
            layerDigests != options.layerManifestDigests ||
            rootJson.value("layerReferences", ndnsf::di::NativeJson::array()).size() !=
              source.layerPayloads.size())
          rejectConflict();

        const auto checkObject = [&] (const std::string& name,
                                      const std::string& expectedDigest,
                                      std::uint64_t expectedBytes) {
          if (!m_repo->has(name))
            return false;
          const auto manifest = m_repo->getManifest(name);
          if (expectedDigest.size() < 7 || expectedDigest.compare(0, 7, "sha256:") != 0 ||
              manifest.objectName != name || manifest.size != expectedBytes ||
              manifest.sha256 != expectedDigest.substr(7))
            rejectConflict();

          ndnsf::di::NativeCanonicalSource stored;
          stored.initializerRangeSource = std::make_shared<RangeSource>(m_repo, manifest);
          auto readControl = sourceControl;
          readControl.maxSourceBytes = std::max(readControl.maxSourceBytes, manifest.size);
          if (ndnsf::di::nativeCanonicalInitializerDigest(stored, readControl) != expectedDigest)
            rejectConflict();
          return true;
        };
        complete = checkObject(sourceName, model.canonicalSourceDigest,
                               model.canonicalSourceBytes) && complete;
        if (!source.preparedMetadataJson.empty())
          complete = checkObject(preparedMetadataName, preparedMetadataDigest,
                                 preparedMetadataBytes) && complete;
        if (hasInitializer)
          complete = checkObject(initializerName, model.canonicalInitializerObjectDigest,
                                 model.canonicalInitializerBytes) && complete;
        if (!source.layerPayloads.empty()) {
          const auto& layerReferences = rootJson.at("layerReferences");
          for (std::size_t i = 0; i < source.layerPayloads.size(); ++i) {
            const auto& layer = source.layerPayloads[i];
            const auto& reference = layerReferences.at(i);
            const auto layerName = canonicalName(root + "/layers/" +
              std::to_string(layer.stageIndex) + "-" + std::to_string(layer.layerBegin) + "-" +
              std::to_string(layer.layerEnd));
            if (reference.value("stageIndex", std::uint64_t{~0U}) != layer.stageIndex ||
                reference.value("layerBegin", std::uint64_t{~0U}) != layer.layerBegin ||
                reference.value("layerEnd", std::uint64_t{~0U}) != layer.layerEnd ||
                reference.value("dataName", std::string{}) != layerName ||
                reference.value("digest", std::string{}) != layer.digest ||
                reference.value("bytes", std::uint64_t{0}) != layer.bytes.size())
              rejectConflict();
            complete = checkObject(layerName, layer.digest, layer.bytes.size()) && complete;
          }
        }
        if (source.materialManifest) {
          complete = checkObject(materialManifestName,
            ndnsf::di::nativePlanningDigest(source.materialManifest->canonicalJson()),
            source.materialManifest->canonicalJson().size()) && complete;
          const auto& materialObjects = metadata.at("materialObjects");
          if (!materialObjects.is_array() || materialObjects.size() != materialPayloadIds.size())
            rejectConflict();
          for (std::size_t i = 0; i < materialPayloadIds.size(); ++i) {
            const auto& object = materialObjects.at(i);
            if (object.value("payloadId", std::string{}) != materialPayloadIds[i] ||
                object.value("dataName", std::string{}) != materialNames[i] ||
                object.value("digest", std::string{}) != materialDigests[i] ||
                object.value("bytes", std::uint64_t{0}) != source.materialManifest->payloads[i].byteSize())
              rejectConflict();
            complete = checkObject(materialNames[i], materialDigests[i],
                                   source.materialManifest->payloads[i].byteSize()) && complete;
          }
        }
        if (complete) {
          complete = checkObject(rootName, ndnsf::di::nativePlanningDigest(manifestJson),
                                 manifestJson.size());
          if (!complete)
            rejectConflict();
        }
      }
      catch (const ndnsf::di::RepositorySourceError&) {
        throw;
      }
      catch (...) {
        rejectConflict();
      }
      if (complete) {
        const auto receipt = makeReceipt(manifestJson);
        ++m_publicationHits;
        return receipt;
      }
    }

    std::vector<RepoObjectManifest> ownedManifests;
    std::random_device random;
    const auto operationPrefix = std::string("ndnsf-di-") + suffix + "-" +
      std::to_string(random()) + "-" + std::to_string(random()) + "-" +
      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    std::uint64_t publicationBytes = 0;
    const auto putObject = [&] (const std::string& objectName,
                                std::uint64_t size, const std::string& digest,
                                const std::string& objectType, const auto& read) {
      if (options.maxPublicationBytes != 0 &&
          (size > options.maxPublicationBytes -
             std::min<std::uint64_t>(publicationBytes, options.maxPublicationBytes)))
        throw ndnsf::di::RepositorySourceError(
          ndnsf::di::RepositorySourceError::Kind::Unavailable,
          "repository publication exceeds the configured material budget");
      publicationBytes += size;
      ndnsf_distributed_repo::RepoObjectManifest manifest;
      manifest.objectName = objectName;
      manifest.objectType = objectType;
      manifest.sha256 = digest.substr(7);
      manifest.size = size;
      manifest.segmentCount = 1;
      manifest.generation = 0;
      manifest.operationId = operationPrefix + "-" + std::to_string(ownedManifests.size());
      if (m_repo->has(objectName)) {
        const auto current = m_repo->getManifest(objectName);
        if (current.objectName != manifest.objectName || current.objectType != manifest.objectType ||
            current.sha256 != manifest.sha256 || current.size != manifest.size ||
            current.segmentCount != manifest.segmentCount)
          throw ndnsf::di::RepositorySourceError(
            ndnsf::di::RepositorySourceError::Kind::Unavailable,
            "repository publication object conflicts with an existing object");
        ndnsf::di::NativeCanonicalSource existing;
        existing.initializerRangeSource = std::make_shared<RangeSource>(m_repo, current);
        auto readControl = sourceControl;
        readControl.maxSourceBytes = std::max(readControl.maxSourceBytes, current.size);
        if (ndnsf::di::nativeCanonicalInitializerDigest(existing, readControl) != digest)
          throw ndnsf::di::RepositorySourceError(
            ndnsf::di::RepositorySourceError::Kind::Unavailable,
            "repository existing object content differs from its manifest");
        return;
      }
      constexpr std::uint64_t window = 1U << 20;
      try {
        bool firstRange = true;
        for (std::uint64_t offset = 0; offset < manifest.size;) {
          control.requireActive();
          const auto length = std::min(window, manifest.size - offset);
          const auto part = read(offset, length);
          if (part.size() != length)
            throw std::runtime_error("repository publication range is incomplete");
          if (firstRange) {
            m_repo->putRangeIfAbsent(manifest, {offset, length}, part);
            firstRange = false;
          }
          else {
            m_repo->putRange(manifest, {offset, length}, part);
          }
          offset += length;
        }
        control.requireActive();
        const auto committed = m_repo->commitRangesIfOwned(manifest);
        ownedManifests.push_back(committed);
        if (committed.objectName != manifest.objectName ||
            committed.sha256 != manifest.sha256 || committed.size != manifest.size ||
            committed.segmentCount != manifest.segmentCount ||
            committed.operationId != manifest.operationId)
          throw ndnsf::di::RepositorySourceError(
            ndnsf::di::RepositorySourceError::Kind::Unavailable,
            "repository commit returned an unexpected manifest");
      }
      catch (...) {
        try { m_repo->abortRangesIfOwned(manifest); } catch (...) {}
        throw;
      }
    };

    const auto putRanges = [&] (const std::string& name,
                                const std::vector<std::uint8_t>& bytes,
                                const std::string& type) {
      putObject(name, bytes.size(), ndnsf::di::nativePlanningDigest(bytes.data(), bytes.size()),
        type, [&] (auto offset, auto length) {
          return std::vector<std::uint8_t>(bytes.begin() + offset, bytes.begin() + offset + length);
        });
    };

    try {
      putRanges(sourceName, source.modelBytes, "ndnsf-di-canonical-source");
      if (hasInitializer)
        putObject(initializerName, initializerSize, model.canonicalInitializerObjectDigest,
          "ndnsf-di-canonical-initializer", [&] (auto offset, auto length) {
            return ndnsf::di::readNativeCanonicalInitializerRange(source, offset, length, sourceControl);
          });
      std::vector<std::string> layerNames;
      layerNames.reserve(source.layerPayloads.size());
      for (const auto& layer : source.layerPayloads) {
        const auto layerName = canonicalName(root + "/layers/" +
          std::to_string(layer.stageIndex) + "-" + std::to_string(layer.layerBegin) + "-" +
          std::to_string(layer.layerEnd));
        putRanges(layerName, layer.bytes, "ndnsf-di-canonical-layer");
        layerNames.push_back(layerName);
      }
      if (source.materialManifest) {
        for (std::size_t i = 0; i < source.materialManifest->payloads.size(); ++i)
          putRanges(materialNames[i], source.materialManifest->payloads[i].copyBytes(),
                    "ndnsf-di-canonical-material");
        const auto materialManifestJson = source.materialManifest->canonicalJson();
        const std::vector<std::uint8_t> materialManifestBytes(
          materialManifestJson.begin(), materialManifestJson.end());
        putRanges(materialManifestName, materialManifestBytes,
                  "ndnsf-di-canonical-material-manifest");
      }
      if (!source.preparedMetadataJson.empty()) {
        const std::vector<std::uint8_t> preparedMetadataBytesWire(
          source.preparedMetadataJson.begin(), source.preparedMetadataJson.end());
        putRanges(preparedMetadataName, preparedMetadataBytesWire,
                  "ndnsf-di-prepared-metadata-v1");
      }
      ndnsf::di::NativeJson metadata{
        {"modelKey", modelKey}, {"serviceName", serviceName},
        {"canonicalSourceDataName", sourceName},
        {"canonicalSourceDigest", model.canonicalSourceDigest},
        {"canonicalSourceBytes", model.canonicalSourceBytes},
        {"canonicalInitializerDataName", hasInitializer ? initializerName : ""},
        {"canonicalInitializerObjectDigest", model.canonicalInitializerObjectDigest},
        {"canonicalInitializerBytes", model.canonicalInitializerBytes},
        {"canonicalGraphDigest", model.canonicalGraphDigest},
        {"packageManifestDigest", options.packageManifestDigest}};
      if (!source.preparedMetadataJson.empty()) {
        metadata["preparedMetadataDataName"] = preparedMetadataName;
        metadata["preparedMetadataDigest"] = preparedMetadataDigest;
        metadata["preparedMetadataBytes"] = preparedMetadataBytes;
      }
      if (source.materialManifest) {
        metadata["materialManifestDataName"] = materialManifestName;
        metadata["materialManifestDigest"] =
          ndnsf::di::nativePlanningDigest(source.materialManifest->canonicalJson());
        metadata["materialManifestBytes"] = source.materialManifest->canonicalJson().size();
        metadata["materialIdentityDigest"] = source.materialManifest->manifestDigest;
        auto materialObjects = ndnsf::di::NativeJson::array();
        for (std::size_t i = 0; i < materialPayloadIds.size(); ++i)
          materialObjects.push_back({{"payloadId", materialPayloadIds[i]},
                                     {"dataName", materialNames[i]},
                                     {"digest", materialDigests[i]},
                                     {"bytes", source.materialManifest->payloads[i].byteSize()}});
        metadata["materialObjects"] = std::move(materialObjects);
      }
      ndnsf::di::NativeJson rootJson{
        {"schema", "ndnsf-di-canonical-model-manifest-v1"}, {"state", "ACTIVE"},
        {"artifactProfileDigest", options.artifactProfileDigest},
        {"publicationIdentityDigest", publicationIdentity},
        {"modelIdentityDigest", model.descriptor.contentDigest},
        {"modelName", model.descriptor.modelName}, {"metadata", std::move(metadata)}};
      if (!options.layerManifestDigests.empty()) {
        rootJson["layerManifestDigests"] = options.layerManifestDigests;
        auto references = ndnsf::di::NativeJson::array();
        for (std::size_t i = 0; i < source.layerPayloads.size(); ++i) {
          const auto& layer = source.layerPayloads[i];
          references.push_back({
            {"stageIndex", layer.stageIndex}, {"layerBegin", layer.layerBegin},
            {"layerEnd", layer.layerEnd}, {"dataName", layerNames[i]},
            {"digest", layer.digest}, {"bytes", layer.bytes.size()}});
        }
        rootJson["layerReferences"] = std::move(references);
      }
      const auto manifestJson = ndnsf::di::nativeCanonicalJson(rootJson);
      const std::vector<std::uint8_t> rootBytes(manifestJson.begin(), manifestJson.end());
      putRanges(rootName, rootBytes, "ndnsf-di-canonical-manifest");
      return makeReceipt(manifestJson);
    }
    catch (...) {
      for (const auto& manifest : ownedManifests) {
        try { m_repo->removeIfCurrent(manifest); } catch (...) {}
      }
      throw;
    }
  }

  void rollback(const ndnsf::di::NativePreparedCanonicalPublication& publication) const noexcept override
  {
    if (!publication.rollbackOwned)
      return;
    for (const auto& name : publication.rollbackDataNames) {
      try { m_repo->remove(name); } catch (...) {}
    }
    for (const auto& name : {publication.sourceDataName, publication.initializerDataName,
                             publication.rootDataName}) {
      if (!name.empty()) {
        try { m_repo->remove(name); } catch (...) {}
      }
    }
  }

  ndnsf::di::NativeCanonicalSource load(
    const ndnsf::di::RepositorySourceRequest& request) const
  { return load(request, m_fallback); }

  /** Read the authenticated material index and only the node/shared payloads
   * selected after ACK.  This is the Repo-side consumer seam; it never falls
   * back to the complete canonical source or external initializer. */
  MaterialSelectionResult loadMaterialSelection(
    const std::string& rootDataName,
    const std::string& expectedRootDigest,
    const std::vector<std::uint64_t>& nodeIndices,
    std::uint64_t maxBytes,
    std::chrono::steady_clock::time_point deadline,
    const std::function<void()>& ownerFence = {}) const
  {
    if (rootDataName.empty() || expectedRootDigest.empty() || nodeIndices.empty() || maxBytes == 0)
      throw ndnsf::di::RepositorySourceError(
        ndnsf::di::RepositorySourceError::Kind::Unavailable,
        "material selection request is incomplete");
    const auto requireDeadline = [&] {
      if (ownerFence)
        ownerFence();
      if (std::chrono::steady_clock::now() >= deadline)
        throw ndnsf::di::RepositorySourceError(
          ndnsf::di::RepositorySourceError::Kind::Timeout,
          "material selection deadline expired");
    };
    std::uint64_t bytesRead = 0;
    const auto readObject = [&] (const std::string& name,
                                 const std::string& digest,
                                 std::uint64_t expectedSize) {
      requireDeadline();
      const auto manifest = m_repo->getManifest(name);
      if (!digest.empty() && "sha256:" + manifest.sha256 != digest)
        throw ndnsf::di::RepositorySourceError(
          ndnsf::di::RepositorySourceError::Kind::Unavailable,
          "material object digest differs from root receipt");
      if (expectedSize != 0 && manifest.size != expectedSize)
        throw ndnsf::di::RepositorySourceError(
          ndnsf::di::RepositorySourceError::Kind::Unavailable,
          "material object size differs from root receipt");
      if (manifest.size > maxBytes || bytesRead > maxBytes - manifest.size)
        throw ndnsf::di::RepositorySourceError(
          ndnsf::di::RepositorySourceError::Kind::Unavailable,
          "material selection exceeds read budget");
      std::vector<std::uint8_t> bytes;
      bytes.reserve(static_cast<std::size_t>(manifest.size));
      constexpr std::uint64_t kReadWindow = 1U << 20;
      for (std::uint64_t offset = 0; offset < manifest.size;) {
        requireDeadline();
        const auto length = std::min(kReadWindow, manifest.size - offset);
        const auto part = m_repo->getRange(name, {offset, length});
        if (part.size() != length)
          throw ndnsf::di::RepositorySourceError(
            ndnsf::di::RepositorySourceError::Kind::Unavailable,
            "material range read returned an unexpected size");
        bytes.insert(bytes.end(), part.begin(), part.end());
        offset += length;
      }
      if (ndnsf::di::nativePlanningDigest(bytes.data(), bytes.size()) != digest)
        throw ndnsf::di::RepositorySourceError(
          ndnsf::di::RepositorySourceError::Kind::Unavailable,
          "material object payload digest differs from receipt");
      bytesRead += manifest.size;
      return bytes;
    };

    const auto rootBytes = readObject(rootDataName, expectedRootDigest, 0);
    const auto root = ndnsf::di::nativeParseJson(
      std::string(rootBytes.begin(), rootBytes.end()));
    if (root.value("schema", std::string{}) != "ndnsf-di-canonical-model-manifest-v1" ||
        root.value("state", std::string{}) != "ACTIVE" || !root.contains("metadata"))
      throw ndnsf::di::RepositorySourceError(
        ndnsf::di::RepositorySourceError::Kind::Unavailable,
        "material root schema is invalid");
    const auto& metadata = root.at("metadata");
    const auto manifestName = metadata.value("materialManifestDataName", std::string{});
    const auto manifestDigest = metadata.value("materialManifestDigest", std::string{});
    const auto identityDigest = metadata.value("materialIdentityDigest", std::string{});
    const auto objects = metadata.value("materialObjects", ndnsf::di::NativeJson::array());
    if (manifestName.empty() || manifestDigest.empty() || identityDigest.empty() ||
        !objects.is_array())
      throw ndnsf::di::RepositorySourceError(
        ndnsf::di::RepositorySourceError::Kind::Unavailable,
        "material root references are incomplete");
    std::map<std::string, ndnsf::di::NativeJson> objectById;
    for (const auto& object : objects) {
      const auto id = object.value("payloadId", std::string{});
      if (id.empty() || objectById.count(id) != 0)
        throw ndnsf::di::RepositorySourceError(
          ndnsf::di::RepositorySourceError::Kind::Unavailable,
          "material root payload identity is invalid");
      objectById.emplace(id, object);
    }
    const auto manifestBytes = readObject(manifestName, manifestDigest, 0);
    auto resultManifest = ndnsf::di::parseNativeCanonicalMaterialManifest(manifestBytes);
    if (resultManifest->manifestDigest != identityDigest)
      throw ndnsf::di::RepositorySourceError(
        ndnsf::di::RepositorySourceError::Kind::Unavailable,
        "material manifest identity differs from root receipt");

    std::set<std::string> selectedIds{resultManifest->templatePayloadId};
    std::set<std::string> selectedNodes;
    std::set<std::string> selectedDependencies;
    std::optional<std::uint64_t> previousNodeIndex;
    for (const auto nodeIndex : nodeIndices) {
      if (previousNodeIndex && nodeIndex <= *previousNodeIndex)
        throw ndnsf::di::RepositorySourceError(
          ndnsf::di::RepositorySourceError::Kind::Unavailable,
          "selected material nodes are not in canonical order");
      previousNodeIndex = nodeIndex;
      const auto logicalName = "node/" + std::to_string(nodeIndex);
      const auto* match = static_cast<const ndnsf::di::NativeCanonicalSource::MaterialReference*>(nullptr);
      for (const auto& reference : resultManifest->references)
        if (reference.kind == "graph-node" && reference.logicalName == logicalName) {
          match = &reference;
          break;
        }
      if (match == nullptr || !selectedNodes.insert(logicalName).second)
        throw ndnsf::di::RepositorySourceError(
          ndnsf::di::RepositorySourceError::Kind::Unavailable,
          "selected material node is absent or duplicated");
      selectedIds.insert(match->payloadId);
      selectedDependencies.insert(match->dependencies.begin(), match->dependencies.end());
    }
    for (const auto& dependency : selectedDependencies) {
      const ndnsf::di::NativeCanonicalSource::MaterialReference* match = nullptr;
      for (const auto& reference : resultManifest->references) {
        if (reference.kind == "shared-initializer" &&
            reference.logicalName == dependency) {
          if (match != nullptr)
            throw ndnsf::di::RepositorySourceError(
              ndnsf::di::RepositorySourceError::Kind::Unavailable,
              "selected material dependency has duplicate references");
          match = &reference;
        }
      }
      if (match == nullptr)
        throw ndnsf::di::RepositorySourceError(
          ndnsf::di::RepositorySourceError::Kind::Unavailable,
          "selected material dependency is absent from manifest");
      selectedIds.insert(match->payloadId);
      selectedIds.insert(match->chunkPayloadIds.begin(), match->chunkPayloadIds.end());
    }
    for (const auto& reference : resultManifest->references) {
      if (reference.kind == "shared-initializer" &&
          selectedDependencies.count(reference.logicalName) != 0)
        selectedIds.insert(reference.payloadId);
    }
    for (const auto& payloadId : selectedIds) {
      requireDeadline();
      const auto object = objectById.find(payloadId);
      if (object == objectById.end())
        throw ndnsf::di::RepositorySourceError(
          ndnsf::di::RepositorySourceError::Kind::Unavailable,
          "selected material payload is absent from root");
      const auto dataName = object->second.value("dataName", std::string{});
      const auto digest = object->second.value("digest", std::string{});
      const auto expectedSize = object->second.value("bytes", std::uint64_t{0});
      const auto* reference = static_cast<const ndnsf::di::NativeCanonicalSource::MaterialReference*>(nullptr);
      bool directReference = false;
      for (const auto& candidate : resultManifest->references) {
        if (candidate.payloadId == payloadId) {
          if (reference != nullptr &&
              (candidate.digest != reference->digest || candidate.bytes != reference->bytes))
            throw ndnsf::di::RepositorySourceError(
              ndnsf::di::RepositorySourceError::Kind::Unavailable,
              "material payload references disagree");
          reference = &candidate;
          directReference = true;
        }
        else if (std::find(candidate.chunkPayloadIds.begin(),
                           candidate.chunkPayloadIds.end(), payloadId) !=
                 candidate.chunkPayloadIds.end()) {
          if (reference != nullptr && reference->payloadId != candidate.payloadId)
            throw ndnsf::di::RepositorySourceError(
              ndnsf::di::RepositorySourceError::Kind::Unavailable,
              "material payload belongs to multiple references");
          reference = &candidate;
        }
      }
      if (dataName.empty() || digest.empty() || expectedSize == 0)
        throw ndnsf::di::RepositorySourceError(
          ndnsf::di::RepositorySourceError::Kind::Unavailable,
          "selected material payload receipt is incomplete");
      if (reference == nullptr ||
          (directReference && (reference->digest != digest ||
                               reference->bytes != expectedSize)))
        throw ndnsf::di::RepositorySourceError(
          ndnsf::di::RepositorySourceError::Kind::Unavailable,
          "selected material payload differs from manifest reference");
      auto bytes = readObject(dataName, digest, expectedSize);
      ndnsf::di::NativeCanonicalSource::MaterialPayload payload;
      payload.payloadId = payloadId;
      payload.digest = digest;
      payload.bytes = std::move(bytes);
      resultManifest->payloads.push_back(std::move(payload));
    }
    resultManifest->payloadsComplete = false;
    resultManifest->validate();
    auto selectedPayloads = std::move(resultManifest->payloads);
    resultManifest->payloads.clear();
    return {std::move(resultManifest), std::move(selectedPayloads), bytesRead};
  }

  Stats stats() const noexcept
  {
    return {m_lookups.load(std::memory_order_relaxed),
            m_missIngests.load(std::memory_order_relaxed),
            m_publicationCalls.load(std::memory_order_relaxed),
            m_publicationHits.load(std::memory_order_relaxed)};
  }

private:
  static std::string
  canonicalName(const std::string& value)
  {
    return ndn::Name(value).toUri(ndn::name::UriFormat::CANONICAL);
  }

  void
  rejectLegacyPreparedKeys(const std::string& root,
                           std::chrono::steady_clock::time_point deadline) const
  {
    const ndn::Name prefix(root);
    for (const auto& manifest : m_repo->list()) {
      if (std::chrono::steady_clock::now() >= deadline) {
        throw ndnsf::di::RepositorySourceError(
          ndnsf::di::RepositorySourceError::Kind::Timeout,
          "repository prepared key inspection deadline expired");
      }
      ndn::Name name;
      try {
        name = ndn::Name(manifest.objectName);
      }
      catch (const std::exception&) {
        // Generic Repo objects need not have an NDN name. Leave them untouched.
        continue;
      }
      if (prefix.isPrefixOf(name) &&
          manifest.objectName != name.toUri(ndn::name::UriFormat::CANONICAL)) {
        throw ndnsf::di::RepositorySourceError(
          ndnsf::di::RepositorySourceError::Kind::Unavailable,
          "legacy noncanonical prepared key requires explicit migration");
      }
    }
  }

  std::shared_ptr<RepoCore> m_repo;
  Fallback m_fallback;
  mutable std::atomic<std::size_t> m_lookups{0};
  mutable std::atomic<std::size_t> m_missIngests{0};
  mutable std::atomic<std::size_t> m_publicationCalls{0};
  mutable std::atomic<std::size_t> m_publicationHits{0};
  mutable std::mutex m_publicationMutex;
};

} // namespace ndnsf_distributed_repo

#endif // NDNSF_DISTRIBUTED_REPO_SOURCE_PROVIDER_HPP
