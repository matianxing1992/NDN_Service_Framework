#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-moe-plan.hpp"

#include <algorithm>
#include <stdexcept>

namespace ndnsf::di::deepseek {
namespace {

void
require(bool condition, const std::string& message)
{
  if (!condition)
    throw std::invalid_argument("deepseek v41 moe plan: " + message);
}

} // namespace

DeepSeekV41MoePlan
nativeDeepSeekMoePlan(const DeepSeekV41Facts& facts, std::uint64_t degree)
{
  facts.validate();
  require(facts.parallel.has_value(),
          "the facts declare no parallel expert geometry");
  const auto& parallel = *facts.parallel;
  require(std::find(parallel.legalDegrees.begin(), parallel.legalDegrees.end(), degree) !=
            parallel.legalDegrees.end(),
          "degree " + std::to_string(degree) + " is not a legal degree");
  const auto count = parallel.expertParallel.count;
  const auto topK = parallel.expertParallel.topK;
  const auto shardMultiple = parallel.expertParallel.shardMultiple;
  require(count > 0 && topK > 0 && topK <= count,
          "the expert count/topK declaration is invalid");
  require(shardMultiple > 0, "the expert shard multiple is zero");
  require(count % degree == 0, "degree does not divide the expert count");
  const auto perRank = count / degree;
  require(perRank % shardMultiple == 0,
          "per-rank expert count is not a multiple of the shard multiple");
  DeepSeekV41MoePlan plan;
  plan.expertCount = count;
  plan.topK = topK;
  plan.shardMultiple = shardMultiple;
  plan.partialSumRequired = degree > 1;
  for (std::uint64_t rank = 0; rank < degree; ++rank) {
    plan.shards.push_back(DeepSeekV41MoeExpertShard{
      rank, perRank * rank, perRank * (rank + 1)});
  }
  return plan;
}

} // namespace ndnsf::di::deepseek
