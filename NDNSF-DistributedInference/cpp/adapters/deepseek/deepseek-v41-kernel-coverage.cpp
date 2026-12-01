#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-kernel-coverage.hpp"

#include <optional>
#include <set>
#include <stdexcept>

namespace ndnsf::di::deepseek {

NativeKernelCoverage
nativeAuditKernelCoverage(const NativeKernelCoverageRequest& request)
{
  if (request.nodeOpTypes.empty())
    throw std::invalid_argument("DI_QUANT_KERNEL_COVERAGE_EMPTY_GRAPH: no sealed node");
  nativeValidateKernelAbiTable(request.kernelAbi);
  std::set<std::string> builtin;
  for (const auto& op : request.builtinOps)
    if (!op.empty()) builtin.insert(op);
  std::set<std::string> exceptions;
  for (const auto& op : request.integerExceptions)
    if (!op.empty() && !exceptions.insert(op).second)
      throw std::invalid_argument("DI_QUANT_KERNEL_EXCEPTION_INVALID: duplicate exception");
  // Sealed graphs record ONNX node op types without the custom domain, while
  // the ABI record spells the qualified `domain::op` form. Accept both, but
  // refuse an ambiguous plain name that maps to two different ABI ops.
  std::set<std::string> customOps;
  std::map<std::string, std::string> plainCustomOps;
  for (const auto& abi : request.kernelAbi) {
    if (abi.opType.empty()) continue;
    customOps.insert(abi.opType);
    const auto separator = abi.opType.rfind("::");
    const auto plain = separator == std::string::npos ? abi.opType
                                                      : abi.opType.substr(separator + 2);
    if (plain.empty()) continue;
    const auto found = plainCustomOps.find(plain);
    if (found != plainCustomOps.end() && found->second != abi.opType)
      throw std::invalid_argument(
        "DI_QUANT_KERNEL_ABI_AMBIGUOUS: two ABI ops share the plain op name " + plain);
    plainCustomOps.emplace(plain, abi.opType);
  }

  NativeKernelCoverage coverage;
  coverage.nodeCount = request.nodeOpTypes.size();
  for (const auto& op : request.nodeOpTypes) {
    if (op.empty())
      throw std::invalid_argument("DI_QUANT_KERNEL_UNCOVERED_NODE: empty op type");
    const auto qualified = customOps.count(op) != 0 ? std::optional<std::string>(op)
      : (plainCustomOps.count(op) ? std::optional<std::string>(plainCustomOps.at(op))
                                  : std::nullopt);
    if (qualified.has_value()) {
      ++coverage.customOpCounts[*qualified];
      continue;
    }
    if (builtin.count(op)) {
      ++coverage.cudaBuiltinCounts[op];
      continue;
    }
    if (exceptions.count(op)) {
      ++coverage.integerExceptionCounts[op];
      ++coverage.exceptionNodeCount;
      continue;
    }
    coverage.uncoveredOps.push_back(op);
  }
  if (!coverage.uncoveredOps.empty()) {
    std::string message = "DI_QUANT_KERNEL_UNCOVERED_NODE:";
    for (const auto& op : coverage.uncoveredOps) message += " " + op;
    throw std::runtime_error(message);
  }
  return coverage;
}

} // namespace ndnsf::di::deepseek
