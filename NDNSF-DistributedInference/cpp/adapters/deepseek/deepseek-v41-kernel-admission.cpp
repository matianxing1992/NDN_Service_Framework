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

std::vector<std::string>
nativeRequiredCustomOpDomains(const std::vector<DeepSeekV41KernelAbi>& abis)
{
  std::set<std::string> domains;
  for (const auto& abi : abis) {
    abi.validate();
    const auto separator = abi.opType.find("::");
    if (separator == std::string::npos || separator == 0 ||
        separator + 2 >= abi.opType.size())
      throw std::invalid_argument(
        "deepseek v41 kernel admission: opType is not 'domain::op'");
    domains.insert(abi.opType.substr(0, separator));
  }
  return std::vector<std::string>(domains.begin(), domains.end());
}

void
nativeAttachKernelAbiCustomOps(NativeModelRunnerSpec& spec,
                               const std::vector<DeepSeekV41KernelAbi>& abis)
{
  spec.requiredCustomOpDomains = nativeRequiredCustomOpDomains(abis);
  std::set<std::string> opTypes;
  for (const auto& abi : abis) {
    if (!abi.opType.empty()) opTypes.insert(abi.opType);
  }
  spec.requiredCustomOpTypes.assign(opTypes.begin(), opTypes.end());
}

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
  // The observed op type must be exactly the op type the admitted ABI declares:
  // an external kind mapping alone must not let a different operator pass.
  for (const auto& opType : observedOpTypes) {
    const auto kind = opTypeToKind.at(opType);
    const auto abi = std::find_if(abis.begin(), abis.end(),
                                 [kind] (const DeepSeekV41KernelAbi& entry) {
                                   return entry.kind == kind;
                                 });
    if (abi == abis.end() || abi->opType != opType) {
      admission.failureCode = "KERNEL_ABI_OPTYPE_MISMATCH";
      return admission;
    }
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
  if (provider.deviceSm.empty())
    return reject("KERNEL_ABI_DEVICE_SM_MISSING");
  if (std::find(provider.cudaArchs.begin(), provider.cudaArchs.end(), provider.deviceSm) ==
        provider.cudaArchs.end() ||
      std::find(expected.cudaArchs.begin(), expected.cudaArchs.end(), provider.deviceSm) ==
        expected.cudaArchs.end())
    return reject("KERNEL_ABI_DEVICE_SM_MISMATCH");
  admission.admitted = true;
  return admission;
}

} // namespace ndnsf::di::deepseek
