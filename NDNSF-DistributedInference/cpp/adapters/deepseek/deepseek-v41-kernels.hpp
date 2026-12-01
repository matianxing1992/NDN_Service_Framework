#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_KERNELS_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_KERNELS_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace ndnsf::di::deepseek {

/** Quantized kernel families the frozen 1017 graph needs (C15). */
enum class DeepSeekV41KernelKind
{
  FP8_GEMM,
  FP4_GEMM,
  MOE_EXPERTS,
  MOE_ROUTING,
  SINKHORN,
  SWA_SINK,
  ENGRAM_GATHER,
  ACT_QUANT,
};

const char*
toString(DeepSeekV41KernelKind kind) noexcept;

/** One portable kernel ABI record bound to the prepared model/metadata. */
struct DeepSeekV41KernelAbi
{
  DeepSeekV41KernelKind kind = DeepSeekV41KernelKind::FP8_GEMM;
  std::string kernelId;
  /** Custom ONNX domain op type the adapter registers. */
  std::string opType;
  std::uint64_t version = 0;
  /** Weight/activation quantization description (for example fp8-e4m3x32-ue8m0). */
  std::string weightQuant;
  std::string actQuant;
  std::string blockScale;
  /** Layout/tiling identity of the implementation. */
  std::string layout;
  std::string sourceRevision;
  /** Only "none" is admitted: a missing kernel must fail closed. */
  std::string fallbackPolicy = "none";

  void validate() const;
};

/** Canonical JSON of one ABI record (schema `ndnsf-di-quant-kernel-abi-v1`). */
std::string
nativeKernelAbiJson(const DeepSeekV41KernelAbi& abi);

DeepSeekV41KernelAbi
nativeKernelAbiFromJson(const std::string& json);

/** Canonical JSON of the full ABI table (schema `ndnsf-di-quant-kernel-abi-table-v1`). */
std::string
nativeKernelAbiTableJson(const std::vector<DeepSeekV41KernelAbi>& abis);

/** Parse and validate a table produced by the canonical renderer. */
std::vector<DeepSeekV41KernelAbi>
nativeParseKernelAbiTable(const NativeJson& value);

/** Validate a complete ABI table: exactly one record per kernel kind, unique ids,
 *  a declared op type and layout, no fallback policy other than "none".
 */
void
nativeValidateKernelAbiTable(const std::vector<DeepSeekV41KernelAbi>& abis);

/** Coverage of the graph op types the runtime observed.
 *
 * `opTypeToKind` is the maintained mapping of ONNX/custom op types to kernel
 * families. Returns the sorted kernel kinds with a declared ABI and lists every
 * observed op type without a matching kernel family; unknown op types are never
 * assumed covered. Admission callers must reject a non-empty uncovered list.
 */
struct DeepSeekV41KernelCoverage
{
  std::vector<DeepSeekV41KernelKind> coveredKinds;
  std::vector<std::string> uncoveredOpTypes;
};

DeepSeekV41KernelCoverage
nativeKernelCoverage(const std::vector<DeepSeekV41KernelAbi>& abis,
                     const std::map<std::string, DeepSeekV41KernelKind>& opTypeToKind,
                     const std::vector<std::string>& observedOpTypes);

} // namespace ndnsf::di::deepseek

#endif // NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_KERNELS_HPP
