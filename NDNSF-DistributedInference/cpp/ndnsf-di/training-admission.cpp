#include "NDNSF-DistributedInference/cpp/ndnsf-di/training.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/placement-host-memory.hpp"

#include <limits>
#include <stdexcept>

namespace ndnsf::di {

NativeTrainingChargeV1
nativeTrainingRoleCharge(const NativeSelectionRoleV3& role)
{
  if (!role.trainingBinding)
    throw std::invalid_argument("role has no training binding");
  const auto increment = trainingResourceIncrementForRole(*role.trainingBinding);
  if (increment.trainingHostBytes == 0 || increment.trainingStagingBytes == 0 ||
      increment.trainingStagingBytes > increment.trainingHostBytes)
    throw std::invalid_argument("training resource increment is inconsistent");
  return {increment.trainingHostBytes, increment.trainingStagingBytes};
}

std::optional<NativeTrainingChargeV1>
nativeTrainingRoleTotalCharge(const NativeSelectionRoleV3& role, std::string_view backend)
{
  const auto host = detail::roleHostMemoryBytes(role.maxSourceBytes, role.maxAssembledBytes,
                                                backend, role.requiredDeviceMemoryMb);
  if (!host)
    return std::nullopt;
  std::uint64_t totalHost = *host;
  std::uint64_t totalStaging = role.maxAssembledBytes;
  if (role.trainingBinding) {
    const auto increment = nativeTrainingRoleCharge(role);
    if (totalHost > std::numeric_limits<std::uint64_t>::max() - increment.hostBytes ||
        totalStaging > std::numeric_limits<std::uint64_t>::max() - increment.stagingBytes)
      throw std::overflow_error("training role resource charge overflows uint64");
    totalHost += increment.hostBytes;
    totalStaging += increment.stagingBytes;
  }
  if (totalStaging > totalHost)
    totalHost = totalStaging;
  return NativeTrainingChargeV1{totalHost, totalStaging};
}

} // namespace ndnsf::di
