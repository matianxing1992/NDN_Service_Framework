#ifndef NDNSF_DI_DETAIL_PLACEMENT_PROBE_BUDGET_HPP
#define NDNSF_DI_DETAIL_PLACEMENT_PROBE_BUDGET_HPP

#include "../NativePlanning.hpp"

#include <map>
#include <set>
#include <string>
#include <utility>

namespace ndnsf::di::detail {

/** One request-cost assignment needs both observations. Keep both sets in
 * Data direction until emitting the reverse Interests for RTT samples. */
struct PlacementProbeBundle
{
  using Edge = std::pair<std::string, std::string>;
  static constexpr size_t LIMIT = 16;

  std::set<Edge> rates;
  std::set<Edge> rtts;

  bool
  include(const PlacementProbeBundle& other)
  {
    auto combined = *this;
    combined.rates.insert(other.rates.begin(), other.rates.end());
    combined.rtts.insert(other.rtts.begin(), other.rtts.end());
    if (combined.rates.size() + combined.rtts.size() > LIMIT)
      return false;
    *this = std::move(combined);
    return true;
  }

  NativePlacementProbeIntentV1
  intent() const
  {
    std::map<std::string, NativePlacementProbeObserverV1> observers;
    for (const auto& [from, to] : rates)
      observers[to].goodputEdges.push_back({from, to});
    for (const auto& [from, to] : rtts)
      observers[to].rttPairs.push_back({to, from});
    NativePlacementProbeIntentV1 result;
    for (auto& [name, observer] : observers) {
      observer.observerProvider = name;
      result.observers.push_back(std::move(observer));
    }
    return result;
  }
};

} // namespace ndnsf::di::detail

#endif // NDNSF_DI_DETAIL_PLACEMENT_PROBE_BUDGET_HPP
