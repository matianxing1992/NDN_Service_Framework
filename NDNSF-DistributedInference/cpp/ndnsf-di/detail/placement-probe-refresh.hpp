#ifndef NDNSF_DI_DETAIL_PLACEMENT_PROBE_REFRESH_HPP
#define NDNSF_DI_DETAIL_PLACEMENT_PROBE_REFRESH_HPP

#include "../NativePlanning.hpp"
#include "ndn-service-framework/NetworkProbeRate.hpp"

#include <ndn-cxx/encoding/tlv.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <vector>

namespace ndnsf::di::detail {

/** The signed scope carries an ordered pair of boot commitments in its nonce.
 * Keep the suffix (16 fresh random bytes in hex) separate from scheduling jitter. */
struct PlacementRefreshScope
{
  static constexpr std::chrono::milliseconds WINDOW{1500};
  // Four intersecting paths must fit one cadence, including grant time.
  static constexpr std::chrono::milliseconds PAIR_WINDOW{500};
  static constexpr char TAG[] = "refresh1.";
  static constexpr std::size_t BOOT_LENGTH = 24;
  std::map<std::string, std::string> boots;
  std::string prefix;
  std::chrono::milliseconds window = WINDOW;

  static std::string
  bootTag(const std::string& epoch)
  {
    return nativePlanningDigest(epoch).substr(7, BOOT_LENGTH);
  }

  static bool
  matches(const std::string& nonce, const std::string& localBoot, bool peer)
  {
    constexpr auto start = sizeof(TAG) - 1;
    return nonce.size() == start + 2 * BOOT_LENGTH + 32 &&
           nonce.rfind(TAG, 0) == 0 &&
           nonce.compare(start + (peer ? BOOT_LENGTH : 0), BOOT_LENGTH,
                         bootTag(localBoot)) == 0;
  }
};

/** Shared by all users of one Provider's registered probe handler. Charge both
 * directions before granting a maintenance scope, including failed exchanges.
 * The warmed train contains 16 Interest/Data pairs, not the legacy four. */
class PlacementRefreshBudget
{
public:
  using Clock = std::chrono::steady_clock;
  static constexpr std::uint64_t BURST = 192 * 1024;
  static constexpr std::uint64_t PER_MINUTE = 128 * 1024;
  static constexpr std::uint64_t CONTROL = 2 * ndn::MAX_NDN_PACKET_SIZE;
  static constexpr std::uint64_t TRAIN =
    ndn_service_framework::NETWORK_PROBE_WARMED_SEGMENTS * (2048 + 6144);
  static_assert(CONTROL + TRAIN <= BURST);

  // Even starting with a full bucket, two trains need this much refill time.
  static constexpr auto TRAIN_SPACING = std::chrono::milliseconds(
    ((2 * (CONTROL + TRAIN) - BURST) * 60000 + PER_MINUTE - 1) / PER_MINUTE);

  // One RTT and one four-packet train share one grant. A full window
  // between grants also bounds failed/early completions across all users.
  bool
  admitPair(Clock::time_point now, Clock::time_point deadline)
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (deadline <= now || now < m_busyUntil)
      return false;
    m_busyUntil = std::max(deadline, now + PlacementRefreshScope::PAIR_WINDOW);
    return true;
  }

  bool
  admit(bool throughput, Clock::time_point now, Clock::time_point deadline)
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (deadline <= now || now < m_busyUntil)
      return false;
    if (m_updated && now > *m_updated) {
      const auto seconds = std::chrono::duration<double>(now - *m_updated).count();
      m_balance = std::min<double>(BURST, m_balance + seconds * PER_MINUTE / 60);
    }
    m_updated = now;
    const auto charge = CONTROL + (throughput ? TRAIN : CONTROL);
    if (m_balance < charge)
      return false;
    m_balance -= charge;
    m_busyUntil = deadline;
    return true;
  }

private:
  std::mutex m_mutex;
  Clock::time_point m_busyUntil{};
  std::optional<Clock::time_point> m_updated;
  double m_balance = BURST;
};

/** Serial, operation-owned queue. Only completion of one item arms its successor. */
class PlacementProbeRefresh
{
public:
  using Clock = std::chrono::steady_clock;
  using Duration = std::chrono::milliseconds;

  explicit PlacementProbeRefresh(std::uint32_t seed)
    : m_random(seed)
  {
  }

  PlacementProbeRefresh(const std::map<std::string, std::string>& boots,
                        const std::vector<NativeJson>& rttPairs,
                        const std::vector<NativeJson>& goodputEdges,
                        bool shortPeriod, Clock::time_point now, std::uint32_t seed)
    : PlacementProbeRefresh(seed)
  {
    const auto append = [&](const auto& pairs, bool throughput, Duration period) {
      for (const auto& pair : pairs) {
        const auto src = pair.at("src_provider").template get<std::string>();
        const auto dst = pair.at("dst_provider").template get<std::string>();
        if (src == dst || !boots.count(src) || !boots.count(dst))
          continue;
        NativePlacementProbeObserverV1 observer;
        observer.observerProvider = throughput ? dst : src;
        (throughput ? observer.goodputEdges : observer.rttPairs).push_back({src, dst});
        m_items.push_back({std::move(observer), period, now + jitter(period, true)});
      }
    };
    append(rttPairs, false, Duration(shortPeriod ? 1000 : 30000));
    append(goodputEdges, true, Duration(shortPeriod ? 2000 : 120000));
  }

  struct Item
  {
    NativePlacementProbeObserverV1 observer;
    Duration period;
    Clock::time_point due;
    unsigned failures = 0;
    std::string pairedPeerBoot = {};
    Clock::time_point available{};

    Clock::time_point
    dispatchAt() const
    {
      return std::max(due, available);
    }

    bool
    overlaps(const Item& other) const
    {
      const auto& a = observer.rttPairs.empty() ? observer.goodputEdges.front()
                                                : observer.rttPairs.front();
      const auto& b = other.observer.rttPairs.empty() ? other.observer.goodputEdges.front()
                                                      : other.observer.rttPairs.front();
      return a.sourceProvider == b.sourceProvider || a.sourceProvider == b.destinationProvider ||
             a.destinationProvider == b.sourceProvider ||
             a.destinationProvider == b.destinationProvider;
    }
  };

  void
  addInferencePairs(const std::map<std::string, std::string>& boots,
                    const std::vector<NativeJson>& rttPairs,
                    const std::vector<NativeJson>& goodputEdges, Clock::time_point now)
  {
    for (const auto& edge : goodputEdges) {
      const auto source = edge.at("src_provider").get<std::string>();
      const auto receiver = edge.at("dst_provider").get<std::string>();
      if (boots.count(source) && boots.count(receiver) &&
          std::any_of(rttPairs.begin(), rttPairs.end(), [&](const NativeJson& rtt) {
            return rtt.at("src_provider") == receiver && rtt.at("dst_provider") == source;
          }))
        addPair(source, receiver, boots.at(source), now);
    }
  }

  void
  addPair(const std::string& source, const std::string& receiver,
          const std::string& peerBoot, Clock::time_point now)
  {
    if (source == receiver || peerBoot.empty())
      return;
    const Duration period{3000};
    m_items.push_back({{receiver, {{receiver, source}}, {{source, receiver}}},
                       period, now + jitter(period, true), 0, peerBoot});
  }

  Item*
  next()
  {
    if (m_items.empty())
      return nullptr;
    auto first = std::min_element(m_items.begin(), m_items.end(), [](const auto& a, const auto& b) {
      if (a.dispatchAt() == b.dispatchAt())
        return a.due < b.due;
      return a.dispatchAt() < b.dispatchAt();
    });
    // An RTT grant would fence the same endpoints until its deadline. Let
    // an imminent train use its own jittered slot instead of starving it.
    auto chosen = first;
    if (first->pairedPeerBoot.empty() && !first->observer.rttPairs.empty()) {
      for (auto it = m_items.begin(); it != m_items.end(); ++it) {
        if (it->failures == 0 && !it->observer.goodputEdges.empty() && first->overlaps(*it) &&
            it->due < first->due + PlacementRefreshScope::WINDOW &&
            (chosen == first || it->due < chosen->due))
          chosen = it;
      }
    }
    return &*chosen;
  }

  void
  finish(Item& item, Clock::time_point now, bool success)
  {
    item.failures = success ? 0 : std::min(2U, item.failures + 1);
    item.due = now + std::min(item.period * 4,
                              jitter(item.period, false) * (1 << item.failures));
    // Completion does not revoke either Provider's accepted scope.
    for (auto& pending : m_items) {
      if (!pending.overlaps(item))
        continue;
      // Preserve the oldest due time on a busy shared endpoint. Clamping
      // every overdue edge to the same time would favor insertion order.
      if (!item.pairedPeerBoot.empty()) {
        pending.available = now + PlacementRefreshScope::PAIR_WINDOW;
        continue;
      }
      const bool twoTrains = success && !item.observer.goodputEdges.empty() &&
                             !pending.observer.goodputEdges.empty();
      const auto gap = twoTrains ? PlacementRefreshBudget::TRAIN_SPACING :
                                   PlacementRefreshScope::WINDOW;
      pending.due = std::max(pending.due, now + gap);
    }
  }

private:
  Duration
  jitter(Duration period, bool initial)
  {
    const auto low = initial ? 0 : period.count() * 4 / 5;
    const auto high = initial ? period.count() : period.count() * 6 / 5;
    return Duration(std::uniform_int_distribution<std::int64_t>(low, high)(m_random));
  }

  std::mt19937 m_random;
  std::vector<Item> m_items;
};

} // namespace ndnsf::di::detail

#endif // NDNSF_DI_DETAIL_PLACEMENT_PROBE_REFRESH_HPP
