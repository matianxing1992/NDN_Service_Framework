#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-kernel-admission.hpp"

#include <algorithm>
#include <set>

namespace ndnsf::di::deepseek {
namespace {

bool
isDigest(const std::string& value)
{
  if (value.size() != 71 || value.compare(0, 7, "sha256:") != 0)
    return false;
  return std::all_of(value.begin() + 7, value.end(), [](char character) {
    return (character >= '0' && character <= '9') || (character >= 'a' && character <= 'f');
  });
}

DeepSeekV41KernelAdmission
reject(const std::string& code)
{
  DeepSeekV41KernelAdmission admission;
  admission.admitted = false;
  admission.failureCode = code;
  return admission;
}

} // namespace

DeepSeekV41KernelAdmission
nativeAdmitProviderKernelAbi(const std::vector<DeepSeekV41KernelAbi>& abis,
                             const std::map<std::string, DeepSeekV41KernelKind>& opTypeToKind,
                             const std::vector<std::string>& observedOpTypes,
                             const DeepSeekV41ProviderKernelIdentity& provider,
                             const DeepSeekV41ExpectedKernelIdentity& expected)
{
  const auto coverage = nativeKernelCoverage(abis, opTypeToKind, observedOpTypes);
  DeepSeekV41KernelAdmission admission;
  admission.uncoveredOpTypes = coverage.uncoveredOpTypes;
  if (!coverage.uncoveredOpTypes.empty()) {
    admission.failureCode = "KERNEL_ABI_UNCOVERED_OP";
    return admission;
  }
  if (observedOpTypes.empty())
    return reject("KERNEL_ABI_EMPTY_OBSERVED_GRAPH");
  if (!isDigest(provider.libraryDigest) || !isDigest(expected.libraryDigest))
    return reject("KERNEL_ABI_LIBRARY_DIGEST_INVALID");
  if (provider.libraryDigest != expected.libraryDigest)
    return reject("KERNEL_ABI_LIBRARY_DIGEST_MISMATCH");
  if (provider.buildId.empty())
    return reject("KERNEL_ABI_BUILD_ID_MISSING");
  if (provider.cudaDriverVersion.empty())
    return reject("KERNEL_ABI_DRIVER_VERSION_MISSING");
  if (provider.cudaArchs.empty() || expected.cudaArchs.empty())
    return reject("KERNEL_ABI_CUDA_ARCH_MISSING");
  bool compatible = false;
  for (const auto& arch : provider.cudaArchs) {
    if (std::find(expected.cudaArchs.begin(), expected.cudaArchs.end(), arch) !=
        expected.cudaArchs.end()) {
      compatible = true;
      break;
    }
  }
  if (!compatible)
    return reject("KERNEL_ABI_CUDA_ARCH_INCOMPATIBLE");
  admission.admitted = true;
  return admission;
}

} // namespace ndnsf::di::deepseek
