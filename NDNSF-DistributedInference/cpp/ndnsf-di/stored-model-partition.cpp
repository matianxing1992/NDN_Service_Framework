#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-partition.hpp"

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
  const auto parts = (totalBytes + maxPartBytes - 1) / maxPartBytes;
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
    if (currentBytes + bytes > maxPartBytes) {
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
