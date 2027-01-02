#ifndef NDN_SERVICE_FRAMEWORK_DETAIL_EXCLUSIVE_ACK_HPP
#define NDN_SERVICE_FRAMEWORK_DETAIL_EXCLUSIVE_ACK_HPP

#include <ndn-cxx/name.hpp>

#include <algorithm>
#include <chrono>

namespace ndn_service_framework::detail {

/** One offer per Provider, serialized with the pending request and token tables. */
class ExclusiveAck
{
public:
  using Clock = std::chrono::steady_clock;
  using Time = Clock::time_point;
  static constexpr auto MAX_WAIT = std::chrono::seconds(5);

  bool
  occupied() const noexcept
  {
    return !m_owner.empty();
  }

  bool
  acquire(const ndn::Name& key)
  {
    if (!m_owner.empty() || key.empty()) {
      return false;
    }
    m_owner = key;
    m_until = Time::min();
    return true;
  }

  bool
  offer(const ndn::Name& key, Time now, Time limit)
  {
    if (key != m_owner || key.empty() || m_until != Time::min() || now >= limit) {
      return false;
    }
    m_until = std::min(now + MAX_WAIT, limit);
    return true;
  }

  Time
  deadline() const
  {
    return m_until;
  }

  bool
  decide(const ndn::Name& key, Time now, bool selected)
  {
    if (key != m_owner || now >= m_until || m_until == Time::max()) {
      return false;
    }
    if (selected) {
      m_until = Time::max(); // The execution fence now owns the lifetime.
    }
    else {
      release(key);
    }
    return true;
  }

  bool
  expire(const ndn::Name& key, Time until, Time now)
  {
    if (key != m_owner || m_until != until || now < until ||
        until == Time::min() || until == Time::max()) {
      return false;
    }
    release(key);
    return true;
  }

  bool
  release(const ndn::Name& key)
  {
    if (!key.empty() && m_owner == key) {
      m_owner.clear();
      m_until = Time::min();
      return true;
    }
    return false;
  }

private:
  ndn::Name m_owner;
  Time m_until = Time::min();
};

} // namespace ndn_service_framework::detail

#endif // NDN_SERVICE_FRAMEWORK_DETAIL_EXCLUSIVE_ACK_HPP
