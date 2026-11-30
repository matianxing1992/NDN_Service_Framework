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
nativeDeepSeekEngramPlan(const DeepSeekV41Facts& facts, std::uint64_t degree,
                         const std::map<std::uint64_t, NativeHostModuleDescriptor>& hostModules)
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
      const auto module = hostModules.find(layer);
      require(module != hostModules.end(),
              "host-gather requires the sealed hostModule of Engram layer " +
              std::to_string(layer));
      const auto& hostModule = module->second;
      hostModule.validate();
      require(hostModule.rowBytes == 256 + 8,
              "hostModule row bytes do not match the frozen [rows,256]+[rows,8] layout");
      require(hostModule.rowCount >= 24,
              "hostModule has fewer rows than the frozen K=24 gather");
      require(hostModule.objectIds.size() > 0,
              "hostModule names no table object");
      DeepSeekV41EngramGatherSpec spec;
      spec.layer = layer;
      spec.placement = parallel.engramMode;
      spec.opType = "ndnsf.deepseek::EngramGather";
      spec.hostModuleId = hostModule.moduleId;
      spec.hostModuleDigest = hostModule.tableDigest;
      spec.hostModuleRows = hostModule.rowCount;
      for (std::uint64_t rank = 0; rank < degree; ++rank)
        spec.ranks.push_back(rank);
      // C13 frozen ABI: K=(4-1)*8=24 rows, 24*(256+8)=6,336 packed bytes and
      // 24*256*2=12,288 BF16 output bytes per token per layer. Table identity is
      // bound by the sealed hostModule descriptor, not by the layer number alone.
      spec.rowsPerTokenMax = 24;
      spec.encodedBytesPerToken = 24 * (256 + 8);
      spec.outputBytesPerToken = 24 * 256 * 2;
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
      spec.opType = "ndnsf.deepseek::EngramGather";
      spec.ranks = {rank};
      spec.rowBegin = width * rank;
      spec.rowEnd = width * (rank + 1);
      spec.rowExtent = axis->extent;
      spec.rowsPerTokenMax = 24;
      spec.encodedBytesPerToken = 24 * (256 + 8);
      spec.outputBytesPerToken = 24 * 256 * 2;
      result.push_back(std::move(spec));
    }
  }
  return result;
}

} // namespace ndnsf::di::deepseek
