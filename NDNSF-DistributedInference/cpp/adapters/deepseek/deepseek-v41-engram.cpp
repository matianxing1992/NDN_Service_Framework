#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-engram.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-tp.hpp"

#include <algorithm>
#include <stdexcept>

namespace ndnsf::di::deepseek {
namespace {

void
require(bool condition, const std::string& message)
{
  if (!condition)
    throw std::invalid_argument("deepseek v41 engram plan: " + message);
}

const DeepSeekV41ShardableAxis*
axisByName(const DeepSeekV41ParallelFacts& parallel, const std::string& name)
{
  for (const auto& axis : parallel.shardableAxes) {
    if (axis.name == name)
      return &axis;
  }
  return nullptr;
}

} // namespace

std::vector<DeepSeekV41EngramGatherSpec>
nativeDeepSeekEngramPlan(const DeepSeekV41Facts& facts, std::uint64_t degree)
{
  facts.validate();
  if (facts.engram.layers.empty())
    return {};
  require(facts.parallel.has_value(),
          "Engram layers require the parallel placement facts");
  const auto& parallel = *facts.parallel;
  require(parallel.engramMode == "host-gather" || parallel.engramMode == "tp-row-shard",
          "Engram layers require a host-gather or tp-row-shard placement");
  require(std::find(parallel.legalDegrees.begin(), parallel.legalDegrees.end(), degree) !=
            parallel.legalDegrees.end(),
          "degree " + std::to_string(degree) + " is not a legal degree");

  std::vector<DeepSeekV41EngramGatherSpec> result;
  if (parallel.engramMode == "host-gather") {
    for (const auto layer : facts.engram.layers) {
      DeepSeekV41EngramGatherSpec spec;
      spec.layer = layer;
      spec.placement = parallel.engramMode;
      spec.opType = "ndnsf.deepseek::engram_gather";
      spec.hostModuleId = "deepseek.engram.layer" + std::to_string(layer);
      for (std::uint64_t rank = 0; rank < degree; ++rank)
        spec.ranks.push_back(rank);
      // Engram hash lookup reads a bounded number of rows per token; the exact
      // table extents belong to the prepared host module, so the plan records the
      // declared bound derived from the frozen hash width (hiddenSize) and the
      // bf16 element width.
      spec.rowsPerTokenMax = parallel.expertParallel.topK;
      spec.bytesPerTokenMax = spec.rowsPerTokenMax * facts.hiddenSize * 2;
      result.push_back(std::move(spec));
    }
    return result;
  }

  const auto* axis = axisByName(parallel, "engram_rows");
  require(axis != nullptr,
          "tp-row-shard requires the declared 'engram_rows' shardable axis");
  require(!axis->replicable, "the 'engram_rows' axis must be shardable");
  require(axis->extent % degree == 0,
          "degree does not divide the 'engram_rows' axis");
  const auto width = axis->extent / degree;
  require(width % axis->blockMultiple == 0,
          "per-rank Engram row range is not block aligned");
  for (const auto layer : facts.engram.layers) {
    for (std::uint64_t rank = 0; rank < degree; ++rank) {
      DeepSeekV41EngramGatherSpec spec;
      spec.layer = layer;
      spec.placement = parallel.engramMode;
      spec.opType = "ndnsf.deepseek::engram_gather";
      spec.ranks = {rank};
      spec.rowBegin = width * rank;
      spec.rowEnd = width * (rank + 1);
      spec.rowExtent = axis->extent;
      spec.rowsPerTokenMax = parallel.expertParallel.topK;
      spec.bytesPerTokenMax = spec.rowsPerTokenMax * facts.hiddenSize * 2;
      result.push_back(std::move(spec));
    }
  }
  return result;
}

} // namespace ndnsf::di::deepseek
