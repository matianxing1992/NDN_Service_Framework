#include "tests/boost-test.hpp"

#include "exact-publication-oracle.hpp"
#include "ndnsf-integration-fixture.hpp"
#include "isolated-test-trust.hpp"
#include "ndn-service-framework/PolicyStatus.hpp"
#include "ndn-service-framework/RequestConfidentiality.hpp"
#include "ndn-service-framework/ServiceProvider.hpp"
#include "ndn-service-framework/common.hpp"
#include "ndn-service-framework/utils.hpp"

#include <ndn-cxx/security/key-params.hpp>
#include <ndn-cxx/util/logging.hpp>
#include <ndn-cxx/security/signing-helpers.hpp>
#include <ndn-cxx/security/verification-helpers.hpp>
#include <ndn-cxx/util/dummy-client-face.hpp>
#include <ndn-cxx/util/scope.hpp>
#include <ndn-cxx/util/time-unit-test-clock.hpp>

#include <boost/asio/post.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iomanip>
#include <iterator>
#include <openssl/sha.h>
#include <optional>
#include <sstream>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace ndn_service_framework::test {

struct LargeResponseFetchOracle
{
  struct Observation
  {
    std::weak_ptr<void> owner;
    std::weak_ptr<void> fetcher;
    std::size_t authenticatedSegments = 0;
    std::size_t plaintextBytes = 0;
    std::size_t committedNonceKeys = 0;
  };

  static Observation observe(ServiceUser& user)
  {
    for (const auto& call : user.m_pendingCalls) {
      for (const auto& item : call.second.largeResponseFetches) {
        const std::weak_ptr<void> fetcher = item.second->manifestFetcher ?
          std::weak_ptr<void>(item.second->manifestFetcher) : item.second->fetcher;
        return {item.second, fetcher,
                item.second->nonces.size(), item.second->plaintext.size(),
                user.m_requestScopedNonceRegistry.size()};
      }
    }
    return {};
  }

  static void corruptIndex(ServiceUser& user, const ndn::Name& requestId,
                           const ndn::Name& provider, ndn::Data& data, bool wrongCount)
  {
    const auto& state = user.m_pendingCalls.at(requestId)
      .requestScopedProviderStates.at(provider.toUri());
    AeadEnvelope envelope;
    BOOST_REQUIRE(envelope.wireDecode(data.getContent().blockFromValue()));
    ndn::Buffer wire;
    BOOST_REQUIRE(decryptRequestContent(state.keys.responseKey, state.keys.keyId,
                                        state.binding, envelope, wire));
    auto reference = parseLargeDataReferencePayload(wire);
    BOOST_REQUIRE(reference && reference->manifestSourceSegments);
    BOOST_REQUIRE_EQUAL(reference->dataName, data.getName());
    if (wrongCount)
      ++*reference->manifestSourceSegments;
    else
      reference->dataName.appendVersion(42);
    const auto changed = encodeLargeDataReferencePayload(*reference);
    const auto replacement = encryptRequestContent(state.keys.responseKey, state.keys.keyId,
      state.binding, ndn::span<const uint8_t>(changed.data(), changed.size()));
    data.setContent(replacement.wireEncode());
  }

  static void cancelThroughSharedTerminalCleanup(ServiceUser& user, const ndn::Name& requestId)
  {
    // CancelCollaboration's shared final step, without fabricating a collaboration
    // assignment for this unary transport fixture. Public cancellation is covered
    // separately by the MainApp production facade/native job fixtures.
    user.erasePendingCallWithTrace(requestId, user.m_pendingCalls.find(requestId),
                                  "caller_cancelled");
  }
};

} // namespace ndn_service_framework::test

namespace ndn_service_framework::integration_test {
namespace {

std::string
certificateDigest(const ndn::security::Certificate& certificate)
{
  const auto wire = certificate.wireEncode();
  unsigned char digest[SHA256_DIGEST_LENGTH];
  SHA256(wire.data(), wire.size(), digest);
  std::ostringstream os;
  os << "sha256:" << std::hex << std::setfill('0');
  for (const auto byte : digest) {
    os << std::setw(2) << static_cast<unsigned>(byte);
  }
  return os.str();
}

} // namespace

BOOST_AUTO_TEST_SUITE(RequestScopedResponseConfidentiality)

BOOST_AUTO_TEST_CASE(OwnedResponsePayloadIsSharedUntilReplacement)
{
  ndn::Buffer bytes{0x23, 0x00, 0x71};
  const auto* originalStorage = bytes.data();
  ResponseMessage response;
  response.setStatus(true);
  response.setPayload(std::move(bytes));
  BOOST_CHECK(response.getPayloadBlock().value() == originalStorage);
  const auto copy = response;
  BOOST_CHECK(copy.getPayloadBlock().value() == originalStorage);
  response.Clear();
  ResponseMessage decoded;
  BOOST_REQUIRE(decoded.WireDecode(copy.WireEncode()));
  const auto actual = decoded.getPayload();
  const std::array<std::uint8_t, 3> expected{0x23, 0x00, 0x71};
  BOOST_CHECK_EQUAL_COLLECTIONS(actual.begin(), actual.end(), expected.begin(), expected.end());
}

BOOST_AUTO_TEST_CASE(LargeResponseUsesConfiguredTrustAndRequestBoundAead)
{
  test::IsolatedTestTrust trustOwner;
  ndn::KeyChain keyChain("pib-memory:spec179-response-confidentiality",
                         "tpm-memory:spec179-response-confidentiality");
  ndn::DummyClientFace::Options faceOptions;
  faceOptions.enableRegistrationReply = true;
  ndn::DummyClientFace providerFace(keyChain, faceOptions);
  ndn::DummyClientFace consumerFace(keyChain, faceOptions);
  auto interestRelay = consumerFace.onSendInterest.connect(
      [&] (const ndn::Interest& interest) {
        providerFace.receive(interest);
      });
  auto dataRelay = providerFace.onSendData.connect(
      [&] (const ndn::Data& data) {
        consumerFace.receive(data);
      });
  const ndn::Name requesterName("/spec179/user/alice");
  const ndn::Name providerName("/spec179/provider/camera");
  const ndn::Name serviceName("/ObjectDetection/YOLOv8");
  const ndn::Name requestId("/request/response-confidentiality");
  const auto userCert = trustOwner.createTestIdentityCertificate(keyChain, requesterName);
  const auto providerCert = trustOwner.createTestIdentityCertificate(keyChain, providerName);
  const auto aaCert = trustOwner.createTestIdentityCertificate(keyChain, ndn::Name("/spec179/aa"));

  ServiceProvider provider(ServiceProvider::LocalMockTag{}, providerFace,
                           ndn::Name("/spec179/group"), providerCert,
                           aaCert, trustOwner.schemaPath());
  // The production large-response path signs every segment with the Provider
  // certificate. LocalMock has an isolated keychain unless explicitly bound.
  provider.useSigningKeyChainForTest(keyChain);
  provider.installLocalMockDataIngressForTest();
  providerFace.processEvents(ndn::time::milliseconds(5));
  providerFace.getIoContext().restart();

  RequestSecurityBinding binding;
  binding.serviceName = serviceName;
  binding.requestId = requestId;
  binding.attempt = 1;
  binding.controllerVersion = ControllerVersion{1788285600123ULL, 7};
  binding.userEncryptionCertName = userCert.getName();
  binding.userEncryptionCertDigest = certificateDigest(userCert);
  binding.providerEncryptionCertName = providerCert.getName();
  binding.providerEncryptionCertDigest = certificateDigest(providerCert);
  binding.selectionDigest = "sha256:" + std::string(64, '1');
  binding.inputDataName = ndn::Name("/spec179/user/alice/NDNSF/INPUT/response-confidentiality");
  binding.segmentOrEventId = "response";
  BOOST_REQUIRE(binding.isValid());

  const auto now = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch()).count());
  const auto keys = generateRequestKeyBundle(now, now + 120000);
  const auto steady = std::make_shared<ndn::time::UnitTestSteadyClock>();
  ndn::time::setCustomClocks(steady);
  const auto restoreClock = ndn::make_scope_exit([] { ndn::time::setCustomClocks(); });
  const std::string plaintext(270 * 1024, 'r');
  ResponseMessage response;
  response.setStatus(true);
  ndn::Buffer responsePayload(
      reinterpret_cast<const uint8_t*>(plaintext.data()), plaintext.size());
  response.setPayload(responsePayload, responsePayload.size());

  const auto published = provider.makeRequestScopedResponseWithLargeDataOptimization(
      requesterName, providerName, serviceName, requestId, response, keys,
      binding, 1024);
  BOOST_REQUIRE_MESSAGE(published.success, published.errorMessage);
  BOOST_REQUIRE(published.usedLargeDataReference);
  const auto reference = parseLargeDataReferencePayload(
      published.responseMessage.getPayload());
  BOOST_REQUIRE(reference);
  BOOST_CHECK_EQUAL(reference->keyScope, "request");
  BOOST_CHECK_EQUAL(reference->plaintextSize, plaintext.size());
  BOOST_CHECK(published.responseMessage.hasControllerVersion());
  BOOST_CHECK(published.responseMessage.getControllerVersion() ==
              binding.controllerVersion);

  // A wide response must survive an IMS miss from the first discovery
  // Interest. Both the root and segment name retrieve the same signed wire.
  BOOST_CHECK_EQUAL(provider.evictImsPrefixForTest(reference->dataName), 0U);
  const auto fetch = [&](ndn::Interest interest) {
    std::optional<ndn::Data> received;
    bool completed = false;
    interest.setInterestLifetime(ndn::time::milliseconds(500));
    const ndn::ScopedPendingInterestHandle pending = consumerFace.expressInterest(
      interest,
      [&](const ndn::Interest&, const ndn::Data& data) {
        received = data;
        completed = true;
      },
      [&](const ndn::Interest&, const ndn::lp::Nack&) { completed = true; },
      [&](const ndn::Interest&) { completed = true; });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!completed && std::chrono::steady_clock::now() < deadline) {
      steady->advance(ndn::time::milliseconds(1));
      consumerFace.getIoContext().restart();
      consumerFace.getIoContext().poll();
      providerFace.getIoContext().restart();
      providerFace.getIoContext().poll();
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    BOOST_REQUIRE(completed);
    return received;
  };
  ndn::Interest discovery(reference->dataName);
  discovery.setCanBePrefix(true).setMustBeFresh(true);
  const auto first = fetch(discovery);
  BOOST_REQUIRE(first);
  const auto segmentName = ndn::Name(reference->dataName).appendSegment(0);
  BOOST_CHECK_EQUAL(first->getName(), segmentName);
  BOOST_REQUIRE(first->getFinalBlock());
  BOOST_CHECK_EQUAL(first->getFinalBlock()->toSegment(), 269U);
  const auto repeated = fetch(ndn::Interest(first->getFullName()));
  BOOST_REQUIRE(repeated);
  BOOST_CHECK(repeated->wireEncode() == first->wireEncode());
  const auto outside = ndn::Name(reference->dataName).appendSegment(270);
  BOOST_CHECK(!fetch(ndn::Interest(outside)));
  const auto rejected = provider.makeRequestScopedResponseWithLargeDataOptimization(
    requesterName, providerName, serviceName, ndn::Name(requestId).append("over-limit"),
    response, keys, [&] {
      auto tooFine = binding;
      tooFine.requestId.append("over-limit");
      return tooFine;
    }(), 1);
  BOOST_CHECK(!rejected.success);
  BOOST_CHECK(!rejected.usedLargeDataReference);
  BOOST_CHECK(rejected.errorMessage.find("response packet file capacity") != std::string::npos);
  const std::vector<ndn::Data> segments{*first};

  // Validate against the fixture's fixed certificate anchors.
  auto validator = std::make_shared<MessageValidator>(
      trustOwner.schemaPath(), std::nullopt, &consumerFace);
  size_t validated = 0;
  size_t validationFailures = 0;
  for (const auto& data : segments) {
    validator->validateWithConfiguredTrustSchema(
        data,
        [&] (const ndn::Data&) { ++validated; },
        [&] (const ndn::Data&, const ndn::security::ValidationError&) {
          ++validationFailures;
        });
    BOOST_CHECK(ndn::security::verifySignature(data, providerCert));
  }
  for (size_t round = 0; round < 100 && validated + validationFailures < segments.size(); ++round) {
    steady->advance(ndn::time::milliseconds(5));
    consumerFace.getIoContext().restart();
    providerFace.getIoContext().restart();
    consumerFace.getIoContext().poll();
    providerFace.getIoContext().poll();
  }
  BOOST_CHECK_EQUAL(validated, segments.size());
  BOOST_CHECK_EQUAL(validationFailures, 0U);

  std::set<std::string> nonceKeys;
  ndn::Buffer recovered;
  for (size_t index = 0; index < segments.size(); ++index) {
    const auto content = segments[index].getContent();
    auto [parsed, envelopeBlock] = ndn::Block::fromBuffer(
        ndn::span<const uint8_t>(content.value(), content.value_size()));
    BOOST_REQUIRE(parsed);
    AeadEnvelope envelope;
    BOOST_REQUIRE(envelope.wireDecode(envelopeBlock));
    const auto expectedId = "response/" + std::to_string(index);
    BOOST_CHECK_EQUAL(envelope.segmentOrEventId, expectedId);
    BOOST_CHECK_EQUAL(envelope.keyId, keys.keyId);
    BOOST_REQUIRE_EQUAL(envelope.nonce.size(), 12U);
    BOOST_CHECK(nonceKeys.insert(std::string(
        reinterpret_cast<const char*>(envelope.nonce.data()), envelope.nonce.size())).second);

    auto segmentBinding = binding;
    segmentBinding.segmentOrEventId = expectedId;
    ndn::Buffer clear;
    RequestCryptoFailure failure = RequestCryptoFailure::NONE;
    BOOST_REQUIRE(decryptRequestContent(keys.responseKey, keys.keyId,
                                         segmentBinding, envelope, clear,
                                         &failure));
    recovered.insert(recovered.end(), clear.begin(), clear.end());

    if (index == 0) {
      auto tampered = envelope;
      tampered.ciphertext[0] ^= 0x01;
      ndn::Buffer ignored;
      BOOST_CHECK(!decryptRequestContent(keys.responseKey, keys.keyId,
                                          segmentBinding, tampered, ignored,
                                          &failure));
      auto wrongProviderBinding = segmentBinding;
      wrongProviderBinding.providerEncryptionCertName =
          ndn::Name("/spec179/provider/other/KEY/default");
      BOOST_CHECK(!decryptRequestContent(keys.responseKey, keys.keyId,
                                          wrongProviderBinding, envelope, ignored,
                                          &failure));
      auto staleBinding = segmentBinding;
      staleBinding.controllerVersion.controllerEpoch++;
      BOOST_CHECK(!decryptRequestContent(keys.responseKey, keys.keyId,
                                          staleBinding, envelope, ignored,
                                          &failure));
    }
  }
  BOOST_REQUIRE(!recovered.empty());
  BOOST_CHECK(std::equal(recovered.begin(), recovered.end(), plaintext.begin()));
  BOOST_CHECK_EQUAL(nonceKeys.size(), segments.size());
  steady->advance(ndn::time::seconds(2 * REQUEST_SCOPED_RESPONSE_FETCH_TIMEOUT.count() + 1));
  // Let the Face dispatch the due retention timer before the replay Interest.
  providerFace.getIoContext().restart();
  providerFace.getIoContext().run_for(std::chrono::milliseconds(10));
  BOOST_CHECK(!fetch(discovery));
}

namespace {

PolicyStatusData
currentStatusFor(const ndn::Name& serviceName, uint64_t epoch)
{
  const auto now = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch()).count());
  PolicyStatusData status;
  status.setServiceName(serviceName);
  status.setControllerVersion(ControllerVersion{now, epoch});
  status.setValidity(now - 1000, now + 120000);
  status.setPolicyDigest("sha256:" + std::string(64, '0'));
  status.setControllerCertificate(ndn::Name("/controller/spec179/response"));
  return status;
}

// Drive one request through the production ingress: the User's attached SVS
// publishes the Request, the Provider's production subscription dispatches it,
// and the response returns through the User's production OnResponse with the
// request-scoped decrypt path.  Large responses additionally traverse the
// Provider segments and the User's SegmentFetcher reconstruction.
enum class StagingPolicy { NONE, REFRESH, REVOKE };

void
runFullRuntimeResponseCase(bool useLargeResponse, bool revokeAfterExecution = false,
                           std::string terminalDuringFetch = {},
                           size_t largeResponseBytes = 9000,
                           std::string expectedResponseError = {},
                           StagingPolicy stagingPolicy = StagingPolicy::NONE,
                           bool signedManifest = false,
                           bool checkExactReservationAfterResponse = false,
                           size_t expectedWindowOnLoss = 0,
                           size_t dropIndexAttempts = 0)
{
  // Callback dependencies outlive the environment and all of its worker teardown.
  std::atomic<bool> releaseSegment{terminalDuringFetch.empty()};
  std::atomic<size_t> heldSegments{0};
  std::atomic<size_t> segmentInterests{0};
  std::set<ndn::Name> indexes;
  size_t indexInterests = 0;
  size_t droppedIndexes = 0;
  std::set<ndn::Name> manifestRoots;
  std::set<ndn::Name> manifestPages;
  std::set<ndn::Name> manifestSources;
  std::optional<ndn::Name> lostSource;
  size_t retries = 0;
  size_t windowBeforeRecovery = 0;
  std::atomic<bool> responseReceived{false};
  std::atomic<bool> requestTimedOut{false};
  std::atomic<size_t> requestExecutions{0};
  std::atomic<size_t> responseCallbacks{0};
  std::atomic<size_t> timeoutCallbacks{0};
  bool policyInstalledWhileStaging = false;
  std::optional<ndn::Data> heldSecondSegment;
  std::optional<ndn::Data> heldRoot;
  std::optional<ndn::Data> heldIndex;
  std::map<ndn::Name, ndn::Data> heldMembers;
  bool probingMember = false;
  const bool invalidIndex = terminalDuringFetch == "wrong-name" ||
                            terminalDuringFetch == "wrong-count";
  std::string responseError;
  test::LargeResponseFetchOracle::Observation observed;
  const std::string inputText = "full-runtime-secret-input";
  const std::string responseText = useLargeResponse ?
      std::string(largeResponseBytes, 'R') : "full-runtime-inline-response";

  test::BootstrapProfile profile;
  profile.providerCount = 2;
  test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  const ndn::Name largeResponseCategory("/NDNSF/LARGE-RESPONSE");
  const auto isLargeResponse = [&] (const ndn::Name& name) {
    return std::search(name.begin(), name.end(),
                       largeResponseCategory.begin(), largeResponseCategory.end()) != name.end();
  };
  test::FaultProfile faults;
  faults.dropDataPredicate = [&] (const ndn::Data& data) {
    const auto& name = data.getName();
    if (dropIndexAttempts && !name.empty() && name[-1].isVersion() && isLargeResponse(name) &&
        indexInterests <= dropIndexAttempts) {
      ++droppedIndexes;
      return true;
    }
    if (expectedWindowOnLoss && name.size() >= 2 && name[-1].isSegment() &&
        name[-1].toSegment() == 0 && name[-2].toUri() == "DATA" && isLargeResponse(name)) {
      // The bridge offers each Data to the User and the peer Provider. Drop
      // both copies of the first send until the User repeats the exact Interest.
      if (!lostSource) lostSource = data.getFullName();
      if (retries == 0) return true;
      if (windowBeforeRecovery == 0) windowBeforeRecovery = manifestSources.size();
    }
    if (invalidIndex && !name.empty() && name[-1].isVersion() && isLargeResponse(name)) {
      heldIndex = data;
      return true;
    }
    if ((terminalDuringFetch == "bad-root" || terminalDuringFetch == "tamper") &&
        !name.empty() &&
        name.at(-1).toUri() == "MANIFEST" && isLargeResponse(name)) {
      heldRoot = data;
      return true;
    }
    const bool hold = !releaseSegment.load() && !name.empty() &&
      name.at(-1).isSegment() && name.at(-1).toSegment() != 0 &&
      isLargeResponse(name);
    if (hold) {
      ++heldSegments;
      heldMembers.insert_or_assign(name, data);
      if ((terminalDuringFetch == "tamper" || terminalDuringFetch == "timeout") &&
          name.at(-1).toSegment() == 1)
        heldSecondSegment = data;
    }
    return hold;
  };
  auto scope = environment.beginRequest("request-scoped-response-runtime", faults);
  environment.user().setHandlerThreads(0);
  ndn::signal::ScopedConnection segmentInterestObserver =
    environment.userFace().onSendInterest.connect(
    [&] (const ndn::Interest& interest) {
      if (probingMember && !interest.getName().empty() && interest.getName()[-1].isSegment())
        return;
      if (isLargeResponse(interest.getName())) {
        ++segmentInterests;
        const auto& name = interest.getName();
        BOOST_CHECK(!interest.getCanBePrefix());
        if (name.at(-1).isVersion()) {
          ++indexInterests;
          indexes.insert(name);
        }
        else if (name.at(-1).toUri() == "MANIFEST") {
          manifestRoots.insert(name);
        }
        else {
          BOOST_REQUIRE(name.at(-1).isImplicitSha256Digest());
          if (name.at(-3).toUri() == "DATA") {
            if (lostSource && name == *lostSource) ++retries;
            manifestSources.insert(name);
          }
          else
            manifestPages.insert(name);
        }
      }
    });

  const auto serviceName = environment.profile().serviceName;
  const auto requesterName = environment.user().getName();
  std::vector<ndn::Name> providers;
  for (size_t index = 0; index < environment.providerCount(); ++index) {
    providers.push_back(environment.provider(index).getName());
  }

  // Bind the status to the fixture Attribute Authority's real public
  // parameters so the runtime NAC re-arm after the first status install can
  // re-establish the Producer CK wrap for the production ACK path.
  auto status = currentStatusFor(serviceName, 1);
  status.setAbePublicParametersName(
      environment.attributeAuthorityPublicParametersName());
  status.setAbePublicParametersDigest(
      environment.attributeAuthorityPublicParametersDigest());
  BOOST_REQUIRE(environment.user().installControllerStatus(status));
  for (size_t index = 0; index < environment.providerCount(); ++index) {
    BOOST_REQUIRE(environment.provider(index).installControllerStatus(status));
    environment.provider(index).setUseTokens(true);
  }
  environment.user().setUseTokens(true);
  // The first status install clears the NAC caches and starts an async
  // public-parameter re-arm.  The normal request pump deliberately skips the
  // Attribute Authority face, so drive the re-arm to completion here before
  // any request is published; otherwise the production ACK CK wrap finds an
  // empty parameter cache and drops the ACK.
  environment.pumpUntilWithAttributeAuthority([] { return false; });

  for (size_t index = 0; index < environment.providerCount(); ++index) {
    auto& provider = environment.provider(index);
    auto* const io = &environment.providerFace(index).getIoContext();
    if (stagingPolicy != StagingPolicy::NONE)
      provider.setHandlerThreads(0);
    provider.addService(
        serviceName,
        ServiceProvider::RequestHandler(
            [&, index, io] (const ndn::Name&, const ndn::Name&, const ndn::Name&,
                 const ndn::Name& invocationId, const RequestMessage& request) {
              ++requestExecutions;
              BOOST_CHECK_EQUAL(request.requiresResponseManifest(), signedManifest);
              const auto actualPayload = request.getPayload();
              BOOST_CHECK_EQUAL_COLLECTIONS(
                  actualPayload.begin(), actualPayload.end(),
                  inputText.begin(), inputText.end());
              ResponseMessage response;
              response.setStatus(true);
              ndn::Buffer payload(
                  reinterpret_cast<const uint8_t*>(responseText.data()),
                  responseText.size());
              response.setPayload(payload, payload.size());
              if (stagingPolicy != StagingPolicy::NONE) {
                boost::asio::post(*io, [&, index, io, invocationId] {
                  boost::asio::post(*io, [&, index, invocationId] {
                    auto& activeProvider = environment.provider(index);
                    const auto lifecycle = activeProvider.getProviderRequestStatus(invocationId);
                    BOOST_REQUIRE(lifecycle);
                    const bool preparing = lifecycle->state ==
                      ServiceProvider::ProviderRequestLifecycleState::EXECUTION_DONE;
                    BOOST_CHECK(preparing);
                    BOOST_CHECK_EQUAL(lifecycle->responsePublishedTimestampUs, 0U);
                    auto refreshed = status;
                    refreshed.setValidity(status.getValidFromMs(),
                                          status.getValidUntilMs() + 1);
                    if (stagingPolicy == StagingPolicy::REVOKE) {
                      auto version = refreshed.getControllerVersion();
                      ++version.controllerEpoch;
                      refreshed.setControllerVersion(version);
                      RevocationTarget target;
                      target.kind = RevocationKind::IDENTITY;
                      target.targetIdentity = activeProvider.getName();
                      refreshed.addRevocation(target);
                    }
                    policyInstalledWhileStaging =
                      preparing && activeProvider.installControllerStatus(refreshed, true, true);
                  });
                });
              }
              return response;
            }));
  }

  // Both roles use their production SVS subscriptions; the response must
  // reach the application only through the real OnResponse decrypt path.
  environment.enableProductionIngressForTest();

  RequestCapabilities capabilities;
  capabilities.setField("RequestScopedConfidentialityV1", "required");
  if (signedManifest)
    capabilities.setField(RequestCapabilities::RESPONSE_MANIFEST_V1_FIELD, "required");
  RequestMessage request;
  request.setRequestCapabilities(capabilities);
  ndn::Buffer input(reinterpret_cast<const uint8_t*>(inputText.data()), inputText.size());
  request.setPayload(input, input.size());
  const auto requestId = environment.user().RequestService(
      providers, serviceName, request,
      (revokeAfterExecution || stagingPolicy == StagingPolicy::REVOKE ||
       terminalDuringFetch == "timeout") ? 800 : (signedManifest ? 20000 : 5000),
      [&] (const ndn::Name&) {
        if (terminalDuringFetch == "timeout") BOOST_CHECK(observed.owner.expired());
        ++timeoutCallbacks;
        requestTimedOut = true;
      },
      [&] (const ResponseMessage& response) {
        responseError = response.getErrorInfo();
        const auto payload = response.getPayload();
        responseReceived = response.getStatus() &&
                           std::string(reinterpret_cast<const char*>(payload.data()),
                                       payload.size()) == responseText;
        ++responseCallbacks;
      },
      tlv::FirstResponding);
  BOOST_REQUIRE(!requestId.empty());
  environment.markRequestPublished(scope);

  if (invalidIndex) {
    environment.pumpUntil([&] { return heldIndex.has_value() || requestTimedOut.load(); });
    BOOST_REQUIRE(heldIndex);
    const auto& name = heldIndex->getName();
    const auto producer = std::find_if(providers.begin(), providers.end(), [&](const auto& id) {
      return id.isPrefixOf(name) && name.at(id.size()).toUri() == "NDNSF";
    });
    BOOST_REQUIRE(producer != providers.end());
    const bool wrongCount = terminalDuringFetch == "wrong-count";
    test::LargeResponseFetchOracle::corruptIndex(environment.user(), requestId, *producer,
                                                 *heldIndex, wrongCount);
    environment.keyChain().sign(*heldIndex, ndn::security::signingByIdentity(*producer));
    environment.userFace().receive(*heldIndex);
    environment.pumpUntil([&] { return responseCallbacks.load() || requestTimedOut.load(); });
    BOOST_CHECK(!requestTimedOut);
    BOOST_CHECK(!responseReceived);
    BOOST_CHECK_EQUAL(responseCallbacks.load(), 1U);
    BOOST_CHECK_EQUAL(responseError, wrongCount ?
      "large response reference fetch failed: segment-manifest-binding" :
      "result fetch failed: invalid result index");
    BOOST_CHECK_EQUAL(indexes.size(), 1U);
    BOOST_CHECK_EQUAL(manifestRoots.size(), wrongCount ? 1U : 0U);
    BOOST_CHECK(manifestPages.empty());
    BOOST_CHECK(manifestSources.empty());
    BOOST_CHECK_EQUAL(environment.user().getPendingCallCount(), 0U);
    environment.updateRequestResidue(scope, {});
    environment.resetRequest(scope);
    return;
  }

  if (terminalDuringFetch == "bad-root") {
    environment.pumpUntil([&] { return heldRoot.has_value() || requestTimedOut.load(); });
    BOOST_REQUIRE(heldRoot);
    const auto content = heldRoot->getContent().value_bytes();
    ndn::Buffer changed(content.begin(), content.end());
    BOOST_REQUIRE(!changed.empty());
    changed.back() ^= 1;
    heldRoot->setContent(std::move(changed));
    environment.userFace().receive(*heldRoot);
    environment.pumpUntil([&] { return responseCallbacks.load() != 0 || requestTimedOut.load(); });
    BOOST_CHECK(!requestTimedOut);
    BOOST_CHECK(!responseReceived);
    BOOST_CHECK_EQUAL(responseCallbacks.load(), 1);
    BOOST_CHECK_EQUAL(responseError,
                      "large response reference fetch failed: signed response manifest root was rejected");
    BOOST_CHECK_EQUAL(manifestRoots.size(), 1);
    BOOST_CHECK(manifestPages.empty());
    BOOST_CHECK(manifestSources.empty());
    BOOST_CHECK_EQUAL(environment.user().getPendingCallCount(), 0);
    environment.updateRequestResidue(scope, {});
    environment.resetRequest(scope);
    return;
  }

  std::optional<ndn::Data> tampered;
  if (terminalDuringFetch == "tamper") {
    // Authenticate the altered member in a genuinely signed root. This isolates AEAD
    // failure from an earlier rejection by the Interest's implicit digest.
    environment.pumpUntil([&] { return heldRoot.has_value() || requestTimedOut.load(); });
    BOOST_REQUIRE(heldRoot);
    const auto member = heldRoot->getName().getPrefix(-1).append("DATA").appendSegment(1);
    probingMember = true;
    environment.userFace().expressInterest(ndn::Interest(member), nullptr, nullptr, nullptr);
    environment.pumpUntil([&] { return heldSecondSegment.has_value() || requestTimedOut.load(); });
    BOOST_REQUIRE(heldSecondSegment);
    probingMember = false;
    auto changed = *heldSecondSegment;
    const auto [parsed, content] = ndn::Block::fromBuffer(changed.getContent().value_bytes());
    AeadEnvelope envelope;
    BOOST_REQUIRE(parsed && envelope.wireDecode(content));
    BOOST_REQUIRE(!envelope.tag.empty());
    envelope.tag.front() ^= 1;
    changed.setContent(envelope.wireEncode());
    const auto& name = changed.getName();
    const auto producer = std::find_if(providers.begin(), providers.end(), [&](const auto& id) {
      return id.isPrefixOf(name) && name.at(id.size()).toUri() == "NDNSF";
    });
    BOOST_REQUIRE(producer != providers.end());
    environment.keyChain().sign(changed, ndn::security::signingWithSha256());
    tampered = changed;
    const auto original = heldSecondSegment->getFullName();
    const auto replacement = changed.getFullName();
    const auto oldDigest = original[-1].value_bytes();
    const auto newDigest = replacement[-1].value_bytes();
    auto bytes = heldRoot->getContent().value_bytes();
    ndn::Buffer root(bytes.begin(), bytes.end());
    const auto at = std::search(root.begin(), root.end(), oldDigest.begin(), oldDigest.end());
    BOOST_REQUIRE(at != root.end());
    BOOST_REQUIRE_EQUAL(oldDigest.size(), newDigest.size());
    std::copy(newDigest.begin(), newDigest.end(), at);
    heldRoot->setContent(root);
    environment.keyChain().sign(*heldRoot, ndn::security::signingByIdentity(*producer));
    environment.userFace().receive(*heldRoot);
  }

  if (!terminalDuringFetch.empty()) {
    environment.pumpUntil([&] {
      observed = test::LargeResponseFetchOracle::observe(environment.user());
      // This 9000-byte fixture has three members. Wait for all three
      // outgoing Interests to cross the Face so an already queued send
      // cannot be mistaken for a retry after cancellation.
      return manifestSources.size() == 3 && heldSegments.load() != 0 &&
             ((terminalDuringFetch != "tamper" && terminalDuringFetch != "timeout") ||
              heldSecondSegment.has_value()) &&
             !observed.fetcher.expired() &&
             observed.authenticatedSegments == 1;
    });
    BOOST_REQUIRE_GT(heldSegments.load(), 0);
    BOOST_REQUIRE_EQUAL(manifestSources.size(), 3U);
    BOOST_REQUIRE(!observed.owner.expired());
    BOOST_REQUIRE(!observed.fetcher.expired());
    BOOST_CHECK_EQUAL(observed.authenticatedSegments, 1);
    BOOST_CHECK_GT(observed.plaintextBytes, 0);
    BOOST_CHECK_LT(observed.plaintextBytes, responseText.size());
    BOOST_CHECK_EQUAL(observed.committedNonceKeys, 1);
    if (terminalDuringFetch == "timeout") {
      environment.pumpUntil([&] { return requestTimedOut.load(); });
      BOOST_CHECK_EQUAL(timeoutCallbacks.load(), 1);
      BOOST_CHECK_EQUAL(environment.user().getPendingCallCount(), 0);
    }
    else if (terminalDuringFetch == "cancel") {
      test::LargeResponseFetchOracle::cancelThroughSharedTerminalCleanup(
        environment.user(), requestId);
      BOOST_CHECK_EQUAL(environment.user().getPendingCallCount(), 0);
    }
    else if (terminalDuringFetch == "tamper") {
      environment.userFace().receive(*tampered);
      environment.pumpUntil([&] { return responseCallbacks.load() != 0 || requestTimedOut.load(); });
      BOOST_CHECK(!responseReceived);
      BOOST_CHECK_EQUAL(responseError,
        "large response reference fetch failed: "
        "request-scoped large response decryption failed: authentication_failed");
    }
    else {
      BOOST_REQUIRE_EQUAL(terminalDuringFetch, "destroy");
      environment.destroyUserForTest();
    }
    releaseSegment = true;
    const auto stoppedInterestCount = segmentInterests.load();
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
    environment.pumpUntil([&] { return std::chrono::steady_clock::now() >= until; });
    BOOST_CHECK(observed.owner.expired());
    BOOST_CHECK(observed.fetcher.expired());
    BOOST_CHECK_EQUAL(segmentInterests.load(), stoppedInterestCount);
    BOOST_CHECK_EQUAL(responseCallbacks.load(), terminalDuringFetch == "tamper" ? 1 : 0);
    BOOST_CHECK_EQUAL(timeoutCallbacks.load(), terminalDuringFetch == "timeout" ? 1 : 0);
    if (terminalDuringFetch == "timeout") {
      const auto stalePacket = *heldSecondSegment;
      releaseSegment = false;
      heldSecondSegment.reset();
      heldMembers.clear();
      bool nextTimedOut = false;
      std::size_t nextCallbacks = 0;
      std::string nextPayload;
      ndn::Name nextResponseName;
      const auto nextId = environment.user().RequestService(
        providers, serviceName, request, 5000,
        [&](const ndn::Name&) { nextTimedOut = true; },
        [&](const ResponseMessage& response) {
          ++nextCallbacks;
          BOOST_CHECK(response.getStatus());
          nextResponseName = ndn::Name(response.getDataName());
          const auto payload = response.getPayload();
          nextPayload.assign(payload.begin(), payload.end());
        }, tlv::FirstResponding);
      BOOST_REQUIRE(!nextId.empty());
      BOOST_REQUIRE(nextId != requestId);
      environment.pumpUntil([&] {
        observed = test::LargeResponseFetchOracle::observe(environment.user());
        return (heldSecondSegment && observed.authenticatedSegments == 1) || nextTimedOut;
      });
      BOOST_REQUIRE(!nextTimedOut);
      BOOST_REQUIRE(heldSecondSegment);
      BOOST_REQUIRE(heldSecondSegment->getName() != stalePacket.getName());
      BOOST_CHECK_EQUAL(observed.authenticatedSegments, 1);
      const auto firstChunkBytes = observed.plaintextBytes;
      environment.userFace().receive(stalePacket);
      const auto afterReplay = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
      environment.pumpUntil([&] { return std::chrono::steady_clock::now() >= afterReplay; });
      auto after = test::LargeResponseFetchOracle::observe(environment.user());
      BOOST_CHECK(after.owner.lock() == observed.owner.lock());
      BOOST_CHECK_EQUAL(after.authenticatedSegments, 1);
      BOOST_CHECK_EQUAL(after.plaintextBytes, firstChunkBytes);
      BOOST_CHECK_EQUAL(after.committedNonceKeys, 1);
      BOOST_CHECK_EQUAL(nextCallbacks, 0);
      BOOST_CHECK_EQUAL(responseCallbacks.load(), 0);
      releaseSegment = true;
      for (const auto& [name, data] : heldMembers)
        environment.userFace().receive(data);
      environment.pumpUntil([&] { return nextCallbacks != 0 || nextTimedOut; });
      BOOST_CHECK(!nextTimedOut);
      BOOST_CHECK_EQUAL(nextCallbacks, 1);
      BOOST_CHECK_EQUAL(nextPayload, responseText);
      BOOST_CHECK_EQUAL(responseCallbacks.load(), 0);
      const auto responseName = parseResponseNameV2(stripTrailingResponseSegments(nextResponseName));
      BOOST_REQUIRE(responseName);
      BOOST_CHECK_EQUAL(responseName->requestId, nextId);
    }
    environment.updateRequestResidue(scope, {});
    environment.resetRequest(scope);
    return;
  }

  if (revokeAfterExecution) {
    // The Provider executed with the current-version material.  Only after
    // execution does the User accept a revoking status; the arriving response
    // (reference or inline) must then be refused before delivery or segment
    // decryption, and the invocation ends with exactly one terminal outcome.
    environment.pumpUntil([&] { return requestExecutions.load() >= 1; });
    auto revokedStatus = status;
    auto revokedVersion = status.getControllerVersion();
    ++revokedVersion.controllerEpoch;
    revokedStatus.setControllerVersion(revokedVersion);
    RevocationTarget revokedUser;
    revokedUser.kind = RevocationKind::IDENTITY;
    revokedUser.targetIdentity = ndn::Name(requesterName);
    revokedStatus.addRevocation(revokedUser);
    BOOST_REQUIRE(environment.user().installControllerStatus(revokedStatus));
  }

  const auto terminal = [&] {
    return requestTimedOut.load() || responseCallbacks.load() != 0;
  };
  // One fixture pump is a scheduling quantum. A 4097-member transfer can
  // span multiple quanta. Keep the original request deadline authoritative.
  const auto watchdog = std::chrono::steady_clock::now() + std::chrono::seconds(20);
  do {
    environment.pumpUntil(terminal);
  } while (!terminal() && std::chrono::steady_clock::now() < watchdog);
  BOOST_REQUIRE(terminal());

  if (dropIndexAttempts) {
    BOOST_CHECK_GT(droppedIndexes, 0U);
    BOOST_CHECK_EQUAL(indexes.size(), 1U);
    BOOST_CHECK_EQUAL(requestExecutions.load(), 1U);
    BOOST_CHECK_EQUAL(responseCallbacks.load(), 1U);
    BOOST_CHECK_EQUAL(timeoutCallbacks.load(), 0U);
    if (dropIndexAttempts == 3) {
      BOOST_CHECK_EQUAL(indexInterests, 3U);
      BOOST_CHECK(!responseReceived);
      BOOST_CHECK_EQUAL(responseError, "result fetch failed: result unavailable");
      BOOST_CHECK(manifestRoots.empty());
      environment.updateRequestResidue(scope, {});
      environment.resetRequest(scope);
      return;
    }
    BOOST_CHECK_EQUAL(indexInterests, dropIndexAttempts + 1);
  }
  if (revokeAfterExecution) {
    BOOST_CHECK(requestTimedOut);
    BOOST_CHECK(!responseReceived);
    BOOST_CHECK_EQUAL(requestExecutions.load(), 1U);
  }
  else if (stagingPolicy == StagingPolicy::REVOKE) {
    BOOST_CHECK(requestTimedOut);
    BOOST_CHECK_EQUAL(responseCallbacks.load(), 0U);
    BOOST_CHECK_EQUAL(segmentInterests.load(), 0U);
    BOOST_CHECK_EQUAL(timeoutCallbacks.load(), 1U);
    for (size_t index = 0; index < environment.providerCount(); ++index) {
      BOOST_CHECK_EQUAL(environment.provider(index).getSelectedOutstandingRequestCountForTesting(),
                        0U);
    }
  }
  else if (!expectedResponseError.empty()) {
    BOOST_CHECK(!requestTimedOut);
    BOOST_CHECK(!responseReceived);
    BOOST_CHECK_EQUAL(responseCallbacks.load(), 1U);
    BOOST_CHECK_EQUAL(responseError, expectedResponseError);
    BOOST_CHECK_EQUAL(segmentInterests.load(), 0U);
  }
  else {
    BOOST_CHECK(!requestTimedOut);
    BOOST_CHECK(responseReceived);
    BOOST_CHECK_EQUAL(indexes.size(), useLargeResponse ? 1 : 0);
    if (signedManifest) {
      const auto count = largeResponseBytes == 8194 ? 4097 : 1 + (largeResponseBytes - 1) / 4096;
      BOOST_CHECK_EQUAL(manifestRoots.size(), count == 4097 ? 2 : 1);
      BOOST_CHECK_EQUAL(manifestSources.size(), count);
      const auto firstGroup = std::min<size_t>(count, 4096);
      BOOST_CHECK_EQUAL(manifestPages.size(), firstGroup <= 128 ? 0 : (firstGroup + 127) / 128);
      if (expectedWindowOnLoss) {
        BOOST_REQUIRE(lostSource);
        BOOST_CHECK_EQUAL(windowBeforeRecovery, expectedWindowOnLoss);
        BOOST_CHECK_EQUAL(retries, 1U);
        BOOST_CHECK_EQUAL(segmentInterests.load(), indexes.size() + manifestRoots.size() +
                          manifestPages.size() + manifestSources.size() + 1);
        BOOST_CHECK_EQUAL(requestExecutions.load(), 1U);
        BOOST_CHECK_EQUAL(responseCallbacks.load(), 1U);
        BOOST_CHECK_EQUAL(timeoutCallbacks.load(), 0U);
      }
    }
  }
  if (checkExactReservationAfterResponse) {
    BOOST_REQUIRE(signedManifest);
    BOOST_REQUIRE(responseReceived);
    BOOST_REQUIRE_EQUAL(manifestRoots.size(), 1U);
    const auto selected = std::find_if(providers.begin(), providers.end(), [&](const auto& name) {
      // Provider 0 is also the namespace ancestor of Provider 1.
      return ndn::Name(name).append(largeResponseCategory).isPrefixOf(*manifestRoots.begin());
    });
    BOOST_REQUIRE(selected != providers.end());
    auto& provider = environment.provider(std::distance(providers.begin(), selected));
    for (const auto diskLimit : {65'537ULL << 20, 96ULL << 30}) {
      ServiceProvider::CollaborationAssignment assignment;
      assignment.role = "manifest-authority";
      assignment.service = serviceName;
      assignment.workDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
      assignment.workCurrent = [] { return true; };
      ServiceProvider::CollaborationContext next(provider, requesterName,
        ndn::Name(requestId).append("next").appendNumber(diskLimit), RequestMessage(), assignment);
      const SegmentManifestScope scope{provider.getName(),
        ndn::Name(provider.getName()).append("NDNSF").append("TENSOR-QUOTA").appendVersion(diskLimit)};

      // The resolved response remains legitimately retained. Only a few bytes are
      // written: these are logical reservations, not multi-gigabyte test files.
      BOOST_CHECK_EXCEPTION(test::ExactPublicationOracle::publishManifest(
        next, scope, 2, {}, 128ULL << 30), std::length_error, [](const auto& error) {
          return std::string_view(error.what()) == "exact packet retention Provider capacity";
        });
      BOOST_CHECK_EQUAL(provider.evictImsPrefixForTest(scope.objectPrefix), 0U);
      BOOST_REQUIRE(test::ExactPublicationOracle::publishManifest(
        next, scope, 2, {}, diskLimit));
      BOOST_REQUIRE(next.tryReleaseExactPacketRetention());
    }
  }
  if (stagingPolicy != StagingPolicy::NONE)
    BOOST_CHECK(policyInstalledWhileStaging);
  // The old service-wide response-key carrier and its
  // NDNSF_REQUEST_SCOPED_COMPATIBILITY switch were removed (Spec179 T012);
  // the default path cannot activate them, structurally.  These runs
  // decrypt the Selection-envelope K_response AEAD end to end, and the
  // post-migration default is pinned by the unit regression
  // RequestScopedDefaultActivationWithConfiguredController.
  environment.updateRequestResidue(scope, {});
  environment.resetRequest(scope);
}

} // namespace

BOOST_AUTO_TEST_CASE(NormalResponseCompletesThroughProductionOnResponse)
{
  runFullRuntimeResponseCase(false);
}

BOOST_AUTO_TEST_CASE(LargeResponseCompletesThroughProductionOnResponse)
{
  runFullRuntimeResponseCase(true);
}

BOOST_AUTO_TEST_CASE(SignedManifestResponseBoundsWindowAndRetriesOnlyTheLostSource)
{
  const auto configure = [] (const char* key, const char* value) {
    const char* previous = std::getenv(key);
    const auto saved = previous ? std::optional<std::string>(previous) : std::nullopt;
    BOOST_REQUIRE_EQUAL(value ? ::setenv(key, value, 1) : ::unsetenv(key), 0);
    return ndn::make_scope_exit([key, saved] {
      if (saved) ::setenv(key, saved->c_str(), 1);
      else ::unsetenv(key);
    });
  };
  const auto chunk = configure("NDNSF_REQUEST_SCOPED_RESPONSE_CHUNK_BYTES", "4096");
  const auto lifetime = configure("NDNSF_RESPONSE_LARGE_INTEREST_LIFETIME_MS", "1000");
  for (size_t window : {16U, 64U}) {
    const auto setting = configure("NDNSF_RESPONSE_LARGE_FETCH_INIT_CWND",
                                   window == 16 ? nullptr : "64");
    runFullRuntimeResponseCase(true, false, {}, 85 * 4096, {}, StagingPolicy::NONE,
                               true, false, window);
  }
  const auto setting = configure("NDNSF_RESPONSE_LARGE_FETCH_INIT_CWND", nullptr);
  runFullRuntimeResponseCase(true, false, {}, 129 * 4096, {}, StagingPolicy::NONE,
                             true, false, 64);
}

BOOST_AUTO_TEST_CASE(SignedManifestResponseAuthenticatesMultipleGroupsThroughProductionOnResponse)
{
  constexpr auto variable = "NDNSF_REQUEST_SCOPED_RESPONSE_CHUNK_BYTES";
  const char* current = std::getenv(variable);
  const auto previous = current ? std::optional<std::string>(current) : std::nullopt;
  BOOST_REQUIRE_EQUAL(::setenv(variable, "2", 1), 0);
  const auto restore = ndn::make_scope_exit([&] {
    if (previous)
      ::setenv(variable, previous->c_str(), 1);
    else
      ::unsetenv(variable);
  });
  runFullRuntimeResponseCase(true, false, {}, 8194, {}, StagingPolicy::NONE, true);
}

BOOST_AUTO_TEST_CASE(SignedManifestResponseProgressLoggingCoversManyGroups)
{
  // The progress line dereferences the response geometry once per 1,024 segments.
  // Evaluating it must be safe after the fetch setup returns (the callback only
  // keeps copies of the name and segment count) and the multi-group case must
  // still complete with INFO logging enabled.
  constexpr auto chunkVariable = "NDNSF_REQUEST_SCOPED_RESPONSE_CHUNK_BYTES";
  const char* previousChunk = std::getenv(chunkVariable);
  const auto savedChunk = previousChunk ? std::optional<std::string>(previousChunk) : std::nullopt;
  BOOST_REQUIRE_EQUAL(::setenv(chunkVariable, "2", 1), 0);
  ndn::util::Logging::setLevel("ndn_service_framework.ServiceUser=INFO");
  const auto restoreLogging = ndn::make_scope_exit([&] {
    ndn::util::Logging::setLevel("ndn_service_framework.ServiceUser=WARN");
  });
  const auto restore = ndn::make_scope_exit([&] {
    if (savedChunk)
      ::setenv(chunkVariable, savedChunk->c_str(), 1);
    else
      ::unsetenv(chunkVariable);
  });
  runFullRuntimeResponseCase(true, false, {}, 8194, {}, StagingPolicy::NONE, true);
}

BOOST_AUTO_TEST_CASE(SignedManifestResponseFetchBudgetAccountsForSequentialGroups)
{
  const auto groupSize = SegmentManifestVerifier::MAX_SOURCE_PACKETS;
  BOOST_CHECK_EQUAL(getRequestResponseManifestFetchTimeout(groupSize).count(), 30);
  BOOST_CHECK_EQUAL(getRequestResponseManifestFetchTimeout(4 * groupSize + 1).count(), 40);
  // The 720p RGB response used 66,001 source segments.
  BOOST_CHECK_EQUAL(getRequestResponseManifestFetchTimeout(66001).count(), 136);
  const auto maxSegments = static_cast<uint32_t>(MAX_REQUEST_RESPONSE_SEGMENTS);
  BOOST_CHECK_EQUAL(getRequestResponseManifestFetchTimeout(UINT32_MAX).count(),
                    getRequestResponseManifestFetchTimeout(maxSegments).count());
}

BOOST_AUTO_TEST_CASE(SignedResultIndexRecoversWithoutExecutingAgain)
{
  runFullRuntimeResponseCase(true, false, {}, 9000, {}, StagingPolicy::NONE, true, false, 0, 1);
}

BOOST_AUTO_TEST_CASE(SignedResultIndexLossStopsAtOriginalDeadline)
{
  runFullRuntimeResponseCase(true, false, {}, 9000, {}, StagingPolicy::NONE, true, false, 0, 3);
}

BOOST_AUTO_TEST_CASE(SignedManifestResponseLeavesCapacityForNextCollaboration)
{
  runFullRuntimeResponseCase(true, false, {}, 9000, {}, StagingPolicy::NONE, true, true);
}

BOOST_AUTO_TEST_CASE(SignedManifestResponseCancelsWithPendingOriginals)
{
  runFullRuntimeResponseCase(true, false, "cancel", 9000, {}, StagingPolicy::NONE, true);
}

BOOST_AUTO_TEST_CASE(SignedIndexRejectsMismatchedResultNameBeforeGroupFetch)
{
  runFullRuntimeResponseCase(true, false, "wrong-name");
}

BOOST_AUTO_TEST_CASE(SignedIndexRejectsWrongSegmentCountBeforeReadingMembers)
{
  runFullRuntimeResponseCase(true, false, "wrong-count");
}

BOOST_AUTO_TEST_CASE(SignedManifestResponseRejectsChangedRootBeforeReadingMembers)
{
  runFullRuntimeResponseCase(true, false, "bad-root", 9000, {}, StagingPolicy::NONE, true);
}

BOOST_AUTO_TEST_CASE(RevokedUserCannotReceiveLargeResponseAfterProviderExecution)
{
  runFullRuntimeResponseCase(true, true);
}

BOOST_AUTO_TEST_CASE(LargeResponseAtActualFrameSizeCompletesWithZeroHandlerWorkers)
{
  runFullRuntimeResponseCase(true, false, {}, 1259436, {}, StagingPolicy::REFRESH);
}

BOOST_AUTO_TEST_CASE(LargeResponseCannotCommitAfterProviderRevocationDuringStaging)
{
  runFullRuntimeResponseCase(true, false, {}, 1259436, {}, StagingPolicy::REVOKE);
}

BOOST_AUTO_TEST_CASE(LargeResponsePreparationFailureCompletesThroughProductionOnResponse)
{
  constexpr auto chunkVariable = "NDNSF_REQUEST_SCOPED_RESPONSE_CHUNK_BYTES";
  const auto* value = std::getenv(chunkVariable);
  const auto previous = value ? std::optional<std::string>(value) : std::nullopt;
  BOOST_REQUIRE_EQUAL(::setenv(chunkVariable, "1", 1), 0);
  const auto restore = ndn::make_scope_exit([&] {
    if (previous) {
      ::setenv(chunkVariable, previous->c_str(), 1);
    }
    else {
      ::unsetenv(chunkVariable);
    }
  });
  runFullRuntimeResponseCase(true, false, {}, MAX_REQUEST_RESPONSE_SEGMENTS + 1,
                            "large response reference preparation failed: "
                            "request-scoped response packet file capacity");
}

BOOST_AUTO_TEST_CASE(LargeResponseTimeoutStopsFetcherBeforeApplicationTerminalCallback)
{
  runFullRuntimeResponseCase(true, false, "timeout");
}

BOOST_AUTO_TEST_CASE(LargeResponseCancellationCleanupStopsFetcherBeforeKeyErasure)
{
  runFullRuntimeResponseCase(true, false, "cancel");
}

BOOST_AUTO_TEST_CASE(LargeResponseUserDestructionStopsFetcherWithExternalFaceStillAlive)
{
  runFullRuntimeResponseCase(true, false, "destroy");
}

BOOST_AUTO_TEST_CASE(AuthenticatedLaterSegmentWithInvalidAeadCannotDeliverPartialResult)
{
  runFullRuntimeResponseCase(true, false, "tamper");
}

BOOST_AUTO_TEST_SUITE_END()

} // namespace ndn_service_framework::integration_test
