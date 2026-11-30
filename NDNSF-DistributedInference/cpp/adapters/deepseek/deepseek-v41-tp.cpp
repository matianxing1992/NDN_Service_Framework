#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-tp.hpp"

#include <algorithm>
#include <limits>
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


namespace {

void
requireTensor(bool condition, const std::string& name, const std::string& message)
{
  require(condition, "tensor '" + name + "': " + message);
}

std::uint64_t
productExcept(const std::vector<std::uint64_t>& dims, std::uint32_t skip)
{
  std::uint64_t product = 1;
  for (std::size_t index = 0; index < dims.size(); ++index) {
    if (index == skip)
      continue;
    require(product <= std::numeric_limits<std::uint64_t>::max() / dims.at(index),
            std::string("dimension product overflows uint64"));
    product *= dims.at(index);
  }
  return product;
}

const DeepSeekV41ShardableAxis&
axisByName(const DeepSeekV41ParallelFacts& parallel, const std::string& name)
{
  for (const auto& axis : parallel.shardableAxes) {
    if (axis.name == name)
      return axis;
  }
  require(false, "tensor references an undeclared shardable axis '" + name + "'");
  throw std::logic_error("unreachable");
}

} // namespace

std::vector<DeepSeekV41RankWeightPlan>
nativeDeepSeekRankWeightPlan(const DeepSeekV41ParallelFacts& parallel, std::uint64_t degree,
                             const std::vector<DeepSeekV41TensorSpec>& tensors)
{
  const auto rankSlices = nativeDeepSeekRankSlices(parallel, degree);
  require(!tensors.empty(), "no tensor is declared");
  std::vector<DeepSeekV41RankWeightPlan> plans(degree);
  for (std::uint64_t rank = 0; rank < degree; ++rank)
    plans.at(rank).rank = rank;

  for (const auto& tensor : tensors) {
    requireTensor(!tensor.name.empty(), tensor.name, "name is empty");
    requireTensor(tensor.elementBytes > 0, tensor.name, "element size is zero");
    requireTensor(!tensor.dims.empty(), tensor.name, "shape is empty");
    for (const auto dim : tensor.dims)
      requireTensor(dim > 0, tensor.name, "shape has a zero dimension");
    std::uint64_t fullElements = 1;
    for (const auto dim : tensor.dims) {
      requireTensor(fullElements <= std::numeric_limits<std::uint64_t>::max() / dim,
                    tensor.name, "element count overflows uint64");
      fullElements *= dim;
    }
    requireTensor(fullElements <= std::numeric_limits<std::uint64_t>::max() /
                              tensor.elementBytes,
                  tensor.name, "byte count overflows uint64");
    const auto fullBytes = fullElements * tensor.elementBytes;

    if (tensor.shardAxis.empty()) {
      for (auto& plan : plans) {
        DeepSeekV41RankTensorSlice slice;
        slice.name = tensor.name;
        slice.replicated = true;
        slice.begin = 0;
        slice.end = tensor.shardDimension < tensor.dims.size()
          ? tensor.dims.at(tensor.shardDimension) : 0;
        slice.extent = slice.end;
        slice.bytes = fullBytes;
        plan.bytes += slice.bytes;
        plan.slices.push_back(std::move(slice));
      }
      continue;
    }

    const auto& axis = axisByName(parallel, tensor.shardAxis);
    requireTensor(tensor.shardDimension < tensor.dims.size(), tensor.name,
                  "shard dimension is outside the shape");
    requireTensor(tensor.dims.at(tensor.shardDimension) == axis.extent, tensor.name,
                  "shard dimension extent differs from the axis extent");
    const auto restElements = productExcept(tensor.dims, tensor.shardDimension);
    requireTensor(restElements <= std::numeric_limits<std::uint64_t>::max() /
                              tensor.elementBytes,
                  tensor.name, "slice byte count overflows uint64");
    const auto bytesPerElement = restElements * tensor.elementBytes;
    for (std::uint64_t rank = 0; rank < degree; ++rank) {
      const auto& axisSlice = [&] () -> const DeepSeekV41AxisSlice& {
        for (const auto& candidate : rankSlices.at(rank)) {
          if (candidate.axis == axis.name && !candidate.replicated)
            return candidate;
        }
        requireTensor(false, tensor.name, "axis '" + axis.name + "' has no rank slice");
        throw std::logic_error("unreachable");
      }();
      const auto width = axisSlice.end - axisSlice.begin;
      requireTensor(width % axis.blockMultiple == 0, tensor.name,
                    "rank slice is not aligned to the axis block multiple");
      DeepSeekV41RankTensorSlice slice;
      slice.name = tensor.name;
      slice.begin = axisSlice.begin;
      slice.end = axisSlice.end;
      slice.extent = axis.extent;
      slice.bytes = width * bytesPerElement;
      plans.at(rank).bytes += slice.bytes;
      plans.at(rank).slices.push_back(std::move(slice));
    }
  }
  return plans;
}

DeepSeekV41WeightByteSummary
nativeDeepSeekWeightByteSummary(const DeepSeekV41ParallelFacts& parallel, std::uint64_t degree,
                                const std::vector<DeepSeekV41TensorSpec>& tensors)
{
  const auto plans = nativeDeepSeekRankWeightPlan(parallel, degree, tensors);
  DeepSeekV41WeightByteSummary summary;
  summary.rankBytes.assign(degree, 0);
  for (const auto& plan : plans) {
    summary.rankBytes.at(plan.rank) = plan.bytes;
    summary.worstRankBytes = std::max(summary.worstRankBytes, plan.bytes);
  }
  for (const auto& tensor : tensors) {
    std::uint64_t fullElements = 1;
    for (const auto dim : tensor.dims)
      fullElements *= dim;
    const auto fullBytes = fullElements * tensor.elementBytes;
    if (tensor.shardAxis.empty())
      summary.replicatedFullBytes += fullBytes;
    else
      summary.shardedFullBytes += fullBytes;
  }
  // Conservation: the per-rank slices of every sharded tensor must sum to the
  // full tensor bytes; replicated tensors are stored once per rank by design.
  std::uint64_t shardedPerRankSum = 0;
  for (const auto& plan : plans) {
    for (const auto& slice : plan.slices) {
      if (!slice.replicated)
        shardedPerRankSum += slice.bytes;
    }
  }
  summary.shardBytesConserved = shardedPerRankSum == summary.shardedFullBytes;
  require(summary.shardBytesConserved,
          "per-rank slices do not conserve the sharded weight bytes");
  return summary;
}

} // namespace ndnsf::di::deepseek
