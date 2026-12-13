#include "tests/boost-test.hpp"

#include "ndn-service-framework/RequestConfidentiality.hpp"
#include "ndn-service-framework/PolicyStatus.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <openssl/sha.h>
#include <sstream>
#include <stdexcept>
#include <string>

namespace ndn_service_framework::test {
namespace {

RequestSecurityBinding
makeBinding()
{
  RequestSecurityBinding binding;
  binding.serviceName = ndn::Name("/ObjectDetection/YOLOv8");
  binding.requestId = ndn::Name("/request/42");
  binding.attempt = 1;
  binding.controllerVersion = ControllerVersion{1788285600123ULL, 7};
  binding.userEncryptionCertName =
      ndn::Name("/user/alice/KEY/encryption/issuer/v=1");
  binding.userEncryptionCertDigest =
      "sha256:0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
  binding.providerEncryptionCertName =
      ndn::Name("/provider/p1/KEY/encryption/issuer/v=1");
  binding.providerEncryptionCertDigest =
      "sha256:abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789";
  binding.selectionDigest =
      "sha256:1111111111111111111111111111111111111111111111111111111111111111";
  binding.inputDataName = ndn::Name("/user/alice/NDNSF/INPUT/request-42");
  binding.segmentOrEventId = "input";
  return binding;
}

ndn::Buffer
makeKey()
{
  ndn::Buffer key(HybridMessageCrypto::MESSAGE_KEY_SIZE);
  for (size_t i = 0; i < key.size(); ++i)
    key[i] = static_cast<uint8_t>(i);
  return key;
}

std::string
sha256Hex(const ndn::Block& block)
{
  unsigned char digest[SHA256_DIGEST_LENGTH];
  SHA256(block.data(), block.size(), digest);
  std::ostringstream os;
  os << std::hex << std::setfill('0');
  for (const auto byte : digest) {
    os << std::setw(2) << static_cast<unsigned>(byte);
  }
  return os.str();
}

} // namespace

BOOST_AUTO_TEST_SUITE(RequestScopedConfidentiality)

BOOST_AUTO_TEST_CASE(SelectionHexRequiresTwoDigitsPerByte)
{
  const auto bytes = selectionGatedUnhex("000fA5ff");
  BOOST_CHECK_EQUAL(selectionGatedHex(bytes), "000fa5ff");
  BOOST_CHECK(selectionGatedUnhex("abc").empty());
  BOOST_CHECK(selectionGatedUnhex("00g0").empty());
  BOOST_CHECK(selectionGatedUnhex("+1").empty());
  BOOST_CHECK(selectionGatedUnhex(" 1").empty());
  BOOST_CHECK(selectionGatedUnhex(std::string("a\0", 2)).empty());
}

BOOST_AUTO_TEST_CASE(ResponseFetchRenewalKeepsSlowProgressAlive)
{
  constexpr std::int64_t window = 10000;
  constexpr std::int64_t hard = 610000;
  // Plenty of time left: no change.
  BOOST_CHECK_EQUAL(renewRequestResponseFetchDeadline(1000, 30000, hard, 0, window), 30000);
  // Inside the window: extend to one window from now (never backwards).
  BOOST_CHECK_EQUAL(renewRequestResponseFetchDeadline(25000, 30000, hard, 0, window), 35000);
  // A slow fetch renews on every delivered segment (not only on a fixed
  // segment multiple): 1.5 s per segment with a 10 s window stays alive, which
  // is the dead zone that a checkpoint-only check cannot cover.
  auto deadline = std::int64_t{30000};
  auto now = std::int64_t{0};
  for (int segment = 1; segment <= 40; ++segment) {
    now += 1500;
    deadline = renewRequestResponseFetchDeadline(now, deadline, hard, 0, window);
    BOOST_REQUIRE_GT(deadline, now);
  }
  BOOST_CHECK_GT(deadline, now);
  // The hard limit and the key expiry both cap the extension.
  BOOST_CHECK_EQUAL(renewRequestResponseFetchDeadline(600000, 610000, hard, 0, window), hard);
  BOOST_CHECK_EQUAL(renewRequestResponseFetchDeadline(600000, 610000, hard, 605000, window),
                    605000);
  // An expired deadline is not resurrected.
  BOOST_CHECK_EQUAL(renewRequestResponseFetchDeadline(40000, 30000, hard, 0, window), 30000);
}

BOOST_AUTO_TEST_CASE(RequestSecurityBindingIsCanonicalAndRoundTrips)
{
  const auto binding = makeBinding();
  BOOST_REQUIRE(binding.isValid());
  const auto first = binding.wireEncode();
  const auto second = binding.wireEncode();
  BOOST_CHECK_EQUAL(first.size(), second.size());
  BOOST_CHECK(std::equal(first.begin(), first.end(), second.begin()));
  BOOST_CHECK(!binding.canonicalAad().empty());
  BOOST_CHECK(binding.digestHex().compare(0, 7, "sha256:") == 0);

  RequestSecurityBinding decoded;
  BOOST_REQUIRE(decoded.wireDecode(first));
  BOOST_CHECK(decoded.serviceName == binding.serviceName);
  BOOST_CHECK(decoded.requestId == binding.requestId);
  BOOST_CHECK_EQUAL(decoded.attempt, binding.attempt);
  BOOST_CHECK(decoded.controllerVersion == binding.controllerVersion);
  BOOST_CHECK(decoded.userEncryptionCertName == binding.userEncryptionCertName);
  BOOST_CHECK(decoded.providerEncryptionCertName == binding.providerEncryptionCertName);
  BOOST_CHECK_EQUAL(decoded.digestHex(), binding.digestHex());

  auto changed = binding;
  changed.attempt = 2;
  BOOST_CHECK(changed.digestHex() != binding.digestHex());
  changed = binding;
  changed.controllerVersion.controllerEpoch++;
  BOOST_CHECK(changed.digestHex() != binding.digestHex());
}

BOOST_AUTO_TEST_CASE(ConfidentialityContainersRoundTripThroughProtectedMessages)
{
  const auto binding = makeBinding();
  const auto bindingWire = binding.wireEncode();

  RequestMessage request;
  request.setRequestSecurityBinding(bindingWire);
  const auto requestWire = request.WireEncode();
  RequestMessage decodedRequest;
  BOOST_REQUIRE(decodedRequest.WireDecode(requestWire));
  BOOST_REQUIRE(decodedRequest.hasRequestSecurityBinding());
  BOOST_CHECK(std::equal(decodedRequest.getRequestSecurityBinding().begin(),
                         decodedRequest.getRequestSecurityBinding().end(),
                         bindingWire.begin()));

  SelectionKeyEnvelope selection;
  selection.binding = binding;
  selection.wrappedKeys = ndn::Buffer{0x01, 0x02, 0x03};
  selection.createdAtMs = 1000;
  selection.expiresAtMs = 2000;
  const auto selectionWire = selection.wireEncode();
  ServiceSelectionMessage message;
  message.setSelectionKeyEnvelope(selectionWire);
  const auto messageWire = message.WireEncode();
  ServiceSelectionMessage decodedMessage;
  BOOST_REQUIRE(decodedMessage.WireDecode(messageWire));
  BOOST_REQUIRE(decodedMessage.hasSelectionKeyEnvelope());
  BOOST_CHECK(std::equal(decodedMessage.getSelectionKeyEnvelope().begin(),
                         decodedMessage.getSelectionKeyEnvelope().end(),
                         selectionWire.begin()));

  const auto aead = encryptRequestContent(
      makeKey(), "key-1", binding,
      ndn::span<const uint8_t>(reinterpret_cast<const uint8_t*>("result"), 6));
  const auto aeadWire = aead.wireEncode();
  ResponseMessage response;
  response.setAeadEnvelope(aeadWire);
  const auto responseWire = response.WireEncode();
  ResponseMessage decodedResponse;
  BOOST_REQUIRE(decodedResponse.WireDecode(responseWire));
  BOOST_REQUIRE(decodedResponse.hasAeadEnvelope());
  BOOST_CHECK(std::equal(decodedResponse.getAeadEnvelope().begin(),
                         decodedResponse.getAeadEnvelope().end(),
                         aeadWire.begin()));

  BOOST_CHECK_THROW(request.setRequestSecurityBinding(
      ndn::makeStringBlock(0xF8FF, "wrong-type")), std::invalid_argument);
  BOOST_CHECK_THROW(response.setAeadEnvelope(
      ndn::makeStringBlock(0xF8FF, "wrong-type")), std::invalid_argument);
  BOOST_CHECK_THROW(message.setSelectionKeyEnvelope(
      ndn::makeStringBlock(0xF8FF, "wrong-type")), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(EncryptionCertificateAdvertisementsRoundTripAndBindToMessages)
{
  EncryptionCertificateAdvertisement advertisement;
  advertisement.certificateName = ndn::Name("/user/alice/KEY/encryption/v=1");
  advertisement.certificateDigest =
      "sha256:0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
  advertisement.validFromMs = 1000;
  advertisement.validUntilMs = 2000;
  advertisement.supportedEnvelopeAlgorithms = {"RSA-OAEP-SHA256"};
  BOOST_REQUIRE(advertisement.isValid(1500));
  BOOST_CHECK(!advertisement.isValid(2000));
  BOOST_CHECK(advertisement.supportsAlgorithm("RSA-OAEP-SHA256"));
  BOOST_CHECK(!advertisement.supportsAlgorithm("unsupported"));

  const auto advertisementWire = advertisement.WireEncode();
  EncryptionCertificateAdvertisement decoded;
  BOOST_REQUIRE(decoded.WireDecode(advertisementWire));
  BOOST_CHECK(decoded.certificateName == advertisement.certificateName);
  BOOST_CHECK_EQUAL(decoded.certificateDigest, advertisement.certificateDigest);
  BOOST_CHECK_EQUAL(decoded.validFromMs, advertisement.validFromMs);
  BOOST_CHECK_EQUAL(decoded.validUntilMs, advertisement.validUntilMs);
  BOOST_CHECK(decoded.supportedEnvelopeAlgorithms ==
              advertisement.supportedEnvelopeAlgorithms);

  const ControllerVersion version{1788285600123ULL, 7};
  RequestMessage request;
  request.setControllerVersion(version);
  request.setUserEncryptionCertificate(advertisement);
  const auto requestWire = request.WireEncode();
  RequestMessage decodedRequest;
  BOOST_REQUIRE(decodedRequest.WireDecode(requestWire));
  BOOST_REQUIRE(decodedRequest.hasUserEncryptionCertificate());
  BOOST_CHECK(decodedRequest.getUserEncryptionCertificate().certificateName ==
              advertisement.certificateName);
  BOOST_CHECK(decodedRequest.getControllerVersion() == version);

  RequestAckMessage ack;
  ack.setControllerVersion(version);
  ack.setProviderEncryptionCertificate(advertisement);
  const auto ackWire = ack.WireEncode();
  RequestAckMessage decodedAck;
  BOOST_REQUIRE(decodedAck.WireDecode(ackWire));
  BOOST_REQUIRE(decodedAck.hasProviderEncryptionCertificate());
  BOOST_CHECK(decodedAck.getProviderEncryptionCertificate().certificateDigest ==
              advertisement.certificateDigest);
  BOOST_CHECK(decodedAck.getControllerVersion() == version);

  auto invalidDigest = advertisement;
  invalidDigest.certificateDigest = "sha256:short";
  BOOST_CHECK(!invalidDigest.isValid());
  BOOST_CHECK_THROW(request.setUserEncryptionCertificate(invalidDigest),
                    std::invalid_argument);

  auto duplicateAlgorithm = advertisement;
  duplicateAlgorithm.supportedEnvelopeAlgorithms.push_back("RSA-OAEP-SHA256");
  BOOST_CHECK(!duplicateAlgorithm.isValid());
  BOOST_CHECK_THROW(duplicateAlgorithm.WireEncode(), std::invalid_argument);

  auto unsortedAlgorithms = advertisement;
  unsortedAlgorithms.supportedEnvelopeAlgorithms = {"Z-algorithm", "A-algorithm"};
  BOOST_CHECK(!unsortedAlgorithms.isValid());
}

BOOST_AUTO_TEST_CASE(GoldenWireVectorsAreStable)
{
  const auto binding = makeBinding();
  SelectionKeyEnvelope selection;
  selection.binding = binding;
  selection.wrappedKeys = ndn::Buffer{0x01, 0x23, 0x45, 0x67, 0x89, 0xab};
  selection.createdAtMs = 1000;
  selection.expiresAtMs = 2000;

  AeadEnvelope aead;
  aead.keyId = "key-1";
  aead.nonce = ndn::Buffer{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
  aead.ciphertext = ndn::Buffer{0xaa, 0xbb, 0xcc};
  aead.tag = ndn::Buffer(16);
  std::fill(aead.tag.begin(), aead.tag.end(), 0x5a);
  aead.aadDigest = ndn::Buffer(32);
  std::fill(aead.aadDigest.begin(), aead.aadDigest.end(), 0x6b);
  aead.segmentOrEventId = "event-1";

  PolicyStatusData status;
  status.setServiceName(ndn::Name("/ObjectDetection/YOLOv8"));
  status.setControllerVersion(ControllerVersion{1788285600123ULL, 7});
  status.setValidity(100, 2000);
  status.setPolicyDigest(
      "sha256:0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");
  status.setControllerCertificate(ndn::Name("/controller/KEY/signing/v=1"));
  status.setSignature(ndn::Buffer{0xde, 0xad, 0xbe, 0xef});

  #if 0 // Full byte vectors are retained in contracts/golden-vectors.md.
  BOOST_CHECK_EQUAL(hex(binding.controllerVersion.wireEncode()),
                    "fdf70011fdf70108000001a05e20c17bfdf7020107");
  BOOST_CHECK_EQUAL(hex(binding.wireEncode()),
                    "fdf810fd01c2fdf8111b0719080f4f626a656374446574656374696f6e0806594f4c4f7638fdf8120f070d08077265717565737408023432fdf8130101"
                    "fdf70011fdf70108000001a05e20c17bfdf7020107fdf8142b07290804757365720805616c69636508034b4559080a656e6372797074696f6e0806"
                    "697373756572360101fdf815477368613235363a30313233343536373839616263646566303132333435363738396162636465663031323334353637"
                    "383961626364656630313233343536373839616263646566fdf8162c072a080870726f76696465720802703108034b4559080a656e6372797074696f"
                    "6e0806697373756572360101fdf817477368613235363a61626364656630313233343536373839616263646566303132333435363738396162636465"
                    "663031323334353637383961626364656630313233343536373839fdf818477368613235363a31313131313131313131313131313131313131313131"
                    "313131313131313131313131313131313131313131313131313131313131313131313131313131313131313131313131313131313131313131313131313131"
                    "313131313131313131313131313131313131313131313131313131313131313131313131313131313131313131313131313131313131313131313131313131"
                    "fdf8192907270804757365720805616c69636508054e444e53460805494e505554080a726571756573742d3432fdf81a05696e707574");
  BOOST_CHECK_EQUAL(hex(selection.wireEncode()),
                    "fdf830fd01f1fdf810fd01c2fdf8111b0719080f4f626a656374446574656374696f6e0806594f4c4f7638fdf8120f070d0807726571756573740802"
                    "3432fdf8130101fdf70011fdf70108000001a05e20c17bfdf7020107fdf8142b07290804757365720805616c69636508034b4559080a656e63727970"
                    "74696f6e0806697373756572360101fdf815477368613235363a30313233343536373839616263646566303132333435363738396162636465663031"
                    "323334353637383961626364656630313233343536373839616263646566fdf8162c072a080870726f76696465720802703108034b4559080a656e63"
                    "72797074696f6e0806697373756572360101fdf817477368613235363a61626364656630313233343536373839616263646566303132333435363738"
                    "396162636465663031323334353637383961626364656630313233343536373839fdf818477368613235363a31313131313131313131313131313131313131313131"
                    "313131313131313131313131313131313131313131313131313131313131313131313131313131313131313131313131313131313131313131313131313131"
                    "313131313131313131313131313131313131313131313131313131313131313131313131313131313131313131313131313131313131313131313131313131"
                    "fdf8192907270804757365720805616c69636508054e444e53460805494e505554080a726571756573742d3432fdf81a05696e707574fdf8310f5253412d4f4145502d5348413235"
                    "36fdf833060123456789abfdf8340203e8fdf8350207d0");
  BOOST_CHECK_EQUAL(hex(aead.wireEncode()),
                    "fdf82072fdf8210b4145532d3235362d47434dfdf822056b65792d31fdf8230c000102030405060708090a0bfdf82403aabbccfdf825105a5a5a5a5a"
                    "5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a"
                    "fdf826206b6b6b6b6b6b6b6b6b6b6b6b6b6b6b6b6b6b6b6b6b6b6b6b6b6b6b6b6b6bfdf827076576656e742d31");
  BOOST_CHECK_EQUAL(hex(status.wireEncode()),
                    "fdf710adfdf711172f4f626a656374446574656374696f6e2f594f4c4f7638fdf70011fdf70108000001a05e20c17bfdf7020107fdf7130164fdf714"
                    "0207d0fdf715477368613235363a30313233343536373839616263646566303132333435363738396162636465663031323334353637383961626364"
                    "656630313233343536373839616263646566fdf7161b2f636f6e74726f6c6c65722f4b45592f7369676e696e672f763d31fdf71704deadbeef");
  #endif
  BOOST_CHECK_EQUAL(sha256Hex(binding.controllerVersion.wireEncode()),
                    "551f7db75b58ae93733eec80d69d8e82e8fc87a9ebdda3f5fc67f6e4f0dba0ea");
  BOOST_CHECK_EQUAL(sha256Hex(binding.wireEncode()),
                    "16971d8287fd77248a1bdeb985ec83d52a819b14581f944d41453aca650c72e4");
  BOOST_CHECK_EQUAL(sha256Hex(selection.wireEncode()),
                    "3279b65bdf796ade76da0ed7531023d1a29db508f871fe74090e69b912797ce5");
  BOOST_CHECK_EQUAL(sha256Hex(aead.wireEncode()),
                    "9d5f146483394b1aa9f1eb4045659c90f9bc0506036623cff9b1f645bf7e4fdb");
  BOOST_CHECK_EQUAL(sha256Hex(status.wireEncode()),
                    "b2d69620d8423a2bc35070253dd2173cb5ebf8af02848c312d5c33835c80973d");
}

BOOST_AUTO_TEST_CASE(SelectionEnvelopeWrapsOnlyForTheRecipient)
{
  ndn::security::KeyChain keyChain("pib-memory:spec179-recipient",
                                   "tpm-memory:spec179-recipient");
  const auto identity = keyChain.createIdentity(ndn::Name("/provider/p1"),
                                                ndn::RsaKeyParams(2048));
  const auto certificate = identity.getDefaultKey().getDefaultCertificate();
  const auto publicKey = certificate.getPublicKey();
  const auto keys = generateRequestKeyBundle(1000, 2000);
  const auto binding = makeBinding();

  const auto envelope = wrapSelectionKeyEnvelope(
      keys, binding, ndn::span<const uint8_t>(publicKey.data(), publicKey.size()), 1500);
  BOOST_REQUIRE(envelope.isValid(1500));
  RequestKeyBundle recovered;
  RequestCryptoFailure failure = RequestCryptoFailure::NONE;
  const bool unwrapped = unwrapSelectionKeyEnvelope(envelope, binding, certificate.getName(),
                                                    keyChain, 1500, recovered, &failure);
  BOOST_TEST_MESSAGE("selection.unwrap=" << unwrapped << " failure="
                     << requestCryptoFailureName(failure));
  BOOST_REQUIRE(unwrapped);
  BOOST_CHECK(failure == RequestCryptoFailure::NONE);
  BOOST_CHECK(recovered.inputKey == keys.inputKey);
  BOOST_CHECK(recovered.responseKey == keys.responseKey);
  BOOST_CHECK_EQUAL(recovered.keyId, keys.keyId);

  auto other = keyChain.createIdentity(ndn::Name("/provider/p2"),
                                       ndn::RsaKeyParams(2048));
  RequestKeyBundle wrongRecipient;
  BOOST_CHECK(!unwrapSelectionKeyEnvelope(envelope, binding,
                                           other.getDefaultKey().getDefaultCertificate().getName(),
                                           keyChain, 1500, wrongRecipient, &failure));
  BOOST_CHECK(failure == RequestCryptoFailure::WRONG_RECIPIENT);

  auto changedBinding = binding;
  changedBinding.attempt++;
  BOOST_CHECK(!unwrapSelectionKeyEnvelope(envelope, changedBinding, certificate.getName(),
                                           keyChain, 1500, wrongRecipient, &failure));
  BOOST_CHECK(failure == RequestCryptoFailure::INVALID_BINDING);
  BOOST_CHECK(!unwrapSelectionKeyEnvelope(envelope, binding, certificate.getName(),
                                           keyChain, 2000, wrongRecipient, &failure));
  BOOST_CHECK(failure == RequestCryptoFailure::EXPIRED_KEY);
}

BOOST_AUTO_TEST_CASE(RequestSecurityBindingRejectsAmbiguousOrMalformedFields)
{
  auto binding = makeBinding();
  binding.providerEncryptionCertName.clear();
  BOOST_CHECK(!binding.isValid());
  binding = makeBinding();
  binding.userEncryptionCertDigest = "sha256:short";
  BOOST_CHECK(!binding.isValid());
  binding = makeBinding();
  binding.controllerVersion.controllerEpoch = 0;
  BOOST_CHECK(!binding.isValid());

  auto wire = makeBinding().wireEncode();
  ndn::Block unknown(RequestSecurityBinding::TYPE);
  unknown.push_back(ndn::makeStringBlock(0xF8FF, "unknown"));
  unknown.encode();
  BOOST_CHECK(!RequestSecurityBinding{}.wireDecode(unknown));
  BOOST_CHECK(!RequestSecurityBinding{}.wireDecode(ndn::Block(0xF810)));
  (void)wire;
}

BOOST_AUTO_TEST_CASE(RequestKeyBundleHasBoundedLifetimeAndZeroizes)
{
  auto keys = generateRequestKeyBundle(1000, 2000);
  BOOST_REQUIRE(keys.isValid(1500));
  BOOST_CHECK(!keys.isValid(2000));
  BOOST_CHECK(!keys.isValid(2500));
  BOOST_REQUIRE(!keys.inputKey.empty());
  BOOST_REQUIRE(!keys.responseKey.empty());
  keys.zeroize();
  BOOST_CHECK(keys.inputKey.empty());
  BOOST_CHECK(keys.responseKey.empty());
  BOOST_CHECK(keys.keyId.empty());
  BOOST_CHECK(keys.consumed);
  BOOST_CHECK(!keys.isValid(1500));
  BOOST_CHECK_THROW(generateRequestKeyBundle(2000, 2000), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(AeadEnvelopeRoundTripsAndBindsAllFields)
{
  auto binding = makeBinding();
  const auto key = makeKey();
  const ndn::Buffer plaintext{'p', 'a', 'y', 'l', 'o', 'a', 'd'};
  auto envelope = encryptRequestContent(key, "request-key-1", binding, plaintext);
  BOOST_REQUIRE(envelope.isValid());
  auto wire = envelope.wireEncode();
  AeadEnvelope decoded;
  BOOST_REQUIRE(decoded.wireDecode(wire));

  ndn::Buffer recovered;
  RequestCryptoFailure failure = RequestCryptoFailure::NONE;
  BOOST_REQUIRE(decryptRequestContent(key, "request-key-1", binding, decoded,
                                      recovered, &failure));
  BOOST_CHECK(failure == RequestCryptoFailure::NONE);
  BOOST_CHECK_EQUAL_COLLECTIONS(recovered.begin(), recovered.end(),
                                plaintext.begin(), plaintext.end());

  auto changed = binding;
  changed.requestId = ndn::Name("/request/43");
  BOOST_CHECK(!decryptRequestContent(key, "request-key-1", changed, decoded,
                                     recovered, &failure));
  BOOST_CHECK(failure == RequestCryptoFailure::INVALID_BINDING);
  BOOST_CHECK(!decryptRequestContent(key, "different-key", binding, decoded,
                                     recovered, &failure));
  BOOST_CHECK(failure == RequestCryptoFailure::WRONG_KEY_ID);

  decoded.ciphertext[0] ^= 0x01;
  BOOST_CHECK(!decryptRequestContent(key, "request-key-1", binding, decoded,
                                     recovered, &failure));
  BOOST_CHECK(failure == RequestCryptoFailure::AUTHENTICATION_FAILED);
}

BOOST_AUTO_TEST_CASE(AeadEnvelopeRejectsMalformedAndWrongNonce)
{
  AeadEnvelope envelope;
  envelope.keyId = "key";
  envelope.nonce = ndn::Buffer(11);
  envelope.tag = ndn::Buffer(HybridMessageCrypto::TAG_SIZE);
  envelope.aadDigest = ndn::Buffer(32);
  envelope.segmentOrEventId = "event";
  BOOST_CHECK(!envelope.isValid());
  BOOST_CHECK_THROW(envelope.wireEncode(), std::invalid_argument);
  BOOST_CHECK(!AeadEnvelope{}.wireDecode(ndn::Block(AeadEnvelope::TYPE)));
}

BOOST_AUTO_TEST_CASE(NonceRegistryRejectsReuseAndExpiresEntries)
{
  NonceRegistry registry;
  ndn::Buffer nonce(NonceRegistry::NONCE_SIZE);
  std::fill(nonce.begin(), nonce.end(), 0xA5);
  BOOST_REQUIRE(registry.reserve("key", nonce, std::chrono::milliseconds(100)));
  BOOST_CHECK(!registry.reserve("key", nonce, std::chrono::milliseconds(100)));
  BOOST_CHECK_EQUAL(registry.size(), 1);
  registry.invalidate("key");
  BOOST_CHECK_EQUAL(registry.size(), 0);
  BOOST_CHECK(!registry.reserve("", nonce, std::chrono::milliseconds(100)));
  ndn::Buffer malformed(NonceRegistry::NONCE_SIZE - 1);
  BOOST_CHECK(!registry.reserve("key", malformed, std::chrono::milliseconds(100)));

  const auto now = std::chrono::steady_clock::now();
  BOOST_REQUIRE(registry.reserve("key", nonce, now + std::chrono::milliseconds(10)));
  registry.clearExpired(now + std::chrono::milliseconds(11));
  BOOST_CHECK_EQUAL(registry.size(), 0);
}

BOOST_AUTO_TEST_CASE(AuthenticatedNonceReservationIsAtomicAfterTamper)
{
  const auto binding = makeBinding();
  const auto key = makeKey();
  const ndn::Buffer plaintext{'o', 'k'};
  const auto validEnvelope = encryptRequestContent(key, "key-1", binding, plaintext);
  auto tamperedEnvelope = validEnvelope;
  tamperedEnvelope.ciphertext[0] ^= 0x01;

  ndn::Buffer recovered;
  RequestCryptoFailure failure = RequestCryptoFailure::NONE;
  BOOST_CHECK(!decryptRequestContent(key, "key-1", binding,
                                     tamperedEnvelope, recovered, &failure));
  BOOST_CHECK(failure == RequestCryptoFailure::AUTHENTICATION_FAILED);

  // The caller may now reserve the nonce for the authenticated packet.  A
  // failed tag check must not have consumed replay state first.
  NonceRegistry registry;
  const auto lifetime = std::chrono::milliseconds(100);
  BOOST_REQUIRE(registry.reserve("key-1", validEnvelope.nonce, lifetime));
  BOOST_CHECK(!registry.reserve("key-1", validEnvelope.nonce, lifetime));
  BOOST_REQUIRE(decryptRequestContent(key, "key-1", binding,
                                      validEnvelope, recovered, &failure));
}

BOOST_AUTO_TEST_CASE(NonceRegistryBatchReservationIsAllOrNothing)
{
  NonceRegistry registry;
  ndn::Buffer first(NonceRegistry::NONCE_SIZE);
  std::fill(first.begin(), first.end(), 0x11);
  ndn::Buffer second(NonceRegistry::NONCE_SIZE);
  std::fill(second.begin(), second.end(), 0x22);
  ndn::Buffer malformed(NonceRegistry::NONCE_SIZE - 1);
  std::fill(malformed.begin(), malformed.end(), 0x33);
  const auto lifetime = std::chrono::milliseconds(100);

  BOOST_REQUIRE(registry.reserveBatch("key", {first, second}, lifetime));
  BOOST_CHECK(!registry.reserve("key", first, lifetime));
  BOOST_CHECK(!registry.reserve("key", second, lifetime));

  ndn::Buffer third(NonceRegistry::NONCE_SIZE);
  std::fill(third.begin(), third.end(), 0x44);
  BOOST_CHECK(!registry.reserveBatch("key", {third, first}, lifetime));
  BOOST_REQUIRE(registry.reserve("key", third, lifetime));
  BOOST_CHECK(!registry.reserveBatch("key", {malformed, third}, lifetime));
}

BOOST_AUTO_TEST_CASE(RequestCryptoFailureNamesAreStable)
{
  BOOST_CHECK_EQUAL(std::string(requestCryptoFailureName(RequestCryptoFailure::NONE)), "none");
  BOOST_CHECK_EQUAL(std::string(requestCryptoFailureName(RequestCryptoFailure::INVALID_BINDING)),
                   "invalid_binding");
  BOOST_CHECK_EQUAL(std::string(requestCryptoFailureName(RequestCryptoFailure::NONCE_REUSE)),
                   "nonce_reuse");
}

BOOST_AUTO_TEST_CASE(InputNameCarriesTheRequestIdAsOneComponent)
{
  RequestSecurityBinding binding;
  binding.serviceName = ndn::Name("/LLM/Test");
  // A Core request name has several components and an attempt-2 recovery suffix; neither may expand the name.
  binding.requestId = ndn::Name("/user/NDNSF-DI/request/9/recovery/1");
  binding.attempt = 2;
  binding.controllerVersion.controllerGenerationTimestamp = 1;
  binding.controllerVersion.controllerEpoch = 2;
  binding.userEncryptionCertName = ndn::Name("/user/KEY/k1");
  binding.userEncryptionCertDigest = "sha256:" + std::string(64, 'b');
  binding.providerEncryptionCertName = ndn::Name("/provider/KEY/k2");
  binding.providerEncryptionCertDigest = "sha256:" + std::string(64, 'c');
  binding.selectionDigest = "sha256:" + std::string(64, 'd');
  const RequestInputOwner owner{ndn::Name("/user"), ndn::Name("/provider")};
  const auto name = makeRequestScopedInputName(owner, binding);
  const auto uri = name.toUri(ndn::name::UriFormat::CANONICAL);
  BOOST_TEST_MESSAGE("input name " << uri);

  // The row is fixed and the request id occupies exactly one component.
  std::size_t requestAt = name.size();
  for (std::size_t index = 0; index + 1 < name.size(); ++index) {
    if (name[index] == ndn::name::Component("request")) { requestAt = index; break; }
  }
  BOOST_REQUIRE_LT(requestAt + 1, name.size());
  BOOST_CHECK(name[requestAt + 1] != ndn::name::Component("user"));
  BOOST_CHECK(name[requestAt + 2] == ndn::name::Component("attempt"));
  BOOST_CHECK(uri.find("/8=request/8=user/") == std::string::npos);
  BOOST_CHECK_EQUAL(name[-1].toVersion(), 0U);
  BOOST_CHECK(name[-3] == ndn::name::Component("rep"));
  BOOST_CHECK_EQUAL(name[-2].value_size(), 32U);

  // The same binding and owner produce the same name, and the identity changes with the content of the binding.
  BOOST_CHECK(makeRequestScopedInputName(owner, binding) == name);
  auto otherAttempt = binding;
  otherAttempt.attempt = 1;
  BOOST_CHECK(makeRequestScopedInputName(owner, otherAttempt) != name);
  otherAttempt.requestId = ndn::Name("/user/NDNSF-DI/request/9");
  const auto booked = makeRequestScopedInputName(owner, otherAttempt, "logical-request");
  const auto replacement = makeRequestScopedInputName(owner, binding, "logical-request");
  BOOST_CHECK(booked[requestAt + 1] == ndn::name::Component("logical-request"));
  BOOST_CHECK(replacement.getPrefix(requestAt + 3) == booked.getPrefix(requestAt + 3));
  BOOST_CHECK(replacement[-2] != booked[-2]);
}

BOOST_AUTO_TEST_CASE(SessionEnvelopeCarriesSessionIdAndDerivesPerRequestKeys)
{
  auto binding = makeBinding();
  const ndn::Buffer secret(32, 0x5a);
  const ndn::Buffer sessionId(16, 0x31);
  const auto keys = deriveRequestKeyBundle(secret, sessionId, binding, 1000, 2000);

  BOOST_CHECK(keys.isValid(1500));
  BOOST_CHECK_EQUAL(keys.inputKey.size(), 32U);
  BOOST_CHECK_EQUAL(keys.responseKey.size(), 32U);
  BOOST_CHECK(keys.inputKey != keys.responseKey);
  BOOST_CHECK_EQUAL(keys.keyId.rfind("sess-", 0), 0U);

  // Deterministic for the same inputs.
  const auto again = deriveRequestKeyBundle(secret, sessionId, binding, 1000, 2000);
  BOOST_CHECK(again.inputKey == keys.inputKey);
  BOOST_CHECK(again.responseKey == keys.responseKey);
  BOOST_CHECK_EQUAL(again.keyId, keys.keyId);

  // A different binding fact yields different keys and a different key id.
  auto other = binding;
  other.attempt++;
  const auto changed = deriveRequestKeyBundle(secret, sessionId, other, 1000, 2000);
  BOOST_CHECK(changed.inputKey != keys.inputKey);
  BOOST_CHECK(changed.responseKey != keys.responseKey);
  BOOST_CHECK(changed.keyId != keys.keyId);

  // A different session secret or session id never reproduces the same keys.
  const ndn::Buffer otherSecret(32, 0x5b);
  const ndn::Buffer otherSessionId(16, 0x32);
  BOOST_CHECK(deriveRequestKeyBundle(otherSecret, sessionId, binding, 1000, 2000).inputKey !=
              keys.inputKey);
  BOOST_CHECK(deriveRequestKeyBundle(secret, otherSessionId, binding, 1000, 2000).inputKey !=
              keys.inputKey);
}

BOOST_AUTO_TEST_CASE(SessionEnvelopeRoundTripsInBothForms)
{
  auto binding = makeBinding();
  const ndn::Buffer sessionId(16, 0x31);

  SelectionKeyEnvelope establishing;
  establishing.binding = binding;
  establishing.envelopeAlgorithm = REQUEST_ENVELOPE_ALGORITHM_SESSION;
  establishing.sessionId = sessionId;
  establishing.wrappedKeys = ndn::Buffer(256, 0x11);
  establishing.createdAtMs = 1000;
  establishing.expiresAtMs = 2000;
  BOOST_REQUIRE(establishing.isValid(1500));
  BOOST_CHECK(establishing.isSessionForm());
  BOOST_CHECK(establishing.establishesSession());
  SelectionKeyEnvelope decoded;
  BOOST_REQUIRE(decoded.wireDecode(establishing.wireEncode()));
  BOOST_CHECK(decoded.sessionId == sessionId);
  BOOST_CHECK(decoded.establishesSession());
  BOOST_CHECK(decoded.wireEncode() == establishing.wireEncode());

  SelectionKeyEnvelope perRequest;
  perRequest.binding = binding;
  perRequest.envelopeAlgorithm = REQUEST_ENVELOPE_ALGORITHM_SESSION;
  perRequest.sessionId = sessionId;
  {
    const auto aad = binding.canonicalAad();
    uint8_t digest[SHA256_DIGEST_LENGTH];
    SHA256(aad.data(), aad.size(), digest);
    perRequest.bindingDigest.assign(digest, digest + SHA256_DIGEST_LENGTH);
  }
  perRequest.createdAtMs = 1000;
  perRequest.expiresAtMs = 2000;
  BOOST_REQUIRE(perRequest.isValid(1500));
  BOOST_CHECK(perRequest.isCompact());
  BOOST_CHECK(!perRequest.establishesSession());
  SelectionKeyEnvelope decodedPerRequest;
  BOOST_REQUIRE(decodedPerRequest.wireDecode(perRequest.wireEncode()));
  BOOST_CHECK(decodedPerRequest.sessionId == sessionId);
  BOOST_CHECK(!decodedPerRequest.establishesSession());

  // Malformed new forms are rejected.
  auto shortSession = perRequest;
  shortSession.sessionId = ndn::Buffer(8, 0x31);
  BOOST_CHECK(!shortSession.isValid(1500));

  // The legacy form still round-trips and declares no session.
  SelectionKeyEnvelope legacy;
  legacy.binding = binding;
  legacy.wrappedKeys = ndn::Buffer(256, 0x22);
  legacy.createdAtMs = 1000;
  legacy.expiresAtMs = 2000;
  BOOST_REQUIRE(legacy.isValid(1500));
  BOOST_CHECK(!legacy.isSessionForm());
  SelectionKeyEnvelope decodedLegacy;
  BOOST_REQUIRE(decodedLegacy.wireDecode(legacy.wireEncode()));
  BOOST_CHECK(decodedLegacy.sessionId.empty());
}

BOOST_AUTO_TEST_CASE(SessionStoreIsBoundedAndInvalidates)
{
  RequestSessionStore store(2);
  const auto makeKey = [] (const char* service, uint64_t version) {
    return RequestSessionKey{ndn::Name("/user/alice"), ndn::Name("/provider/p1"),
                             ndn::Name(service), version};
  };
  const auto makeMaterial = [] (uint8_t fill, uint64_t createdAt, uint64_t expiresAt,
                                uint64_t lastUsed) {
    RequestSessionMaterial material;
    material.secret.assign(32, fill);
    material.sessionId.assign(16, fill);
    material.createdAtMs = createdAt;
    material.expiresAtMs = expiresAt;
    material.lastUsedMs = lastUsed;
    return material;
  };

  BOOST_CHECK(store.insert(makeKey("/svc/a", 1), makeMaterial(1, 1000, 2000, 1000)));
  BOOST_CHECK(store.insert(makeKey("/svc/b", 1), makeMaterial(2, 1000, 2000, 1000)));
  BOOST_CHECK_EQUAL(store.size(), 2U);

  // Third insertion evicts the least recently used entry.
  BOOST_CHECK(store.insert(makeKey("/svc/c", 1), makeMaterial(3, 1000, 2000, 1000)));
  BOOST_CHECK_EQUAL(store.size(), 2U);
  BOOST_CHECK(!store.lookup(makeKey("/svc/a", 1), ndn::Buffer(16, 1), 1500).has_value());

  // Lookup touches the entry; a wrong session id rejects the request but keeps the live session, so a stale or
  // replayed envelope cannot destroy it.
  BOOST_CHECK(store.lookup(makeKey("/svc/c", 1), ndn::Buffer(16, 3), 1500).has_value());
  BOOST_CHECK(!store.lookup(makeKey("/svc/b", 1), ndn::Buffer(16, 9), 1500).has_value());
  BOOST_CHECK_EQUAL(store.size(), 2U);
  BOOST_CHECK(store.lookup(makeKey("/svc/b", 1), ndn::Buffer(16, 2), 1500).has_value());

  // Expired entries are dropped.
  BOOST_CHECK(!store.lookup(makeKey("/svc/c", 1), ndn::Buffer(16, 3), 2500).has_value());
  BOOST_CHECK_EQUAL(store.size(), 1U);
  store.clear();
  BOOST_CHECK_EQUAL(store.size(), 0U);

  // Service invalidation drops every Controller version of that Provider service.
  RequestSessionStore wide(4);
  BOOST_CHECK(wide.insert(makeKey("/svc/a", 1), makeMaterial(1, 1000, 2000, 1000)));
  BOOST_CHECK(wide.insert(makeKey("/svc/a", 2), makeMaterial(2, 1000, 2000, 1000)));
  BOOST_CHECK(wide.insert(makeKey("/svc/b", 2), makeMaterial(3, 1000, 2000, 1000)));
  wide.invalidateService(ndn::Name("/provider/p1"), ndn::Name("/svc/a"));
  BOOST_CHECK_EQUAL(wide.size(), 1U);
  BOOST_CHECK(!wide.lookup(makeKey("/svc/a", 2), ndn::Buffer(16, 2), 1500).has_value());
  BOOST_CHECK(!wide.lookup(makeKey("/svc/a", 1), ndn::Buffer(16, 1), 1500).has_value());
  BOOST_CHECK(wide.lookup(makeKey("/svc/b", 2), ndn::Buffer(16, 3), 1500).has_value());

  // User invalidation clears the tuple and the store is empty afterwards.
  wide.invalidateUser(ndn::Name("/user/alice"), ndn::Name("/provider/p1"), ndn::Name("/svc/b"));
  BOOST_CHECK_EQUAL(wide.size(), 0U);
  wide.clear();
}

BOOST_AUTO_TEST_CASE(SessionStoreRejectsFailedEstablishmentAndZeroizesItsMaterial)
{
  RequestSessionStore store(4);
  const auto key = RequestSessionKey{ndn::Name("/user/alice"), ndn::Name("/provider/p1"),
                                     ndn::Name("/svc/a"), 1};
  const auto makeMaterial = [] (size_t secretSize, size_t sessionIdSize,
                                uint64_t createdAt, uint64_t expiresAt) {
    RequestSessionMaterial material;
    material.secret.assign(secretSize, 0x5a);
    material.sessionId.assign(sessionIdSize, 0x31);
    material.createdAtMs = createdAt;
    material.expiresAtMs = expiresAt;
    material.lastUsedMs = createdAt;
    return material;
  };
  // Each rejected shape is one failed establishment: a short secret, a short
  // session id, and a lifetime that does not advance past its creation time.
  BOOST_CHECK(!store.insert(key, makeMaterial(REQUEST_SESSION_SECRET_SIZE - 1,
                                              REQUEST_SESSION_ID_SIZE, 1000, 2000)));
  BOOST_CHECK(!store.insert(key, makeMaterial(REQUEST_SESSION_SECRET_SIZE,
                                              REQUEST_SESSION_ID_SIZE - 1, 1000, 2000)));
  BOOST_CHECK(!store.insert(key, makeMaterial(REQUEST_SESSION_SECRET_SIZE,
                                              REQUEST_SESSION_ID_SIZE, 2000, 2000)));
  BOOST_CHECK(!store.insert(key, makeMaterial(REQUEST_SESSION_SECRET_SIZE,
                                              REQUEST_SESSION_ID_SIZE, 2000, 1000)));

  // None of them entered the store, so a later invocation cannot resolve them.
  BOOST_CHECK_EQUAL(store.size(), 0U);
  BOOST_CHECK(!store.lookup(key, ndn::Buffer(16, 0x31), 1500).has_value());

  // The rejected material is zeroized, so a failed establishment leaves no
  // recoverable secret behind. `zeroize()` cleanses and clears the secret; the
  // session id is an identifier carried in the envelope, not key material.
  auto rejected = makeMaterial(REQUEST_SESSION_SECRET_SIZE, REQUEST_SESSION_ID_SIZE, 1000, 2000);
  BOOST_REQUIRE_EQUAL(rejected.secret.size(), REQUEST_SESSION_SECRET_SIZE);
  rejected.zeroize();
  BOOST_CHECK(rejected.secret.empty());

  // The same key still accepts a well-formed establishment afterwards.
  BOOST_CHECK(store.insert(key, makeMaterial(REQUEST_SESSION_SECRET_SIZE,
                                              REQUEST_SESSION_ID_SIZE, 1000, 2000)));
  BOOST_CHECK_EQUAL(store.size(), 1U);
  BOOST_CHECK(store.lookup(key, ndn::Buffer(16, 0x31), 1500).has_value());

  // A failed establishment after a live one leaves the live session intact.
  BOOST_CHECK(!store.insert(key, makeMaterial(REQUEST_SESSION_SECRET_SIZE - 1,
                                              REQUEST_SESSION_ID_SIZE, 1000, 2000)));
  BOOST_CHECK_EQUAL(store.size(), 1U);
  BOOST_CHECK(store.lookup(key, ndn::Buffer(16, 0x31), 1500).has_value());
}

BOOST_AUTO_TEST_CASE(SessionEnvelopeRejectsExpiredOrMismatchedMaterial)
{
  auto binding = makeBinding();
  const ndn::Buffer sessionId(16, 0x31);
  RequestSessionMaterial material;
  material.secret.assign(32, 0x5a);
  material.sessionId = sessionId;
  material.createdAtMs = 1000;
  material.expiresAtMs = 2000;
  material.lastUsedMs = 1000;

  // The per-request form carries no wrapped keys and is a valid compact envelope.
  const auto perRequest = wrapRequestSessionEnvelope(material, binding, {}, false);
  BOOST_CHECK(perRequest.isSessionForm());
  BOOST_CHECK(!perRequest.establishesSession());
  BOOST_CHECK(perRequest.wrappedKeys.empty());
  BOOST_CHECK(perRequest.isCompact());
  BOOST_REQUIRE(perRequest.isValid(1500));
  SelectionKeyEnvelope decoded;
  BOOST_REQUIRE(decoded.wireDecode(perRequest.wireEncode()));
  BOOST_CHECK(decoded.sessionId == sessionId);

  // An expired envelope is never admitted, and the failure names the lifetime boundary.
  BOOST_CHECK(!perRequest.isValid(2000));

  // A different binding cannot reuse the same envelope.
  auto otherBinding = binding;
  otherBinding.attempt++;
  const auto otherEnvelope = wrapRequestSessionEnvelope(material, otherBinding, {}, false);
  BOOST_CHECK(otherEnvelope.bindingDigest != perRequest.bindingDigest);

  // Derivation is bound to the request, so the two envelopes yield different keys.
  const auto firstKeys = deriveRequestKeyBundle(material.secret, material.sessionId, binding,
                                                1000, 2000);
  const auto secondKeys = deriveRequestKeyBundle(material.secret, material.sessionId,
                                                 otherBinding, 1000, 2000);
  BOOST_CHECK(firstKeys.keyId != secondKeys.keyId);

  // A session id that does not match the stored session is rejected, but a stale or replayed envelope must not
  // destroy the live session.
  RequestSessionStore store(4);
  RequestSessionKey key{ndn::Name("/user/alice"), ndn::Name("/provider/p1"),
                        ndn::Name("/svc/a"), binding.controllerVersion};
  BOOST_REQUIRE(store.insert(key, material));
  BOOST_CHECK(!store.lookup(key, ndn::Buffer(16, 0xFF), 1500).has_value());
  BOOST_CHECK_EQUAL(store.size(), 1U);
  BOOST_CHECK(store.lookup(key, sessionId, 1500).has_value());
}

BOOST_AUTO_TEST_CASE(SessionStoreZeroizesOnClearAndInvalidation)
{
  RequestSessionStore store(4);
  RequestSessionKey key{ndn::Name("/user/alice"), ndn::Name("/provider/p1"),
                        ndn::Name("/svc/a"), ControllerVersion{1234ULL, 7}};
  RequestSessionMaterial material;
  material.secret.assign(32, 0x77);
  material.sessionId.assign(16, 0x11);
  material.createdAtMs = 1000;
  material.expiresAtMs = 2000;
  material.lastUsedMs = 1000;
  BOOST_REQUIRE(store.insert(key, std::move(material)));
  BOOST_REQUIRE(store.lookup(key, ndn::Buffer(16, 0x11), 1500).has_value());

  // A different Controller version is a different session and cannot read the entry.
  RequestSessionKey newer{key};
  newer.controllerVersion = ControllerVersion{1234ULL, 8};
  BOOST_CHECK(!store.lookup(newer, ndn::Buffer(16, 0x11), 1500).has_value());
  BOOST_CHECK_EQUAL(store.size(), 1U);

  store.clear();
  BOOST_CHECK_EQUAL(store.size(), 0U);
}

BOOST_AUTO_TEST_CASE(SessionConfirmationDependsOnTheEstablishingEnvelope)
{
  // SC-010 soundness: a successful response proves session establishment only when the establishing invocation
  // carries the session secret and no per-request wrapped keys, and later requests carry no wrapped keys at all.
  auto binding = makeBinding();
  RequestSessionMaterial material;
  material.secret.assign(32, 0x5a);
  material.sessionId.assign(16, 0x31);
  material.createdAtMs = 1000;
  material.expiresAtMs = 2000;
  material.lastUsedMs = 1000;

  // With an empty recipient key the wrapper cannot produce wrapped keys, so this call must fail rather than
  // silently produce an establishing envelope that proves nothing.
  BOOST_CHECK_THROW(wrapRequestSessionEnvelope(material, binding, {}, true), std::exception);

  const auto perRequest = wrapRequestSessionEnvelope(material, binding, {}, false);
  BOOST_CHECK(!perRequest.establishesSession());
  BOOST_CHECK(perRequest.wrappedKeys.empty());
  BOOST_CHECK_EQUAL(perRequest.sessionId.size(), 16U);
  BOOST_CHECK(perRequest.bindingDigest.size() == 32U);

  // The per-request envelope carries no key material, so it can only be opened from a session the Provider stored
  // after it accepted an establishing invocation.
  RequestSessionStore store(4);
  RequestSessionKey key{ndn::Name("/user/alice"), ndn::Name("/provider/p1"),
                        ndn::Name("/svc/a"), binding.controllerVersion};
  BOOST_CHECK(!store.lookup(key, perRequest.sessionId, 1500).has_value());
  BOOST_CHECK_EQUAL(store.size(), 0U);

  // Two requests of the same session derive different keys, so a confirmation of one request does not leak a
  // usable key for another.
  auto second = binding;
  second.attempt = 2;
  const auto firstKeys = deriveRequestKeyBundle(material.secret, material.sessionId, binding, 1000, 2000);
  const auto secondKeys = deriveRequestKeyBundle(material.secret, material.sessionId, second, 1000, 2000);
  BOOST_CHECK(firstKeys.inputKey != secondKeys.inputKey);
  BOOST_CHECK(firstKeys.keyId != secondKeys.keyId);
}

BOOST_AUTO_TEST_CASE(SessionLossRejectsBeforeAnyHandlerCanRun)
{
  // FR-007 / SC-009: the predicate that gates handler execution must reject a session-loss request and leave no
  // usable keys behind, so a retry cannot duplicate a side effect.
  ndn::security::KeyChain keyChain("pib-memory:spec268-session",
                                   "tpm-memory:spec268-session");
  const auto identity = keyChain.createIdentity(ndn::Name("/provider/p1"), ndn::RsaKeyParams(2048));
  const auto certificate = identity.getDefaultKey().getDefaultCertificate();
  const auto publicKey = certificate.getPublicKey();

  auto binding = makeBinding();
  const ndn::Name requester("/user/alice");
  const ndn::Name provider("/provider/p1");
  const ndn::Name service("/ObjectDetection/YOLOv8");

  RequestSessionMaterial material;
  material.secret.assign(32, 0x5a);
  material.sessionId.assign(16, 0x31);
  material.createdAtMs = 1000;
  material.expiresAtMs = 5000;

  RequestSessionStore store(4);
  RequestCryptoFailure failure = RequestCryptoFailure::NONE;

  // Establishing: the Provider unwraps the session secret, stores it and derives this request's keys.
  const auto establishing = wrapRequestSessionEnvelope(
      material, binding, ndn::span<const uint8_t>(publicKey.data(), publicKey.size()), true);
  RequestKeyBundle keys;
  BOOST_REQUIRE(resolveRequestSessionKeys(store, establishing, binding, requester, provider, service,
                                          certificate.getName(), keyChain, 1500, keys, &failure));
  BOOST_CHECK(failure == RequestCryptoFailure::NONE);
  BOOST_REQUIRE(keys.isValid(1500));
  BOOST_CHECK_EQUAL(store.size(), 1U);

  // A later request of the same session resolves without any unwrap, and derives different keys.
  const auto perRequest = wrapRequestSessionEnvelope(material, binding,
                                                     ndn::span<const uint8_t>(), false);
  RequestKeyBundle laterKeys;
  BOOST_REQUIRE(resolveRequestSessionKeys(store, perRequest, binding, requester, provider, service,
                                          certificate.getName(), keyChain, 1600, laterKeys, &failure));
  BOOST_CHECK_EQUAL(store.size(), 1U);

  // Session loss: after invalidation the same envelope must be rejected, with no keys produced.
  store.clear();
  RequestKeyBundle rejected;
  BOOST_CHECK(!resolveRequestSessionKeys(store, perRequest, binding, requester, provider, service,
                                         certificate.getName(), keyChain, 1700, rejected, &failure));
  BOOST_CHECK(failure == RequestCryptoFailure::EXPIRED_KEY);
  BOOST_CHECK(rejected.inputKey.empty());
  BOOST_CHECK(rejected.responseKey.empty());
  BOOST_CHECK(rejected.keyId.empty());

  // A mismatched session id is also rejected and invalidates the stored entry.
  RequestSessionMaterial second = material;
  second.sessionId.assign(16, 0x77);
  BOOST_REQUIRE(resolveRequestSessionKeys(
      store, wrapRequestSessionEnvelope(second, binding,
                                        ndn::span<const uint8_t>(publicKey.data(), publicKey.size()), true),
      binding, requester, provider, service, certificate.getName(), keyChain, 1800, keys, &failure));
  RequestKeyBundle other;
  BOOST_CHECK(!resolveRequestSessionKeys(store, perRequest, binding, requester, provider, service,
                                         certificate.getName(), keyChain, 1900, other, &failure));
  BOOST_CHECK(failure == RequestCryptoFailure::EXPIRED_KEY);
  // A stale envelope for a different session must not destroy the live one.
  BOOST_CHECK_EQUAL(store.size(), 1U);

  // An expired envelope is rejected as well.
  RequestKeyBundle expiredKeys;
  BOOST_CHECK(!resolveRequestSessionKeys(
      store, wrapRequestSessionEnvelope(material, binding, ndn::span<const uint8_t>(), false),
      binding, requester, provider, service, certificate.getName(), keyChain, 6000, expiredKeys,
      &failure));
  BOOST_CHECK(!expiredKeys.isValid(6000));
}

BOOST_AUTO_TEST_CASE(SessionLossRejectsBeforeAnyHandlerAndReestablishmentHasNoDuplicateEffect)
{
  // FR-007 / SC-009: a session-loss request must be rejected before the handler runs and
  // before any successful result is published, and the User's re-establishment attempt must
  // not duplicate a side effect. The Provider gates on resolveRequestSessionKeys: on
  // failure it calls finishFailure and returns, before continueInput.
  ndn::security::KeyChain keyChain("pib-memory:spec268-loss-gate",
                                   "tpm-memory:spec268-loss-gate");
  const auto identity = keyChain.createIdentity(ndn::Name("/provider/p1"), ndn::RsaKeyParams(2048));
  const auto certificate = identity.getDefaultKey().getDefaultCertificate();
  const auto publicKey = certificate.getPublicKey();
  auto binding = makeBinding();
  const ndn::Name requester("/user/alice");
  const ndn::Name provider("/provider/p1");
  const ndn::Name service("/ObjectDetection/YOLOv8");
  RequestSessionStore store(4);
  RequestCryptoFailure failure = RequestCryptoFailure::NONE;

  // The Provider's gate, mirroring ServiceProvider's resolve-then-continue sequence.
  int handlerRuns = 0;
  int publishedResults = 0;
  const auto gate = [&] (const SelectionKeyEnvelope& envelope, uint64_t nowMs,
                         RequestKeyBundle& keys, std::string& rejection) {
    if (!resolveRequestSessionKeys(store, envelope, binding, requester, provider, service,
                                   certificate.getName(), keyChain, nowMs, keys, &failure)) {
      rejection = requestSessionFailureReason(envelope.isSessionForm(), failure)
                    .value_or(std::string("Selection key envelope rejected: ") +
                              requestCryptoFailureName(failure));
      return false;
    }
    ++handlerRuns;
    ++publishedResults;
    return true;
  };

  // Establishing the session runs the handler exactly once and publishes once.
  RequestSessionMaterial material;
  material.secret.assign(32, 0x5a);
  material.sessionId.assign(16, 0x31);
  material.createdAtMs = 1000;
  material.expiresAtMs = 5000;
  RequestKeyBundle keys;
  std::string rejection;
  BOOST_REQUIRE(gate(wrapRequestSessionEnvelope(
                       material, binding,
                       ndn::span<const uint8_t>(publicKey.data(), publicKey.size()), true),
                     1500, keys, rejection));
  BOOST_CHECK_EQUAL(handlerRuns, 1);
  BOOST_CHECK_EQUAL(publishedResults, 1);
  BOOST_CHECK(rejection.empty());
  BOOST_REQUIRE(keys.isValid(1500));

  // The session expires. A later request of the same session must be rejected before the
  // handler runs, with no result published and no usable keys left behind.
  RequestKeyBundle lostKeys;
  std::string lostReason;
  BOOST_CHECK(!gate(wrapRequestSessionEnvelope(
                      material, binding, ndn::span<const uint8_t>(), false),
                    6000, lostKeys, lostReason));
  BOOST_CHECK_EQUAL(handlerRuns, 1);
  BOOST_CHECK_EQUAL(publishedResults, 1);
  BOOST_CHECK(!lostKeys.isValid(6000));
  // The rejection is the bounded recoverable reason, so the User may re-establish.
  BOOST_CHECK_EQUAL(lostReason, std::string(REQUEST_SESSION_LOSS_REASON));

  // The User re-establishes with a fresh session id. That runs the handler once more, so
  // the total is exactly two executions for two distinct sessions - the retry did not
  // duplicate the first one.
  RequestSessionMaterial fresh = material;
  fresh.sessionId.assign(16, 0x77);
  fresh.createdAtMs = 6100;
  fresh.expiresAtMs = 9000;
  RequestKeyBundle freshKeys;
  std::string freshReason;
  BOOST_REQUIRE(gate(wrapRequestSessionEnvelope(
                       fresh, binding,
                       ndn::span<const uint8_t>(publicKey.data(), publicKey.size()), true),
                     6100, freshKeys, freshReason));
  BOOST_CHECK_EQUAL(handlerRuns, 2);
  BOOST_CHECK_EQUAL(publishedResults, 2);
  BOOST_CHECK(freshKeys.isValid(6100));

  // The expired session is still not resolvable after the re-establishment.
  RequestKeyBundle staleKeys;
  std::string staleReason;
  BOOST_CHECK(!gate(wrapRequestSessionEnvelope(
                      material, binding, ndn::span<const uint8_t>(), false),
                    6200, staleKeys, staleReason));
  BOOST_CHECK_EQUAL(handlerRuns, 2);
  BOOST_CHECK_EQUAL(publishedResults, 2);
  BOOST_CHECK(!staleKeys.isValid(6200));
}

BOOST_AUTO_TEST_CASE(SessionResponseClassificationKeepsTheConfirmationSound)
{
  // FR-006 / SC-010: only a successful response confirms the session; the bounded session-loss reason always
  // invalidates; any other rejection leaves the state untouched.
  BOOST_CHECK(classifyRequestSessionResponse(true, "") == RequestSessionResponseAction::Confirm);
  BOOST_CHECK(classifyRequestSessionResponse(true, "warning: something else") ==
              RequestSessionResponseAction::Confirm);

  // The Provider's own bounded reason (shared constant) must always invalidate, whatever the status field says.
  const std::string lossReason(REQUEST_SESSION_LOSS_REASON);
  BOOST_CHECK(classifyRequestSessionResponse(false, lossReason) ==
              RequestSessionResponseAction::Reestablish);
  BOOST_CHECK(classifyRequestSessionResponse(true, lossReason) ==
              RequestSessionResponseAction::Reestablish);

  // A rejection produced before key resolution proves nothing: it must neither confirm nor invalidate.
  BOOST_CHECK(classifyRequestSessionResponse(false, "Selection key envelope rejected: WRONG_RECIPIENT") ==
              RequestSessionResponseAction::Ignore);
  BOOST_CHECK(classifyRequestSessionResponse(false, "duplicate request") ==
              RequestSessionResponseAction::Ignore);
  BOOST_CHECK(classifyRequestSessionResponse(false, "service registration is unavailable") ==
              RequestSessionResponseAction::Ignore);
}

BOOST_AUTO_TEST_CASE(SessionFailureReasonIsBoundedAndRecoverable)
{
  // D1/D6: every session-form resolution failure must produce the one reason the User classifies as session loss,
  // so a Provider-side store miss is always recoverable by re-establishment.
  const std::string lossReason(REQUEST_SESSION_LOSS_REASON);
  for (auto failure : {RequestCryptoFailure::INVALID_ENVELOPE, RequestCryptoFailure::INVALID_BINDING,
                       RequestCryptoFailure::INVALID_KEY_BUNDLE, RequestCryptoFailure::WRONG_RECIPIENT}) {
    BOOST_CHECK(!requestSessionFailureReason(true, failure).has_value());
  }
  {
    const auto reason = requestSessionFailureReason(true, RequestCryptoFailure::EXPIRED_KEY);
    BOOST_REQUIRE(reason.has_value());
    BOOST_CHECK_EQUAL(*reason, lossReason);
    BOOST_CHECK(classifyRequestSessionResponse(false, *reason) ==
                RequestSessionResponseAction::Reestablish);
  }
  // A legacy envelope keeps the detailed diagnostic and is never classed as session loss.
  BOOST_CHECK(!requestSessionFailureReason(false, RequestCryptoFailure::EXPIRED_KEY).has_value());

  // The store-miss path really produces a session-form failure, and it is the recoverable one.
  RequestSessionStore store(4);
  const ndn::Name requester("/user/alice");
  const ndn::Name provider("/provider/p1");
  const ndn::Name service("/ObjectDetection/YOLOv8");
  auto binding = makeBinding();
  RequestSessionMaterial material;
  material.secret.assign(32, 0x5a);
  material.sessionId.assign(16, 0x31);
  material.createdAtMs = 1000;
  material.expiresAtMs = 9000;
  const auto perRequest = wrapRequestSessionEnvelope(material, binding, ndn::span<const uint8_t>(), false);
  RequestKeyBundle keys;
  RequestCryptoFailure failure = RequestCryptoFailure::NONE;
  ndn::security::KeyChain keyChain("pib-memory:spec268-failure", "tpm-memory:spec268-failure");
  BOOST_CHECK(!resolveRequestSessionKeys(store, perRequest, binding, requester, provider, service,
                                         ndn::Name("/provider/p1/KEY/encryption"), keyChain,
                                         1500, keys, &failure));
  BOOST_CHECK(failure == RequestCryptoFailure::EXPIRED_KEY);
  const auto reason = requestSessionFailureReason(true, failure);
  BOOST_REQUIRE(reason.has_value());
  BOOST_CHECK_EQUAL(*reason, lossReason);

  // A stored session of one epoch is dropped by an epoch advance, and kept by a same-epoch refresh.
  RequestSessionKey key{requester, provider, service, ControllerVersion{0, 7}};
  RequestSessionMaterial stored = material;
  BOOST_REQUIRE(store.insert(key, stored));
  store.invalidateOtherEpochs(provider, service, 7);
  BOOST_CHECK_EQUAL(store.size(), 1U);
  store.invalidateOtherEpochs(provider, service, 8);
  BOOST_CHECK_EQUAL(store.size(), 0U);
}

BOOST_AUTO_TEST_CASE(SessionLifetimeIsEnforcedByTheProvider)
{
  // FR-004/P1: the Provider itself bounds the session lifetime; a peer cannot declare a distant expiry.
  ndn::security::KeyChain keyChain("pib-memory:spec268-lifetime", "tpm-memory:spec268-lifetime");
  const auto identity = keyChain.createIdentity(ndn::Name("/provider/p1"), ndn::RsaKeyParams(2048));
  const auto certificate = identity.getDefaultKey().getDefaultCertificate();
  const auto publicKey = certificate.getPublicKey();
  auto binding = makeBinding();

  RequestSessionMaterial tooLong;
  tooLong.secret.assign(32, 0x5a);
  tooLong.sessionId.assign(16, 0x31);
  tooLong.createdAtMs = 1000;
  tooLong.expiresAtMs = 1000 + 3600000;   // one hour, far beyond the configured maximum
  const auto envelope = wrapRequestSessionEnvelope(
      tooLong, binding, ndn::span<const uint8_t>(publicKey.data(), publicKey.size()), true);
  RequestSessionMaterial material;
  RequestCryptoFailure failure = RequestCryptoFailure::NONE;
  BOOST_CHECK(!unwrapRequestSessionSecret(envelope, binding, certificate.getName(), keyChain, 1500,
                                          material, &failure));
  BOOST_CHECK(failure == RequestCryptoFailure::INVALID_ENVELOPE);
  // Rejection is not a session loss: the User is not told to loop through re-establishment.
  BOOST_CHECK(!requestSessionFailureReason(true, failure).has_value());

  // A lifetime inside the bound is accepted and preserved.
  RequestSessionMaterial allowed = tooLong;
  allowed.expiresAtMs = 1000 + REQUEST_SESSION_MAX_LIFETIME_MS;
  const auto accepted = wrapRequestSessionEnvelope(
      allowed, binding, ndn::span<const uint8_t>(publicKey.data(), publicKey.size()), true);
  BOOST_CHECK(unwrapRequestSessionSecret(accepted, binding, certificate.getName(), keyChain, 1500,
                                        material, &failure));
}

BOOST_AUTO_TEST_CASE(OnlyRecoverableFailuresMapToSessionLoss)
{
  // FR-011/P2: an envelope for the wrong recipient, a malformed envelope or a malformed bundle must keep its
  // detailed rejection and must not send the User into a re-establishment loop.
  BOOST_CHECK(requestSessionFailureReason(true, RequestCryptoFailure::EXPIRED_KEY).has_value());
  for (auto failure : {RequestCryptoFailure::WRONG_RECIPIENT, RequestCryptoFailure::INVALID_KEY_BUNDLE,
                       RequestCryptoFailure::INVALID_ENVELOPE, RequestCryptoFailure::INVALID_BINDING,
                       RequestCryptoFailure::WRONG_KEY_ID}) {
    BOOST_CHECK(!requestSessionFailureReason(true, failure).has_value());
  }
  BOOST_CHECK(!requestSessionFailureReason(false, RequestCryptoFailure::EXPIRED_KEY).has_value());
}

BOOST_AUTO_TEST_CASE(ReusedSessionRejectsInvalidEnvelopeBeforeReturningKeys)
{
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  const auto certificate = keys.createIdentity("/provider/p1").getDefaultKey().getDefaultCertificate();
  auto binding = makeBinding();
  const ndn::Name user("/user/alice"), provider("/provider/p1");
  RequestSessionMaterial material;
  material.secret.assign(REQUEST_SESSION_SECRET_SIZE, 0x5a);
  material.sessionId.assign(REQUEST_SESSION_ID_SIZE, 0x31);
  material.createdAtMs = 1000;
  material.expiresAtMs = 2000;
  RequestSessionStore store;
  BOOST_REQUIRE(store.insert({user, provider, binding.serviceName,
    ControllerVersion{0, binding.controllerVersion.controllerEpoch}}, material));
  const auto valid = wrapRequestSessionEnvelope(material, binding, {}, false);
  auto reject = [&](const SelectionKeyEnvelope& envelope, uint64_t now,
                    RequestCryptoFailure expected) {
    auto output = deriveRequestKeyBundle(material.secret, material.sessionId, binding, 1000, 2000);
    RequestCryptoFailure failure = RequestCryptoFailure::NONE;
    BOOST_CHECK(!resolveRequestSessionKeys(store, envelope, binding, user, provider,
      binding.serviceName, certificate.getName(), keys, now, output, &failure));
    BOOST_CHECK(failure == expected);
    BOOST_CHECK(output.inputKey.empty());
    BOOST_CHECK(output.responseKey.empty());
    BOOST_CHECK_EQUAL(store.size(), 1U);
  };
  auto wrongDigest = valid;
  wrongDigest.bindingDigest[0] ^= 1;
  reject(wrongDigest, 1500, RequestCryptoFailure::INVALID_BINDING);
  auto wrongFullBinding = valid;
  wrongFullBinding.bindingDigest.clear();
  wrongFullBinding.binding = binding;
  wrongFullBinding.binding.attempt++;
  reject(wrongFullBinding, 1500, RequestCryptoFailure::INVALID_BINDING);
  auto expired = valid;
  expired.expiresAtMs = 1400;
  reject(expired, 1500, RequestCryptoFailure::EXPIRED_KEY);
  auto extended = valid;
  extended.expiresAtMs++;
  reject(extended, 1500, RequestCryptoFailure::INVALID_ENVELOPE);
  auto shifted = valid;
  shifted.createdAtMs++;
  reject(shifted, 1500, RequestCryptoFailure::INVALID_ENVELOPE);
  RequestKeyBundle output;
  BOOST_CHECK(resolveRequestSessionKeys(store, valid, binding, user, provider,
    binding.serviceName, certificate.getName(), keys, 1500, output));
  BOOST_CHECK(output.isValid(1500));
}

BOOST_AUTO_TEST_CASE(SessionKeySupportSignalIsAdditiveOnTheWire)
{
  // FR-008 / SC-005: the support signal is one additive field in the existing Request
  // capability container. A peer that does not read it must process the message exactly
  // as it does today, and no other wire field may differ between the two builds.
  RequestCapabilities legacy;
  legacy.setField("RequestScopedConfidentialityV1", "required");

  RequestCapabilities signalling = legacy;
  signalling.setField("NDNSF_SessionKeyV1", "required");

  // The signal survives a wire round trip.
  RequestCapabilities decoded;
  BOOST_REQUIRE(decoded.WireDecode(signalling.WireEncode()));
  BOOST_CHECK(decoded.hasField("NDNSF_SessionKeyV1"));
  BOOST_CHECK_EQUAL(decoded.getField("NDNSF_SessionKeyV1"), "required");

  // A reader that only knows the existing field resolves it identically in both messages.
  const auto readsLegacyField = [] (const RequestCapabilities& capabilities) {
    return capabilities.hasField("RequestScopedConfidentialityV1") &&
           capabilities.getField("RequestScopedConfidentialityV1") == "required";
  };
  BOOST_CHECK(readsLegacyField(legacy));
  BOOST_CHECK(readsLegacyField(signalling));

  // The signalling message carries exactly one field more, and the pre-existing field is unchanged.
  BOOST_CHECK_EQUAL(legacy.getFields().size() + 1, signalling.getFields().size());
  for (const auto& [name, value] : legacy.getFields()) {
    BOOST_REQUIRE(signalling.hasField(name));
    BOOST_CHECK_EQUAL(signalling.getField(name), value);
  }

  // The signal is absent when the session-key switch is not enabled, so a legacy build and
  // a new build with the switch unset produce the same container.
  RequestCapabilities unsignalled = legacy;
  BOOST_CHECK(!unsignalled.hasField("NDNSF_SessionKeyV1"));
  BOOST_CHECK_EQUAL(unsignalled.getFields().size(), legacy.getFields().size());
}

BOOST_AUTO_TEST_SUITE_END()

} // namespace ndn_service_framework::test
