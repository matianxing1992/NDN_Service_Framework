#ifndef NDN_SERVICE_FRAMEWORK_SERVICE_EVENT_LOOP_HPP
#define NDN_SERVICE_FRAMEWORK_SERVICE_EVENT_LOOP_HPP

#include <ndn-cxx/face.hpp>
#include <boost/asio/io_context.hpp>

namespace ndn_service_framework {

inline constexpr bool DEFAULT_POLL_FACE = true;

/** Run the Face on its owning thread until stopped or out of work.
 *  Polling needs a CPU per endpoint. Pass false to block when idle.
 *  Both modes use the Face's own exception handling and shutdown path.
 */
inline void
processServiceEvents(ndn::Face& face, bool pollFace = DEFAULT_POLL_FACE)
{
  if (!pollFace) {
    face.processEvents();
    return;
  }

  do {
    face.processEvents(ndn::time::milliseconds(-1));
  } while (!face.getIoContext().stopped());
}

} // namespace ndn_service_framework

#endif
