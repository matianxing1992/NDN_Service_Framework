#ifndef NDN_SERVICE_FRAMEWORK_SERVICE_EVENT_LOOP_HPP
#define NDN_SERVICE_FRAMEWORK_SERVICE_EVENT_LOOP_HPP

#include <ndn-cxx/face.hpp>
#include <boost/asio/io_context.hpp>

namespace ndn_service_framework {

/** Run the Face on its owning thread until stopped or out of work.
 *  Active polling is opt-in and needs a CPU dedicated to this event loop.
 *  Both modes use the Face's own exception handling and shutdown path.
 */
inline void
processServiceEvents(ndn::Face& face, bool pollFace = false)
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
