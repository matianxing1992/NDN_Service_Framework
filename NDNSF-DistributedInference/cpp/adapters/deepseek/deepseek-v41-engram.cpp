#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-engram.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-tp.hpp"

#include <algorithm>
#include <map>
#include <set>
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



DeepSeekV41EngramGatherNode
nativeBuildEngramGatherNode(const DeepSeekV41EngramGatherSpec& spec,
                            const NativeHostModuleDescriptor& hostModule,
                            std::uint64_t batchSize, std::uint64_t sequenceLength)
{
  require(spec.placement == "host-gather",
          "the gather node only exists for host-gather placements");
  require(batchSize > 0 && sequenceLength > 0, "the gather batch/sequence is empty");
  hostModule.validate();
  require(hostModule.moduleId == spec.hostModuleId,
          "the host module id differs from the planned Engram module");
  require(hostModule.tableDigest == spec.hostModuleDigest,
          "the host module digest differs from the planned Engram module");
  require(hostModule.rowCount >= 24,
          "the host module has fewer rows than the frozen K=24 gather");
  DeepSeekV41EngramGatherNode node;
  node.layer = spec.layer;
  node.nodeName = "engram_gather.layer" + std::to_string(spec.layer);
  node.moduleId = hostModule.moduleId;
  node.tableDigest = hostModule.tableDigest;
  const auto b = static_cast<std::int64_t>(batchSize);
  const auto s = static_cast<std::int64_t>(sequenceLength);
  node.indicesShape = {b, s, 24};
  node.outputShape = {b, s, 24, 256};
  node.encodedBytesPerToken = 24 * (256 + 8);
  node.outputBytesPerToken = 24 * 256 * 2;
  require(spec.rowsPerTokenMax == 24 &&
          spec.encodedBytesPerToken == node.encodedBytesPerToken &&
          spec.outputBytesPerToken == node.outputBytesPerToken,
          "the planned Engram gather bytes differ from the C13 ABI");
  return node;
}

DeepSeekV41EngramRemovalPlan
nativePlanEngramInitializerRemoval(
  const std::vector<DeepSeekV41EngramGatherSpec>& gatherPlan,
  const std::map<std::uint64_t, NativeHostModuleDescriptor>& hostModules,
  const std::vector<DeepSeekV41EngramInitializer>& initializers)
{
  require(!gatherPlan.empty(), "the Engram gather plan is empty");
  std::set<std::uint64_t> layers;
  for (const auto& spec : gatherPlan) {
    require(spec.placement == "host-gather",
            "initializer removal only applies to host-gather placements");
    if (!layers.insert(spec.layer).second)
      require(false, "Engram layer " + std::to_string(spec.layer) + " appears twice in the plan");
  }
  DeepSeekV41EngramRemovalPlan result;
  std::set<std::string> seen;
  std::map<std::uint64_t, std::vector<const DeepSeekV41EngramInitializer*>> byLayer;
  for (const auto& initializer : initializers) {
    require(!initializer.name.empty(), "an initializer has an empty name");
    if (!seen.insert(initializer.name).second)
      require(false, "initializer '" + initializer.name + "' is declared twice");
    require(initializer.kind == "table" || initializer.kind == "scale",
            "initializer '" + initializer.name + "' has an unknown Engram kind");
    if (layers.count(initializer.layer) == 0)
      continue;  // not an Engram table tensor
    byLayer[initializer.layer].push_back(&initializer);
  }
  for (const auto layer : layers) {
    const auto module = hostModules.find(layer);
    require(module != hostModules.end(),
            "initializer removal requires the hostModule of Engram layer " +
            std::to_string(layer));
    const auto& hostModule = module->second;
    const auto found = byLayer.find(layer);
    if (found == byLayer.end())
      require(false, "Engram layer " + std::to_string(layer) + " has no table initializer");
    const DeepSeekV41EngramInitializer* table = nullptr;
    const DeepSeekV41EngramInitializer* scale = nullptr;
    for (const auto* initializer : found->second) {
      if (initializer->kind == "table") {
        require(table == nullptr,
                "Engram layer " + std::to_string(layer) + " has more than one table");
        table = initializer;
      }
      else {
        require(scale == nullptr,
                "Engram layer " + std::to_string(layer) + " has more than one scale");
        scale = initializer;
      }
    }
    require(table != nullptr && scale != nullptr,
            "Engram layer " + std::to_string(layer) + " has no table/scale pair");
    require(table->byteCount == hostModule.rowCount * 256,
            "Engram table initializer size differs from rowCount*256");
    require(scale->byteCount == hostModule.rowCount * 8,
            "Engram scale initializer size differs from rowCount*8");
    const auto tableBytes = table->byteCount + scale->byteCount;
    result.removedBytesByLayer[layer] = tableBytes;
    result.removedBytes += tableBytes;
    result.removedNames.push_back(table->name);
    result.removedNames.push_back(scale->name);
  }
  result.preservedCount = initializers.size() - result.removedNames.size();
  return result;
}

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
