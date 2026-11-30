#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-partition.hpp"

#include <stdexcept>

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
  const auto base = totalBytes / parts;
  for (std::uint64_t index = 0; index < parts; ++index) {
    const auto bytes = index + 1 == parts ? totalBytes - base * index : base;
    require(bytes <= maxPartBytes, "a part exceeds the material limit");
    plan.partBytes.push_back(bytes);
  }
  return plan;
}

} // namespace ndnsf::di
