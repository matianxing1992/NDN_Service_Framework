#ifndef NDNSF_EXPERIMENTS_QWEN4_EP_TENSOR_SEGMENT_HPP
#define NDNSF_EXPERIMENTS_QWEN4_EP_TENSOR_SEGMENT_HPP

#include <ndn-cxx/name.hpp>

#include <algorithm>
#include <cstdint>

namespace ndnsf::di::ep {

/** Fast socket routing hint only. The Face and Core still admit the original packet. */
inline bool
isBareTensorSegment(const ndn::Block& packet, const ndn::Name& prefix)
{
  if ((packet.type() != ndn::tlv::Data && packet.type() != ndn::tlv::Interest) ||
      packet.value_size() == 0 || prefix.empty())
    return false;

  const auto* pos = packet.value();
  const auto* end = pos + packet.value_size();
  std::uint32_t type = 0;
  std::uint64_t length = 0;
  if (!ndn::tlv::readType(pos, end, type) || type != ndn::tlv::Name ||
      !ndn::tlv::readVarNumber(pos, end, length) ||
      length > static_cast<std::uint64_t>(end - pos))
    return false;

  // Compare whole encoded components, as in Fast's longest-prefix lookup.
  const auto components = prefix.wireEncode().value_bytes();
  if (length <= components.size() || !std::equal(components.begin(), components.end(), pos))
    return false;
  end = pos + length;
  pos += components.size();
  // Walk the suffix at TLV boundaries. A MANIFEST or a component containing
  // segment-like bytes must still go through the ordinary observer.
  while (pos != end) {
    if (!ndn::tlv::readType(pos, end, type) || type > 65535 ||
        !ndn::tlv::readVarNumber(pos, end, length) ||
        length > static_cast<std::uint64_t>(end - pos))
      return false;
    pos += length;
  }
  return type == ndn::tlv::SegmentNameComponent &&
         (length == 1 || length == 2 || length == 4 || length == 8);
}

} // namespace ndnsf::di::ep

#endif // NDNSF_EXPERIMENTS_QWEN4_EP_TENSOR_SEGMENT_HPP
