#ifndef NDNSF_DI_DETAIL_STEP_CARDINALITY_HPP
#define NDNSF_DI_DETAIL_STEP_CARDINALITY_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"

#include <limits>

namespace ndnsf::di::detail {

/** Source-derived cardinality for costing a single batch. Zero means unknown. */
inline std::int64_t
stepElements(const NativeSplitCandidate& candidate, const std::string& dependencyId,
             std::uint64_t tokens)
{
  const auto fact = candidate.estimatedCosts.find("elements_per_token/" + dependencyId);
  if (fact == candidate.estimatedCosts.end() || !tokens)
    return 0;
  const auto count = std::get_if<std::uint64_t>(&fact->second);
  if (!count || *count > std::numeric_limits<std::int64_t>::max() / tokens)
    return 0;
  return static_cast<std::int64_t>(*count * tokens);
}

} // namespace ndnsf::di::detail

#endif // NDNSF_DI_DETAIL_STEP_CARDINALITY_HPP
