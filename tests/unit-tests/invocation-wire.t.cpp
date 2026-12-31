#include "ndn-service-framework/HybridMessageCrypto.hpp"
#include "ndn-service-framework/NDNSFMessages.hpp"

#include "ndn-service-framework/detail/exclusive-ack.hpp"

#include <boost/test/unit_test.hpp>

namespace ndn_service_framework::test {

BOOST_AUTO_TEST_SUITE(GenericDynamicApi)
BOOST_AUTO_TEST_SUITE(PreparedAndMessages)

BOOST_AUTO_TEST_CASE(ExclusiveAckOwnership)
{
  using namespace std::chrono_literals;
  ndn_service_framework::detail::ExclusiveAck slot;
  const ndn::Name a("/A/service/r1"), b("/B/service/r1"), next("/A/service/r2");
  const auto t = std::chrono::steady_clock::now();
  BOOST_REQUIRE(slot.acquire(a));
  BOOST_CHECK(!slot.acquire(a));
  BOOST_CHECK(!slot.acquire(b));
  BOOST_REQUIRE(slot.offer(a, t, t + 60s));
  BOOST_CHECK(slot.deadline() == t + 5s);
  BOOST_CHECK(!slot.offer(a, t + 1s, t + 10s));
  BOOST_CHECK(!slot.acquire(next));
  BOOST_CHECK(!slot.decide(b, t + 1s, false));
  BOOST_REQUIRE(slot.decide(a, t + 2s, false));
  BOOST_REQUIRE(slot.acquire(b));
  BOOST_REQUIRE(slot.offer(b, t + 2s, t + 10s));
  BOOST_CHECK(!slot.expire(a, t + 5s, t + 5s));
  BOOST_REQUIRE(slot.decide(b, t + 7s - 1ms, true));
  BOOST_CHECK(!slot.expire(b, t + 7s, t + 15s));
  BOOST_CHECK(!slot.decide(b, t + 15s, false));
  slot.release(a);
  BOOST_CHECK(!slot.acquire(next));
  slot.release(b);
  BOOST_REQUIRE(slot.acquire(next));
  BOOST_REQUIRE(slot.offer(next, t, t + 2s));
  BOOST_CHECK(!slot.expire(next, t + 2s, t + 1s));
  BOOST_CHECK(!slot.decide(next, t + 2s, true));
  BOOST_REQUIRE(slot.expire(next, t + 2s, t + 2s));
  BOOST_CHECK(!slot.decide(next, t + 3s, true));
  BOOST_CHECK(slot.acquire(a));
}

BOOST_AUTO_TEST_CASE(V3InvocationWire)
{
  // Numeric field IDs, literal Name TLVs and scalar values are independent of the codec.
  auto item = [] (uint32_t type, const std::string& value) {
    return ndn::makeStringBlock(type, value);
  };
  auto byte = [&] (uint32_t type, uint8_t value) {
    return item(type, std::string(1, static_cast<char>(value)));
  };
  auto packet = [] (uint32_t type, std::initializer_list<ndn::Block> children) {
    ndn::Block b(type);
    for (const auto& child : children) {
      b.push_back(child);
    }
    b.encode();
    return b;
  };
  const auto version = packet(0xf700, {byte(0xf701, 5), byte(0xf702, 9)});
  const std::string user(32, 'a'), provider(32, 'b');
  const auto u = item(170, user);
  const auto p = item(171, provider);
  const auto strategy = byte(155, 2);
  const auto target = item(158, "/8=B");
  const auto attempt = byte(0xf626, 1);
  const auto name = packet(0xf901, {packet(7, {item(8, "X")})});
  const auto key = item(0xf902, std::string(32, 'k'));
  const auto empty = item(151, "");
  RequestMessage req;
  req.setControllerVersion({5, 9});
  req.setUserToken(user);
  req.setStrategy(2);
  BOOST_CHECK(req.wireEncodeV3() == packet(128, {u, strategy, version}));
  RequestCapabilities capabilities;
  capabilities.setField(RequestCapabilities::EXCLUSIVE_ACK_FIELD, "required");
  auto exclusive = req;
  exclusive.setRequestCapabilities(capabilities);
  RequestMessage decodedOffer;
  BOOST_REQUIRE(decodedOffer.wireDecodeV3(exclusive.wireEncodeV3()));
  BOOST_CHECK(decodedOffer.usesExclusiveAck());
  BOOST_CHECK(!req.usesExclusiveAck());
  BOOST_CHECK(!RequestMessage(req).hasPayload());
  BOOST_CHECK(!RequestMessage(req).hasDiscoveryPayload());
  for (size_t n : {0, 4096, 4097}) {
    const auto b = packet(128, {u, strategy, item(151, std::string(n, 'd')), version});
    if (n > 4096) {
      BOOST_CHECK(!req.wireDecodeV3(b));
      BOOST_CHECK(!req.hasDiscoveryPayload());
      continue;
    }
    BOOST_REQUIRE(req.wireDecodeV3(b));
    BOOST_CHECK(req.hasDiscoveryPayload());
    BOOST_CHECK_EQUAL(req.getDiscoveryPayload().size(), n);
    BOOST_CHECK(RequestMessage(req).wireEncodeV3() == b);
  }
  const auto first = packet(128, {u, strategy, target, name, key, empty, byte(189, 2), version});
  const auto warm = packet(128, {u, strategy, p, target, item(0xf900, ""), byte(189, 1), version});
  for (const auto& bad : {packet(128, {strategy, u, version}),
                          packet(128, {u, strategy, empty, empty, version}),
                          packet(128, {u, strategy, name, key, version}),
                          packet(128, {u, strategy, p, target, byte(189, 2), version}),
                          packet(128, {u, strategy, target, byte(189, 1), version}),
                          packet(128, {u, strategy, target, name, byte(189, 2), version}),
                          packet(128, {u, strategy, target, item(0xf900, "x"), name, key,
                                       byte(189, 2), version})}) {
    BOOST_CHECK(!req.wireDecodeV3(bad));
  }
  const auto overlong = item(0xf901, std::string("\x07\x05\xfd\x00\x08\x01X", 7));
  BOOST_CHECK(!req.wireDecodeV3(packet(128, {u, strategy, target, overlong, key,
                                           byte(189, 2), version})));
  BOOST_REQUIRE(req.wireDecodeV3(first));
  BOOST_REQUIRE(req.getExternalPayload());
  BOOST_CHECK(req.getExternalPayload()->name == ndn::Name("/X"));
  BOOST_CHECK(req.wireEncodeV3() == first);
  BOOST_REQUIRE(req.wireDecodeV3(warm));
  BOOST_CHECK(!req.getExternalPayload() && req.hasPayload() && req.getPayload().empty());
  BOOST_CHECK(req.wireEncodeV3() == warm);

  RequestAckMessage ack;
  ack.setControllerVersion({5, 9});
  ack.setUserToken(user);
  ack.setProviderToken(provider);
  BOOST_CHECK_THROW(ack.wireEncodeV3(), std::invalid_argument);
  ack.setStatus(true);
  BOOST_CHECK(RequestAckMessage(ack).wireEncodeV3() == packet(130, {u, p, version}));
  const ndn::Buffer metaData{0x41, 0x00, 0x42};
  ack.setAckMetaData(metaData);
  const auto withMetaData = packet(130, {u, p, item(151, std::string("A\0B", 3)), version});
  BOOST_CHECK(ack.wireEncodeV3() == withMetaData);
  BOOST_REQUIRE(ack.wireDecodeV3(withMetaData));
  BOOST_CHECK(ack.getAckMetaData() == metaData);
  BOOST_CHECK(ack.getPayload() == metaData);
  BOOST_REQUIRE(ack.wireDecodeV3(packet(130, {u, p, version})));
  BOOST_CHECK(!ack.hasPayload());
  ack.setAckMetaData({});
  BOOST_CHECK(ack.wireEncodeV3() == packet(130, {u, p, empty, version}));
  BOOST_CHECK(!ack.wireDecodeV3(packet(130, {byte(152, 0), u, p, version})));
  BOOST_CHECK(!ack.wireDecodeV3(packet(130, {u, p, byte(152, 1), version})));
  BOOST_CHECK(!ack.wireDecodeV3(packet(130, {u, p, p, version})));
  BOOST_CHECK(!ack.wireDecodeV3(packet(130, {u, item(171, "bad"), version})));
  BOOST_REQUIRE(ack.wireDecodeV3(packet(130, {u, p, empty, version})));
  BOOST_CHECK(ack.getStatus() && ack.hasPayload() && ack.getAckMetaData().empty());
  ack.Clear();
  BOOST_CHECK(!ack.hasPayload());
  ack.setStatus(false);
  const auto legacy = ack.WireEncode();
  BOOST_CHECK(!ack.wireDecodeV3(legacy));
  BOOST_REQUIRE(ack.WireDecode(legacy));
  BOOST_CHECK(!ack.getStatus());

  ServiceSelectionMessage selection;
  const auto id = item(154, "/8=id");
  const auto release = packet(131, {id, p, byte(152, 0), version, attempt});
  BOOST_REQUIRE(selection.wireDecodeV3(release));
  BOOST_CHECK(selection.isNotSelected());
  BOOST_CHECK(ServiceSelectionMessage(selection).wireEncodeV3() == release);
  BOOST_CHECK_THROW(selection.WireEncode(), std::logic_error);
  BOOST_CHECK(!selection.wireDecodeV3(packet(131, {id, p, byte(152, 1), version, attempt})));
  BOOST_CHECK(!selection.wireDecodeV3(packet(131, {id, p, byte(152, 0), name, key, version, attempt})));
  BOOST_CHECK(!selection.isNotSelected());
  const auto selected = packet(131, {id, p, name, key, version, attempt});
  BOOST_REQUIRE(selection.wireDecodeV3(selected));
  BOOST_CHECK(ServiceSelectionMessage(selection).wireEncodeV3() == selected);
  BOOST_CHECK(!selection.wireDecodeV3(packet(131, {id, id, p, version, attempt})));
  BOOST_CHECK(!selection.wireDecodeV3(packet(131, {item(154, "/"), p, version, attempt})));
  BOOST_CHECK(!selection.wireDecodeV3(packet(131, {id, p, version, attempt, packet(0xf503, {p})})));
  BOOST_CHECK(!selection.wireDecodeV3(packet(131, {id, p, version, byte(0xf626, 0)})));
  BOOST_REQUIRE(selection.wireDecodeV3(packet(131, {id, p, item(0xf900, ""), version, attempt})));
  BOOST_CHECK(selection.getInput() && selection.getInput()->empty());
  BOOST_CHECK(!selection.getExternalPayload());

  ResponseMessage response;
  const auto status = byte(152, 0);
  const auto expiry = byte(0xf906, 55);
  const auto batch = packet(0xf905, {expiry, p});
  const auto boot = byte(0xf907, 2);
  const auto generation = byte(0xf908, 3);
  const auto error = item(153, "failure");
  const auto result = packet(129, {status, u, empty, error, batch, version, attempt, boot, generation});
  BOOST_REQUIRE(response.wireDecodeV3(result));
  BOOST_CHECK(ResponseMessage(response).wireEncodeV3() == result);
  BOOST_REQUIRE(response.getProviderTokenBatch());
  BOOST_CHECK_EQUAL(response.getProviderTokenBatch()->providerTokens.at(0), provider);
  BOOST_CHECK(!response.wireDecodeV3(packet(129, {byte(152, 1), u, error, version, attempt})));
  BOOST_CHECK(!response.wireDecodeV3(packet(129, {status, u, batch, version, attempt})));
  BOOST_CHECK(!response.wireDecodeV3(packet(129, {status, u, version})));
  BOOST_CHECK(!response.wireDecodeV3(packet(129, {status, u, packet(0xf905, {expiry, p, p}),
                                                version, attempt, boot, generation})));
  BOOST_REQUIRE(response.wireDecodeV3(packet(129, {status, u, version, attempt})));
  BOOST_CHECK(!response.hasPayload() && !response.getProviderTokenBatch());
  const auto ref = packet(0xf903, {packet(7, {item(8, "Y")})});
  const auto resultKey = item(0xf904, std::string(32, 'z'));
  BOOST_REQUIRE(response.wireDecodeV3(packet(129, {byte(152, 1), u, ref, resultKey,
                                                  version, attempt})));
  BOOST_CHECK(response.getExternalPayload()->name == ndn::Name("/Y"));
  ProviderTokenBatch large;
  large.expiresAtMs = 1;
  response.setIssuer(1, 1);
  ndn::Block oversized(0xf905);
  oversized.push_back(expiry);
  for (size_t i = 0; i < 257; ++i) {
    auto token = std::to_string(i);
    token.insert(0, 32 - token.size(), '0');
    large.providerTokens.push_back(token);
    oversized.push_back(item(171, token));
    if (i == 255) {
      response.setProviderTokenBatch(large);
      ResponseMessage decoded;
      BOOST_REQUIRE(decoded.wireDecodeV3(response.wireEncodeV3()));
      BOOST_REQUIRE(decoded.getProviderTokenBatch());
      BOOST_CHECK_EQUAL(decoded.getProviderTokenBatch()->providerTokens.size(), 256);
    }
  }
  oversized.encode();
  ResponseMessage reject;
  BOOST_CHECK(!reject.wireDecodeV3(packet(129, {status, u, oversized, version, attempt,
                                              boot, generation})));
  response.setProviderTokenBatch(large);
  BOOST_CHECK_THROW(response.wireEncodeV3(), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(V3InvocationEnvelope)
{
  HybridMessageEnvelope envelope;
  const auto packet = [] (int version, bool duplicate) {
    ndn::Block b(172);
    auto add = [&] (uint32_t type, size_t count, char value) {
      b.push_back(ndn::makeStringBlock(type, std::string(count, value)));
    };
    add(163, 1, version);
    add(166, 1, 1);
    add(173, 8, 'k');
    add(174, 8, 'e');
    add(178, 1, 2);
    add(175, 12, 'n');
    add(169, 1, 'c');
    add(176, 16, 'a');
    if (duplicate) {
      add(176, 16, 'a');
    }
    b.encode();
    return b;
  };
  BOOST_CHECK(!envelope.wireDecodeV3(packet(2, false)));
  BOOST_CHECK(!envelope.wireDecodeV3(packet(3, true)));
  BOOST_CHECK(!envelope.WireDecode(packet(3, false)));
  BOOST_REQUIRE(envelope.wireDecodeV3(packet(3, false)));
  BOOST_CHECK_EQUAL(envelope.getMessageType(), "ACK");
  BOOST_CHECK(envelope.WireEncode() == packet(3, false));
  HybridMessageCrypto crypto;
  HybridCryptoCounters counters;
  const auto key = crypto.getOrCreateSendKey(ndn::Name("/HELLO"), ndn::Name("/test/p"),
                                             "/SERVICE/HELLO", "ACK", counters);
  envelope.setKeyId(key.keyId);
  envelope.setEpochId(key.epochId);
  HybridMessageEnvelope decoded;
  BOOST_REQUIRE(decoded.wireDecodeV3(envelope.WireEncode()));
  BOOST_CHECK_EQUAL(decoded.getKeyId(), hybridCompactKeyId(key.keyId));
  envelope.setKeyId("bad");
  BOOST_CHECK_THROW(envelope.WireEncode(), std::invalid_argument);
}

BOOST_AUTO_TEST_SUITE_END()
BOOST_AUTO_TEST_SUITE_END()

} // namespace ndn_service_framework::test
