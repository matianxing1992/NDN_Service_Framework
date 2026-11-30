#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-tp.hpp"

#include <algorithm>
#include <stdexcept>

namespace ndnsf::di::deepseek {
namespace {

void
require(bool condition, const std::string& message)
{
  if (!condition)
    throw std::invalid_argument("deepseek v41 tensor parallel: " + message);
}

} // namespace

std::string
nativeDeepSeekRankRole(const std::string& baseRole, std::uint64_t degree,
                       std::uint64_t rank)
{
  require(!baseRole.empty(), "base role name is empty");
  require(degree > 0, "degree is zero");
  require(rank < degree, "rank is outside the degree");
  if (degree == 1)
    return baseRole;
  return baseRole + "#" + std::to_string(rank);
}

std::vector<std::vector<DeepSeekV41AxisSlice>>
nativeDeepSeekRankSlices(const DeepSeekV41ParallelFacts& parallel, std::uint64_t degree)
{
  require(degree > 0, "degree is zero");
  require(!parallel.shardableAxes.empty(), "no shardable axis is declared");
  const auto legal = std::find(parallel.legalDegrees.begin(), parallel.legalDegrees.end(),
                               degree);
  require(legal != parallel.legalDegrees.end(), "degree is not a legal degree");
  require(parallel.expertParallel.count > 0 && parallel.expertParallel.topK > 0 &&
          parallel.expertParallel.topK <= parallel.expertParallel.count,
          "expert-parallel declaration is invalid");
  require(parallel.expertParallel.shardMultiple > 0, "expert shard multiple is zero");

  std::vector<std::vector<DeepSeekV41AxisSlice>> ranks(degree);
  for (const auto& axis : parallel.shardableAxes) {
    require(axis.extent > 0 && axis.blockMultiple > 0 && axis.extent % axis.blockMultiple == 0,
            "axis '" + axis.name + "' is not block aligned");
    if (axis.replicable) {
      for (std::uint64_t rank = 0; rank < degree; ++rank) {
        DeepSeekV41AxisSlice slice;
        slice.axis = axis.name;
        slice.replicated = true;
        slice.rank = rank;
        slice.begin = 0;
        slice.end = axis.extent;
        slice.extent = axis.extent;
        ranks.at(rank).push_back(std::move(slice));
      }
      continue;
    }
    require(axis.extent % degree == 0,
            "degree does not divide axis '" + axis.name + "'");
    const auto width = axis.extent / degree;
    require(width % axis.blockMultiple == 0,
            "rank slice of axis '" + axis.name + "' is not block aligned");
    for (std::uint64_t rank = 0; rank < degree; ++rank) {
      DeepSeekV41AxisSlice slice;
      slice.axis = axis.name;
      slice.rank = rank;
      slice.begin = width * rank;
      slice.end = width * (rank + 1);
      slice.extent = axis.extent;
      ranks.at(rank).push_back(std::move(slice));
    }
  }
  // The routed-expert axis is owned through the expert-parallel declaration and
  // is not repeated as a regular shardable axis slice.
  require(parallel.expertParallel.count % degree == 0,
          "degree does not shard the expert axis evenly");
  require((parallel.expertParallel.count / degree) % parallel.expertParallel.shardMultiple == 0,
          "per-rank expert count is not a multiple of the expert shard multiple");
  return ranks;
}

} // namespace ndnsf::di::deepseek
