#ifndef NDNSF_TESTS_ENCRYPTED_ACK_USER_HPP
#define NDNSF_TESTS_ENCRYPTED_ACK_USER_HPP

#include "tests/unit-tests/generic-dynamic-api-fixture.hpp"

#include <nac-abe/algo/abe-support.hpp>
#include <ndn-cxx/security/verification-helpers.hpp>

namespace ndn_service_framework::test {
namespace {

// Seed only the CP receive cache. The LocalMock body exercises the normal
// authenticated ACK callback, collection window and selection state machine.
class EncryptedAckUser : public LocalServiceUser
{
public:
  using LocalServiceUser::LocalServiceUser;

  void
  deliverCpParameters(ndn::DummyClientFace& face, ndn::KeyChain& keys,
                      const ndn::Name& authority)
  {
    face.processEvents(ndn::time::milliseconds(15), true);
    ndn::nacabe::algo::PublicParams params;
    ndn::nacabe::algo::MasterKey master;
    ndn::nacabe::algo::ABESupport::getInstance().cpInit(params, master);
    ndn::Data packet(ndn::Name(authority).append("PUBPARAMS").append("CP-ABE").appendVersion(1));
    packet.setContent(params.toBuffer());
    keys.sign(packet, ndn::security::signingByIdentity(authority));
    face.receive(packet);
    face.processEvents(ndn::time::milliseconds(30), true);
    BOOST_REQUIRE(!activeNacConsumer().getPublicParamsDataName().empty());
  }

  void
  deliverEncryptedAckPublicationForTest(
      const ndn::Name& providerName,
      const ndn::Name& serviceName,
      const ndn::Name& requestId,
      const RequestAckMessage& ackMessage,
      ndn::KeyChain& signingKeys,
      const ndn::security::Certificate& signer, bool corruptTag = false)
  {
    const auto ackName = makeAckPublicationName(
      makeRequestAckNameV2(providerName, identity, serviceName, requestId));
    const auto ackBlock = ackMessage.WireEncode();
    const auto& consumer = activeNacConsumer();
    const auto context = makeInvocationProtection(ackName, serviceName, providerName,
      consumer.getPublicParamsDataName(), consumer.getPublicParamsDigest());
    const std::string epoch = "ab1234567890cdef";
    const auto keyId = makeHybridMessageKeyName(serviceName, providerName, context.scope, epoch)
                         .toUri(ndn::name::UriFormat::CANONICAL);
    const ndn::Buffer key(32, 0x37);
    m_hybridMessageCrypto.cacheReceiveKey(serviceName, keyId, epoch, key, context.scope);
    const auto aad = hybridAssociatedData(ackName, "ACK", requestId, serviceName, providerName,
                                          keyId, epoch, true);
    auto encrypted = hybridAesGcmEncrypt(key, {ackBlock.data(), ackBlock.size()}, aad);
    if (corruptTag)
      encrypted.tag.front() ^= 1;
    HybridMessageEnvelope envelope;
    envelope.setVersion(3);
    envelope.setMessageType("ACK");
    envelope.setKeyId(keyId);
    envelope.setEpochId(epoch);
    envelope.setNonce(encrypted.nonce);
    envelope.setCipherText(encrypted.ciphertext);
    envelope.setAuthTag(encrypted.tag);
    const auto wire = envelope.WireEncode();
    const ndn::Buffer ackBuffer(wire.data(), wire.size());
    ndn::Data signedPacket(ackName);
    signedPacket.setContent(ackBuffer);
    signingKeys.sign(signedPacket, ndn::security::signingByCertificate(signer));
    BOOST_REQUIRE(ndn::security::verifySignature(signedPacket, signer));
    const std::optional<ndn::Data> packet(signedPacket);
    const ndn::Name producerPrefix = ndn::Name(providerName).append("provider").append("1");
    const ndn::svs::SVSPubSub::SubscriptionData publication{
      ackName,
      ndn::span<const uint8_t>(ackBuffer.data(), ackBuffer.size()),
      producerPrefix,
      1,
      packet};
    OnRequestAck(publication);
  }
};

} // namespace
} // namespace ndn_service_framework::test

#endif // NDNSF_TESTS_ENCRYPTED_ACK_USER_HPP
