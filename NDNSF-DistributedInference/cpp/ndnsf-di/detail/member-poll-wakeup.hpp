#ifndef NDNSF_DISTRIBUTED_INFERENCE_DETAIL_MEMBER_POLL_WAKEUP_HPP
#define NDNSF_DISTRIBUTED_INFERENCE_DETAIL_MEMBER_POLL_WAKEUP_HPP

#include <atomic>
#include <chrono>
#include <future>

namespace ndnsf::di::detail {

/** Wake the sole reader on first verified progress or terminal completion.
 *  Neither notification transfers ownership of a packet or its admission decision.
 */
class MemberPollWakeup
{
public:
  void
  notify()
  {
    // Progress can race an abort. The future publishes readiness to the reader.
    if (!m_sent.test_and_set(std::memory_order_relaxed))
      m_arrival.set_value();
  }

  /** Called once per batch. A late notification is safe after timeout. */
  bool
  waitUntil(std::chrono::steady_clock::time_point deadline)
  {
    return m_arrival.get_future().wait_until(deadline) == std::future_status::ready;
  }

private:
  std::atomic_flag m_sent = ATOMIC_FLAG_INIT;
  std::promise<void> m_arrival;
};

} // namespace ndnsf::di::detail

#endif // NDNSF_DISTRIBUTED_INFERENCE_DETAIL_MEMBER_POLL_WAKEUP_HPP
