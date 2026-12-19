#ifndef NDNSF_EXPERIMENTS_QWEN4_EP_TENSOR_EXCHANGE_HPP
#define NDNSF_EXPERIMENTS_QWEN4_EP_TENSOR_EXCHANGE_HPP

#include <ndn-cxx/encoding/block-helpers.hpp>
#include <ndn-cxx/name.hpp>

#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <ostream>
#include <string>
#include <unordered_map>
#include <utility>

namespace ndnsf::di::ep {

/** Face-thread counters for the two serial directions of this fixed EP experiment.
 *  Retries count toward the same operation. No packet or tensor content is retained.
 */
class TensorExchangeLog
{
private:
  struct PacketTotals
  {
    std::uint64_t count = 0;
    std::uint64_t bytes = 0;
  };

  struct SegmentSamples
  {
    // One full top-k decode reply fits in ten segments in this fixture.
    // Prefill and retries still contribute to the complete totals below.
    static constexpr std::size_t SAMPLED_SEGMENTS = 10;
    std::array<std::int64_t, SAMPLED_SEGMENTS> segmentInterestUs{};
    std::array<std::int64_t, SAMPLED_SEGMENTS> segmentDataUs{};
  };

  struct ExchangeWire
  {
    PacketTotals sentInterests;
    PacketTotals receivedInterests;
    PacketTotals sentData;
    PacketTotals receivedData;
    std::int64_t firstInterestUs = 0;
    std::int64_t lastDataUs = 0;
    std::unique_ptr<SegmentSamples> samples;
  };

  static void
  sampleSegment(SegmentSamples& exchange, const ndn::Name& name, bool data, std::int64_t us)
  {
    const auto& component = name.get(-1);
    if (!component.isSegment())
      return;
    std::uint64_t segment;
    try {
      segment = component.toSegment();
    }
    catch (const ndn::tlv::Error&) {
      return;
    }
    if (segment >= exchange.segmentInterestUs.size())
      return;
    auto& stamp = data ? exchange.segmentDataUs[segment]
                       : exchange.segmentInterestUs[segment];
    if (!stamp)
      stamp = us;
  }

  // Own just the Name TLV-VALUE through INDEX/<operation>, including component types.
  using Records = std::unordered_map<std::string, ExchangeWire>;

public:
  explicit
  TensorExchangeLog(std::size_t capacity, bool detailed)
    : m_capacity(capacity)
    , m_detailed(detailed)
  {
  }

  TensorExchangeLog(const TensorExchangeLog&) = delete;
  TensorExchangeLog& operator=(const TensorExchangeLog&) = delete;

  /** Reuse the operation prefix for adjacent bare segments, including retransmissions. */
  void
  recordSegment(ndn::span<const std::uint8_t> nameValue, std::size_t prefixSize,
                std::size_t wireBytes, bool data, bool outgoing, std::int64_t us)
  {
    auto* recent = m_recent[data == outgoing];
    if (recent && !m_detailed) {
      const auto& key = recent->first;
      if (nameValue.size() >= key.size() &&
          std::memcmp(key.data(), nameValue.data(), key.size()) == 0) {
        count(recent->second, wireBytes, data, outgoing, us);
        return;
      }
    }
    // Only copy the Name on a miss. The transport buffer may contain a large Data body.
    const ndn::Name name(ndn::makeBinaryBlock(ndn::tlv::Name, nameValue));
    record(name, prefixSize, wireBytes, data, outgoing, us);
  }

  void
  record(const ndn::Name& name, std::size_t prefixSize, std::size_t wireBytes,
         bool data, bool outgoing, std::int64_t us)
  {
    static const ndn::name::Component operation("OP");
    static const ndn::name::Component index("INDEX");
    for (std::size_t i = prefixSize; i + 3 < name.size(); ++i) {
      if (name.get(i) != operation || name.get(i + 2) != index)
        continue;
      auto key = ndn::readString(name.getPrefix(i + 4).wireEncode());
      if (m_exchangeWire.size() >= m_capacity && m_exchangeWire.find(key) == m_exchangeWire.end()) {
        m_exchangeWireTruncated = true;
        return;
      }
      auto [pos, inserted] = m_exchangeWire.try_emplace(std::move(key));
      if (inserted && m_detailed)
        pos->second.samples = std::make_unique<SegmentSamples>();
      m_recent[data == outgoing] = &*pos;
      count(pos->second, wireBytes, data, outgoing, us);
      if (m_detailed)
        sampleSegment(*pos->second.samples, name, data, us);
      return;
    }
  }

  void
  report(std::ostream& out) const
  {
    for (const auto& [key, exchange] : m_exchangeWire) {
      const ndn::Name name(ndn::makeStringBlock(ndn::tlv::Name, key));
      out << "EP_EXCHANGE_WIRE name=" << name.toUri(ndn::name::UriFormat::CANONICAL)
          << " interests=" << exchange.sentInterests.count
          << " interestBytes=" << exchange.sentInterests.bytes
          << " data=" << exchange.sentData.count
          << " dataBytes=" << exchange.sentData.bytes
          << " receivedInterests=" << exchange.receivedInterests.count
          << " receivedInterestBytes=" << exchange.receivedInterests.bytes
          << " receivedData=" << exchange.receivedData.count
          << " receivedDataBytes=" << exchange.receivedData.bytes
          << " firstInterestUs=" << exchange.firstInterestUs
          << " lastDataUs=" << exchange.lastDataUs;
      if (const auto& samples = exchange.samples) {
        out << " segmentInterestUs=";
        for (std::size_t i = 0; i < samples->segmentInterestUs.size(); ++i)
          out << (i ? "," : "") << samples->segmentInterestUs[i];
        out << " segmentDataUs=";
        for (std::size_t i = 0; i < samples->segmentDataUs.size(); ++i)
          out << (i ? "," : "") << samples->segmentDataUs[i];
      }
      out << '\n';
    }
    if (m_exchangeWireTruncated)
      out << "EP_EXCHANGE_WIRE_LIMIT reached\n";
  }

private:
  static void
  count(ExchangeWire& exchange, std::size_t wireBytes, bool data, bool outgoing, std::int64_t us)
  {
    auto& totals = data ? (outgoing ? exchange.sentData : exchange.receivedData)
                        : (outgoing ? exchange.sentInterests : exchange.receivedInterests);
    ++totals.count;
    totals.bytes += wireBytes;
    if (!data && outgoing && !exchange.firstInterestUs)
      exchange.firstInterestUs = us;
    if (data && !outgoing)
      exchange.lastDataUs = us;
  }

  const std::size_t m_capacity;
  const bool m_detailed;
  bool m_exchangeWireTruncated = false;
  Records m_exchangeWire;
  // Rehash preserves pointers to elements. Records live until both directions are reported.
  std::array<Records::value_type*, 2> m_recent{};
};

} // namespace ndnsf::di::ep

#endif // NDNSF_EXPERIMENTS_QWEN4_EP_TENSOR_EXCHANGE_HPP
