#ifndef NDNSF_DI_DETAIL_TENSOR_READ_TRANSPORT_HPP
#define NDNSF_DI_DETAIL_TENSOR_READ_TRANSPORT_HPP

#include <ndn-cxx/transport/unix-transport.hpp>

#include <utility>

namespace ndnsf::di::detail {

/** A read-only auxiliary Face has no registered prefix. Its PIT empties between
 * tensor batches, even when a late Data packet is only partly read. Keep the
 * stream decoder running until close and suppress delivery while idle.
 */
class TensorReadTransport final : public ndn::UnixTransport
{
public:
  using ndn::UnixTransport::UnixTransport;

  void
  connect(boost::asio::io_context& io, ReceiveCallback receive) override
  {
    m_draining = false;
    ndn::UnixTransport::connect(io, [this, receive = std::move(receive)](const ndn::Block& wire) {
      if (!m_draining)
        receive(wire);
    });
  }

  void
  pause() override
  {
    if (getState() == State::RUNNING) {
      m_draining = true;
      setState(State::PAUSED);
    }
  }

  void
  resume() override
  {
    if (m_draining && getState() == State::PAUSED) {
      m_draining = false;
      setState(State::RUNNING);
      return;
    }
    // The initial connection has no outstanding read yet.
    ndn::UnixTransport::resume();
  }

private:
  bool m_draining = false;
};

} // namespace ndnsf::di::detail

#endif // NDNSF_DI_DETAIL_TENSOR_READ_TRANSPORT_HPP
