#ifndef NDNSF_DISTRIBUTED_REPO_REPO_PROTOCOL_HPP
#define NDNSF_DISTRIBUTED_REPO_REPO_PROTOCOL_HPP

#include "ndnsf-distributed-repo/RepoTypes.hpp"

#include <ndn-cxx/name.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace ndn_service_framework {
class ManifestPublication;
}

namespace ndnsf_distributed_repo {

/** Storage selectors only; the writer identity comes from authenticated Core context. */
struct RepoUserStorageInsertRequest
{
  /** Wire versions 1 and 2 bind original packets to the authenticated writer's
   * exact hash manifest and storage grant. Repo treats their signatures as opaque;
   * consumers independently validate original signatures, trust and context.
   * Version 3 adds a Producer-authenticated segment manifest and execution binding.
   * Version 4 omits the derived names and offsets on the wire.
   */
  uint32_t schemaVersion = 1;
  std::string operationId;
  uint64_t generation = 0;
  RepoDataReference reference;
  RepoUserStorageBinding storageBinding;
  std::optional<std::array<uint8_t, 32>> segmentManifestBinding;
};

ndn::Name
makeRepoServiceName(const ndn::Name& prefix, const std::string& operation);

std::vector<uint8_t>
toBytes(const std::string& text);

std::string
toString(const std::vector<uint8_t>& bytes);

std::vector<uint8_t>
encodeStoreRequest(const RepoObjectManifest& manifest,
                   const std::vector<uint8_t>& payload);

/** Encode one bounded range write without concatenating the object payload. */
std::vector<uint8_t>
encodeRangeWriteRequest(const RepoObjectManifest& manifest,
                        RepoByteRange range,
                        const std::vector<uint8_t>& bytes);

/** Encode a bounded range read request. */
std::vector<uint8_t>
encodeRangeReadRequest(const std::string& objectName, RepoByteRange range);

std::vector<uint8_t>
encodeRangeAbortRequest(const std::string& objectName);

std::vector<uint8_t>
encodeManifestRequest(const RepoObjectManifest& manifest);

std::vector<uint8_t>
encodeDataReferenceRequest(const RepoDataReference& reference);

std::vector<uint8_t>
encodeStatusRequest(const std::string& operationId);

/** Build an owned INSERT reference to the complete original manifest packet set. */
RepoUserStorageInsertRequest
makeManifestInsertRequest(const ndn_service_framework::ManifestPublication& original,
  const ndn::Name& forwardingHint, std::string operationId, uint64_t generation,
  RepoUserStorageBinding binding);

std::vector<uint8_t>
encodeUserStorageInsertRequest(const RepoUserStorageInsertRequest& request);

RepoUserStorageInsertRequest
decodeUserStorageInsertRequest(const std::vector<uint8_t>& request);

std::vector<uint8_t>
encodeCatalogDeltaRequest(uint64_t sinceEpoch);

uint64_t
decodeCatalogDeltaRequest(const std::vector<uint8_t>& request);

std::vector<uint8_t>
encodeCatalogLookupRequest(const std::string& objectName);

void
decodeStoreRequest(const std::vector<uint8_t>& request,
                   RepoObjectManifest& manifest,
                   std::vector<uint8_t>& payload);

void
decodeRangeWriteRequest(const std::vector<uint8_t>& request,
                        RepoObjectManifest& manifest,
                        RepoByteRange& range,
                        std::vector<uint8_t>& bytes);

void
decodeRangeReadRequest(const std::vector<uint8_t>& request,
                       std::string& objectName,
                       RepoByteRange& range);

std::string
decodeRangeAbortRequest(const std::vector<uint8_t>& request);

RepoDataReference
parseDataReferenceJson(const std::string& referenceJson);

RepoOperationStatus
parseOperationStatusJson(const std::string& statusJson);

RepoObjectManifest
parseManifestJson(const std::string& manifestJson);

RepoCatalogEntry
parseCatalogEntryJson(const std::string& entryJson);

RepoCatalogStatus
parseCatalogStatusJson(const std::string& statusJson);

RepoCacheStatus
parseCacheStatusJson(const std::string& statusJson);

RepoCatalogDelta
parseCatalogDeltaJson(const std::string& deltaJson);

std::vector<RepoObjectManifest>
parseInventoryJson(const std::string& inventoryJson);

std::string
encodeInventory(const std::vector<RepoObjectManifest>& manifests);

} // namespace ndnsf_distributed_repo

#endif // NDNSF_DISTRIBUTED_REPO_REPO_PROTOCOL_HPP
