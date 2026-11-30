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

NativeJson
encodePart(const NativeStoredModelPart& part)
{
  NativeJson covers = NativeJson::array();
  for (const auto& cover : part.covers)
    covers.push_back(cover);
  return NativeJson{
    {"partId", part.partId},
    {"root", part.root.toUri()},
    {"manifest", part.manifest.toUri()},
    {"rootWireDigest", part.rootWireDigest},
    {"catalogDigest", part.catalogDigest},
    {"materialBytes", part.materialBytes},
    {"objectCount", part.objectCount},
    {"bundleBytes", part.bundleBytes},
    {"covers", std::move(covers)},
  };
}

NativeStoredModelPart
decodePart(const NativeJson& value)
{
  if (!value.is_object())
    fail("DI_STORED_MANIFEST_PART_INVALID", "part entry is not an object");
  requireExactKeys(value, "part", {"partId", "root", "manifest", "rootWireDigest",
                                   "catalogDigest", "materialBytes", "objectCount",
                                   "bundleBytes", "covers"});
  NativeStoredModelPart part;
  part.partId = requireString(value, "partId", "DI_STORED_MANIFEST_PART_INVALID");
  part.root = requireNameField(value, "root", "DI_STORED_MANIFEST_PART_INVALID");
  part.manifest = requireNameField(value, "manifest", "DI_STORED_MANIFEST_PART_INVALID");
  part.rootWireDigest = requireString(value, "rootWireDigest", "DI_STORED_MANIFEST_PART_INVALID");
  part.catalogDigest = requireString(value, "catalogDigest", "DI_STORED_MANIFEST_PART_INVALID");
  part.materialBytes = requireUnsigned(value, "materialBytes", "DI_STORED_MANIFEST_PART_INVALID");
  part.objectCount = requireUnsigned(value, "objectCount", "DI_STORED_MANIFEST_PART_INVALID");
  part.bundleBytes = requireUnsigned(value, "bundleBytes", "DI_STORED_MANIFEST_PART_INVALID");
  const auto& covers = requireArray(value, "covers", "DI_STORED_MANIFEST_PART_INVALID");
  for (const auto& cover : covers) {
    if (!cover.is_string())
      fail("DI_STORED_MANIFEST_PART_INVALID", "cover entry is not a string");
    part.covers.push_back(cover.get<std::string>());
  }
  return part;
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

} // namespace

void
nativeValidateStoredModelManifest(const NativeStoredModelManifest& manifest)
{
  requireDigest(manifest.modelDigest, "DI_STORED_MANIFEST_MODEL_DIGEST");
  requireDigest(manifest.canonicalGraphDigest, "DI_STORED_MANIFEST_GRAPH_DIGEST");
  requireDigest(manifest.initializerDigest, "DI_STORED_MANIFEST_INITIALIZER_DIGEST");
  requireDigest(manifest.metaRootWireDigest, "DI_STORED_MANIFEST_META_WIRE_DIGEST");
  if (manifest.modelKey.empty())
    fail("DI_STORED_MANIFEST_MODEL_KEY", "modelKey is empty");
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
    if (part.materialBytes == 0 || part.materialBytes > STORED_MODEL_PART_MATERIAL_LIMIT)
      fail("DI_STORED_MANIFEST_PART_BUDGET:" + part.partId, "materialBytes outside the part budget");
    if (part.objectCount == 0 || part.objectCount > STORED_MODEL_PART_OBJECT_LIMIT)
      fail("DI_STORED_MANIFEST_PART_OBJECTS:" + part.partId, "objectCount outside the part budget");
    if (part.bundleBytes == 0 || part.bundleBytes > STORED_MODEL_PART_BUNDLE_LIMIT)
      fail("DI_STORED_MANIFEST_PART_BUNDLE:" + part.partId, "bundleBytes outside the bundle limit");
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
}

std::string
nativeEncodeStoredModelManifest(const NativeStoredModelManifest& manifest)
{
  nativeValidateStoredModelManifest(manifest);
  NativeJson parts = NativeJson::array();
  for (const auto& part : manifest.parts)
    parts.push_back(encodePart(part));
  NativeJson value{
    {"schema", STORED_MODEL_MANIFEST_SCHEMA},
    {"modelDigest", manifest.modelDigest},
    {"canonicalGraphDigest", manifest.canonicalGraphDigest},
    {"initializerDigest", manifest.initializerDigest},
    {"modelKey", manifest.modelKey},
    {"metaRootWireDigest", manifest.metaRootWireDigest},
    {"parts", std::move(parts)},
  };
  return nativeCanonicalJson(value);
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
  requireExactKeys(value, "manifest", {"schema", "modelDigest", "canonicalGraphDigest",
                                       "initializerDigest", "modelKey", "metaRootWireDigest",
                                       "parts"});
  if (requireString(value, "schema", "DI_STORED_MANIFEST_SCHEMA") != STORED_MODEL_MANIFEST_SCHEMA)
    fail("DI_STORED_MANIFEST_SCHEMA", "unsupported manifest schema");
  NativeStoredModelManifest manifest;
  manifest.modelDigest = requireString(value, "modelDigest", "DI_STORED_MANIFEST_FIELD");
  manifest.canonicalGraphDigest =
    requireString(value, "canonicalGraphDigest", "DI_STORED_MANIFEST_FIELD");
  manifest.initializerDigest =
    requireString(value, "initializerDigest", "DI_STORED_MANIFEST_FIELD");
  manifest.modelKey = requireString(value, "modelKey", "DI_STORED_MANIFEST_FIELD");
  manifest.metaRootWireDigest =
    requireString(value, "metaRootWireDigest", "DI_STORED_MANIFEST_FIELD");
  const auto& parts = requireArray(value, "parts", "DI_STORED_MANIFEST_FIELD");
  for (const auto& part : parts)
    manifest.parts.push_back(decodePart(part));
  nativeValidateStoredModelManifest(manifest);
  return manifest;
}

std::string
nativeStoredModelManifestDigest(const NativeStoredModelManifest& manifest)
{
  return nativePlanningDigest(nativeEncodeStoredModelManifest(manifest));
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
