#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-moe-plan.hpp"

#include <algorithm>
#include <set>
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

void
nativeValidateMoePartialContributions(const DeepSeekV41MoePlan& plan,
                                      const std::vector<DeepSeekV41MoeContribution>& contributions)
{
  require(!plan.shards.empty(), "the MoE plan has no rank");
  require(contributions.size() == plan.shards.size(),
          "the reduction contributions do not cover every rank");
  std::set<std::uint64_t> shardRanks;
  for (const auto& shard : plan.shards)
    shardRanks.insert(shard.rank);
  std::set<std::uint64_t> ranks;
  std::uint64_t sharedExpertOwners = 0;
  for (const auto& contribution : contributions) {
    if (shardRanks.count(contribution.rank) == 0)
      throw std::invalid_argument("deepseek v41 moe plan: contribution rank is out of range");
    if (!ranks.insert(contribution.rank).second)
      throw std::invalid_argument("deepseek v41 moe plan: rank contributes twice");
    if (!contribution.routedExperts)
      throw std::invalid_argument("deepseek v41 moe plan: rank has no routed-expert output");
    if (contribution.sharedExpert) {
      if (!plan.sharedExpertCountedOnceInReduction)
        throw std::invalid_argument("deepseek v41 moe plan: shared expert reduction is not single-count");
      ++sharedExpertOwners;
      if (plan.partialSumRequired && contribution.rank != plan.shards.back().rank)
        throw std::invalid_argument(
          "deepseek v41 moe plan: shared expert must be counted by the egress rank only");
    }
  }
  if (sharedExpertOwners != 1)
    throw std::invalid_argument(
      "deepseek v41 moe plan: the shared expert must be counted exactly once");
}

} // namespace ndnsf::di::deepseek
