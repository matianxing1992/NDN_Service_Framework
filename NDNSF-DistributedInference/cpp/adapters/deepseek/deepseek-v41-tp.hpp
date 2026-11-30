#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_TP_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_TP_HPP

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-facts.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace ndnsf::di::deepseek {

/** Rank role id of one multi-rank DeepSeek layout.
 *
 * Degree 1 keeps the logical role name; degree>1 appends `#<rank>` with rank
 * starting at zero, matching the shared plan/artifact naming convention.
 */
std::string
nativeDeepSeekRankRole(const std::string& baseRole, std::uint64_t degree,
                       std::uint64_t rank);

/** One contiguous slice of a model axis owned by one rank. */
struct DeepSeekV41AxisSlice
{
  /** Shardable axis name from the parallel facts. */
  std::string axis;
  /** True when the whole axis is replicated instead of sliced. */
  bool replicated = false;
  std::uint64_t rank = 0;
  /** Half-open range `[begin, end)` of the true axis extent. */
  std::uint64_t begin = 0;
  std::uint64_t end = 0;
  /** True extent of the axis in the frozen model. */
  std::uint64_t extent = 0;
};

/** Per-rank slice plan of one tensor-parallel degree.
 *
 * Every non-replicable shardable axis is split into `degree` contiguous,
 * block-aligned slices covering the whole extent exactly once; a replicated
 * axis keeps its full extent for every rank. The routed-expert axis is sliced
 * through `parallel.expertParallel` and must satisfy its `shardMultiple`.
 * Throws `std::invalid_argument` when the facts do not admit the degree.
 */
std::vector<std::vector<DeepSeekV41AxisSlice>>
nativeDeepSeekRankSlices(const DeepSeekV41ParallelFacts& parallel, std::uint64_t degree);

} // namespace ndnsf::di::deepseek

#endif // NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_TP_HPP
