#include "ndnsf-distributed-repo/RepoProtocol.hpp"
#include "owned-manifest-query.hpp"
#include "face-data-reference-fetcher.hpp"
#include "ndn-service-framework/segment-manifest.hpp"

#include <ndn-cxx/util/sha256.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <limits>
#include <stdexcept>
#include <sstream>

namespace ndnsf_distributed_repo {

namespace {

constexpr size_t MAX_RANGE_MANIFEST_BYTES = 1U << 20;
constexpr size_t MAX_RANGE_OBJECT_NAME_BYTES = 4096;
constexpr size_t MAX_RANGE_FRAME_BYTES = 16U << 20;
constexpr size_t MAX_STORE_MANIFEST_BYTES = 1U << 20;

size_t
readFramedLine(const std::vector<uint8_t>& request, size_t& cursor,
               const char* field)
{
  const auto begin = request.begin() + static_cast<std::ptrdiff_t>(cursor);
  const auto end = std::find(begin, request.end(), '\n');
  if (end == request.end()) {
    throw std::invalid_argument(std::string("repo range request missing ") + field);
  }
  const auto lineLength = static_cast<size_t>(std::distance(begin, end));
  if (lineLength == 0 || lineLength > 32) {
    throw std::invalid_argument(std::string("repo range request invalid ") + field);
  }
  uint64_t value = 0;
  const auto result = std::from_chars(
    reinterpret_cast<const char*>(request.data() + cursor),
    reinterpret_cast<const char*>(request.data() + cursor + lineLength), value);
  if (result.ec != std::errc{} || result.ptr !=
      reinterpret_cast<const char*>(request.data() + cursor + lineLength)) {
    throw std::invalid_argument(std::string("repo range request invalid ") + field);
  }
  cursor += lineLength + 1;
  if (value > std::numeric_limits<size_t>::max()) {
    throw std::invalid_argument(std::string("repo range request oversized ") + field);
  }
  return static_cast<size_t>(value);
}

void
appendFramedLine(std::vector<uint8_t>& encoded, uint64_t value)
{
  const auto text = std::to_string(value) + "\n";
  encoded.insert(encoded.end(), text.begin(), text.end());
}

std::string
extractJsonString(const std::string& json, const std::string& key)
{
  const std::string marker = "\"" + key + "\":\"";
  const auto start = json.find(marker);
  if (start == std::string::npos) {
    return "";
  }
  const auto valueStart = start + marker.size();
  std::string value;
  bool escaping = false;
  for (size_t i = valueStart; i < json.size(); ++i) {
    const char ch = json[i];
    if (escaping) {
      switch (ch) {
      case 'n':
        value.push_back('\n');
        break;
      case 'r':
        value.push_back('\r');
        break;
      case 't':
        value.push_back('\t');
        break;
      default:
        value.push_back(ch);
        break;
      }
      escaping = false;
      continue;
    }
    if (ch == '\\') {
      escaping = true;
      continue;
    }
    if (ch == '"') {
      break;
    }
    value.push_back(ch);
  }
  return value;
}

uint64_t
extractJsonUInt(const std::string& json, const std::string& key, uint64_t fallback)
{
  const std::string marker = "\"" + key + "\":";
  const auto start = json.find(marker);
  if (start == std::string::npos) {
    return fallback;
  }
  const auto valueStart = start + marker.size();
  size_t valueEnd = valueStart;
  while (valueEnd < json.size() && json[valueEnd] >= '0' && json[valueEnd] <= '9') {
    ++valueEnd;
  }
  if (valueEnd == valueStart) {
    return fallback;
  }
  return std::stoull(json.substr(valueStart, valueEnd - valueStart));
}

bool
extractJsonBool(const std::string& json, const std::string& key, bool fallback)
{
  const std::string marker = "\"" + key + "\":";
  const auto start = json.find(marker);
  if (start == std::string::npos) {
    return fallback;
  }
  const auto valueStart = start + marker.size();
  if (json.compare(valueStart, 4, "true") == 0) {
    return true;
  }
  if (json.compare(valueStart, 5, "false") == 0) {
    return false;
  }
  return fallback;
}

std::string
extractJsonObject(const std::string& json, const std::string& key)
{
  const std::string marker = "\"" + key + "\":";
  const auto markerStart = json.find(marker);
  if (markerStart == std::string::npos) {
    return "";
  }
  const auto valueStart = json.find('{', markerStart + marker.size());
  if (valueStart == std::string::npos) {
    return "";
  }

  size_t depth = 0;
  bool inString = false;
  bool escaping = false;
  for (size_t i = valueStart; i < json.size(); ++i) {
    const char ch = json[i];
    if (inString) {
      if (escaping) {
        escaping = false;
      }
      else if (ch == '\\') {
        escaping = true;
      }
      else if (ch == '"') {
        inString = false;
      }
      continue;
    }
    if (ch == '"') {
      inString = true;
      continue;
    }
    if (ch == '{') {
      ++depth;
      continue;
    }
    if (ch == '}') {
      if (depth == 0) {
        return "";
      }
      --depth;
      if (depth == 0) {
        return json.substr(valueStart, i - valueStart + 1);
      }
    }
  }
  return "";
}

std::vector<std::string>
extractJsonObjectArray(const std::string& json, const std::string& key)
{
  std::vector<std::string> objects;
  const std::string marker = "\"" + key + "\":[";
  const auto start = json.find(marker);
  if (start == std::string::npos) {
    return objects;
  }
  const auto arrayStart = start + marker.size();
  size_t depth = 0;
  size_t objectStart = std::string::npos;
  bool inString = false;
  bool escaping = false;

  for (size_t i = arrayStart; i < json.size(); ++i) {
    const char ch = json[i];
    if (inString) {
      if (escaping) {
        escaping = false;
      }
      else if (ch == '\\') {
        escaping = true;
      }
      else if (ch == '"') {
        inString = false;
      }
      continue;
    }
    if (ch == '"') {
      inString = true;
      continue;
    }
    if (ch == '{') {
      if (depth == 0) {
        objectStart = i;
      }
      ++depth;
      continue;
    }
    if (ch == '}') {
      if (depth == 0) {
        throw std::invalid_argument("repo catalog JSON has unmatched object close");
      }
      --depth;
      if (depth == 0 && objectStart != std::string::npos) {
        objects.push_back(json.substr(objectStart, i - objectStart + 1));
        objectStart = std::string::npos;
      }
      continue;
    }
    if (ch == ']' && depth == 0) {
      break;
    }
  }
  return objects;
}

std::vector<std::string>
extractJsonStringArray(const std::string& json, const std::string& key)
{
  std::vector<std::string> values;
  const std::string marker = "\"" + key + "\":[";
  const auto start = json.find(marker);
  if (start == std::string::npos) {
    return values;
  }
  const auto arrayStart = start + marker.size();
  const auto arrayEnd = json.find(']', arrayStart);
  if (arrayEnd == std::string::npos) {
    return values;
  }
  std::string array = json.substr(arrayStart, arrayEnd - arrayStart);
  size_t pos = 0;
  while (pos < array.size()) {
    const auto quote = array.find('"', pos);
    if (quote == std::string::npos) {
      break;
    }
    const auto endQuote = array.find('"', quote + 1);
    if (endQuote == std::string::npos) {
      break;
    }
    values.push_back(array.substr(quote + 1, endQuote - quote - 1));
    pos = endQuote + 1;
  }
  return values;
}

std::vector<uint64_t>
extractJsonUIntArray(const std::string& json, const std::string& key)
{
  const auto marker = "\"" + key + "\":[";
  const auto start = json.find(marker);
  if (start == std::string::npos) return {};
  const auto end = json.find(']', start + marker.size());
  if (end == std::string::npos) throw std::invalid_argument("repo-invalid-index-array");
  std::vector<uint64_t> values;
  size_t pos = start + marker.size();
  while (pos < end) {
    uint64_t value = 0;
    const auto parsed = std::from_chars(json.data() + pos, json.data() + end, value);
    if (parsed.ec != std::errc() || parsed.ptr == json.data() + pos ||
        (json[pos] == '0' && parsed.ptr - (json.data() + pos) > 1))
      throw std::invalid_argument("repo-invalid-index-integer");
    values.push_back(value);
    pos = static_cast<size_t>(parsed.ptr - json.data());
    if (pos == end) break;
    if (json[pos++] != ',' || pos == end)
      throw std::invalid_argument("repo-invalid-index-separator");
  }
  return values;
}

} // namespace

ndn::Name
makeRepoServiceName(const ndn::Name& prefix, const std::string& operation)
{
  ndn::Name service(prefix);
  service.append(operation);
  return service;
}

std::vector<uint8_t>
toBytes(const std::string& text)
{
  return std::vector<uint8_t>(text.begin(), text.end());
}

std::string
toString(const std::vector<uint8_t>& bytes)
{
  return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

std::vector<uint8_t>
encodeStoreRequest(const RepoObjectManifest& manifest,
                   const std::vector<uint8_t>& payload)
{
  const auto manifestJson = manifest.toJson();
  const auto header = std::to_string(manifestJson.size()) + "\n";
  std::vector<uint8_t> encoded;
  encoded.reserve(header.size() + manifestJson.size() + payload.size());
  encoded.insert(encoded.end(), header.begin(), header.end());
  encoded.insert(encoded.end(), manifestJson.begin(), manifestJson.end());
  encoded.insert(encoded.end(), payload.begin(), payload.end());
  return encoded;
}

std::vector<uint8_t>
encodeRangeWriteRequest(const RepoObjectManifest& manifest,
                        RepoByteRange range,
                        const std::vector<uint8_t>& bytes)
{
  if (range.lengthBytes != bytes.size()) {
    throw std::invalid_argument("repo range write payload length mismatch");
  }
  const auto manifestJson = manifest.toJson();
  if (manifestJson.size() > MAX_RANGE_MANIFEST_BYTES) {
    throw std::invalid_argument("repo range write manifest too large");
  }
  std::vector<uint8_t> encoded;
  encoded.reserve(manifestJson.size() + bytes.size() + 96);
  appendFramedLine(encoded, manifestJson.size());
  appendFramedLine(encoded, range.offsetBytes);
  appendFramedLine(encoded, range.lengthBytes);
  encoded.insert(encoded.end(), manifestJson.begin(), manifestJson.end());
  encoded.insert(encoded.end(), bytes.begin(), bytes.end());
  return encoded;
}

std::vector<uint8_t>
encodeRangeReadRequest(const std::string& objectName, RepoByteRange range)
{
  if (objectName.empty() || objectName.size() > MAX_RANGE_OBJECT_NAME_BYTES) {
    throw std::invalid_argument("repo range read object name length invalid");
  }
  std::vector<uint8_t> encoded;
  encoded.reserve(objectName.size() + 64);
  appendFramedLine(encoded, objectName.size());
  appendFramedLine(encoded, range.offsetBytes);
  appendFramedLine(encoded, range.lengthBytes);
  encoded.insert(encoded.end(), objectName.begin(), objectName.end());
  return encoded;
}

std::vector<uint8_t>
encodeRangeAbortRequest(const std::string& objectName)
{
  if (objectName.empty() || objectName.size() > MAX_RANGE_OBJECT_NAME_BYTES) {
    throw std::invalid_argument("repo range abort object name length invalid");
  }
  return toBytes(objectName);
}

std::vector<uint8_t>
encodeManifestRequest(const RepoObjectManifest& manifest)
{
  return toBytes(manifest.toJson());
}

std::vector<uint8_t>
encodeDataReferenceRequest(const RepoDataReference& reference)
{
  return toBytes(reference.toJson());
}

namespace {

uint32_t
validateSegmentManifestInsert(const RepoDataReference& reference, bool compact = false)
{
  using ndn_service_framework::SegmentManifestScope;
  using ndn_service_framework::SegmentManifestVerifier;
  const auto& metadata = *reference.packetSetMetadata;
  const SegmentManifestScope names{{}, ndn::Name(reference.dataPrefix)};
  if (metadata.packetNames.size() < 3 ||
      metadata.packetNames.size() > detail::MAX_NAMED_PACKET_COUNT ||
      reference.expectedSize > detail::MAX_NAMED_PACKET_WIRE_BYTES ||
      metadata.envelopeBytes != 0 || !metadata.dataPrefix.empty() ||
      ndn::Name(reference.objectName) != names.rootName()) {
    throw std::invalid_argument("repo-segment-manifest-insert-layout-invalid");
  }
  // The indexed request includes the page names. The signed root later
  // authenticates the exact layout, names and wire sizes.
  const auto entries = static_cast<uint32_t>(metadata.packetNames.size() - 1);
  uint32_t pages = 0;
  while (pages < entries && ndn::Name(metadata.packetNames[1 + pages]) == names.pageName(pages)) {
    ++pages;
  }
  const auto count = entries - pages;
  if (count < 2 || count > SegmentManifestVerifier::MAX_SOURCE_PACKETS ||
      (pages != SegmentManifestVerifier::pageCountFor(count) &&
       (compact || pages != SegmentManifestVerifier::pageCountFor(count, true)))) {
    throw std::invalid_argument("repo-segment-manifest-insert-source-count-invalid");
  }
  auto remainingNameBytes = detail::MAX_NAMED_PACKET_NAME_BYTES;
  constexpr auto canonical = ndn::name::UriFormat::CANONICAL;
  const auto chargeName = [&](std::size_t length) {
    if (length > remainingNameBytes) {
      throw std::invalid_argument("repo-segment-manifest-insert-names-too-large");
    }
    remainingNameBytes -= length;
  };
  const auto checkName = [&](const std::string& text, const ndn::Name& expected, const char* error) {
    const auto encoded = expected.toUri(canonical);
    if (text != encoded && ndn::Name(text) != expected) {
      throw std::invalid_argument(error);
    }
    chargeName(encoded.size());
  };
  checkName(metadata.packetNames.front(), names.rootName(),
            "repo-segment-manifest-insert-layout-invalid");
  for (uint32_t i = 0; i < pages; ++i) {
    checkName(metadata.packetNames[1 + i], names.pageName(i),
              "repo-segment-manifest-insert-page-name-invalid");
  }
  // An indexed layout can preserve arbitrary Producer names. If the page count
  // fits both layouts, only the authenticated root can determine their order.
  const bool generated = compact || pages != SegmentManifestVerifier::pageCountFor(count, true);
  const auto sourcePrefix = generated
    ? names.sourceName(0).getPrefix(-1).toUri(canonical) + '/' : std::string{};
  for (uint32_t i = 0; i < count; ++i) {
    const auto& text = metadata.packetNames[1 + pages + i];
    if (generated) {
      const auto encoded = sourcePrefix + ndn::name::Component::fromSegment(i).toUri(canonical);
      if (text != encoded && ndn::Name(text) != names.sourceName(i))
        throw std::invalid_argument("repo-segment-manifest-insert-source-name-invalid");
      chargeName(std::max(text.size(), encoded.size()));
    }
    else {
      chargeName(text.size());
    }
  }
  return count;
}

void
expandCompactManifestInsert(RepoDataReference& reference)
{
  using ndn_service_framework::SegmentManifestScope;
  using ndn_service_framework::SegmentManifestVerifier;
  auto* metadata = reference.packetSetMetadata ? &*reference.packetSetMetadata : nullptr;
  if (!metadata || !metadata->packetNames.empty() || !metadata->packetOffsets.empty() ||
      metadata->segmentCount < 2 ||
      metadata->segmentCount > SegmentManifestVerifier::MAX_SOURCE_PACKETS) {
    throw std::invalid_argument("repo-compact-manifest-insert-index-invalid");
  }
  if (metadata->envelopeBytes != 0 || !metadata->dataPrefix.empty()) {
    throw std::invalid_argument("repo-segment-manifest-insert-layout-invalid");
  }
  const auto sources = metadata->segmentCount;
  const auto pages = SegmentManifestVerifier::pageCountFor(sources);
  const auto count = 1 + pages + sources;
  if (count > detail::MAX_NAMED_PACKET_COUNT || count > reference.expectedSize ||
      reference.expectedSize > detail::MAX_NAMED_PACKET_WIRE_BYTES) {
    throw std::invalid_argument("repo-compact-manifest-insert-budget-invalid");
  }
  const SegmentManifestScope scope{{}, ndn::Name(reference.dataPrefix)};
  if (scope.objectPrefix.empty() || scope.rootName() != ndn::Name(reference.objectName)) {
    throw std::invalid_argument("repo-compact-manifest-insert-root-invalid");
  }
  size_t remainingNameBytes = detail::MAX_NAMED_PACKET_NAME_BYTES;
  constexpr auto canonical = ndn::name::UriFormat::CANONICAL;
  const auto add = [&](std::string text) {
    if (text.size() > 4096 || text.size() > remainingNameBytes) {
      throw std::invalid_argument("repo-segment-manifest-insert-names-too-large");
    }
    remainingNameBytes -= text.size();
    metadata->packetNames.push_back(std::move(text));
  };
  metadata->packetNames.reserve(count);
  add(scope.rootName().toUri(canonical));
  for (uint32_t i = 0; i < pages; ++i) {
    add(scope.pageName(i).toUri(canonical));
  }
  const auto sourcePrefix = scope.sourceName(0).getPrefix(-1).toUri(canonical) + '/';
  for (uint32_t i = 0; i < sources; ++i) {
    add(sourcePrefix + ndn::name::Component::fromSegment(i).toUri(canonical));
  }
  metadata->segmentCount = count;
}

std::vector<uint8_t>
frameUserStorageInsertRequest(const RepoUserStorageInsertRequest& request,
                              const std::string& reference)
{
  static constexpr uint8_t MAGIC[] = {'R', 'P', 'O', 'I', '1', '\n'};
  const auto binding = request.storageBinding.toJson();
  if (reference.size() > MAX_STORE_MANIFEST_BYTES || binding.size() > 16U * 1024U)
    throw std::invalid_argument("repo-user-storage-insert-request-too-large");

  std::vector<uint8_t> encoded(std::begin(MAGIC), std::end(MAGIC));
  encoded[4] = static_cast<uint8_t>('0' + request.schemaVersion);
  const auto appendString = [&encoded] (const std::string& value) {
    appendFramedLine(encoded, value.size());
    encoded.insert(encoded.end(), value.begin(), value.end());
  };
  appendString(request.operationId);
  appendFramedLine(encoded, request.generation);
  appendString(reference);
  appendString(binding);
  if (request.segmentManifestBinding) {
    const auto& digest = *request.segmentManifestBinding;
    appendFramedLine(encoded, digest.size());
    encoded.insert(encoded.end(), digest.cbegin(), digest.cend());
  }
  if (encoded.size() > MAX_RANGE_FRAME_BYTES)
    throw std::invalid_argument("repo-user-storage-insert-request-too-large");
  return encoded;
}

} // namespace

RepoUserStorageInsertRequest
makeManifestInsertRequest(const ndn_service_framework::ManifestPublication& original,
  const ndn::Name& forwardingHint, std::string operationId, uint64_t generation,
  RepoUserStorageBinding binding)
{
  RepoUserStorageInsertRequest request;
  request.schemaVersion = 3;
  request.operationId = std::move(operationId);
  request.generation = generation;
  request.storageBinding = std::move(binding);
  const auto& scope = original.scope();
  request.segmentManifestBinding = scope.bindingDigest;
  auto& reference = request.reference;
  reference.objectName = scope.rootName().toUri(ndn::name::UriFormat::ALTERNATE);
  reference.dataPrefix = scope.objectPrefix.toUri(ndn::name::UriFormat::ALTERNATE);
  reference.forwardingHint = forwardingHint.toUri(ndn::name::UriFormat::ALTERNATE);
  auto& metadata = reference.packetSetMetadata.emplace();
  metadata.objectName = reference.objectName;
  metadata.objectType = "original-packet-set";
  metadata.packetOffsets.push_back(0);
  ndn::util::Sha256 digest;
  for (const auto& packet : original.packets()) {
    const auto& wire = packet.wireEncode();
    metadata.packetNames.push_back(packet.getName().toUri(ndn::name::UriFormat::CANONICAL));
    metadata.size += wire.size();
    metadata.packetOffsets.push_back(metadata.size);
    digest.update(ndn::span<const uint8_t>(wire.begin(), wire.size()));
  }
  auto hex = digest.toString();
  std::transform(hex.begin(), hex.end(), hex.begin(), [](unsigned char byte) {
    return static_cast<char>(std::tolower(byte));
  });
  reference.expectedSha256 = metadata.sha256 = std::move(hex);
  reference.expectedSize = metadata.size;
  reference.validateExactPacketSet();
  validateSegmentManifestInsert(reference);
  return request;
}

std::vector<uint8_t>
encodeUserStorageInsertRequest(const RepoUserStorageInsertRequest& request)
{
  if (request.schemaVersion < 1 || request.schemaVersion > 4 ||
      (request.schemaVersion >= 3) != request.segmentManifestBinding.has_value() ||
      request.operationId.empty() || request.operationId.size() > 256 || request.operationId.find('\0') != std::string::npos ||
      request.generation == 0) {
    throw std::invalid_argument("repo-user-storage-insert-request-invalid");
  }
  if (!request.reference.packetSetMetadata) {
    throw std::invalid_argument("repo-user-storage-insert-requires-exact-packets");
  }
  request.reference.validateExactPacketSet();
  const auto sourceCount = request.segmentManifestBinding
    ? validateSegmentManifestInsert(request.reference, request.schemaVersion == 4) : 0;
  const auto reference = [&] {
    if (request.schemaVersion != 4) {
      return request.reference.toJson();
    }
    auto compact = request.reference;
    auto& metadata = *compact.packetSetMetadata;
    metadata.packetNames.clear();
    metadata.packetOffsets.clear();
    metadata.segmentCount = sourceCount;
    return compact.toJson();
  }();
  return frameUserStorageInsertRequest(request, reference);
}

std::vector<uint8_t>
encodeStatusRequest(const std::string& operationId)
{
  return toBytes(operationId);
}

std::vector<uint8_t>
encodeCatalogDeltaRequest(uint64_t sinceEpoch)
{
  return toBytes(std::to_string(sinceEpoch));
}

uint64_t
decodeCatalogDeltaRequest(const std::vector<uint8_t>& request)
{
  if (request.empty()) return 0;
  const auto* begin = reinterpret_cast<const char*>(request.data());
  const auto* end = begin + request.size();
  uint64_t epoch = 0;
  const auto parsed = std::from_chars(begin, end, epoch);
  if (parsed.ec != std::errc{} || parsed.ptr != end)
    throw std::invalid_argument("repo-catalog-delta-invalid-epoch");
  return epoch;
}

std::vector<uint8_t>
encodeCatalogLookupRequest(const std::string& objectName)
{
  return toBytes(objectName);
}

void
decodeStoreRequest(const std::vector<uint8_t>& request,
                   RepoObjectManifest& manifest,
                   std::vector<uint8_t>& payload)
{
  const auto newline = std::find(request.begin(), request.end(), '\n');
  if (newline == request.end()) {
    throw std::invalid_argument("repo store request missing manifest length");
  }
  const std::string lengthText(request.begin(), newline);
  if (lengthText.empty() || lengthText.size() > 20) {
    throw std::invalid_argument("repo store request invalid manifest length");
  }
  uint64_t manifestSizeValue = 0;
  const auto parsed = std::from_chars(lengthText.data(),
                                      lengthText.data() + lengthText.size(),
                                      manifestSizeValue);
  if (parsed.ec != std::errc{} ||
      parsed.ptr != lengthText.data() + lengthText.size()) {
    throw std::invalid_argument("repo store request invalid manifest length");
  }
  if (manifestSizeValue > MAX_STORE_MANIFEST_BYTES) {
    throw std::invalid_argument("repo store request oversized manifest");
  }
  const auto newlineOffset = static_cast<size_t>(std::distance(request.begin(), newline));
  if (newlineOffset == std::numeric_limits<size_t>::max()) {
    throw std::invalid_argument("repo store request invalid manifest offset");
  }
  const auto manifestStart = newlineOffset + 1;
  const auto manifestSize = static_cast<size_t>(manifestSizeValue);
  if (manifestStart > request.size() ||
      manifestSize > request.size() - manifestStart) {
    throw std::invalid_argument("repo store request truncated manifest");
  }
  const std::string manifestJson(
    reinterpret_cast<const char*>(request.data() + manifestStart),
    manifestSize);
  manifest = parseManifestJson(manifestJson);
  payload.assign(request.begin() + manifestStart + manifestSize, request.end());
}

void
decodeRangeWriteRequest(const std::vector<uint8_t>& request,
                        RepoObjectManifest& manifest,
                        RepoByteRange& range,
                        std::vector<uint8_t>& bytes)
{
  size_t cursor = 0;
  const auto manifestSize = readFramedLine(request, cursor, "manifest length");
  range.offsetBytes = readFramedLine(request, cursor, "range offset");
  range.lengthBytes = readFramedLine(request, cursor, "range length");
  if (range.lengthBytes > MAX_RANGE_FRAME_BYTES) {
    throw std::invalid_argument("repo range write payload exceeds protocol window");
  }
  if (manifestSize > MAX_RANGE_MANIFEST_BYTES ||
      manifestSize > request.size() - std::min(cursor, request.size())) {
    throw std::invalid_argument("repo range write request truncated manifest");
  }
  if (cursor > request.size() || manifestSize > request.size() - cursor) {
    throw std::invalid_argument("repo range write request truncated manifest");
  }
  const std::string manifestJson(
    reinterpret_cast<const char*>(request.data() + cursor), manifestSize);
  cursor += manifestSize;
  if (range.lengthBytes != request.size() - cursor) {
    throw std::invalid_argument("repo range write request payload length mismatch");
  }
  manifest = parseManifestJson(manifestJson);
  bytes.assign(request.begin() + static_cast<std::ptrdiff_t>(cursor), request.end());
}

void
decodeRangeReadRequest(const std::vector<uint8_t>& request,
                       std::string& objectName,
                       RepoByteRange& range)
{
  size_t cursor = 0;
  const auto objectNameSize = readFramedLine(request, cursor, "object name length");
  range.offsetBytes = readFramedLine(request, cursor, "range offset");
  range.lengthBytes = readFramedLine(request, cursor, "range length");
  if (range.lengthBytes > MAX_RANGE_FRAME_BYTES) {
    throw std::invalid_argument("repo range read exceeds protocol window");
  }
  if (objectNameSize == 0 || objectNameSize > MAX_RANGE_OBJECT_NAME_BYTES ||
      cursor > request.size() || objectNameSize != request.size() - cursor) {
    throw std::invalid_argument("repo range read request object name length invalid");
  }
  objectName.assign(reinterpret_cast<const char*>(request.data() + cursor), objectNameSize);
}

std::string
decodeRangeAbortRequest(const std::vector<uint8_t>& request)
{
  if (request.empty() || request.size() > MAX_RANGE_OBJECT_NAME_BYTES) {
    throw std::invalid_argument("repo range abort object name length invalid");
  }
  return toString(request);
}

RepoDataReference
parseDataReferenceJson(const std::string& referenceJson)
{
  RepoDataReference reference;
  reference.objectName = extractJsonString(referenceJson, "objectName");
  reference.dataPrefix = extractJsonString(referenceJson, "dataPrefix");
  reference.firstSegment = extractJsonUInt(referenceJson, "firstSegment", 0);
  reference.finalSegment = extractJsonUInt(referenceJson, "finalSegment", 0);
  reference.hasFinalSegment = extractJsonBool(referenceJson, "hasFinalSegment", false);
  reference.forwardingHint = extractJsonString(referenceJson, "forwardingHint");
  reference.expectedSha256 = extractJsonString(referenceJson, "expectedSha256");
  reference.expectedSize = extractJsonUInt(referenceJson, "expectedSize", 0);
  reference.storeWirePackets = extractJsonBool(referenceJson, "storeWirePackets", true);
  const auto packetSetMetadata = extractJsonString(referenceJson, "packetSetMetadata");
  if (!packetSetMetadata.empty()) {
    if (packetSetMetadata.size() > MAX_STORE_MANIFEST_BYTES) {
      throw std::invalid_argument("repo-exact-packet-metadata-too-large");
    }
    reference.packetSetMetadata = parseManifestJson(packetSetMetadata);
  }
  reference.objectType = extractJsonString(referenceJson, "objectType");
  if (reference.objectType.empty()) {
    reference.objectType = "ndn-segmented-data";
  }
  return reference;
}

RepoUserStorageInsertRequest
decodeUserStorageInsertRequest(const std::vector<uint8_t>& request)
{
  static constexpr uint8_t MAGIC[] = {'R', 'P', 'O', 'I', '1', '\n'};
  if (request.size() < sizeof(MAGIC) || request.size() > MAX_RANGE_FRAME_BYTES ||
      !std::equal(std::begin(MAGIC), std::begin(MAGIC) + 4, request.begin()) ||
      (request[4] < '1' || request[4] > '4') || request[5] != '\n') {
    throw std::invalid_argument("repo-user-storage-insert-request-invalid");
  }
  size_t cursor = sizeof(MAGIC);
  const auto takeString = [&request, &cursor] (size_t maximum, const char* field) {
    const auto length = readFramedLine(request, cursor, field);
    if (length == 0 || length > maximum || length > request.size() - cursor)
      throw std::invalid_argument(std::string("repo-user-storage-insert-request-invalid-") + field);
    std::string value(reinterpret_cast<const char*>(request.data() + cursor), length);
    cursor += length;
    return value;
  };

  RepoUserStorageInsertRequest decoded;
  decoded.schemaVersion = request[4] - '0';
  decoded.operationId = takeString(256, "operation-id");
  decoded.generation = readFramedLine(request, cursor, "generation");
  const auto referenceWire = takeString(MAX_STORE_MANIFEST_BYTES, "reference");
  const auto bindingWire = takeString(16U * 1024U, "binding");
  if (decoded.schemaVersion >= 3) {
    auto& digest = decoded.segmentManifestBinding.emplace();
    const auto wire = takeString(digest.size(), "segment-manifest-binding");
    if (wire.size() != digest.size()) {
      throw std::invalid_argument("repo-segment-manifest-insert-binding-length-invalid");
    }
    std::copy(wire.begin(), wire.end(), digest.begin());
  }
  if (cursor != request.size() || decoded.generation == 0 ||
      decoded.operationId.find('\0') != std::string::npos)
    throw std::invalid_argument("repo-user-storage-insert-request-invalid-trailing-or-generation");
  decoded.reference = parseDataReferenceJson(referenceWire);
  decoded.storageBinding = RepoUserStorageBinding::fromJson(bindingWire);
  if (decoded.schemaVersion == 4) {
    // Check the compact frame before materializing the derived index.
    // Expansion generates the canonical root, pages and sources.
    if (frameUserStorageInsertRequest(decoded, decoded.reference.toJson()) != request) {
      throw std::invalid_argument("repo-user-storage-insert-request-noncanonical");
    }
    expandCompactManifestInsert(decoded.reference);
    decoded.reference.validateExactPacketSet();
    return decoded;
  }
  // One bounded re-encoding checks both JSON fields and decimal frame spelling.
  if (encodeUserStorageInsertRequest(decoded) != request) {
    throw std::invalid_argument("repo-user-storage-insert-request-noncanonical");
  }
  return decoded;
}

namespace detail {

RepoObjectManifest
makeOriginalPacketSetManifest(const RepoDataReference& reference,
                              std::vector<std::string> packetNames,
                              std::vector<uint64_t> packetOffsets,
                              std::string wireSha256, uint64_t contentBytes,
                              std::string operationId, uint64_t generation)
{
  if (packetNames.size() > std::numeric_limits<uint32_t>::max()) {
    throw std::invalid_argument("repo-packet-count-overflow");
  }
  RepoObjectManifest manifest;
  manifest.objectName = ndn::Name(reference.objectName).toUri(ndn::name::UriFormat::CANONICAL);
  manifest.objectType = "original-packet-set";
  manifest.sha256 = std::move(wireSha256);
  manifest.size = packetOffsets.back();
  manifest.segmentCount = static_cast<uint32_t>(packetNames.size());
  manifest.packetNames = std::move(packetNames);
  manifest.packetOffsets = std::move(packetOffsets);
  manifest.envelopeBytes = contentBytes;
  manifest.dataPrefix = ndn::Name(reference.dataPrefix).toUri(ndn::name::UriFormat::CANONICAL);
  manifest.operationId = std::move(operationId);
  manifest.generation = generation;
  if (reference.packetSetMetadata) {
    const auto& metadata = *reference.packetSetMetadata;
    manifest.publicationIdentity = metadata.publicationIdentity;
    manifest.protectionEpoch = metadata.protectionEpoch;
    manifest.keyReferenceId = metadata.keyReferenceId;
    manifest.keyReferenceVersion = metadata.keyReferenceVersion;
    manifest.ciphertextManifestDigest = metadata.ciphertextManifestDigest;
    manifest.servingLocator = metadata.servingLocator;
    manifest.contentDigest = metadata.contentDigest;
    manifest.plaintextSize = metadata.plaintextSize;
  }
  return manifest;
}

std::vector<uint8_t>
encodeOwnedManifestQuery(const OwnedManifestQuery& request)
{
  if (request.operationId.empty() || request.operationId.size() > 256 ||
      request.operationId.find('\0') != std::string::npos || request.generation == 0 ||
      request.objectName.empty() || request.objectName.size() > MAX_RANGE_OBJECT_NAME_BYTES ||
      request.dataPrefix.empty() || request.dataPrefix.size() > MAX_RANGE_OBJECT_NAME_BYTES ||
      request.expectedSize == 0 || request.expectedSize > REPO_USER_STORAGE_OBJECT_MAX_BYTES) {
    throw std::invalid_argument("repo-owned-manifest-query-invalid");
  }
  const ndn::Name objectName(request.objectName), prefix(request.dataPrefix);
  if (prefix.empty() || !prefix.isPrefixOf(objectName))
    throw std::invalid_argument("repo-owned-manifest-query-prefix-invalid");
  validateDigest("sha256", request.expectedSha256, "manifest query payload digest");
  if (!request.manifestSha256.empty())
    validateDigest("sha256", request.manifestSha256, "manifest query metadata digest");
  const auto binding = request.storageBinding.toJson();
  if (binding.size() > 16U * 1024U)
    throw std::invalid_argument("repo-owned-manifest-query-binding-too-large");
  auto encoded = toBytes("RPOM1\n");
  const auto appendString = [&encoded] (const std::string& value) {
    appendFramedLine(encoded, value.size());
    encoded.insert(encoded.end(), value.begin(), value.end());
  };
  appendString(request.operationId);
  appendFramedLine(encoded, request.generation);
  appendString(request.objectName);
  appendString(request.dataPrefix);
  appendFramedLine(encoded, request.expectedSize);
  appendString(request.expectedSha256);
  appendString(binding);
  appendString(request.manifestSha256);
  return encoded;
}

OwnedManifestQuery
decodeOwnedManifestQuery(const std::vector<uint8_t>& request)
{
  static constexpr uint8_t MAGIC[] = {'R', 'P', 'O', 'M', '1', '\n'};
  if (request.size() < sizeof(MAGIC) || request.size() > 32U * 1024U ||
      !std::equal(std::begin(MAGIC), std::end(MAGIC), request.begin()))
    throw std::invalid_argument("repo-owned-manifest-query-frame-invalid");
  size_t cursor = sizeof(MAGIC);
  const auto takeString = [&request, &cursor] (size_t maximum, const char* field) {
    const auto length = readFramedLine(request, cursor, field);
    if (length > maximum || length > request.size() - cursor)
      throw std::invalid_argument("repo-owned-manifest-query-field-invalid");
    std::string value(reinterpret_cast<const char*>(request.data() + cursor), length);
    cursor += length;
    return value;
  };
  OwnedManifestQuery decoded;
  decoded.operationId = takeString(256, "operation-id");
  decoded.generation = readFramedLine(request, cursor, "generation");
  decoded.objectName = takeString(MAX_RANGE_OBJECT_NAME_BYTES, "object-name");
  decoded.dataPrefix = takeString(MAX_RANGE_OBJECT_NAME_BYTES, "data-prefix");
  decoded.expectedSize = readFramedLine(request, cursor, "payload-size");
  decoded.expectedSha256 = takeString(64, "payload-digest");
  decoded.storageBinding = RepoUserStorageBinding::fromJson(takeString(16U * 1024U, "binding"));
  decoded.manifestSha256 = takeString(64, "manifest-digest");
  if (cursor != request.size() || encodeOwnedManifestQuery(decoded) != request)
    throw std::invalid_argument("repo-owned-manifest-query-noncanonical");
  return decoded;
}

std::string
extractCommittedManifestOperationId(const std::string& statusJson)
{
  return extractJsonString(statusJson, "committedManifestOperationId");
}

} // namespace detail

RepoOperationStatus
parseOperationStatusJson(const std::string& statusJson)
{
  RepoOperationStatus status;
  status.operationId = extractJsonString(statusJson, "operationId");
  status.operation = extractJsonString(statusJson, "operation");
  status.state = extractJsonString(statusJson, "state");
  status.objectName = extractJsonString(statusJson, "objectName");
  status.message = extractJsonString(statusJson, "message");
  status.completedSegments = extractJsonUInt(statusJson, "completedSegments", 0);
  status.totalSegments = extractJsonUInt(statusJson, "totalSegments", 0);
  status.createdAtMs = extractJsonUInt(statusJson, "createdAtMs", 0);
  status.updatedAtMs = extractJsonUInt(statusJson, "updatedAtMs", 0);
  status.expiresAtMs = extractJsonUInt(statusJson, "expiresAtMs", 0);
  return status;
}

RepoObjectManifest
parseManifestJson(const std::string& manifestJson)
{
  RepoObjectManifest manifest;
  manifest.objectName = extractJsonString(manifestJson, "objectName");
  manifest.objectType = extractJsonString(manifestJson, "objectType");
  manifest.sha256 = extractJsonString(manifestJson, "sha256");
  manifest.size = extractJsonUInt(manifestJson, "size", 0);
  manifest.segmentCount = static_cast<uint32_t>(
    extractJsonUInt(manifestJson, "segmentCount", 1));
  manifest.replicationFactor = static_cast<uint32_t>(
    extractJsonUInt(manifestJson, "replicationFactor", 1));
  manifest.generation = extractJsonUInt(manifestJson, "generation", 0);
  const auto parentText = extractJsonString(manifestJson, "parentGeneration");
  (void)parentText;
  const std::string parentMarker = "\"parentGeneration\":";
  const auto parentStart = manifestJson.find(parentMarker);
  if (parentStart != std::string::npos) {
    const auto valueStart = parentStart + parentMarker.size();
    size_t valueEnd = valueStart;
    if (valueEnd < manifestJson.size() && manifestJson[valueEnd] == '-') {
      ++valueEnd;
    }
    while (valueEnd < manifestJson.size() &&
           manifestJson[valueEnd] >= '0' && manifestJson[valueEnd] <= '9') {
      ++valueEnd;
    }
    manifest.parentGeneration = std::stoll(
      manifestJson.substr(valueStart, valueEnd - valueStart));
  }
  manifest.writeConsistency = extractJsonString(manifestJson, "writeConsistency");
  if (manifest.writeConsistency.empty()) {
    manifest.writeConsistency = "ALL";
  }
  manifest.requiredWriteAcks = static_cast<uint32_t>(extractJsonUInt(
    manifestJson, "requiredWriteAcks",
    ndnsf_distributed_repo::requiredWriteAcks(
      manifest.replicationFactor,
      parseRepoWriteConsistency(manifest.writeConsistency))));
  manifest.operationId = extractJsonString(manifestJson, "operationId");
  manifest.lifecycleState = extractJsonString(manifestJson, "lifecycleState");
  manifest.dataReceiptId = extractJsonString(manifestJson, "dataReceiptId");
  manifest.dataReceiptRepoNode = extractJsonString(manifestJson, "dataReceiptRepoNode");
  manifest.dataReceiptProviderIdentity = extractJsonString(
    manifestJson, "dataReceiptProviderIdentity");
  manifest.dataReceiptCommittedAtMs = extractJsonUInt(
    manifestJson, "dataReceiptCommittedAtMs", 0);
  if (manifest.lifecycleState.empty()) {
    manifest.lifecycleState = "COMMITTED";
  }
  manifest.policyEpoch = extractJsonString(manifestJson, "policyEpoch");
  manifest.publicationIdentity = extractJsonString(manifestJson, "publicationIdentity");
  manifest.protectionEpoch = extractJsonString(manifestJson, "protectionEpoch");
  manifest.keyReferenceId = extractJsonString(manifestJson, "keyReferenceId");
  manifest.keyReferenceVersion = extractJsonString(manifestJson, "keyReferenceVersion");
  manifest.ciphertextManifestDigest = extractJsonString(
    manifestJson, "ciphertextManifestDigest");
  manifest.servingLocator = extractJsonString(manifestJson, "servingLocator");
  manifest.contentDigest = extractJsonString(manifestJson, "contentDigest");
  manifest.plaintextSize = extractJsonUInt(manifestJson, "plaintextSize", 0);
  manifest.replicaNodes = extractJsonStringArray(manifestJson, "replicaNodes");
  manifest.confirmedReplicaNodes = extractJsonStringArray(
    manifestJson, "confirmedReplicaNodes");
  if (manifest.confirmedReplicaNodes.empty()) {
    manifest.confirmedReplicaNodes = manifest.replicaNodes;
  }
  manifest.packetNames = extractJsonStringArray(manifestJson, "packetNames");
  manifest.packetOffsets = extractJsonUIntArray(manifestJson, "packetOffsets");
  manifest.envelopeBytes = extractJsonUInt(manifestJson, "envelopeBytes", 0);
  manifest.dataPrefix = extractJsonString(manifestJson, "dataPrefix");
  return manifest;
}

RepoCatalogEntry
parseCatalogEntryJson(const std::string& entryJson)
{
  RepoCatalogEntry entry;
  const auto manifestJson = extractJsonObject(entryJson, "manifest");
  if (!manifestJson.empty()) {
    entry.manifest = parseManifestJson(manifestJson);
  }
  else {
    entry.manifest.objectName = extractJsonString(entryJson, "objectName");
    entry.manifest.objectType = extractJsonString(entryJson, "objectType");
    entry.manifest.sha256 = extractJsonString(entryJson, "manifestSha256");
    entry.manifest.size = extractJsonUInt(entryJson, "size", 0);
    entry.manifest.segmentCount = static_cast<uint32_t>(
      extractJsonUInt(entryJson, "segmentCount", 1));
    entry.manifest.replicaNodes = extractJsonStringArray(entryJson, "replicaNodes");
  }
  entry.sourceRepo = extractJsonString(entryJson, "sourceRepo");
  entry.repoMode = extractJsonString(entryJson, "repoMode");
  if (entry.repoMode.empty()) {
    entry.repoMode = "persistent";
  }
  entry.state = extractJsonString(entryJson, "state");
  if (entry.state.empty()) {
    entry.state = "AVAILABLE";
  }
  entry.catalogEpoch = extractJsonUInt(entryJson, "catalogEpoch", 0);
  return entry;
}

RepoCatalogStatus
parseCatalogStatusJson(const std::string& statusJson)
{
  RepoCatalogStatus status;
  status.repoNode = extractJsonString(statusJson, "repoNode");
  status.repoMode = extractJsonString(statusJson, "repoMode");
  if (status.repoMode.empty()) {
    status.repoMode = "persistent";
  }
  status.catalogEpoch = extractJsonUInt(statusJson, "catalogEpoch", 0);
  status.objectCount = extractJsonUInt(statusJson, "objectCount", 0);
  status.acceptsBackupReplica = extractJsonBool(statusJson, "acceptsBackupReplica", true);
  status.reconciliationRequired = extractJsonBool(
    statusJson, "reconciliationRequired", false);
  return status;
}

RepoCacheStatus
parseCacheStatusJson(const std::string& statusJson)
{
  RepoCacheStatus status;
  status.storageBackend = extractJsonString(statusJson, "storageBackend");
  status.authoritativeBackend = extractJsonString(statusJson, "authoritativeBackend");
  status.cachePolicy = extractJsonString(statusJson, "cachePolicy");
  status.budgetBytes = extractJsonUInt(statusJson, "budgetBytes", 0);
  status.usedBytes = extractJsonUInt(statusJson, "usedBytes", 0);
  status.entryCount = extractJsonUInt(statusJson, "entryCount", 0);
  status.hits = extractJsonUInt(statusJson, "hits", 0);
  status.misses = extractJsonUInt(statusJson, "misses", 0);
  status.admissions = extractJsonUInt(statusJson, "admissions", 0);
  status.evictions = extractJsonUInt(statusJson, "evictions", 0);
  status.invalidations = extractJsonUInt(statusJson, "invalidations", 0);
  status.oversizedBypasses = extractJsonUInt(statusJson, "oversizedBypasses", 0);
  status.backingReads = extractJsonUInt(statusJson, "backingReads", 0);
  status.backingWrites = extractJsonUInt(statusJson, "backingWrites", 0);
  status.reconciliationRequired = extractJsonBool(
    statusJson, "reconciliationRequired", false);
  return status;
}

RepoCatalogDelta
parseCatalogDeltaJson(const std::string& deltaJson)
{
  RepoCatalogDelta delta;
  delta.repoNode = extractJsonString(deltaJson, "repoNode");
  delta.repoMode = extractJsonString(deltaJson, "repoMode");
  if (delta.repoMode.empty()) {
    delta.repoMode = "persistent";
  }
  delta.sinceEpoch = extractJsonUInt(deltaJson, "sinceEpoch", 0);
  delta.catalogEpoch = extractJsonUInt(deltaJson, "catalogEpoch", 0);
  for (const auto& entryJson : extractJsonObjectArray(deltaJson, "entries")) {
    delta.entries.push_back(parseCatalogEntryJson(entryJson));
  }
  return delta;
}

std::vector<RepoObjectManifest>
parseInventoryJson(const std::string& inventoryJson)
{
  std::vector<RepoObjectManifest> manifests;
  size_t depth = 0;
  size_t objectStart = std::string::npos;
  bool inString = false;
  bool escaping = false;

  for (size_t i = 0; i < inventoryJson.size(); ++i) {
    const char ch = inventoryJson[i];
    if (inString) {
      if (escaping) {
        escaping = false;
      }
      else if (ch == '\\') {
        escaping = true;
      }
      else if (ch == '"') {
        inString = false;
      }
      continue;
    }

    if (ch == '"') {
      inString = true;
      continue;
    }
    if (ch == '{') {
      if (depth == 0) {
        objectStart = i;
      }
      ++depth;
      continue;
    }
    if (ch == '}') {
      if (depth == 0) {
        throw std::invalid_argument("repo inventory JSON has unmatched object close");
      }
      --depth;
      if (depth == 0 && objectStart != std::string::npos) {
        manifests.push_back(
          parseManifestJson(inventoryJson.substr(objectStart, i - objectStart + 1)));
        objectStart = std::string::npos;
      }
    }
  }

  if (depth != 0 || inString) {
    throw std::invalid_argument("repo inventory JSON is truncated");
  }
  return manifests;
}

std::string
encodeInventory(const std::vector<RepoObjectManifest>& manifests)
{
  std::ostringstream os;
  os << "[";
  for (size_t i = 0; i < manifests.size(); ++i) {
    if (i != 0) {
      os << ",";
    }
    os << manifests[i].toJson();
  }
  os << "]";
  return os.str();
}

} // namespace ndnsf_distributed_repo
