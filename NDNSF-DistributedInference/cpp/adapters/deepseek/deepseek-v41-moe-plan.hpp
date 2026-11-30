#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_MOE_PLAN_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_MOE_PLAN_HPP

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-facts.hpp"

#include <cstdint>
#include <vector>

namespace ndnsf::di::deepseek {

/** Experts owned by one rank of a multi-rank MoE layout. */
struct DeepSeekV41MoeExpertShard
{
  std::uint64_t rank = 0;
  std::uint64_t expertBegin = 0;
  /** Half-open expert range. */
  std::uint64_t expertEnd = 0;
};

/** Expert-parallel placement plan of one degree (C12/T22). */
struct DeepSeekV41MoePlan
{
  std::uint64_t expertCount = 0;
  std::uint64_t topK = 0;
  std::uint64_t shardMultiple = 0;
  std::vector<DeepSeekV41MoeExpertShard> shards;
  /** The shared expert runs on every rank (no sharding). */
  bool sharedExpertReplicated = true;
  /** A rank produces a routing/FFN partial that the egress rank must sum. */
  bool partialSumRequired = false;
};

/** Derive the expert-parallel plan from the sealed facts.
 *
 * Experts are split into contiguous, shard-multiple-aligned ranges across the
 * degree; degree one keeps the single-rank plan. A degree that does not divide
 * the expert count or the per-rank shard multiple fails closed.
 */
DeepSeekV41MoePlan
nativeDeepSeekMoePlan(const DeepSeekV41Facts& facts, std::uint64_t degree);

} // namespace ndnsf::di::deepseek

#endif // NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_MOE_PLAN_HPP
