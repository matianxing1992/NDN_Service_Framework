#ifndef NDNSF_EXAMPLES_STREAM_EVENT_POLL_HPP
#define NDNSF_EXAMPLES_STREAM_EVENT_POLL_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/Runtime.hpp"

#include <optional>
#include <stdexcept>

namespace ndnsf::examples {

/** Poll once while awaiting the terminal frame. An empty result means to
 *  check cancellation and the original deadline before polling again.
 */
template<typename Read>
std::optional<di::Event>
pollStreamEvent(Read read)
{
  try {
    auto event = read();
    // The reliable reader propagates operation failures before returning EOF.
    if (!event)
      throw std::runtime_error("NATIVE_STREAM_ORACLE_FAILED: terminal event missing");
    return event;
  }
  catch (const di::DiError& error) {
    if (error.code() != "WAIT_TIMEOUT" || error.domain() != "local" ||
        error.boundary() != "wait")
      throw;
    // Completion can race a local timeout. Only the reader can tell whether
    // a final event is queued, even when the result is already available.
    return std::nullopt;
  }
}

} // namespace ndnsf::examples

#endif // NDNSF_EXAMPLES_STREAM_EVENT_POLL_HPP
