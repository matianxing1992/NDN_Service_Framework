#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_CAPACITY_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_CAPACITY_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace ndnsf::di::deepseek {

/** One node's admission request for a multi-rank/host-Engram geometry (T24). */
struct DeepSeekV41NodeCapacityRequest
{
  /** Per-rank requirements of the node's providers (worst rank is charged). */
  std::vector<NativeRoleResourceRequirement> ranks;
  /** Distinct host-resident tables this node must map once each. */
  std::uint64_t hostTableCount = 0;
  std::uint64_t hostTableBytes = 0;
  std::uint64_t deviceCount = 0;
  std::uint64_t deviceBytes = 0;
  std::uint64_t hostRamBytes = 0;
};

/** Node-level admission result; a failure code names the first exceeded bound. */
struct DeepSeekV41NodeCapacityResult
{
  bool admitted = false;
  std::string failureCode;
  std::uint64_t worstRankDeviceBytes = 0;
  std::uint64_t totalDeviceBytes = 0;
  std::uint64_t hostTableBytes = 0;
};

/** Evaluate one node's capacity from the already-computed per-rank resource
 *  requirements (the same peak the native admission charges a device) plus the
 *  host-resident table bytes.
 *
 *  Same-table providers on one node map one physical copy; each distinct table
 *  counts once (`hostTableCount * hostTableBytes`). A missing device per rank,
 *  a rank peak above the device memory, the node device total above the node's
 *  devices, or the host tables above host RAM fails closed with the first bound.
 */
DeepSeekV41NodeCapacityResult
nativeEvaluateDeepSeekNodeCapacity(const DeepSeekV41NodeCapacityRequest& request);

} // namespace ndnsf::di::deepseek

#endif // NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_CAPACITY_HPP
