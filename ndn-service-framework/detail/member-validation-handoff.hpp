#ifndef NDNSF_DETAIL_MEMBER_VALIDATION_HANDOFF_HPP
#define NDNSF_DETAIL_MEMBER_VALIDATION_HANDOFF_HPP

#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <utility>

namespace ndn_service_framework::detail {

/** A single waiting reader can take one more MAC check while it verifies a packet.
 *  The Face never waits for space. Closing the poll claims the last accepted check.
 */
class MemberValidationHandoff
{
public:
  using Clock = std::chrono::steady_clock;

  bool
  available() const noexcept
  {
    return m_state.load(std::memory_order_relaxed) == OPEN;
  }

  bool
  tryPost(std::function<void()> check)
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!available() || Clock::now() >= m_until)
      return false;
    m_pending = std::move(check);
    m_state.store(FULL, std::memory_order_relaxed);
    return true;
  }

  /** One reader per operation. Checks must report failure to the operation. */
  template<typename Ready>
  void
  pollUntil(Clock::time_point until, Ready ready)
  {
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      m_until = until;
      m_state.store(OPEN, std::memory_order_relaxed);
    }
    while (Clock::now() < until && !ready()) {
      if (m_state.load(std::memory_order_relaxed) == FULL) {
        take(OPEN)();
      }
      else {
#if defined(__i386__) || defined(__x86_64__)
        __builtin_ia32_pause();
#endif
      }
    }
    if (auto last = take(CLOSED))
      last();
  }

private:
  enum State { CLOSED, OPEN, FULL };

  std::function<void()>
  take(State next)
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_state.store(next, std::memory_order_relaxed);
    return std::exchange(m_pending, {});
  }

private:
  std::mutex m_mutex;
  std::atomic<State> m_state{CLOSED};
  Clock::time_point m_until;
  std::function<void()> m_pending;
};

} // namespace ndn_service_framework::detail

#endif // NDNSF_DETAIL_MEMBER_VALIDATION_HANDOFF_HPP
