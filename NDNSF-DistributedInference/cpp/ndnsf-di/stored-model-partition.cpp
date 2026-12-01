#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-partition.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <stdexcept>
#include <string>

namespace ndnsf::di {
namespace {

void
require(bool condition, const std::string& message)
{
  if (!condition)
    throw std::invalid_argument("stored model partition: " + message);
}

} // namespace

NativeStoredModelPartitionPlan
nativePlanStoredModelPartition(std::uint64_t totalBytes, std::uint64_t maxPartBytes,
                               std::uint64_t minimumParts)
{
  require(totalBytes > 0, "the model has no bytes");
  require(maxPartBytes > 0, "the part limit is zero");
  require(minimumParts > 0, "the minimum part count is zero");
  // Compute the ceiling division without `total + limit - 1`, which overflows
  // for large but valid 64-bit inputs.
  const auto parts = totalBytes / maxPartBytes + (totalBytes % maxPartBytes != 0 ? 1 : 0);
  require(parts >= minimumParts,
          "the part limit admits " + std::to_string(parts) + " parts, below the required " +
          std::to_string(minimumParts));
  NativeStoredModelPartitionPlan plan;
  plan.totalBytes = totalBytes;
  plan.maxPartBytes = maxPartBytes;
  // Spread the remainder over the first parts so no part exceeds the limit
  // (putting it all on the last part would reject feasible inputs such as 14/4).
  const auto base = totalBytes / parts;
  const auto remainder = totalBytes % parts;
  for (std::uint64_t index = 0; index < parts; ++index) {
    const auto bytes = base + (index < remainder ? 1 : 0);
    require(bytes <= maxPartBytes, "a part exceeds the material limit");
    plan.partBytes.push_back(bytes);
  }
  return plan;
}

void
nativeValidateStoredModelPartitionCoverage(
  const NativeStoredModelObjectPartitionPlan& plan,
  const std::vector<std::vector<std::string>>& objectIdsByPart,
  const std::map<std::string, std::uint64_t>& objectBytes,
  const std::map<std::string, std::string>& expectedPartByObject)
{
  require(plan.partBytes.size() == objectIdsByPart.size(),
          "the coverage part count differs from the publication plan");
  require(plan.objectsPerPart.size() == objectIdsByPart.size(),
          "the coverage object counts are incomplete");
  std::set<std::string> covered;
  for (std::size_t index = 0; index < objectIdsByPart.size(); ++index) {
    std::uint64_t partBytes = 0;
    for (const auto& id : objectIdsByPart.at(index)) {
      const auto bytes = objectBytes.find(id);
      require(bytes != objectBytes.end(), "object '" + id + "' has no sealed byte size");
      require(covered.insert(id).second, "object '" + id + "' appears in two parts");
      if (!expectedPartByObject.empty()) {
        const auto owner = expectedPartByObject.find(id);
        require(owner != expectedPartByObject.end(), "object '" + id + "' has no declared owner");
        require(owner->second == std::to_string(index + 1),
                "object '" + id + "' belongs to another part");
      }
      partBytes += bytes->second;
    }
    require(plan.objectsPerPart.at(index) == objectIdsByPart.at(index).size(),
            "part " + std::to_string(index) + " object count differs from its ids");
    require(plan.partBytes.at(index) == partBytes,
            "part " + std::to_string(index) + " bytes differ from its object sizes");
  }
  require(covered.size() == objectBytes.size(),
          "the partition does not cover every sealed object");
  if (!expectedPartByObject.empty())
    require(expectedPartByObject.size() == objectBytes.size(),
            "the declared ownership does not cover every sealed object");
}

void
nativeValidateStoredModelPartitionAgainstManifest(
  const NativeStoredModelObjectPartitionPlan& plan,
  const NativeStoredModelManifest& manifest)
{
  nativeValidateStoredModelManifest(manifest);
  require(plan.partBytes.size() == manifest.parts.size(),
          "the publication plan part count differs from the manifest");
  require(plan.objectsPerPart.size() == manifest.parts.size(),
          "the publication plan object counts are incomplete");
  for (std::size_t index = 0; index < manifest.parts.size(); ++index) {
    const auto& part = manifest.parts.at(index);
    require(plan.partBytes.at(index) <= part.materialBytes,
            "part '" + part.partId + "' exceeds its declared material budget");
    if (part.objectCount != 0)
      require(plan.objectsPerPart.at(index) == part.objectCount,
              "part '" + part.partId + "' object count differs from the manifest");
  }
}

std::vector<std::vector<std::string>>
nativePlanStoredModelObjectParts(const NativeStoredModelManifest& manifest,
                                 const std::vector<NativeStoredModelObjectPlacement>& objects)
{
  nativeValidateStoredModelManifest(manifest);
  require(!objects.empty(), "there is no object to place");
  std::vector<std::vector<std::string>> idsByPart(manifest.parts.size());
  std::map<std::string, std::uint64_t> bytesByPart;
  std::set<std::string> placed;
  for (const auto& object : objects) {
    require(!object.objectId.empty(), "an object has no identifier");
    require(placed.insert(object.objectId).second, "object '" + object.objectId + "' appears twice");
    require(object.bytes > 0, "object '" + object.objectId + "' has no byte size");
    std::size_t matched = manifest.parts.size();
    for (std::size_t index = 0; index < manifest.parts.size(); ++index) {
      const auto& part = manifest.parts[index];
      const bool covers = std::any_of(part.covers.begin(), part.covers.end(),
        [&] (const auto& cover) {
          return std::find(object.covers.begin(), object.covers.end(), cover) !=
                 object.covers.end();
        });
      if (!covers)
        continue;
      require(matched == manifest.parts.size(),
              "object '" + object.objectId + "' is covered by more than one part");
      matched = index;
    }
    require(matched < manifest.parts.size(),
            "object '" + object.objectId + "' is not covered by any part");
    idsByPart.at(matched).push_back(object.objectId);
    bytesByPart[manifest.parts.at(matched).partId] += object.bytes;
  }
  // Build the byte plan from the actual objects and enforce the declared budgets.
  NativeStoredModelObjectPartitionPlan plan;
  std::map<std::string, std::uint64_t> objectBytes;
  for (const auto& object : objects) objectBytes.emplace(object.objectId, object.bytes);
  for (std::size_t index = 0; index < manifest.parts.size(); ++index) {
    const auto& part = manifest.parts[index];
    const auto bytes = bytesByPart[part.partId];
    require(!idsByPart.at(index).empty(),
            "part '" + part.partId + "' receives no object");
    require(bytes <= part.materialBytes,
            "part '" + part.partId + "' exceeds its declared material budget");
    plan.partBytes.push_back(bytes);
    plan.objectsPerPart.push_back(idsByPart.at(index).size());
  }
  nativeValidateStoredModelPartitionCoverage(plan, idsByPart, objectBytes,
    [&] {
      std::map<std::string, std::string> ownership;
      for (std::size_t index = 0; index < idsByPart.size(); ++index)
        for (const auto& id : idsByPart.at(index))
          ownership.emplace(id, manifest.parts.at(index).partId);
      return ownership;
    }());
  return idsByPart;
}

NativeStoredModelObjectPartitionPlan
nativePlanStoredModelPartitionByObjects(const std::vector<std::uint64_t>& objectBytes,
                                        std::uint64_t maxPartBytes,
                                        std::uint64_t minimumParts)
{
  require(!objectBytes.empty(), "the model has no object");
  require(maxPartBytes > 0, "the part limit is zero");
  require(minimumParts > 0, "the minimum part count is zero");
  NativeStoredModelObjectPartitionPlan plan;
  plan.totalObjects = objectBytes.size();
  std::uint64_t currentBytes = 0;
  std::uint64_t currentObjects = 0;
  for (const auto bytes : objectBytes) {
    require(bytes > 0, "an object has no bytes");
    require(bytes <= maxPartBytes, "an object exceeds the material limit");
    // Unsigned-safe: currentBytes is always <= maxPartBytes here, so compare
    // against the remaining room instead of summing two large values.
    if (bytes > maxPartBytes - currentBytes) {
      plan.partBytes.push_back(currentBytes);
      plan.objectsPerPart.push_back(currentObjects);
      currentBytes = 0;
      currentObjects = 0;
    }
    currentBytes += bytes;
    ++currentObjects;
  }
  plan.partBytes.push_back(currentBytes);
  plan.objectsPerPart.push_back(currentObjects);
  require(plan.partBytes.size() >= minimumParts,
          "the object grouping needs " + std::to_string(plan.partBytes.size()) +
          " parts, below the required " + std::to_string(minimumParts));
  return plan;
}

} // namespace ndnsf::di
