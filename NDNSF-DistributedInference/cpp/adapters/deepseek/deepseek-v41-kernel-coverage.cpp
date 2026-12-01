#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-kernel-coverage.hpp"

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
  std::set<std::string> customOps;
  for (const auto& abi : request.kernelAbi)
    if (!abi.opType.empty()) customOps.insert(abi.opType);

  NativeKernelCoverage coverage;
  coverage.nodeCount = request.nodeOpTypes.size();
  for (const auto& op : request.nodeOpTypes) {
    if (op.empty())
      throw std::invalid_argument("DI_QUANT_KERNEL_UNCOVERED_NODE: empty op type");
    if (customOps.count(op)) {
      ++coverage.customOpCounts[op];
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
  if (request.integerExceptions.empty() && coverage.exceptionNodeCount != 0)
    throw std::runtime_error("DI_QUANT_KERNEL_UNCOVERED_NODE: the CPU fallback exception is empty");
  return coverage;
}

} // namespace ndnsf::di::deepseek
