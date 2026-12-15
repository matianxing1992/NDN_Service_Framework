#ifndef NDNSF_DISTRIBUTED_INFERENCE_DETAIL_WORK_READY_NOTIFICATION_HPP
#define NDNSF_DISTRIBUTED_INFERENCE_DETAIL_WORK_READY_NOTIFICATION_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/RuntimeTiming.hpp"

#include <atomic>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace ndnsf::di::detail {

/** Notify a single observer after a result has settled. */
class WorkReadyNotification
{
public:
  bool
  isReady() const noexcept
  {
    return m_ready.load(std::memory_order_acquire);
  }

  void
  subscribe(std::function<void()> observer)
  {
    if (!observer) throw std::invalid_argument("invalid work result observer");
    {
      std::lock_guard lock(m_mutex);
      if (m_registered) throw std::logic_error("work result observer already registered");
      m_registered = true;
      if (!m_ready.load(std::memory_order_relaxed)) {
        m_observer = std::move(observer);
        return;
      }
    }
    observer();
  }

  /** Replace the abandoned continuation with its settlement callback. */
  void
  retire(std::function<void()> observer)
  {
    std::function<void()> abandoned;
    {
      std::lock_guard lock(m_mutex);
      if (!m_ready.load(std::memory_order_relaxed)) {
        abandoned = std::exchange(m_observer, std::move(observer));
        m_registered = true;
        return;
      }
    }
    observer();
  }

  void
  complete() noexcept
  {
    std::function<void()> observer;
    {
      std::lock_guard lock(m_mutex);
      m_ready.store(true, std::memory_order_release);
      observer = std::move(m_observer);
    }
    if (observer) {
      try { observer(); }
      catch (...) { logRuntimeWarn("work result notification failed"); }
    }
  }

private:
  std::mutex m_mutex;
  std::function<void()> m_observer;
  bool m_registered = false;
  std::atomic_bool m_ready{false};
};

} // namespace ndnsf::di::detail

#endif // NDNSF_DISTRIBUTED_INFERENCE_DETAIL_WORK_READY_NOTIFICATION_HPP
