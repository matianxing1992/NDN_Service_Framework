#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-manifest.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <limits>
#include <set>
#include <sstream>

namespace ndnsf::di {
namespace {

constexpr std::size_t MAX_PARTS = 4096;

void
fail(const std::string& code, const std::string& detail)
{
  throw StoredModelManifestError(code + ": " + detail);
}

bool
isHex(char value)
{
  return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f');
}

bool
isDigest(const std::string& value)
{
  static const std::string prefix = "sha256:";
  if (value.size() != prefix.size() + 64 || value.compare(0, prefix.size(), prefix) != 0)
    return false;
  return std::all_of(value.begin() + prefix.size(), value.end(), isHex);
}

void
requireDigest(const std::string& value, const std::string& code)
{
  if (!isDigest(value))
    fail(code, "not a sha256 digest");
}

bool
canonicalDecimal(const std::string& value, std::uint32_t& number)
{
  if (value.empty() || (value.size() > 1 && value[0] == '0'))
    return false;
  std::uint32_t result = 0;
  for (char c : value) {
    if (!std::isdigit(static_cast<unsigned char>(c)))
      return false;
    const std::uint32_t digit = static_cast<std::uint32_t>(c - '0');
    if (result > (std::numeric_limits<std::uint32_t>::max() - digit) / 10)
      return false;
    result = result * 10 + digit;
  }
  number = result;
  return true;
}

void
requireName(const ndn::Name& name, const std::string& code)
{
  if (name.empty())
    fail(code, "empty Name");
}

void
requirePublishableName(const ndn::Name& name, const std::string& code)
{
  requireName(name, code);
  for (const auto& component : name) {
    if (component.value_size() > 1024)
      fail(code, "Name component exceeds 1024 bytes");
  }
}

const NativeJson&
requireObject(const NativeJson& parent, const std::string& key, const std::string& code)
{
  const auto found = parent.find(key);
  if (found == parent.end())
    fail(code, "missing field '" + key + "'");
  if (!found->is_object())
    fail(code, "field '" + key + "' is not an object");
  return *found;
}

const NativeJson&
requireArray(const NativeJson& parent, const std::string& key, const std::string& code)
{
  const auto found = parent.find(key);
  if (found == parent.end())
    fail(code, "missing field '" + key + "'");
  if (!found->is_array())
    fail(code, "field '" + key + "' is not an array");
  return *found;
}

std::string
requireString(const NativeJson& parent, const std::string& key, const std::string& code)
{
  const auto found = parent.find(key);
  if (found == parent.end())
    fail(code, "missing field '" + key + "'");
  if (!found->is_string())
    fail(code, "field '" + key + "' is not a string");
  return found->get<std::string>();
}

std::uint64_t
requireUnsigned(const NativeJson& parent, const std::string& key, const std::string& code)
{
  const auto found = parent.find(key);
  if (found == parent.end())
    fail(code, "missing field '" + key + "'");
  if (!found->is_number_unsigned())
    fail(code, "field '" + key + "' is not an unsigned integer");
  return found->get<std::uint64_t>();
}

void
requireExactKeys(const NativeJson& value, const std::string& context,
                 std::initializer_list<const char*> allowed)
{
  std::set<std::string> expected;
  for (const char* key : allowed) expected.insert(key);
  for (auto it = value.begin(); it != value.end(); ++it) {
    if (expected.count(it.key()) == 0)
      fail("DI_STORED_MANIFEST_UNKNOWN_FIELD", context + " has unexpected field '" + it.key() + "'");
  }
}

ndn::Name
requireNameField(const NativeJson& parent, const std::string& key, const std::string& code)
{
  const auto uri = requireString(parent, key, code);
  try {
    return ndn::Name(uri);
  }
  catch (const std::exception&) {
    fail(code, "field '" + key + "' is not a valid Name URI");
  }
  return {};
}

bool
coverValueMatchesRole(const std::string& value, const std::string& role)
{
  if (value == role)
    return true;
  if (value.size() <= role.size() || value.compare(0, role.size(), role) != 0)
    return false;
  const char separator = value[role.size()];
  return separator == '/' || separator == '#' || separator == '@';
}

bool
coverMatchesRole(const std::string& cover, const std::string& role)
{
  if (coverValueMatchesRole(cover, role))
    return true;
  const auto colon = cover.find(':');
  if (colon == std::string::npos || colon + 1 >= cover.size())
    return false;
  return coverValueMatchesRole(cover.substr(colon + 1), role);
}

std::vector<std::string>
uniqueRoles(const NativeStoredModelManifest& manifest)
{
  std::vector<std::string> roles;
  std::set<std::string> seen;
  for (const auto& part : manifest.parts)
    for (const auto& cover : part.covers)
      if (seen.insert(cover).second)
        roles.push_back(cover);
  return roles;
}

NativeStoredModelManifestCoverage
computedCoverage(const NativeStoredModelManifest& manifest)
{
  NativeStoredModelManifestCoverage coverage;
  for (const auto& part : manifest.parts) {
    coverage.objectCount += part.objectCount;
    coverage.materialBytes += part.materialBytes;
  }
  coverage.roles = uniqueRoles(manifest);
  return coverage;
}

ndn::Name
partProducer(const NativeStoredModelManifest& manifest, const NativeStoredModelPart& part)
{
  return part.producer.empty() ? manifest.producer : part.producer;
}

NativeJson
encodeCoverage(const NativeStoredModelManifestCoverage& coverage)
{
  NativeJson roles = NativeJson::array();
  for (const auto& role : coverage.roles) roles.push_back(role);
  NativeJson rankCoverage = NativeJson::array();
  for (const auto& rank : coverage.rankCoverage) rankCoverage.push_back(rank);
  NativeJson missing = NativeJson::array();
  for (const auto& item : coverage.missing) missing.push_back(item);
  return NativeJson{
    {"objectCount", coverage.objectCount},
    {"materialBytes", coverage.materialBytes},
    {"roles", std::move(roles)},
    {"rankCoverage", std::move(rankCoverage)},
    {"missing", std::move(missing)},
  };
}

NativeJson
encodePart(const NativeStoredModelManifest& manifest, const NativeStoredModelPart& part)
{
  NativeJson roleIds = NativeJson::array();
  for (const auto& cover : part.covers) roleIds.push_back(cover);
  NativeJson rankRanges = NativeJson::array();
  for (const auto& range : part.rankRanges) rankRanges.push_back(range);
  NativeJson objectIdRanges = NativeJson::array();
  for (const auto& range : part.objectIdRanges) objectIdRanges.push_back(range);
  return NativeJson{
    {"partId", static_cast<std::uint64_t>(std::stoul(part.partId))},
    {"producer", partProducer(manifest, part).toUri(ndn::name::UriFormat::CANONICAL)},
    {"rootName", part.root.toUri(ndn::name::UriFormat::CANONICAL)},
    {"rootWireDigest", part.rootWireDigest},
    {"materialBytes", part.materialBytes},
    {"objectCount", part.objectCount},
    {"bundleObjectMaxBytes", part.bundleObjectMaxBytes != 0 ? part.bundleObjectMaxBytes
                                                            : part.bundleBytes},
    {"coverageDigest", part.coverageDigest.empty() ? part.catalogDigest : part.coverageDigest},
    {"area", NativeJson{
      {"roleIds", std::move(roleIds)},
      {"rankRanges", std::move(rankRanges)},
      {"layerBegin", part.layerBegin},
      {"layerEnd", part.layerEnd},
      {"objectIdRanges", std::move(objectIdRanges)},
    }},
  };
}

NativeJson
manifestBody(const NativeStoredModelManifest& manifest)
{
  NativeJson parts = NativeJson::array();
  for (const auto& part : manifest.parts)
    parts.push_back(encodePart(manifest, part));
  const auto coverage = computedCoverage(manifest);
  return NativeJson{
    {"schema", STORED_MODEL_MANIFEST_SCHEMA},
    {"modelDigest", manifest.modelDigest},
    {"graphDigest", manifest.canonicalGraphDigest},
    {"initializerDigest", manifest.initializerDigest},
    {"sourceRevision", manifest.sourceRevision},
    {"partCount", static_cast<std::uint64_t>(manifest.parts.size() + 1)},
    {"coverage", encodeCoverage(coverage)},
    {"parts", std::move(parts)},
  };
}

} // namespace

void
nativeValidateStoredModelManifest(const NativeStoredModelManifest& manifest)
{
  requireDigest(manifest.modelDigest, "DI_STORED_MANIFEST_MODEL_DIGEST");
  requireDigest(manifest.canonicalGraphDigest, "DI_STORED_MANIFEST_GRAPH_DIGEST");
  requireDigest(manifest.initializerDigest, "DI_STORED_MANIFEST_INITIALIZER_DIGEST");
  if (manifest.sourceRevision.empty())
    fail("DI_STORED_MANIFEST_SOURCE_REVISION", "sourceRevision is empty");
  if (manifest.producer.empty())
    fail("DI_STORED_MANIFEST_PRODUCER", "producer is empty");
  if (manifest.parts.empty())
    fail("DI_STORED_MANIFEST_EMPTY", "manifest lists no weight part");
  if (manifest.parts.size() > MAX_PARTS)
    fail("DI_STORED_MANIFEST_TOO_MANY_PARTS", "manifest lists too many parts");

  std::set<std::string> covers;
  for (std::size_t index = 0; index < manifest.parts.size(); ++index) {
    const auto& part = manifest.parts[index];
    const std::string context = "part " + part.partId;
    std::uint32_t partId = 0;
    if (!canonicalDecimal(part.partId, partId))
      fail("DI_STORED_MANIFEST_PART_ID", context + " is not a canonical decimal identifier");
    if (partId == 0 || partId > MAX_PARTS)
      fail("DI_STORED_MANIFEST_PART_ID", context + " is out of range");
    if (partId != index + 1)
      fail("DI_STORED_MANIFEST_PART_ID", context + " is not contiguous from 1");
    requirePublishableName(part.root, "DI_STORED_MANIFEST_PART_ROOT:" + part.partId);
    requirePublishableName(part.manifest, "DI_STORED_MANIFEST_PART_MANIFEST:" + part.partId);
    requireDigest(part.rootWireDigest, "DI_STORED_MANIFEST_PART_WIRE:" + part.partId);
    requireDigest(part.catalogDigest, "DI_STORED_MANIFEST_PART_CATALOG:" + part.partId);
    // The wire has one coverage digest; an alias must not silently drop the
    // catalog digest on decode.
    if (!part.coverageDigest.empty()) {
      requireDigest(part.coverageDigest,
                    "DI_STORED_MANIFEST_PART_COVERAGE_DIGEST:" + part.partId);
      if (part.coverageDigest != part.catalogDigest)
        fail("DI_STORED_MANIFEST_PART_COVERAGE_DIGEST:" + part.partId,
             "coverage digest differs from the catalog digest");
    }
    const auto producer = partProducer(manifest, part);
    requirePublishableName(producer, "DI_STORED_MANIFEST_PART_PRODUCER:" + part.partId);
    if (!producer.isPrefixOf(part.root))
      fail("DI_STORED_MANIFEST_PART_PRODUCER:" + part.partId,
           "producer is not a prefix of the part root");
    if (part.materialBytes == 0 || part.materialBytes > STORED_MODEL_PART_MATERIAL_LIMIT)
      fail("DI_STORED_MANIFEST_PART_BUDGET:" + part.partId, "materialBytes outside the part budget");
    if (part.objectCount == 0 || part.objectCount > STORED_MODEL_PART_OBJECT_LIMIT)
      fail("DI_STORED_MANIFEST_PART_OBJECTS:" + part.partId, "objectCount outside the part budget");
    const auto bundleMax = part.bundleObjectMaxBytes != 0 ? part.bundleObjectMaxBytes
                                                          : part.bundleBytes;
    if (bundleMax == 0 || bundleMax > STORED_MODEL_PART_BUNDLE_LIMIT)
      fail("DI_STORED_MANIFEST_PART_BUNDLE:" + part.partId, "bundle limit outside the range");
    if (part.covers.empty())
      fail("DI_STORED_MANIFEST_PART_COVERAGE:" + part.partId, "part declares no coverage");
    for (const auto& cover : part.covers) {
      if (cover.empty())
        fail("DI_STORED_MANIFEST_PART_COVERAGE:" + part.partId, "empty coverage entry");
      if (!covers.insert(cover).second)
        fail("DI_STORED_MANIFEST_PART_COVERAGE:" + part.partId,
             "coverage '" + cover + "' is declared by more than one part");
    }
  }
  // A caller-provided coverage must agree with the weight parts it describes.
  const auto expected = computedCoverage(manifest);
  if (manifest.coverage.objectCount != 0 &&
      manifest.coverage.objectCount != expected.objectCount)
    fail("DI_STORED_MANIFEST_COVERAGE", "coverage objectCount differs from the parts");
  if (manifest.coverage.materialBytes != 0 &&
      manifest.coverage.materialBytes != expected.materialBytes)
    fail("DI_STORED_MANIFEST_COVERAGE", "coverage materialBytes differs from the parts");
  if (!manifest.coverage.roles.empty() && manifest.coverage.roles != expected.roles)
    fail("DI_STORED_MANIFEST_COVERAGE", "coverage roles differ from the parts");
}

std::string
nativeEncodeStoredModelManifest(const NativeStoredModelManifest& manifest)
{
  nativeValidateStoredModelManifest(manifest);
  auto body = manifestBody(manifest);
  const auto bodyBytes = nativeCanonicalJson(body);
  body["manifestDigest"] = nativePlanningDigest(bodyBytes);
  return nativeCanonicalJson(body);
}

NativeStoredModelManifest
nativeDecodeStoredModelManifest(const std::string& wire, std::size_t maxBytes)
{
  if (wire.size() > maxBytes)
    fail("DI_STORED_MANIFEST_OVERSIZED", "manifest exceeds the byte limit");
  NativeJson value;
  try {
    value = nativeParseJson(wire, 8);
  }
  catch (const std::exception& error) {
    fail("DI_STORED_MANIFEST_JSON", error.what());
  }
  if (!value.is_object())
    fail("DI_STORED_MANIFEST_JSON", "manifest is not an object");
  requireExactKeys(value, "manifest", {"schema", "modelDigest", "graphDigest",
                                       "initializerDigest", "sourceRevision", "partCount",
                                       "coverage", "parts", "manifestDigest"});
  if (requireString(value, "schema", "DI_STORED_MANIFEST_SCHEMA") != STORED_MODEL_MANIFEST_SCHEMA)
    fail("DI_STORED_MANIFEST_SCHEMA", "unsupported manifest schema");
  NativeStoredModelManifest manifest;
  manifest.modelDigest = requireString(value, "modelDigest", "DI_STORED_MANIFEST_FIELD");
  manifest.canonicalGraphDigest = requireString(value, "graphDigest", "DI_STORED_MANIFEST_FIELD");
  manifest.initializerDigest =
    requireString(value, "initializerDigest", "DI_STORED_MANIFEST_FIELD");
  manifest.sourceRevision = requireString(value, "sourceRevision", "DI_STORED_MANIFEST_FIELD");
  const auto& parts = requireArray(value, "parts", "DI_STORED_MANIFEST_FIELD");
  for (const auto& part : parts) {
    if (!part.is_object())
      fail("DI_STORED_MANIFEST_PART_INVALID", "part entry is not an object");
    requireExactKeys(part, "part", {"partId", "producer", "rootName", "rootWireDigest",
                                    "materialBytes", "objectCount", "bundleObjectMaxBytes",
                                    "coverageDigest", "area"});
    NativeStoredModelPart decoded;
    decoded.partId = std::to_string(requireUnsigned(part, "partId",
                                                   "DI_STORED_MANIFEST_PART_INVALID"));
    decoded.producer = requireNameField(part, "producer", "DI_STORED_MANIFEST_PART_INVALID");
    decoded.root = requireNameField(part, "rootName", "DI_STORED_MANIFEST_PART_INVALID");
    decoded.manifest = decoded.root;
    decoded.rootWireDigest = requireString(part, "rootWireDigest",
                                           "DI_STORED_MANIFEST_PART_INVALID");
    decoded.materialBytes = requireUnsigned(part, "materialBytes",
                                            "DI_STORED_MANIFEST_PART_INVALID");
    decoded.objectCount = requireUnsigned(part, "objectCount",
                                          "DI_STORED_MANIFEST_PART_INVALID");
    decoded.bundleObjectMaxBytes = requireUnsigned(part, "bundleObjectMaxBytes",
                                                   "DI_STORED_MANIFEST_PART_INVALID");
    decoded.bundleBytes = decoded.bundleObjectMaxBytes;
    decoded.coverageDigest = requireString(part, "coverageDigest",
                                           "DI_STORED_MANIFEST_PART_INVALID");
    decoded.catalogDigest = decoded.coverageDigest;
    const auto& area = requireObject(part, "area", "DI_STORED_MANIFEST_PART_INVALID");
    requireExactKeys(area, "area", {"roleIds", "rankRanges", "layerBegin", "layerEnd",
                                    "objectIdRanges"});
    const auto& roleIds = requireArray(area, "roleIds", "DI_STORED_MANIFEST_PART_INVALID");
    for (const auto& role : roleIds) {
      if (!role.is_string())
        fail("DI_STORED_MANIFEST_PART_INVALID", "roleIds entry is not a string");
      decoded.covers.push_back(role.get<std::string>());
    }
    const auto& rankRanges = requireArray(area, "rankRanges",
                                          "DI_STORED_MANIFEST_PART_INVALID");
    for (const auto& range : rankRanges) {
      if (!range.is_string())
        fail("DI_STORED_MANIFEST_PART_INVALID", "rankRanges entry is not a string");
      decoded.rankRanges.push_back(range.get<std::string>());
    }
    decoded.layerBegin = requireUnsigned(area, "layerBegin", "DI_STORED_MANIFEST_PART_INVALID");
    decoded.layerEnd = requireUnsigned(area, "layerEnd", "DI_STORED_MANIFEST_PART_INVALID");
    const auto& objectIdRanges = requireArray(area, "objectIdRanges",
                                              "DI_STORED_MANIFEST_PART_INVALID");
    for (const auto& range : objectIdRanges) {
      if (!range.is_string())
        fail("DI_STORED_MANIFEST_PART_INVALID", "objectIdRanges entry is not a string");
      decoded.objectIdRanges.push_back(range.get<std::string>());
    }
    manifest.parts.push_back(std::move(decoded));
  }
  if (manifest.parts.empty())
    fail("DI_STORED_MANIFEST_EMPTY", "manifest lists no weight part");
  manifest.producer = manifest.parts.front().producer;
  const auto partCount = requireUnsigned(value, "partCount", "DI_STORED_MANIFEST_FIELD");
  if (partCount != manifest.parts.size() + 1)
    fail("DI_STORED_MANIFEST_PART_COUNT", "partCount differs from the listed weight parts");
  const auto& coverage = requireObject(value, "coverage", "DI_STORED_MANIFEST_FIELD");
  requireExactKeys(coverage, "coverage", {"objectCount", "materialBytes", "roles",
                                          "rankCoverage", "missing"});
  manifest.coverage.objectCount = requireUnsigned(coverage, "objectCount",
                                                  "DI_STORED_MANIFEST_COVERAGE");
  manifest.coverage.materialBytes = requireUnsigned(coverage, "materialBytes",
                                                    "DI_STORED_MANIFEST_COVERAGE");
  const auto readStrings = [] (const NativeJson& parent, const char* key) {
    std::vector<std::string> result;
    const auto& array = requireArray(parent, key, "DI_STORED_MANIFEST_COVERAGE");
    for (const auto& item : array) {
      if (!item.is_string())
        fail("DI_STORED_MANIFEST_COVERAGE", "coverage entry is not a string");
      result.push_back(item.get<std::string>());
    }
    return result;
  };
  manifest.coverage.roles = readStrings(coverage, "roles");
  manifest.coverage.rankCoverage = readStrings(coverage, "rankCoverage");
  manifest.coverage.missing = readStrings(coverage, "missing");
  nativeValidateStoredModelManifest(manifest);
  // The self digest covers every field except itself; a mismatch means the
  // metadata was changed in transit or produced by another encoder.
  const auto expected = nativeStoredModelManifestDigest(manifest);
  if (requireString(value, "manifestDigest", "DI_STORED_MANIFEST_SELF_DIGEST") != expected)
    fail("DI_STORED_MANIFEST_SELF_DIGEST", "manifestDigest differs from the manifest body");
  return manifest;
}

std::string
nativeStoredModelManifestDigest(const NativeStoredModelManifest& manifest)
{
  nativeValidateStoredModelManifest(manifest);
  return nativePlanningDigest(nativeCanonicalJson(manifestBody(manifest)));
}

std::vector<std::string>
nativeStoredModelPartsForRole(const NativeStoredModelManifest& manifest, const std::string& role)
{
  std::vector<std::string> selected;
  if (role.empty())
    return selected;
  for (const auto& part : manifest.parts) {
    for (const auto& cover : part.covers) {
      if (coverMatchesRole(cover, role)) {
        selected.push_back(part.partId);
        break;
      }
    }
  }
  return selected;
}

} // namespace ndnsf::di
