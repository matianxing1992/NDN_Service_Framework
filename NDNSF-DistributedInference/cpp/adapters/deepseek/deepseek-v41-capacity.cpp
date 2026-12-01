#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-capacity.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>

namespace ndnsf::di::deepseek {
namespace {

DeepSeekV41NodeCapacityResult
reject(const std::string& code)
{
  DeepSeekV41NodeCapacityResult result;
  result.admitted = false;
  result.failureCode = code;
  return result;
}

} // namespace

DeepSeekV41NodeCapacityResult
nativeEvaluateDeepSeekNodeCapacity(const DeepSeekV41NodeCapacityRequest& request)
{
  if (request.ranks.empty())
    throw std::invalid_argument("deepseek v41 capacity: the node has no rank");
  if (request.deviceCount == 0 || request.deviceBytes == 0 || request.hostRamBytes == 0)
    throw std::invalid_argument("deepseek v41 capacity: the node bounds are incomplete");
  if (request.ranks.size() > request.deviceCount)
    return reject("CAPACITY_INSUFFICIENT_DEVICES");
  if (request.hostTableCount > 0 && request.hostTableBytes == 0)
    return reject("CAPACITY_HOST_TABLE_INVALID");
  if (request.hostTableCount == 0 && request.hostTableBytes != 0)
    return reject("CAPACITY_HOST_TABLE_INVALID");

  if (request.hostTableCount > 0 && request.hostTableBytes >
      std::numeric_limits<std::uint64_t>::max() / request.hostTableCount)
    throw std::invalid_argument("deepseek v41 capacity: host table bytes overflow");
  DeepSeekV41NodeCapacityResult result;
  result.hostTableBytes = request.hostTableBytes * request.hostTableCount;
  for (const auto& rank : request.ranks) {
    try {
      rank.validate();
    }
    catch (const std::exception&) {
      return reject("CAPACITY_RANK_BUDGET_INCOMPLETE");
    }
    const auto peak = rank.estimatedPeakDeviceBytesWithCollectives();
    if (!peak)
      return reject("CAPACITY_RANK_BUDGET_INCOMPLETE");
    result.worstRankDeviceBytes = std::max(result.worstRankDeviceBytes, *peak);
    if (*peak > std::numeric_limits<std::uint64_t>::max() - result.totalDeviceBytes)
      return reject("CAPACITY_TOTAL_DEVICE_BYTES_OVERFLOW");
    result.totalDeviceBytes += *peak;
  }
  if (result.worstRankDeviceBytes > request.deviceBytes)
    return reject("CAPACITY_DEVICE_RANK_OVER_BUDGET");
  if (result.hostTableBytes > request.hostRamBytes)
    return reject("CAPACITY_HOST_RAM_OVER_BUDGET");
  result.admitted = true;
  return result;
}

} // namespace ndnsf::di::deepseek
