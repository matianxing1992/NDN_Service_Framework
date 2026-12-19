#ifndef NDNSF_DETAIL_MEMBER_SIGNING_HPP
#define NDNSF_DETAIL_MEMBER_SIGNING_HPP

#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>

#include <atomic>
#include <cstddef>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>

namespace ndn_service_framework::detail {

/** One outstanding signing handler per Face event loop. Only the publisher
 *  touches the cache. It never waits for a queued handler to start.
 */
class MemberSigning final : public boost::asio::io_context::service
{
public:
  inline static boost::asio::execution_context::id id;
  static constexpr std::size_t MAX_ASSIST = 4;

  explicit
  MemberSigning(boost::asio::io_context& io)
    : service(io)
  {
  }

  template<typename Sign>
  void
  run(std::size_t count, Sign sign)
  {
    std::shared_ptr<Batch> batch;
    if (count > 1) {
      std::lock_guard<std::mutex> lock(m_mutex);
      if (m_pending.expired()) {
        batch = std::make_shared<Batch>();
        m_pending = batch;
      }
    }
    if (!batch) {
      for (std::size_t i = 0; i < count; ++i)
        sign(i);
      return;
    }

    batch->assist = [&] {
      // Bound the time away from network events even for large prefill batches.
      for (std::size_t n = 0; n < MAX_ASSIST; ++n) {
        const auto i = batch->next.fetch_add(1, std::memory_order_relaxed);
        if (i >= count)
          break;
        sign(i);
      }
    };
    try {
      boost::asio::post(get_io_context(), [batch] {
        std::unique_lock<std::mutex> lock(batch->mutex, std::try_to_lock);
        if (lock && batch->assist) {
          try {
            batch->assist();
          }
          catch (...) {
            batch->error = std::current_exception();
          }
        }
      });
      for (;;) {
        const auto i = batch->next.fetch_add(1, std::memory_order_relaxed);
        if (i >= count)
          break;
        sign(i);
      }
    }
    catch (...) {
      batch->close();
      throw;
    }
    if (auto error = batch->close())
      std::rethrow_exception(error);
  }

private:
  struct Batch
  {
    // Join an active signer or detach all borrowed state from a late post.
    std::exception_ptr
    close()
    {
      std::lock_guard<std::mutex> lock(mutex);
      assist = {};
      return error;
    }

    std::atomic_size_t next{0};
    std::mutex mutex;
    std::function<void()> assist;
    std::exception_ptr error;
  };

  std::mutex m_mutex;
  std::weak_ptr<Batch> m_pending;
};

} // namespace ndn_service_framework::detail

#endif // NDNSF_DETAIL_MEMBER_SIGNING_HPP
