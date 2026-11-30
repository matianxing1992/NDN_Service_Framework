#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_KERNEL_ADMISSION_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_KERNEL_ADMISSION_HPP

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-kernels.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeModelRunner.hpp"

#include <map>
#include <string>
#include <vector>

namespace ndnsf::di::deepseek {

/** Trusted install identity of one Provider's CUDA kernel library (C15/T40d). */
struct DeepSeekV41ProviderKernelIdentity
{
  /** CUDA architectures the installed library was built for (for example sm_90). */
  std::vector<std::string> cudaArchs;
  /** sha256 of the installed custom-op library. */
  std::string libraryDigest;
  /** Build identity recorded by the trusted installer. */
  std::string buildId;
  /** Driver/runtime versions the Provider reports before session creation. */
  std::string cudaDriverVersion;
  /** Actual selected device compute capability (for example sm_90). */
  std::string deviceSm;
};

/** Expected identity pinned by the sealed candidate/install manifest. */
struct DeepSeekV41ExpectedKernelIdentity
{
  std::vector<std::string> cudaArchs;
  std::string libraryDigest;
};

/** Result of the session-before ABI admission check. */
struct DeepSeekV41KernelAdmission
{
  bool admitted = false;
  /** Empty when admitted; a stable failure code otherwise. */
  std::string failureCode;
  std::vector<std::string> uncoveredOpTypes;
};

/** Admit one Provider's kernel library before creating an ORT session.
 *
 * The check is fail-closed: every observed custom op must map to a declared
 * kernel ABI, the installed library digest must equal the sealed expectation,
 * the Provider must be built for at least one of the expected CUDA
 * architectures, and the build/driver identity must be present. A provider that
 * fails is never admitted with a generic CPU fallback.
 */
/** Custom ONNX domains required by a sealed kernel ABI table (C15).
 *
 * Each ABI op type is `domain::op`. A table with a malformed op type fails; the
 * result is the sorted unique domain set an ORT session must register before the
 * first run. An empty table needs no custom-op library.
 */
std::vector<std::string>
nativeRequiredCustomOpDomains(const std::vector<DeepSeekV41KernelAbi>& abis);

/** Attach the custom domains named by a sealed kernel ABI table to a runner spec.
 *  The library path stays empty (resolved from NDNSF_DI_CUSTOM_OPS_LIBRARY or an
 *  explicit caller value at session creation); malformed ABI fails closed.
 */
void
nativeAttachKernelAbiCustomOps(NativeModelRunnerSpec& spec,
                               const std::vector<DeepSeekV41KernelAbi>& abis);

DeepSeekV41KernelAdmission
nativeAdmitProviderKernelAbi(const std::vector<DeepSeekV41KernelAbi>& abis,
                             const std::map<std::string, DeepSeekV41KernelKind>& opTypeToKind,
                             const std::vector<std::string>& observedOpTypes,
                             const DeepSeekV41ProviderKernelIdentity& provider,
                             const DeepSeekV41ExpectedKernelIdentity& expected);

} // namespace ndnsf::di::deepseek

#endif // NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_KERNEL_ADMISSION_HPP
