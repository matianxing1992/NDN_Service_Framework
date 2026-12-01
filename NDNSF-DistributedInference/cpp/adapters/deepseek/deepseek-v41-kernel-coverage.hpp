#ifndef NDNSF_DISTRIBUTED_INFERENCE_DEEPSEEK_V41_KERNEL_COVERAGE_HPP
#define NDNSF_DISTRIBUTED_INFERENCE_DEEPSEEK_V41_KERNEL_COVERAGE_HPP

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-kernels.hpp"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace ndnsf::di::deepseek {

/** One node classification in the C15 pre-execution coverage audit. */
enum class KernelCoverageKind
{
  CUDA_BUILTIN,
  CUSTOM_OP,
  INTEGER_EXCEPTION,
  UNCOVERED,
};

struct NativeKernelCoverageRequest
{
  /** Op types of every node in the sealed graph, in graph order. */
  std::vector<std::string> nodeOpTypes;
  /** Portable kernel ABI table bound to the prepared catalog. */
  std::vector<DeepSeekV41KernelAbi> kernelAbi;
  /** ONNX ops executed by the selected CUDA execution provider's builtin kernels. */
  std::vector<std::string> builtinOps;
  /** Explicit integer-metadata exceptions admitted by the bounded allowlist. */
  std::vector<std::string> integerExceptions;
};

struct NativeKernelCoverage
{
  std::map<std::string, std::uint64_t> cudaBuiltinCounts;
  std::map<std::string, std::uint64_t> customOpCounts;
  std::map<std::string, std::uint64_t> integerExceptionCounts;
  std::vector<std::string> uncoveredOps;
  std::uint64_t nodeCount = 0;
  std::uint64_t exceptionNodeCount = 0;
};

/** Classify every sealed-graph node before the first execution.
 *
 * Every node must be covered by a CUDA builtin kernel, a registered custom op
 * from the sealed ABI, or a bounded integer-metadata exception. Uncovered nodes
 * fail with `DI_QUANT_KERNEL_UNCOVERED_NODE`; an empty allowlist must leave zero
 * exception nodes (`CPU fallback is disabled`).
 */
NativeKernelCoverage
nativeAuditKernelCoverage(const NativeKernelCoverageRequest& request);

} // namespace ndnsf::di::deepseek

#endif
