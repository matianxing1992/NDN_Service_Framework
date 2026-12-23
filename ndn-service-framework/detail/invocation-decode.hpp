#ifndef NDN_SERVICE_FRAMEWORK_DETAIL_INVOCATION_DECODE_HPP
#define NDN_SERVICE_FRAMEWORK_DETAIL_INVOCATION_DECODE_HPP

#include "../HybridMessageCrypto.hpp"

#include <boost/asio/post.hpp>

#include <exception>
#include <functional>
#include <string>
#include <utility>

namespace ndn_service_framework::detail {

/** Decode exactly one authenticated plaintext and finish on the owning Face.
 *  Block owns the bytes across a worker handoff. Inline decoding needs no
 *  intermediate vector and no second trip through the Face queue.
 */
template<typename Message, typename Finish>
void
decodeInvocation(boost::asio::io_context& io, BoundedWorkerPool& pool, const ndn::Buffer& bytes,
                 bool v3, Finish finish)
{
  auto [ok, block] = ndn::Block::fromBuffer(bytes);
  const bool exact = ok && block.size() == bytes.size();
  auto decode = [&io, block = std::move(block), exact, v3, finish = std::move(finish)]() mutable {
    Message message;
    std::string error;
    try {
      if (!exact || !(v3 ? message.wireDecodeV3(block) : message.WireDecode(block)))
        error = "wire_decode_failed";
    }
    catch (const std::exception& e) {
      error = *e.what() ? e.what() : "wire_decode_failed";
    }

    if (io.get_executor().running_in_this_thread()) {
      finish(std::move(message), std::move(error));
      return;
    }
    boost::asio::post(io, [finish = std::move(finish), message = std::move(message),
                           error = std::move(error)]() mutable {
      finish(std::move(message), std::move(error));
    });
  };

  if (exact && bytes.size() > HybridMessageCrypto::INLINE_CRYPTO_MAX_BYTES &&
      pool.getThreadCount() != 0) {
    std::function<void()> task = std::move(decode);
    if (!pool.tryPost(task))
      task();
    return;
  }
  decode();
}

} // namespace ndn_service_framework::detail

#endif
