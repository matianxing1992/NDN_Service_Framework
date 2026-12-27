#include "isolated-test-trust.hpp"
#include "ndnsf-integration-fixture.hpp"
#include "ndn-service-framework/HybridMessageCrypto.hpp"
#include "ndn-service-framework/utils.hpp"
#include "ndn-service-framework/detail/TargetedRequestRouting.hpp"

#include <boost/asio/post.hpp>
#include <boost/test/unit_test.hpp>
#include <ndn-cxx/security/signing-helpers.hpp>
#include <ndn-cxx/security/verification-helpers.hpp>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <thread>

namespace {
ndn::Buffer makeFilledBuffer(size_t size, uint8_t value)
{
  ndn::Buffer result(size);
  std::fill(result.begin(), result.end(), value);
  return result;
}
}

namespace ndn_service_framework::test {
struct InvocationNamesOracle
{
  static size_t bindings(const MessageValidator& validator)
  { return validator.m_invocationSegmentSigners.size(); }
  static auto timestamp(const MessageValidator& validator, const ndn::Name& base)
  { return validator.m_invocationSegmentSigners.at(base).second; }
  static void expire(MessageValidator& validator, const ndn::Name& base)
  { validator.m_invocationSegmentSigners.at(base).second -= std::chrono::minutes(6); }
  static void fill(MessageValidator& validator, const ndn::Name& signer)
  {
    validator.m_invocationSegmentSigners.clear();
    for (size_t i = 0; i < 4096; ++i)
      validator.m_invocationSegmentSigners.emplace(ndn::Name("/capacity").appendNumber(i),
        std::make_pair(signer, std::chrono::steady_clock::now()));
  }
  static bool admitVerified(MessageValidator& validator, const ndn::Data& packet)
  { return validator.acceptValidatedInvocationSegmentSigner(packet); }
  static void publish(ServiceUser& user, ServiceProvider& provider, const ndn::Name& name,
                      const ndn::Name& id, const ndn::Buffer& input, const std::string& category,
                      std::function<void(bool, const std::string&)> done)
  {
    if (category == "ACK" || category == "RESPONSE") {
      provider.publishHybridEncodedMessageCandidates(name, {input});
      return;
    }
    const auto& service = user.m_pendingCalls.at(id).serviceName;
    if (category == "SELECTION") {
      const auto pending = makeRequestNameV2(user.identity, service, id);
      provider.m_selectionDecryptsInFlight.insert(pending);
      provider.pendingRequests[pending] = std::make_shared<RequestMessage>();
      provider.pendingProviderTokens[pending] = "pending";
      provider.m_pendingCleanupDeadlines[pending] =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    }
    user.publishHybridEncodedMessage(name, input, std::move(done),
      category == "SELECTION" ? user.selectionRetryContext(id, provider.identity) : "",
      user.getControllerVersion(service));
  }

  static void expireSelection(ServiceProvider& provider, const ndn::Name& requester,
                              const ndn::Name& service, const ndn::Name& id)
  {
    const auto pending = makeRequestNameV2(requester, service, id);
    provider.m_pendingCleanupDeadlines.erase(pending);
    provider.schedulePendingRequestCleanup(pending, ndn::time::milliseconds(0), true);
  }

  template<typename Actor>
  static void clearKeys(Actor& actor, const ndn::Name& service)
  {
    actor.m_hybridMessageCrypto.invalidateService(service);
    actor.m_hybridMessageCrypto.resetUnwrapCache();
  }

  template<typename Actor>
  static bool receive(Actor& actor, const ndn::Name& name,
                      const ndn::Block& block, const ndn::Name& sender, const ndn::Name& service,
                      const ndn::Name& id, std::function<void(const ndn::Buffer&)> ok,
                      std::function<void(const std::string&)> error)
  {
    return actor.decryptHybridMessage(name, block, sender, service, id, std::move(ok), std::move(error));
  }

  static bool verifyRequestEnvelope(ServiceUser& user, const ndn::Name& id, const ndn::Name& name,
                                    const ndn::span<const uint8_t>& wire)
  {
    const auto& pending = user.m_pendingCalls.at(id);
    HybridMessageEnvelope envelope;
    if (!envelope.wireDecodeV3(ndn::Block(wire)) || envelope.getMessageType() != "REQUEST") return false;
    auto& producer = user.activeNacProducer();
    const auto protection = makeInvocationProtection(name, pending.serviceName, user.identity,
        producer.getPublicParamsDataName(), producer.getPublicParamsDigest());
    const auto key = user.m_hybridMessageCrypto.getOrCreateSendKey(pending.serviceName, user.identity,
      protection.scope, "REQUEST", user.m_hybridCryptoCounters);
    const auto aad = hybridAssociatedData(name, "REQUEST", id, pending.serviceName, user.identity,
                                         key.keyId, envelope.getEpochId(), true);
    ndn::Buffer plaintext;
    RequestMessage decoded;
    return hybridAesGcmDecrypt(key.key, envelope, aad, plaintext) &&
           decoded.wireDecodeV3(ndn::Block(ndn::span<const uint8_t>(plaintext.data(), plaintext.size()))) &&
           !decoded.hasPayload() && !decoded.getExternalPayload() &&
           decoded.getUserToken() == pending.requestMessage.getUserToken();
  }
  static void seed(ServiceUser& user, const ndn::Name& requestId, const ndn::Name& service,
                   const std::vector<ndn::Name>& providers, const RequestMessage& request,
                   ServiceUser::ResponseHandler response = {})
  {
    ServiceUser::PendingCall pending;
    pending.serviceName = service;
    pending.providers = providers;
    pending.expectedResponseProviders = providers;
    pending.requestMessage = request;
    pending.requestName = makeRequestNameV2(user.identity, service, requestId);
    pending.requestNameWithoutPrefix = makeRequestNameWithoutPrefixV2(service, requestId);
    pending.timeoutMs = 5000;
    pending.responseHandler = std::move(response);
    user.m_pendingCalls.emplace(requestId, std::move(pending));
  }
  static auto input(ServiceProvider& provider, const ndn::Name& user,
                    const ndn::Name& service, const ndn::Name& id)
  {
    std::lock_guard lock(provider.m_pendingRequestMutex);
    const auto& state = provider.m_requestScopedInvocations.at(makeRequestNameV2(user, service, id));
    return ExternalPayload{state.binding.inputDataName, state.keys.inputKey};
  }
  static std::string resultKey(ServiceUser& user, const ndn::Name& id, const ndn::Name& provider)
  {
    const auto& state = user.m_pendingCalls.at(id).requestScopedProviderStates.at(provider.toUri());
    return state.keys.keyId;
  }
  static bool externalize(ServiceUser& user, const ndn::Name& provider, const ndn::Name& service,
                          const ndn::Name& id, CollaborationAssignmentEnvelope& envelope)
  {
    return user.externalizeCollaborationEnvelope(provider, service, id, envelope);
  }
  static void prepare(ServiceProvider& provider, const ndn::Name& requester, const ndn::Name& id,
                      ServiceProvider::CollaborationAssignment assignment,
                      std::function<void(bool, std::string, ServiceProvider::CollaborationAssignment)> done)
  {
    provider.prepareCollaborationAssignmentAsync(requester, id, std::move(assignment), std::move(done));
  }
  static RequestMessage request(ServiceUser& user, const ndn::Name& id)
  {
    return user.m_pendingCalls.at(id).requestMessage;
  }

  static size_t available(ServiceUser& user, const ndn::Name& provider, const ndn::Name& service)
  {
    const auto it = user.m_targetedTokenPools.find(user.makeTargetedTokenPoolKey(provider, service));
    return it == user.m_targetedTokenPools.end() ? 0 : it->second.size();
  }

  static void setOfferDeadline(ServiceProvider& provider, const ndn::Name& key, int offset)
  {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(offset);
    provider.m_pendingCleanupDeadlines.at(key) = deadline;
    provider.schedulePendingRequestCleanup(key, ndn::time::seconds(60), true);
    BOOST_CHECK(provider.m_pendingCleanupDeadlines.at(key) == deadline);
  }

  static void checkWorkDeadline(ServiceProvider& provider, const ndn::Name& user,
                                const ndn::Name& service)
  {
    const ndn::Name id("/bounded/work");
    const auto key = makeRequestNameV2(user, service, id);
    provider.setPendingRequestTimeoutGrace(ndn::time::milliseconds(0));
    provider.schedulePendingRequestCleanup(key);
    const auto provisional = provider.m_pendingCleanupDeadlines.at(key);
    const auto start = std::chrono::steady_clock::now() - std::chrono::seconds(1);
    provider.schedulePendingRequestCleanup(key, ndn::time::seconds(3), true,
                                           ndn::time::seconds(16), start);
    const auto admission = provider.m_pendingCleanupDeadlines.at(key);
    const auto expiry = provider.m_pendingCleanupExpiryUnixMs.at(key);
    const auto limit = provider.m_authoritativePendingCleanupDeadlines.at(key).limit;
    BOOST_CHECK(limit == start + std::chrono::seconds(16));
    BOOST_CHECK(admission == start + std::chrono::seconds(3));
    provider.schedulePendingRequestCleanup(key, ndn::time::seconds(30), true,
                                           ndn::time::seconds(90));
    provider.checkPendingCleanup(key, provisional);
    provider.m_pendingRegistrationStates[key] =
      std::make_shared<ServiceProvider::RegistrationState>(service, 1);
    auto& input = provider.m_requestScopedInvocations[key];
    input.binding.controllerVersion = {100, 1};
    input.keys.expiresAtMs = expiry;
    input.inputObserved = true;
    BOOST_CHECK(!provider.activateCollaborationDeadline(key));
    provider.m_selectedProviderRequests.insert(key);
    input.inputObserved = false;
    BOOST_CHECK(!provider.activateCollaborationDeadline(key));
    input.inputObserved = true;
    const auto past = std::chrono::steady_clock::now() - std::chrono::seconds(1);
    provider.m_pendingCleanupDeadlines.at(key) = past;
    BOOST_CHECK(!provider.activateCollaborationDeadline(key));
    provider.m_pendingCleanupDeadlines.at(key) = admission;
    BOOST_REQUIRE(provider.activateCollaborationDeadline(key));
    BOOST_CHECK(!provider.activateCollaborationDeadline(key));
    BOOST_CHECK(provider.m_pendingCleanupDeadlines.at(key) == admission);
    BOOST_CHECK_EQUAL(provider.m_pendingCleanupExpiryUnixMs.at(key), expiry);
    BOOST_CHECK_GT(input.keys.expiresAtMs, expiry);
    BOOST_CHECK_LE(input.keys.expiresAtMs, expiry + 13002);
    const auto fence = provider.makeCollaborationWorkFence(user, id, service, {}, {});
    BOOST_CHECK(fence.deadline == limit);
    // The Face sees the queued inline result only after the work limit.
    RequestMessage request, admitted;
    request.setUserToken(makeOneTimeToken());
    request.setControllerVersion({100, 1});
    request.setStrategy(tlv::FirstResponding);
    BOOST_REQUIRE(admitted.wireDecodeV3(request.wireEncodeV3()));
    BOOST_REQUIRE(input.collaboration);
    BOOST_CHECK(input.collaboration->workLimit == limit);
    provider.publishCollaborationFinalResponse(user, service, id, admitted,
                                               makeFilledBuffer(5, 'x'), "late", true, {});
    input.collaboration->workLimit = past;
    auto& io = provider.m_face.getIoContext();
    if (io.stopped())
      io.restart();
    BOOST_REQUIRE_GT(io.poll(), 0U);
    BOOST_CHECK(!provider.getProviderRequestStatus(id));
    provider.m_pendingCleanupDeadlines.at(key) = past;
    provider.checkPendingCleanup(key, past);
    BOOST_CHECK_EQUAL(provider.m_requestScopedInvocations.count(key), 1U);
    provider.m_authoritativePendingCleanupDeadlines.at(key).limit = past;
    provider.checkPendingCleanup(key, past);
    BOOST_CHECK_EQUAL(provider.m_requestScopedInvocations.count(key), 0U);
    BOOST_CHECK_EQUAL(provider.m_authoritativePendingCleanupDeadlines.count(key), 0U);
  }

  static bool expireOffer(ServiceProvider& provider, const ndn::Name& key)
  { return provider.expirePendingRequestState(key); }

  static bool dispatch(ServiceProvider& provider, const ndn::Name& requester, const ndn::Name& id,
                       RequestMessage request, ServiceProvider::CollaborationAssignment assignment)
  {
    const auto service = assignment.service;
    return provider.dispatchCollaborationExecutionAsync(requester, provider.identity, service, id,
      std::move(request), std::move(assignment), requester.toUri());
  }

  static ndn::Buffer inputScope(ServiceProvider& provider, const ndn::Name& key)
  {
    std::lock_guard lock(provider.m_collaborationMutex);
    const auto entry = provider.m_collaborationScopeKeysByRequest.find(key);
    return entry == provider.m_collaborationScopeKeysByRequest.end() ?
      ndn::Buffer{} : entry->second.at("input");
  }

  static void retire(ServiceProvider& provider, const ndn::Name& key)
  { provider.retireCollaborationInput(key); }

  static void complete(ServiceProvider& provider, const ndn::Name& requester,
                       const ndn::Name& service, const ndn::Name& id)
  {
    provider.completeCollaborationRoleOnEventLoop(requester, provider.identity, service, id,
                                                  requester.toUri());
  }

  static void loseIssuedTokens(ServiceProvider& provider)
  {
    std::lock_guard lock(provider.m_pendingRequestMutex);
    provider.m_targetedProviderTokens.clear();
  }

  static size_t issued(ServiceProvider& provider)
  {
    std::lock_guard lock(provider.m_pendingRequestMutex);
    return provider.m_targetedProviderTokens.size();
  }

  static void authorize(ServiceUser& user, ServiceProvider& provider)
  {
    const ControllerVersion version{100, 1};
    user.adoptControllerVersion(version);
    provider.adoptControllerVersion(version);
  }
  // Isolate the outbound Selection commit fence from the inbound ACK path.
  static void seedSelection(ServiceUser& user, const ndn::Name& id)
  {
    auto& pending = user.m_pendingCalls.at(id);
    pending.requestScopedConfidentiality = user.prepareRequestScopedRequest(
      pending.requestMessage, pending.serviceName, id, pending.requestScopedPlaintext);
    for (const auto& provider : pending.providers)
      pending.providerTokens.emplace(provider.toUri(), makeOneTimeToken());
  }
  static void launch(ServiceUser& user, const ndn::Name& id)
  {
    auto& pending = user.m_pendingCalls.at(id);
    pending.requestScopedConfidentiality = user.prepareRequestScopedRequest(
      pending.requestMessage, pending.serviceName, id, pending.requestScopedPlaintext);
    pending.strategy = pending.requestMessage.getStrategy();
    user.publishHybridMessage(pending.requestName, pending.requestNameWithoutPrefix, pending.requestMessage);
  }
  static void retry(ServiceUser& user, const ndn::Name& id, const ndn::Name& provider)
  { user.PublishServiceSelectionMessageV2(provider, user.m_pendingCalls.at(id).serviceName, id); }
  static const auto& packets(ServiceUser& user, const ndn::Name& id, const ndn::Name& provider)
  { return user.m_pendingCalls.at(id).selectionOriginalPacketsByProvider.at(provider.toUri()); }
  static const auto& prepared(ServiceUser& user, const ndn::Name& id, const ndn::Name& provider)
  { return user.m_pendingCalls.at(id).preparedSelectionsByProvider.at(provider.toUri()); }
  static bool hasOffer(ServiceUser& user, const ndn::Name& id)
  { return !user.m_pendingCalls.at(id).requestAcks.empty(); }
  static bool closeWindow(ServiceUser& user, const ndn::Name& id)
  { return user.handleAckCollectionTimeout(id, false); }
  static RequestAckMessage offer(ServiceUser& user, const ndn::Name& id)
  { return user.m_pendingCalls.at(id).requestAcks.front().message; }
  static void restoreOffer(ServiceUser& user, const ndn::Name& id, const RequestAckMessage& offer)
  { user.m_pendingCalls.at(id).requestAcks.front().message = offer; }
  static void changeOffer(ServiceUser& user, const ndn::Name& id)
  {
    auto& ack = user.m_pendingCalls.at(id).requestAcks.front().message;
    ack.setAckMetaData(ndn::Buffer{7, 8, 9});
  }
  static void changeAttempt(ServiceUser& user, const ndn::Name& id)
  {
    auto& pending = user.m_pendingCalls.at(id);
    StreamRequestOptions options;
    options.generationId.fill(1);
    options.eventKeyCommitment.fill(2);
    options.streamEpoch = 1;
    options.attemptEpoch = 2;
    options.deadlineEpochMs = 2000000000000ULL;
    options.validate();
    pending.streamOptions = options;
  }
  static auto streamOptions(ServiceUser& user, const ndn::Name& id)
  { return user.m_pendingCalls.at(id).streamOptions; }
  static void restoreStreamOptions(ServiceUser& user, const ndn::Name& id,
                                    const std::optional<StreamRequestOptions>& options)
  { user.m_pendingCalls.at(id).streamOptions = options; }
  static void setLargeAssignment(ServiceUser& user, const ndn::Name& id, const ndn::Name& provider)
  {
    // Each opaque item is within the existing inline assignment bound;
    // their valid aggregate still exercises SVS message segmentation.
    std::vector<ndn::Buffer> items(6, makeFilledBuffer(3000, 'x'));
    user.m_pendingCalls.at(id).selectionAssignmentPayloads[provider.toUri()] =
      encodeOpaqueAssignmentSet(items);
  }
  static void setInvalidLargeAssignment(ServiceUser& user, const ndn::Name& id, const ndn::Name& provider)
  { user.m_pendingCalls.at(id).selectionAssignmentPayloads[provider.toUri()] = makeFilledBuffer(5000, 'x'); }
  static bool evaluatePreparationFailure(ServiceUser& user, const ndn::Name& id,
      const std::vector<ndn::Name>& providers, bool custom,
      ServiceUser::SelectionStatusTimeoutHandler timeout)
  {
    auto& pending = user.m_pendingCalls.at(id);
    pending.strategy = tlv::AllSelected;
    pending.trackSelectionStatus = true;
    pending.selectionStatusOptions.enabled = false;
    pending.statusTimeoutHandler = std::move(timeout);
    for (const auto& provider : providers) {
      ServiceUser::StoredAck ack;
      ack.providerName = provider;
      ack.serviceName = pending.serviceName;
      ack.requestId = id;
      ack.message.setStatus(true);
      ack.message.setMessage(provider.toUri(ndn::name::UriFormat::CANONICAL));
      pending.requestAcks.push_back(std::move(ack));
    }
    if (custom) pending.acksHandler = [](const std::vector<RequestAckMessage>& acks) { return acks; };
    return user.evaluateAckSelection(id);
  }
  static void queueSelectionThenFail(ServiceUser& user, const ndn::Name& id,
      const std::vector<ndn::Name>& providers, std::function<void(bool)> completion,
      ServiceUser::SelectionStatusTimeoutHandler timeout)
  {
    auto& pending = user.m_pendingCalls.at(id);
    pending.trackSelectionStatus = true;
    pending.selectionStatusOptions.enabled = false;
    pending.statusTimeoutHandler = std::move(timeout);
    const ndn::Name service = pending.serviceName;
    user.PublishServiceSelectionMessageV2(providers[0], service, id, std::move(completion));
    user.PublishServiceSelectionMessageV2(providers[1], service, id);
  }
  static void fanout(ServiceUser& user, const ndn::Name& id, const std::vector<ndn::Name>& providers,
                     ServiceUser::SelectionStatusTimeoutHandler timeout)
  {
    auto& pending = user.m_pendingCalls.at(id);
    pending.trackSelectionStatus = true;
    pending.selectionStatusOptions.enabled = false;
    pending.statusTimeoutHandler = std::move(timeout);
    std::vector<ServiceUser::StoredAck> acks;
    for (const auto& provider : providers) {
      ServiceUser::StoredAck ack;
      ack.providerName = provider;
      ack.serviceName = pending.serviceName;
      ack.requestId = id;
      ack.message.setStatus(true);
      acks.push_back(ack);
    }
    user.PublishCompactServiceSelectionMessageV2(acks);
  }

  // Evaluate the membership predicate after authentication. The observation
  // stays in memory and is never passed to the transport or delivery callback.
  static ResponseMessage
  memberReply(ServiceUser& user, const ndn::Name& id, const ndn::Name& provider)
  {
    const auto& call = user.m_pendingCalls.at(id);
    const auto& request = call.requestMessage;
    ResponseMessage result;
    result.setStatus(true);
    result.setAttempt(1);
    result.setControllerVersion(request.getControllerVersion());
    result.setPolicyEpoch(request.getPolicyEpoch());
    result.setUserToken(request.getUserToken());
    result.setAuthenticatedTransportEvidence(
      makeResponseNameV2(provider, user.getName(), call.serviceName, id).toUri(),
      "fixture", "fixture", provider.toUri());
    return result;
  }

  static ResponseMessage
  checkMembers(ServiceUser& user, const ndn::Name& id, const ndn::Name& selected,
               const ndn::Name& other)
  {
    const auto& call = user.m_pendingCalls.at(id);
    BOOST_REQUIRE_EQUAL(call.requestMessage.getRequestMode(), tlv::NormalRequest);
    BOOST_REQUIRE_EQUAL(call.expectedResponseProviders.size(), 1U);
    BOOST_REQUIRE_EQUAL(call.expectedResponseProviders.front(), selected);
    BOOST_REQUIRE_EQUAL(call.selectionPublishedProviders.size(), 1U);
    BOOST_REQUIRE_EQUAL(call.selectionPublishedProviders.front(), selected);
    auto result = memberReply(user, id, selected);
    BOOST_REQUIRE(user.acceptsInvocationResponse(id, selected, result));
    BOOST_CHECK(!user.acceptsInvocationResponse(id, other, memberReply(user, id, other)));

    // Isolate the second membership check on a separate in-memory call.
    // This provider is expected but has no published Selection.
    const ndn::Name unpublished("/before-selection");
    BOOST_REQUIRE(!user.m_pendingCalls.count(unpublished));
    seed(user, unpublished, call.serviceName, {selected}, call.requestMessage);
    const auto& pending = user.m_pendingCalls.at(unpublished);
    BOOST_REQUIRE_EQUAL(pending.expectedResponseProviders.front(), selected);
    BOOST_REQUIRE(pending.selectionPublishedProviders.empty());
    auto early = memberReply(user, unpublished, selected);
    BOOST_CHECK(!user.acceptsInvocationResponse(unpublished, selected, early));
    user.m_pendingCalls.erase(unpublished);
    return result;
  }

  static bool
  acceptsAfterCompletion(ServiceUser& user, const ndn::Name& id, const ndn::Name& provider,
                         const ResponseMessage& result)
  {
    return user.acceptsInvocationResponse(id, provider, result);
  }

  static uint64_t committed(ServiceUser& user, const ndn::Name& id)
  { return user.m_pendingCalls.at(id).selectionPublishedAtUs; }
  static auto publisher(ServiceUser& user) { return user.m_svsps; }
  static void select(ServiceUser& user, const ndn::Name& id, const ndn::Name& provider,
                     std::function<void(bool)> completion)
  { user.PublishServiceSelectionMessageV2(provider, user.m_pendingCalls.at(id).serviceName,
                                        id, std::move(completion)); }
  static void invalidate(ServiceUser& user, const ndn::Name& id, int kind)
  {
    if (kind == 1) user.m_pendingCalls.erase(id);
    else if (kind == 2) user.m_pendingCalls.at(id).timedOut = true;
    else if (kind == 3) changeAttempt(user, id);
    else if (kind == 5) {
      auto version = user.getControllerVersion().value_or(ControllerVersion{});
      ++version.controllerGenerationTimestamp;
      ++version.controllerEpoch;
      user.adoptControllerVersion(version);
    }
    else if (kind == 6) user.m_controllerPrefix = ndn::Name("/configured/controller/without-status");
  }
};
} // namespace ndn_service_framework::test

namespace {
using namespace ndn_service_framework;
using test::InvocationNamesOracle;

struct EnvValue
{
  std::string key;
  std::optional<std::string> old;
  EnvValue(std::string name, const char* value) : key(std::move(name))
  {
    if (const auto* previous = std::getenv(key.c_str())) old = previous;
    ::setenv(key.c_str(), value, 1);
  }
  ~EnvValue() { if (old) ::setenv(key.c_str(), old->c_str(), 1); else ::unsetenv(key.c_str()); }
};

test::BootstrapProfile profile()
{
  test::BootstrapProfile result;
  result.validateSvsPackets = true;
  result.userIdentity = ndn::Name("/org/NDNSF/REQUEST/user");
  result.providerIdentity = ndn::Name("/org/NDNSF/ACK/provider");
  result.userNode = ndn::Name(result.userIdentity).append("user");
  result.providerNode = ndn::Name(result.providerIdentity).append("provider");
  result.serviceName = ndn::Name("/service/NDNSF/SELECTION/REQUEST/model");
  return result;
}

BOOST_AUTO_TEST_SUITE(NamingInvocationNames)

BOOST_AUTO_TEST_CASE(CpRequestInlineWarmAndNamedRetrieval)
{
  const auto config = profile();
  std::map<ndn::Name, ndn::Buffer> observed;
  test::NdnsfIntegrationEnvironment environment(config);
  environment.bootstrap();
  auto& user = environment.user();
  auto& provider = environment.provider();
  const auto& u = config.userIdentity;
  const auto& p = config.providerIdentity;
  const auto& service = config.serviceName;
  provider.addService(service, ServiceProvider::RequestHandler(
    [](const auto&, const auto&, const auto&, const auto&, const auto&) {
      BOOST_FAIL("crypto-only subscription must not execute");
      return ResponseMessage{};
    }));
  // Install the actual content filters. Subscribe only at the encrypted boundary.
  user.attachLocalMockPubSubForTest(std::shared_ptr<ndn::svs::SVSPubSub>(
    &environment.userPubSub(), [] (auto*) {}));
  provider.attachLocalMockPubSubForTest(std::shared_ptr<ndn::svs::SVSPubSub>(
    &environment.providerPubSub(), [] (auto*) {}));
  user.refreshNacProducerForTest();
  provider.refreshNacProducerForTest();
  environment.pumpUntilWithAttributeAuthority([&] {
    return user.isNacProducerReadyForTest() && provider.isRequestDecryptionReady() &&
           provider.isNacProducerReadyForTest() && user.isNacConsumerReadyForTest();
  });
  const auto observe = [&](const ndn::svs::SVSPubSub::SubscriptionData& publication) {
    observed.emplace(publication.name, ndn::Buffer(publication.data.begin(), publication.data.end()));
  };
  environment.providerPubSub().subscribeToProducer(config.userNode, observe, true, false);
  environment.userPubSub().subscribeToProducer(config.providerNode, observe, true, false);
  const auto exercise = [&](const std::string& category, auto& sender, auto& receiver,
                            const ndn::Name& producer) {
    const auto wraps = sender.getHybridCryptoCounters().nac_abe_key_wrap_count.load();
    for (int round = 0; round < 3; ++round) {
      BOOST_TEST_CONTEXT(category << " round " << round) {
        const auto id = ndn::Name("/cp").append(category.c_str()).appendNumber(round);
        const auto logical = category == "REQUEST" ? makeRequestNameV2(u, service, id) :
          category == "SELECTION" ? makeServiceSelectionNameV2(u, p, service, id) :
          category == "ACK" ? makeRequestAckNameV2(p, u, service, id) :
          makeResponseNameV2(p, u, service, id);
        const ndn::Buffer input{9, 8, 7, static_cast<uint8_t>(round)};
        InvocationNamesOracle::seed(user, id, service, {p}, {});
        std::string failure;
        InvocationNamesOracle::publish(user, provider, logical, id, input, category,
          [&](bool ok, const auto& error) { if (!ok) failure = error; });
        auto found = observed.end();
        environment.pumpUntilWithAttributeAuthority([&] {
          found = observed.lower_bound(logical);
          return (found != observed.end() && logical.isPrefixOf(found->first)) || !failure.empty();
        });
        BOOST_REQUIRE_MESSAGE(failure.empty(), failure);
        BOOST_REQUIRE(found != observed.end());
        const auto& [name, wire] = *found;
        if (category == "ACK") BOOST_REQUIRE(parseAckPublicationName(name, p));
        else BOOST_CHECK_EQUAL(name, logical);
        const ndn::Block block(ndn::span<const uint8_t>(wire.data(), wire.size()));
        HybridMessageEnvelope envelope;
        BOOST_REQUIRE(envelope.wireDecodeV3(block));
        BOOST_CHECK_EQUAL(envelope.hasWrappedMessageKey(), round == 0);
        if (round == 2)
          InvocationNamesOracle::clearKeys(receiver, service);
        auto& counts = receiver.getHybridCryptoCounters();
        ndn::Buffer clear;
        const auto receive = [&](const ndn::Block& candidate) {
          BOOST_REQUIRE(InvocationNamesOracle::receive(receiver, name, candidate, producer,
            service, id, [&](const auto& data) { clear = data; },
            [&](const auto& error) { failure = error; }));
          environment.pumpUntilWithAttributeAuthority([&] { return !clear.empty() || !failure.empty(); });
        };
        if (round == 0) {
          auto tag = envelope.getAuthTag();
          tag.front() ^= 1;
          envelope.setAuthTag(tag);
          receive(envelope.WireEncode());
          BOOST_REQUIRE_EQUAL(failure, "hybrid AES-GCM authentication failed");
          BOOST_REQUIRE(clear.empty());
          failure.clear();
        }
        const auto before = counts.nac_abe_key_unwrap_count.load();
        receive(block);
        BOOST_REQUIRE_MESSAGE(failure.empty(), failure);
        BOOST_CHECK(clear == input);
        BOOST_CHECK_EQUAL(counts.nac_abe_key_unwrap_count.load(), before + (round != 1));
        BOOST_CHECK_EQUAL(sender.getHybridCryptoCounters().nac_abe_key_wrap_count.load(), wraps + 1);
        if (category == "SELECTION" && round == 2) {
          InvocationNamesOracle::clearKeys(receiver, service);
          clear.clear();
          BOOST_REQUIRE(InvocationNamesOracle::receive(receiver, name, block, producer, service, id,
            [&](const auto& data) { clear = data; },
            [&](const auto& error) { failure = error; }));
          InvocationNamesOracle::expireSelection(provider, u, service, id);
          environment.pumpUntilWithAttributeAuthority([&] { return !clear.empty() || !failure.empty(); });
          BOOST_CHECK(clear.empty());
          BOOST_CHECK(!failure.empty());
        }
      }
    }
  };
  exercise("REQUEST", user, provider, u);
  exercise("SELECTION", user, provider, u);
  exercise("ACK", provider, user, p);
  exercise("RESPONSE", provider, user, p);
}

BOOST_AUTO_TEST_CASE(SelectionWaitsForEarlierAsyncPublicationAndRechecksOwner)
{
  EnvValue async("NDNSF_SVS_ASYNC_PUBLISH", "1");
  for (int invalidation = 0; invalidation != 7; ++invalidation) {
    auto config = profile();
    bool released = false, completed = false, accepted = false;
    size_t callbacks = 0;
    test::NdnsfIntegrationEnvironment environment(config);
    environment.bootstrap();
    environment.enableProductionIngressForTest();
    auto& user = environment.user();
    InvocationNamesOracle::authorize(user, environment.provider());
    const auto publisher = InvocationNamesOracle::publisher(user);
    BOOST_REQUIRE(publisher);
    const ndn::Name id("/selection/awaiting/async");
    RequestMessage request;
    request.setPolicyEpoch(user.getCurrentPolicyEpoch(config.serviceName));
    InvocationNamesOracle::seed(user, id, config.serviceName, {config.providerIdentity}, request);
    InvocationNamesOracle::seedSelection(user, id);
    const auto earlier = ndn::Name(config.userIdentity).append("NDNSF").append("status");
    const ndn::Buffer bytes{1, 2, 3};
    // Block the actual worker just before commit. A rejected predicate would
    // cancel the predecessor, not exercise waiting for its successful commit.
    auto ready = std::make_shared<std::promise<void>>();
    auto prepared = ready->get_future();
    std::promise<void> release;
    auto committed = std::make_shared<std::promise<bool>>();
    auto result = committed->get_future();
    publisher->publishAsync(earlier, bytes,
      [committed](ndn::svs::SeqNo seq, std::exception_ptr error) {
        committed->set_value(seq != 0 && !error);
      }, ndn::Name(), ndn::time::seconds(10), {},
      [ready, gate = release.get_future().share()] {
        ready->set_value();
        if (gate.wait_for(std::chrono::seconds(10)) != std::future_status::ready) {
          return false;
        }
        gate.get();
        return true;
      });
    BOOST_REQUIRE(prepared.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    prepared.get();
    BOOST_REQUIRE_GT(publisher->getPublicationPreparationStats().outstanding, 0U);
    const auto encryptions = user.getHybridCryptoCounters().symmetric_encrypt_count.load();
    InvocationNamesOracle::select(user, id, config.providerIdentity, [&](bool ok) {
      ++callbacks;
      accepted = ok;
      completed = true;
      BOOST_CHECK(released);
    });
    ndn::Scheduler scheduler(environment.userFace().getIoContext());
    std::function<void()> invalidateAfterFence;
    if (invalidation == 4) {
      // The User Face is manually pumped: invalidate before its first posted
      // publication continuation, after the real Selection preparation call.
      InvocationNamesOracle::changeAttempt(user, id);
      released = true;
      release.set_value();
    }
    else {
      invalidateAfterFence = [&] {
        if (user.getHybridCryptoCounters().symmetric_encrypt_count.load() == encryptions) {
          scheduler.schedule(ndn::time::milliseconds(1), invalidateAfterFence);
          return;
        }
        // Only this Selection uses User hybrid encryption after the baseline.
        // Its Face continuation has run and the blocked predecessor prevents
        // acceptance; no wall-time guess determines owner invalidation.
        BOOST_CHECK(!completed);
        InvocationNamesOracle::invalidate(user, id, invalidation);
        released = true;
        release.set_value();
      };
      scheduler.schedule(ndn::time::milliseconds(1), invalidateAfterFence);
    }
    environment.pumpUntilWithAttributeAuthority([&] {
      return completed && result.wait_for(std::chrono::seconds(0)) == std::future_status::ready &&
             publisher->getPublicationPreparationStats().outstanding == 0;
    });
    BOOST_REQUIRE(result.wait_for(std::chrono::seconds(0)) == std::future_status::ready);
    BOOST_CHECK(result.get());
    BOOST_REQUIRE(completed);
    BOOST_CHECK_EQUAL(callbacks, 1U);
    BOOST_CHECK_EQUAL(accepted, invalidation == 0);
    BOOST_CHECK_EQUAL(publisher->getPublicationPreparationStats().outstanding, 0U);
    if (invalidation == 0) {
      const auto& originals = InvocationNamesOracle::packets(user, id, config.providerIdentity);
      BOOST_CHECK(!originals.empty());
    }
  }
}

BOOST_AUTO_TEST_CASE(ContextKeepsFullActorServiceAndTypedRequestIdentity)
{
  const ndn::Name user("/org/NDNSF/REQUEST/User"), provider("/org/NDNSF/ACK/Provider");
  const ndn::Name service("/REQUEST/NDNSF/SELECTION/model"), id("/arbitrary/a/tail");
  auto typedId = id;
  typedId.appendVersion(73).appendSegment(4);
  const auto request = makeRequestNameV2(user, service, typedId);
  const auto ack = makeRequestAckNameV2(provider, user, service, typedId);
  const auto selection = makeServiceSelectionNameV2(user, provider, service, typedId);
  const auto response = makeResponseNameV2(provider, user, service, typedId);
  const auto encodedUser = ndn::name::Component(user.toUri(ndn::name::UriFormat::CANONICAL));
  const auto encodedProvider = ndn::name::Component(provider.toUri(ndn::name::UriFormat::CANONICAL));
  const ndn::name::Component serviceField(service.toUri(ndn::name::UriFormat::CANONICAL));
  const ndn::name::Component idField(typedId.toUri(ndn::name::UriFormat::CANONICAL));
  const auto paperRequest = ndn::Name(user).append("NDNSF").append("REQUEST")
    .append(serviceField).append(idField);
  const auto paperAck = ndn::Name(provider).append("NDNSF").append("ACK")
    .append(encodedUser).append(serviceField).append(idField);
  const auto paperSelection = ndn::Name(user).append("NDNSF").append("SELECTION")
    .append(encodedProvider).append(serviceField).append(idField);
  const auto paperResponse = ndn::Name(provider).append("NDNSF").append("RESPONSE")
    .append(encodedUser).append(serviceField).append(idField);
  BOOST_CHECK(request.wireEncode() == paperRequest.wireEncode());
  BOOST_CHECK(ack.wireEncode() == paperAck.wireEncode());
  BOOST_CHECK(selection.wireEncode() == paperSelection.wireEncode());
  BOOST_CHECK(response.wireEncode() == paperResponse.wireEncode());
  const auto parsedRequest = parseRequestNameV2(request, user, service);
  const auto parsedAck = parseRequestAckNameV2(ack, provider, service);
  const auto parsedSelection = parseServiceSelectionNameV2(selection, user, service);
  const auto parsedResponse = parseResponseNameV2(response, provider, service);
  BOOST_REQUIRE(parsedRequest && parsedAck && parsedSelection && parsedResponse);
  BOOST_CHECK(parsedRequest->requestId == typedId);
  BOOST_CHECK(parsedAck->requestId == typedId);
  BOOST_CHECK(parsedSelection->requestId == typedId);
  BOOST_CHECK(parsedResponse->requestId == typedId);
  BOOST_CHECK(parsedAck->requesterName == user);
  BOOST_CHECK(parsedSelection->providerName == provider);
  BOOST_CHECK_EQUAL(hybridMessageTypeForName(request, user), "REQUEST");
  BOOST_CHECK_EQUAL(hybridMessageTypeForName(ack, provider), "ACK");
  BOOST_CHECK_EQUAL(hybridMessageTypeForName(selection, user), "SELECTION");
  BOOST_CHECK_EQUAL(hybridMessageTypeForName(response, provider), "RESPONSE");
  BOOST_CHECK(!parseRequestNameV2(request, ndn::Name("/org"), service));
  BOOST_CHECK(!parseRequestNameV2(request, user, ndn::Name("/wrong")));
  BOOST_CHECK(!parseRequestAckNameV2(ack, user, service));
  const auto recipient = ndn::name::Component(user.toUri(ndn::name::UriFormat::CANONICAL));
  BOOST_CHECK(ack[provider.size() + 2] == recipient);
  auto alias = makeRequestAckNameV2(provider, user, service, id);
  alias.set(provider.size() + 2, ndn::name::Component(user.toUri(ndn::name::UriFormat::ALTERNATE)));
  BOOST_CHECK(!parseRequestAckNameV2(alias, provider, service));
  const auto decision = makeServiceSelectionDecisionNameV2(user, provider, service, typedId, 9);
  const auto parsedDecision = parseServiceSelectionDecisionNameV2(decision, user, service);
  BOOST_REQUIRE(parsedDecision);
  BOOST_CHECK(parsedDecision->requestId == typedId);
  BOOST_CHECK_EQUAL(parsedDecision->attempt, 9);
  BOOST_CHECK(!parseServiceSelectionDecisionNameV2(selection, user, service));
  BOOST_CHECK(!parseSvsProducerActor(ndn::Name(user).append("provider").append("3"), "user"));
  BOOST_REQUIRE(parseSvsProducerActor(ndn::Name(user).append("user").append("3"), "user"));
  BOOST_CHECK(*parseSvsProducerActor(ndn::Name(user).append("user").append("3"), "user") == user);
}

BOOST_AUTO_TEST_CASE(InvocationComponentAndAckVersion)
{
  const ndn::Name user("/org/U"), actor("/org/NDNSF/ACK/P"), service("/a/b");
  const auto literal = ndn::Name().append(ndn::name::Component("/8=A/8=B"));
  const auto typed = ndn::Name().append(ndn::name::Component::fromNumber(9, 54));
  BOOST_CHECK_THROW(makeInvocationComponent(ndn::Name()), std::invalid_argument);
  BOOST_CHECK(makeInvocationComponent(ndn::Name("/plain")) == ndn::name::Component("plain"));
  for (const auto& id : {literal, typed, ndn::Name("/NDNSF/DI/REQUEST/7")}) {
    const auto logical = makeRequestAckNameV2(actor, user, service, id);
    const auto physical = makeAckPublicationName(logical);
    BOOST_CHECK_EQUAL(physical[-1].type(), 54U);
    BOOST_CHECK_GT(physical[-1].toNumber(), 0);
    BOOST_CHECK(physical[-2] == ndn::name::Component(id.toUri(ndn::name::UriFormat::CANONICAL)));
    const auto parsed = parseAckPublicationName(physical, actor);
    BOOST_REQUIRE(parsed);
    BOOST_CHECK(parsed->requestId == id && parsed->serviceName == service);
    BOOST_CHECK(!parseAckPublicationName(physical, ndn::Name("/other/P")));
    BOOST_CHECK(!parseAckPublicationName(logical, actor));
    BOOST_CHECK(!parseAckPublicationName(ndn::Name(physical).appendVersion(2), actor));
    BOOST_CHECK(!parseAckPublicationName(ndn::Name(logical).appendVersion(0), actor));
    BOOST_CHECK(!parseAckPublicationName(ndn::Name(physical).appendSegment(0), actor));
  }
  const auto check = [&](ndn::Name name, const ndn::Name& signer, auto parse) {
    BOOST_REQUIRE(parse(name, signer));
    BOOST_CHECK(!parse(ndn::Name(name).append("tail"), signer));
    for (const auto& component : {ndn::name::Component("/8=id"), ndn::name::Component("/"),
                                  ndn::name::Component::fromNumber(3, 54),
                                  ndn::name::Component("NDNSF-TARGETED-V1:bad")}) {
      name.set(name.size() - 1, component);
      BOOST_CHECK(!parse(name, signer));
    }
  };
  const ndn::Name id("/id");
  check(makeRequestNameV2(user, service, id), user, parseRequestNameV3);
  check(makeResponseNameV2(actor, user, service, id), actor, parseResponseNameV3);
  check(makeServiceSelectionNameV2(user, actor, service, id), user, parseServiceSelectionNameV3);
  const auto routed = detail::makeTargetedRequestId(actor, typed);
  BOOST_CHECK(detail::targetedRequestProvider(routed) == actor);
  for (const auto* suffix : {"/8=p|/8=id/8=extra", "/8=%70|/8=id", "/8=p|/8=%69d",
                             "/8=p|/8=id|garbage", "/|/8=id", "/8=p|/"}) {
    const auto value = std::string(detail::TARGETED_REQUEST_ID_PREFIX) + suffix;
    const auto invalid = ndn::Name().append(ndn::name::Component(value));
    BOOST_CHECK(!detail::targetedRequestProvider(invalid));
    BOOST_CHECK(!parseRequestNameV3(makeRequestNameV2(user, service, invalid), user));
  }
  BOOST_CHECK(!detail::targetedRequestProvider(
    detail::makeTargetedRequestId(ndn::Name("/" + std::string(4096, 'x')), id)));
  const auto plain = makeRequestAckNameV2(actor, user, service, ndn::Name("/id"));
  auto alias = plain;
  alias.set(alias.size() - 1, ndn::name::Component("/8=id"));
  BOOST_CHECK(!parseAckPublicationName(makeAckPublicationName(alias), actor));
  const auto physical = makeAckPublicationName(plain);
  const auto aadFor = [&](const ndn::Name& publication) {
    return hybridAssociatedData(publication, "ACK", ndn::Name("/id"), service, actor, "k", "e");
  };
  const auto key = makeFilledBuffer(32, 7);
  const auto sealed = hybridAesGcmEncrypt(key, makeFilledBuffer(64, 1), aadFor(physical));
  HybridMessageEnvelope envelope;
  envelope.setNonce(sealed.nonce);
  envelope.setCipherText(sealed.ciphertext);
  envelope.setAuthTag(sealed.tag);
  ndn::Buffer clear;
  BOOST_CHECK(hybridAesGcmDecrypt(key, envelope, aadFor(physical), clear));
  BOOST_CHECK(!hybridAesGcmDecrypt(key, envelope, aadFor(plain), clear));
  const auto replaced = ndn::Name(plain).append(ndn::name::Component::fromNumber(
    physical[-1].toNumber() == 1 ? 2 : 1, 54));
  BOOST_CHECK(!hybridAesGcmDecrypt(key, envelope, aadFor(replaced), clear));
  BOOST_CHECK(makeRequestNameV2(user, service, ndn::Name("/c")) !=
              makeRequestNameV2(user, ndn::Name("/a"), ndn::Name("/b/c")));
}

BOOST_AUTO_TEST_CASE(AeadUsesExactContextAndExplicitUriProfile)
{
  const ndn::Name actor("/org/ACK/User"), service("/REQUEST/service"), id("/a/tail");
  const auto name = makeRequestNameV2(actor, service, id);
  const auto key = makeFilledBuffer(32, 7);
  const auto plaintext = makeFilledBuffer(127, 13);
  const auto aad = hybridAssociatedData(name, "REQUEST", id, service, actor, "key", "epoch");
  const auto encrypted = hybridAesGcmEncrypt(key, plaintext, aad);
  HybridMessageEnvelope envelope;
  envelope.setNonce(encrypted.nonce);
  envelope.setCipherText(encrypted.ciphertext);
  envelope.setAuthTag(encrypted.tag);
  ndn::Buffer decoded;
  BOOST_CHECK(hybridAesGcmDecrypt(key, envelope, aad, decoded));
  BOOST_CHECK(decoded == plaintext);
  for (const auto& altered : {
       hybridAssociatedData(name, "ACK", id, service, actor, "key", "epoch"),
       hybridAssociatedData(name, "REQUEST", ndn::Name("/b/tail"), service, actor, "key", "epoch"),
       hybridAssociatedData(name, "REQUEST", id, service, ndn::Name("/foreign"), "key", "epoch"),
       hybridAssociatedData(name, "REQUEST", id, service, actor, "key", "next")})
    BOOST_CHECK(!hybridAesGcmDecrypt(key, envelope, altered, decoded));
  const std::string expected = name.toUri(ndn::name::UriFormat::CANONICAL) + "|REQUEST|" +
    id.toUri(ndn::name::UriFormat::CANONICAL) + "|" + service.toUri(ndn::name::UriFormat::CANONICAL) +
    "|" + actor.toUri(ndn::name::UriFormat::CANONICAL) + "|" + hybridCompactKeyId("key") + "|epoch";
  BOOST_CHECK_EQUAL(std::string(reinterpret_cast<const char*>(aad.data()), aad.size()), expected);
  BOOST_CHECK_EQUAL(hybridAccessAttributeForName(name, service, actor), "/SERVICE/REQUEST/service");
}

BOOST_AUTO_TEST_CASE(ValidatedAssemblyBindsEverySignerAndExpiresWithoutEviction)
{
  ndn::KeyChain keys;
  const ndn::Name actor("/spec201/segment-owner"), foreign("/spec201/segment-owner/NDNSF/REQUEST");
  keys.createIdentity(actor);
  keys.createIdentity(foreign);
  ndn_service_framework::test::IsolatedTestTrust fixedTrust1{
    keys.getPib().getIdentity(actor).getDefaultKey().getDefaultCertificate(),
    keys.getPib().getIdentity(foreign).getDefaultKey().getDefaultCertificate()};
  const auto validatorOwner = std::make_shared<MessageValidator>(fixedTrust1.schemaPath());
  auto& validator = *validatorOwner;
  const auto base = makeRequestNameV2(actor, ndn::Name("/service"), ndn::Name("/a/tail")).appendVersion(0);
  auto packet = [&](const ndn::Name& signer, uint64_t segment) {
    ndn::Data data(ndn::Name(base).appendSegment(segment));
    data.setContent("part");
    data.setFinalBlock(ndn::name::Component::fromSegment(2));
    keys.sign(data, ndn::security::signingByIdentity(signer));
    BOOST_REQUIRE(ndn::security::verifySignature(data, keys.getPib().getIdentity(signer).getDefaultKey()));
    return data;
  };
  BOOST_CHECK(!InvocationNamesOracle::admitVerified(validator, packet(foreign, 0)));
  BOOST_CHECK_EQUAL(InvocationNamesOracle::bindings(validator), 0);
  const auto first = packet(actor, 1); // The first validated packet need not be segment zero.
  bool accepted = false;
  validator.validate(first, [&](const ndn::Data&) { accepted = true; },
                     [](const ndn::Data&, const auto&) { BOOST_FAIL("valid first packet rejected"); });
  BOOST_REQUIRE(accepted);
  BOOST_CHECK_EQUAL(InvocationNamesOracle::bindings(validator), 1);
  const auto before = InvocationNamesOracle::timestamp(validator, base);
  const auto mixed = packet(foreign, 2);
  bool rejected = false;
  validator.validate(mixed, [](const ndn::Data&) { BOOST_FAIL("mixed signer accepted"); },
    [&](const ndn::Data&, const auto&) { rejected = true; });
  BOOST_CHECK(rejected);
  BOOST_CHECK(InvocationNamesOracle::timestamp(validator, base) == before);
  BOOST_CHECK(InvocationNamesOracle::admitVerified(validator, packet(actor, 0)));
  BOOST_CHECK(InvocationNamesOracle::admitVerified(validator, first));
  InvocationNamesOracle::expire(validator, base);
  BOOST_CHECK(InvocationNamesOracle::admitVerified(validator, first));
  BOOST_CHECK_EQUAL(InvocationNamesOracle::bindings(validator), 1);
  InvocationNamesOracle::fill(validator, actor);
  auto extra = packet(actor, 0);
  extra.setName(ndn::Name(base).append("new").appendVersion(1).appendSegment(0));
  keys.sign(extra, ndn::security::signingByIdentity(actor));
  BOOST_REQUIRE(ndn::security::verifySignature(extra, keys.getPib().getIdentity(actor).getDefaultKey()));
  BOOST_CHECK(!InvocationNamesOracle::admitVerified(validator, extra));
  BOOST_CHECK_EQUAL(InvocationNamesOracle::bindings(validator), 4096);
}

BOOST_AUTO_TEST_CASE(InvalidSignatureNeverRefreshesAssemblyBinding)
{
  ndn::KeyChain keys;
  const ndn::Name actor("/spec201/invalid-signature-owner");
  keys.createIdentity(actor);
  boost::asio::io_context io;
  ndn::DummyClientFace face(io, keys);
  ndn_service_framework::test::IsolatedTestTrust fixedTrust2{
    keys.getPib().getIdentity(actor).getDefaultKey().getDefaultCertificate()};
  auto validator = std::make_shared<MessageValidator>(fixedTrust2.schemaPath(), std::nullopt, &face);
  ndn::Data original(makeRequestNameV2(actor, ndn::Name("/service"), ndn::Name("/request"))
                       .appendVersion(0).appendSegment(0));
  original.setContent("valid");
  original.setFinalBlock(ndn::name::Component::fromSegment(0));
  keys.sign(original, ndn::security::signingByIdentity(actor));
  const auto validate = [&](const ndn::Data& data, bool expectedSuccess) {
    bool done = false;
    validator->validate(data,
      [&](const ndn::Data&) { BOOST_CHECK(expectedSuccess); done = true; },
      [&](const ndn::Data&, const auto&) { BOOST_CHECK(!expectedSuccess); done = true; });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!done && std::chrono::steady_clock::now() < deadline) {
      io.poll();
      io.restart();
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    BOOST_REQUIRE(done);
  };
  validate(original, true);
  const auto base = original.getName().getPrefix(-1);
  const auto before = InvocationNamesOracle::timestamp(*validator, base);
  auto invalid = original;
  invalid.setContent("changed without signature");
  validate(invalid, false);
  BOOST_CHECK(InvocationNamesOracle::timestamp(*validator, base) == before);
}

BOOST_AUTO_TEST_CASE(NestedMarkersKeepTheActualSignerBoundary)
{
  const ndn::Name ancestor("/spec201/nested"), actor("/spec201/nested/NDNSF/REQUEST/actor");
  ndn::KeyChain keys;
  keys.createIdentity(ancestor);
  keys.createIdentity(actor);
  ndn::Data original(makeRequestNameV2(actor, ndn::Name("/service"), ndn::Name("/request"))
                       .appendVersion(0).appendSegment(0));
  original.setContent("valid");
  original.setFinalBlock(ndn::name::Component::fromSegment(0));
  keys.sign(original, ndn::security::signingByIdentity(actor));
  ndn_service_framework::test::IsolatedTestTrust fixedTrust3{
    keys.getPib().getIdentity(actor).getDefaultKey().getDefaultCertificate()};
  const std::filesystem::path trust(fixedTrust3.schemaPath());
  {
    std::ofstream permissions(trust.string() + ".producer-signers");
    permissions << "producer-signer\n{\n producer \"" << ancestor.toUri(ndn::name::UriFormat::CANONICAL)
                << "\"\n signer \"" << actor.toUri(ndn::name::UriFormat::CANONICAL) << "\"\n}\n";
  }
  const auto validatorOwner = std::make_shared<MessageValidator>(trust.string());
  auto& validator = *validatorOwner;
  auto forged = original;
  keys.sign(forged, ndn::security::signingByIdentity(ancestor));
  BOOST_REQUIRE(ndn::security::verifySignature(forged,
    keys.getPib().getIdentity(ancestor).getDefaultKey()));
  BOOST_CHECK(!InvocationNamesOracle::admitVerified(validator, forged));
  BOOST_CHECK_EQUAL(InvocationNamesOracle::bindings(validator), 0);
  bool accepted = false;
  validator.validate(original, [&](const ndn::Data&) { accepted = true; },
    [](const ndn::Data&, const auto&) { BOOST_FAIL("actual owner was rejected"); });
  BOOST_CHECK(accepted);
  BOOST_CHECK_EQUAL(InvocationNamesOracle::bindings(validator), 1);
}

BOOST_AUTO_TEST_CASE(ProviderSpecificFanoutPreservesAcceptedStatusOnLaterFailure)
{
  auto config = profile();
  config.providerCount = 2;
  const ndn::Name id("/fanout/arbitrary/tail");
  const ndn::Name preparationId("/fanout/preparation/tail");
  const ndn::Name queuedId("/queued/preparation/tail");
  std::vector<ndn::Name> providers;
  size_t emitted = 0;
  std::vector<SelectionExecutionStatus> terminal;
  bool queuedCompletion = false;
  bool queuedAccepted = true;
  size_t selectionPackets = 0;
  ndn::Name queuedName;
  test::NdnsfIntegrationEnvironment environment(config);
  environment.bootstrap();
  auto& user = environment.user();
  user.setUseTokens(false);
  providers = {environment.provider(0).getName(), environment.provider(1).getName()};
  RequestMessage request;
  request.setPolicyEpoch(user.getCurrentPolicyEpoch(config.serviceName));
  InvocationNamesOracle::seed(user, id, config.serviceName, providers, request);
  user.setLocalPublicationHandler([&](const ndn::Name& name, const ndn::Buffer& wire) {
    const auto parsed = parseServiceSelectionNameV2(name, config.userIdentity, config.serviceName);
    BOOST_REQUIRE(parsed);
    BOOST_CHECK(parsed->providerName == providers[emitted]);
    BOOST_CHECK(parsed->requestId == id);
    ServiceSelectionMessage decoded;
    BOOST_REQUIRE(decoded.WireDecode(ndn::Block(ndn::span<const uint8_t>(wire.data(), wire.size()))));
    BOOST_CHECK_EQUAL(decoded.getProviderEntries().size(), 1);
    BOOST_CHECK_EQUAL(InvocationNamesOracle::committed(user, id), 0);
    if (emitted++ == 1) throw std::runtime_error("injected second Provider publication failure");
  });
  InvocationNamesOracle::fanout(user, id, providers,
    [&](const ndn::Name& requestId, const std::vector<SelectionExecutionStatus>& statuses) {
      BOOST_CHECK(requestId == id);
      terminal = statuses;
    });
  environment.pumpUntil([&] { return !terminal.empty(); });
  BOOST_CHECK_EQUAL(emitted, 2);
  BOOST_REQUIRE_EQUAL(terminal.size(), 2);
  BOOST_CHECK(terminal[0].providerName == providers[0]);
  BOOST_CHECK(terminal[0].state == SelectionExecutionState::Unknown);
  BOOST_CHECK(!terminal[0].selectionDigest.empty());
  BOOST_CHECK(terminal[1].providerName == providers[1]);
  BOOST_CHECK(terminal[1].state == SelectionExecutionState::Failed);
  BOOST_CHECK(terminal[1].message.find("injected") != std::string::npos);

  InvocationNamesOracle::seed(user, preparationId, config.serviceName, providers, request);
  InvocationNamesOracle::setInvalidLargeAssignment(user, preparationId, providers[1]);
  emitted = 0;
  terminal.clear();
  user.setLocalPublicationHandler([&](const ndn::Name& name, const ndn::Buffer&) {
    const auto parsed = parseServiceSelectionNameV2(name, config.userIdentity, config.serviceName);
    BOOST_REQUIRE(parsed);
    BOOST_CHECK(parsed->providerName == providers[0]);
    BOOST_CHECK(parsed->requestId == preparationId);
    ++emitted;
  });
  InvocationNamesOracle::fanout(user, preparationId, providers,
    [&](const ndn::Name& requestId, const std::vector<SelectionExecutionStatus>& statuses) {
      BOOST_CHECK(requestId == preparationId);
      terminal = statuses;
    });
  environment.pumpUntil([&] { return !terminal.empty(); });
  BOOST_CHECK_EQUAL(emitted, 1);
  BOOST_REQUIRE_EQUAL(terminal.size(), 2);
  BOOST_CHECK(terminal[0].providerName == providers[0]);
  BOOST_CHECK(terminal[0].state == SelectionExecutionState::Unknown);
  BOOST_CHECK(!terminal[0].selectionDigest.empty());
  BOOST_CHECK(terminal[1].providerName == providers[1]);
  BOOST_CHECK(terminal[1].state == SelectionExecutionState::Failed);
  BOOST_CHECK(terminal[1].message.find("structured envelope") != std::string::npos);

  for (const bool custom : {false, true}) {
    const ndn::Name evaluatorId(custom ? "/custom/preparation/tail" : "/builtin/preparation/tail");
    const std::vector<ndn::Name> candidates = custom ? providers : std::vector<ndn::Name>{providers[0]};
    InvocationNamesOracle::seed(user, evaluatorId, config.serviceName, candidates, request);
    InvocationNamesOracle::setInvalidLargeAssignment(user, evaluatorId, candidates.back());
    terminal.clear();
    emitted = 0;
    user.setLocalPublicationHandler([&, candidates, evaluatorId](const ndn::Name& name, const ndn::Buffer&) {
      const auto parsed = parseServiceSelectionNameV2(name, config.userIdentity, config.serviceName);
      BOOST_REQUIRE(parsed);
      BOOST_CHECK(parsed->providerName == candidates[0]);
      BOOST_CHECK(parsed->requestId == evaluatorId);
      ++emitted;
    });
    BOOST_CHECK(!InvocationNamesOracle::evaluatePreparationFailure(user, evaluatorId, candidates, custom,
      [&, evaluatorId](const ndn::Name& requestId, const std::vector<SelectionExecutionStatus>& statuses) {
        BOOST_CHECK(requestId == evaluatorId);
        terminal = statuses;
      }));
    environment.pumpUntil([&] { return !terminal.empty(); });
    BOOST_REQUIRE_EQUAL(terminal.size(), candidates.size());
    BOOST_CHECK_EQUAL(emitted, custom ? 1 : 0);
    if (custom) {
      BOOST_CHECK(terminal.front().state == SelectionExecutionState::Unknown);
      BOOST_CHECK(!terminal.front().selectionDigest.empty());
    }
    BOOST_CHECK(terminal.back().providerName == candidates.back());
    BOOST_CHECK(terminal.back().state == SelectionExecutionState::Failed);
    BOOST_CHECK(terminal.back().message.find("structured envelope") != std::string::npos);
    user.setLocalPublicationHandler({});
  }

  InvocationNamesOracle::seed(user, queuedId, config.serviceName, providers, request);
  InvocationNamesOracle::setInvalidLargeAssignment(user, queuedId, providers[1]);
  user.setLocalPublicationHandler({});
  user.setUseTokens(true);
  environment.enableProductionIngressForTest();
  InvocationNamesOracle::authorize(user, environment.provider());
  InvocationNamesOracle::seedSelection(user, queuedId);
  terminal.clear();
  queuedName = makeServiceSelectionNameV2(config.userIdentity, providers[0], config.serviceName, queuedId);
  ndn::signal::ScopedConnection queuedObserver(environment.userFace().onSendData.connect([&](const ndn::Data& data) {
    if (queuedName.isPrefixOf(data.getName())) ++selectionPackets;
  }));
  const auto beforeSequence = environment.userPubSub().getSVSync().getCore().getSeqNo();
  InvocationNamesOracle::queueSelectionThenFail(user, queuedId, providers,
    [&](bool accepted) { queuedAccepted = accepted; queuedCompletion = true; },
    [&](const ndn::Name& requestId, const std::vector<SelectionExecutionStatus>& statuses) {
      BOOST_CHECK(requestId == queuedId);
      terminal = statuses;
    });
  environment.pumpUntil([&] { return queuedCompletion && !terminal.empty(); });
  BOOST_CHECK(queuedCompletion);
  BOOST_CHECK(!queuedAccepted);
  BOOST_CHECK_EQUAL(selectionPackets, 0);
  BOOST_CHECK_EQUAL(environment.userPubSub().getSVSync().getCore().getSeqNo(), beforeSequence);
  bool failedPreparation = false;
  for (const auto& status : terminal) {
    BOOST_CHECK(status.state == SelectionExecutionState::Failed);
    if (status.providerName == providers[1] && status.message.find("structured envelope") != std::string::npos)
      failedPreparation = true;
  }
  BOOST_CHECK(failedPreparation);
}

BOOST_AUTO_TEST_CASE(FixedTailRoutesOnlyTheExactRegisteredService)
{
  const ndn::Name id("/arbitrary/tail");
  for (const bool ambiguous : {true, false}) {
    auto config = profile();
    config.serviceName = ndn::Name("/service/long");
    config.providerAdditionalServices = {ndn::Name("/service")};
    config.userAdditionalServices = {ndn::Name("/service")};
    bool observed = false;
    std::atomic<size_t> executions{0};
    std::atomic<bool> completed{false};
    test::NdnsfIntegrationEnvironment environment(config);
    environment.bootstrap();
    auto& user = environment.user();
    auto& provider = environment.provider();
    InvocationNamesOracle::authorize(user, provider);
    const auto handler = ServiceProvider::RequestHandler([&](const auto&, const auto&, const auto&, const auto&, const auto&) {
      ++executions;
      ResponseMessage response;
      response.setStatus(true);
      return response;
    });
    provider.addService(config.serviceName, handler);
    if (ambiguous) provider.addService(ndn::Name("/service"), ServiceProvider::RequestHandler(
      [](const auto&, const auto&, const auto&, const auto&, const auto&) {
        BOOST_ERROR("short service received the long service request");
        return ResponseMessage{};
      }));
    environment.enableProductionIngressForTest();
    RequestMessage request;
    request.setStrategy(tlv::FirstResponding);
    request.setPolicyEpoch(user.getCurrentPolicyEpoch(config.serviceName));
    auto payload = makeFilledBuffer(3, 13);
    request.setPayload(payload, payload.size());
    InvocationNamesOracle::seed(user, id, config.serviceName, {config.providerIdentity}, request,
      [&](const ResponseMessage& response) { BOOST_CHECK(response.getStatus()); completed = true; });
    const auto name = makeRequestNameV2(config.userIdentity, config.serviceName, id);
    const auto before = provider.getHybridCryptoCounters().symmetric_decrypt_count.load();
    environment.providerPubSub().subscribeToProducer(config.userNode,
      [&, name](const ndn::svs::SVSPubSub::SubscriptionData& publication) {
        if (publication.name != name) return;
        BOOST_CHECK(InvocationNamesOracle::verifyRequestEnvelope(user, id, name, publication.data));
        observed = true;
      }, true, false);
    InvocationNamesOracle::launch(user, id);
    environment.pumpUntilWithAttributeAuthority([&] { return observed && completed.load(); });
    BOOST_REQUIRE(observed);
    BOOST_CHECK(completed.load());
    BOOST_CHECK_EQUAL(executions.load(), 1);
    BOOST_CHECK_GT(provider.getHybridCryptoCounters().symmetric_decrypt_count.load(), before);
  }
}

void runActualMessageChain(bool large, bool failDirectDelivery)
{
  EnvValue direct("NDNSF_SELECTION_TARGETED_PREFETCH", failDirectDelivery ? "1" : "0");
  auto config = profile();
  config.deferBridgeDelivery = true;
  auto id = ndn::Name(large ? "/large/arbitrary/tail" : "/small/arbitrary/tail");
  id.appendVersion(7).appendSegment(3);
  std::atomic<bool> executing{false}, released{false}, completed{false};
  std::mutex waitMutex;
  std::condition_variable waitCondition;
  const auto selectionName = makeServiceSelectionNameV2(config.userIdentity, config.providerIdentity,
                                                        config.serviceName, id);
  size_t directFailures = 0, observedOuterPackets = 0;
  bool observedAsyncDeliveryFailure = false;
  // Every worker-captured owner precedes the environment, which drains the
  // Provider pool before any captured state is destroyed on assertion failure.
  test::NdnsfIntegrationEnvironment environment(config);
  environment.bootstrap();
  auto& user = environment.user();
  auto& provider = environment.provider();
  InvocationNamesOracle::authorize(user, provider);
  provider.addService(config.serviceName,
    ServiceProvider::RequestHandler([&](const ndn::Name& requester, const ndn::Name& producer,
        const ndn::Name& service, const ndn::Name& requestId, const RequestMessage& request) {
      BOOST_CHECK(requester == config.userIdentity);
      BOOST_CHECK(producer == config.providerIdentity);
      BOOST_CHECK(service == config.serviceName);
      BOOST_CHECK(requestId == id);
      BOOST_CHECK_EQUAL(request.getPayload().size(), 3);
      executing = true;
      std::unique_lock<std::mutex> lock(waitMutex);
      waitCondition.wait_for(lock, std::chrono::seconds(3), [&] { return released.load(); });
      ResponseMessage response;
      response.setStatus(true);
      auto payload = makeFilledBuffer(3, 'r');
      response.setPayload(payload, payload.size());
      return response;
    }));
  environment.enableProductionIngressForTest();
  RequestMessage request;
  request.setPolicyEpoch(user.getCurrentPolicyEpoch(config.serviceName));
  request.setStrategy(tlv::FirstResponding);
  auto payload = makeFilledBuffer(3, 'q');
  request.setPayload(payload, payload.size());
  InvocationNamesOracle::seed(user, id, config.serviceName, {config.providerIdentity}, request,
    [&](const ResponseMessage& response) { BOOST_CHECK(response.getStatus()); completed = true; });
  if (large) InvocationNamesOracle::setLargeAssignment(user, id, config.providerIdentity);
  ndn::signal::ScopedConnection connection(environment.userFace().onSendData.connect([&](const ndn::Data& data) {
    if (data.getContentType() == ndn::tlv::Data) {
      ++observedOuterPackets;
      BOOST_CHECK_LE(data.wireEncode().size(), ndn::MAX_NDN_PACKET_SIZE);
    }
    if (failDirectDelivery && data.getName() == selectionName) {
      ++directFailures;
      throw std::runtime_error("injected post-acceptance direct delivery failure");
    }
  }));
  InvocationNamesOracle::launch(user, id);
  try {
    environment.pumpUntilWithAttributeAuthority([&] {
      return executing.load() && (!failDirectDelivery || directFailures > 0);
    });
  }
  catch (const std::runtime_error& error) {
    // DummyFace emits onSendData from its asynchronous dispatch. Observe
    // this transport failure at that executor boundary, after SVS acceptance.
    if (!failDirectDelivery || directFailures != 1 ||
        std::string(error.what()) != "injected post-acceptance direct delivery failure") throw;
    observedAsyncDeliveryFailure = true;
    connection.disconnect();
  }
  if (!failDirectDelivery) BOOST_REQUIRE(executing.load());
  BOOST_CHECK_GT(observedOuterPackets, 0);
  const auto& originals = InvocationNamesOracle::packets(user, id, config.providerIdentity);
  BOOST_REQUIRE(!originals.empty());
  if (large) BOOST_CHECK_GT(originals.size(), 1);
  else BOOST_CHECK_EQUAL(originals.size(), 1);
  std::vector<ndn::Block> originalWires;
  for (const auto& original : originals) {
    BOOST_CHECK_LE(original.wireEncode().size(), ndn::MAX_NDN_PACKET_SIZE);
    BOOST_CHECK(selectionName.isPrefixOf(original.getName()));
    originalWires.push_back(original.wireEncode());
  }
  auto& sync = environment.userPubSub().getSVSync();
  const auto sequence = sync.getCore().getSeqNo();
  const auto digest = computeSelectionDigest(InvocationNamesOracle::prepared(user, id, config.providerIdentity), true);
  if (failDirectDelivery) {
    BOOST_CHECK_GT(directFailures, 0);
    BOOST_CHECK(observedAsyncDeliveryFailure);
    connection.disconnect();
  }
  InvocationNamesOracle::retry(user, id, config.providerIdentity);
  BOOST_CHECK_EQUAL(sync.getCore().getSeqNo(), sequence);
  BOOST_CHECK_EQUAL(computeSelectionDigest(InvocationNamesOracle::prepared(user, id, config.providerIdentity), true), digest);
  const auto& retried = InvocationNamesOracle::packets(user, id, config.providerIdentity);
  BOOST_REQUIRE_EQUAL(retried.size(), originalWires.size());
  for (size_t index = 0; index < retried.size(); ++index) BOOST_CHECK(retried[index].wireEncode() == originalWires[index]);
  const auto savedOffer = InvocationNamesOracle::offer(user, id);
  InvocationNamesOracle::changeOffer(user, id);
  BOOST_CHECK_THROW(InvocationNamesOracle::retry(user, id, config.providerIdentity), std::runtime_error);
  InvocationNamesOracle::restoreOffer(user, id, savedOffer);
  const auto savedStreamOptions = InvocationNamesOracle::streamOptions(user, id);
  InvocationNamesOracle::changeAttempt(user, id);
  BOOST_CHECK_THROW(InvocationNamesOracle::retry(user, id, config.providerIdentity), std::runtime_error);
  InvocationNamesOracle::restoreStreamOptions(user, id, savedStreamOptions);
  BOOST_CHECK_EQUAL(sync.getCore().getSeqNo(), sequence);
  released = true;
  waitCondition.notify_all();
  // Face::processEvents shuts down its Impl after an escaping handler
  // exception. This fault case proves accepted-packet ownership, not recovery
  // of that closed Face; both ordinary real-chain cases prove final response.
  if (!failDirectDelivery) {
    environment.pumpUntilWithAttributeAuthority([&] { return completed.load(); });
    BOOST_CHECK(completed.load());
  }
}

BOOST_AUTO_TEST_CASE(ExternalAssignmentBindsTargetRoleAndAttempt)
{
  auto config = profile();
  config.providerCount = 2;
  config.deferBridgeDelivery = true;
  test::NdnsfIntegrationEnvironment environment(config);
  environment.bootstrap();
  auto& user = environment.user();
  auto& target = environment.provider();
  auto& other = environment.provider(1);
  InvocationNamesOracle::authorize(user, target);
  InvocationNamesOracle::authorize(user, other);
  environment.enableProductionIngressForTest();
  const ndn::Name id("/external/assignment");
  InvocationNamesOracle::seed(user, id, config.serviceName, {target.getName()}, RequestMessage{});
  InvocationNamesOracle::seedSelection(user, id);
  CollaborationAssignmentEnvelope envelope;
  envelope.role = "stage-a";
  envelope.opaquePayload = makeFilledBuffer(9729, 0x84);
  envelope.opaquePayload[4] = 0;
  envelope.opaquePayload[5] = ';';
  const auto plaintext = envelope.opaquePayload;
  BOOST_REQUIRE(InvocationNamesOracle::externalize(user, target.getName(), config.serviceName, id,
                                                  envelope));
  BOOST_REQUIRE_LT(envelope.opaquePayload.size(), 4096);
  BOOST_CHECK(!InvocationNamesOracle::externalize(user, target.getName(), config.serviceName, id,
                                                  envelope));
  BOOST_CHECK_THROW(InvocationNamesOracle::externalize(user, other.getName(), config.serviceName, id,
                                                       envelope), std::invalid_argument);
  for (unsigned variant = 0; variant < 4; ++variant) {
    ServiceProvider::CollaborationAssignment assignment;
    assignment.role = variant == 2 ? "stage-b" : envelope.role;
    assignment.invocationAttempt = variant == 3 ? 2 : 1;
    assignment.service = config.serviceName;
    assignment.assignmentPayload = envelope.opaquePayload;
    bool done = false;
    InvocationNamesOracle::prepare(variant == 1 ? other : target, user.getName(), id,
      std::move(assignment), [&](bool ok, std::string error, auto received) {
        BOOST_CHECK_MESSAGE(ok == (variant == 0), "assignment variant " << variant << " " << error);
        BOOST_CHECK_EQUAL(received.assignmentPayload == plaintext, variant == 0);
        if (ok) {
          BOOST_REQUIRE(received.preparationFetchReceipt);
          BOOST_CHECK_EQUAL(received.preparationFetchReceipt->assignmentObjects, 1);
          BOOST_CHECK_EQUAL(received.preparationFetchReceipt->assignmentBytes, plaintext.size());
        }
        else {
          BOOST_CHECK(!error.empty());
        }
        done = true;
      });
    environment.pumpUntilWithAttributeAuthority([&] { return done; });
    BOOST_REQUIRE(done);
  }
}

BOOST_AUTO_TEST_CASE(TargetedInvocationRefillsOnlyAfterCommittedBusinessResults)
{
  EnvValue async("NDNSF_SVS_ASYNC_PUBLISH", "1");
  auto config = profile();
  config.deferBridgeDelivery = true;
  std::map<uint8_t, ServiceProvider::AsyncTargetedCompletion> completions;
  std::map<uint8_t, ResponseMessage> results;
  std::vector<uint8_t> executed;
  std::set<std::string> userTokens;
  std::set<std::string> spent;
  size_t timeouts = 0;
  test::NdnsfIntegrationEnvironment environment(config);
  environment.bootstrap();
  auto& user = environment.user();
  auto& provider = environment.provider();
  const auto target = provider.getName();
  InvocationNamesOracle::authorize(user, provider);
  user.setHandlerThreads(0);
  provider.setHandlerThreads(0);
  provider.setAckThreads(0);
  auto registration = provider.addScopedTargetedService(config.serviceName,
    [&](const auto&, const auto&, const auto&, const auto&, const RequestMessage& request,
        ServiceProvider::AsyncTargetedCompletion complete) {
      const auto input = request.getPayload();
      BOOST_REQUIRE(!input.empty());
      const uint8_t index = input[0];
      BOOST_CHECK(input == makeFilledBuffer(index == 2 ? 9100 : 8, index));
      executed.push_back(index);
      if (index == 4 || index == 5)
        throw std::runtime_error("application exception");
      completions.emplace(index, std::move(complete));
    });
  environment.enableProductionIngressForTest();
  auto& u = environment.userPubSub().getSVSync().getCore();
  auto& p = environment.providerPubSub().getSVSync().getCore();
  const auto u0 = u.getSeqNo();
  const auto p0 = p.getSeqNo();
  const auto submit = [&](uint8_t index, bool bootstrap) {
    RequestMessage request;
    auto input = makeFilledBuffer(index == 2 ? 9100 : 8, index);
    request.setPayload(input, input.size());
    request.setTokens({{"targeted.batch_hint", bootstrap ? "2" : "1"}});
    const auto id = user.RequestServiceTargeted(target, config.serviceName, request, 9000,
      [&](const ndn::Name&) { ++timeouts; },
      [&, index](const ResponseMessage& result) {
        BOOST_CHECK(!result.getProviderTokenBatch());
        BOOST_CHECK(result.getTokens().empty());
        BOOST_CHECK_EQUAL(result.getAttempt(), 1);
        BOOST_CHECK_NE(result.getRegistrationGeneration(), 0);
        BOOST_CHECK_EQUAL(std::to_string(result.getProviderBootEpoch()), provider.getProviderBootEpoch());
        BOOST_CHECK(results.emplace(index, result).second);
      });
    BOOST_REQUIRE(!id.empty());
    const auto sent = InvocationNamesOracle::request(user, id);
    BOOST_CHECK_EQUAL(sent.getTargetProvider(), target);
    BOOST_CHECK_EQUAL(sent.getRequestMode(), bootstrap ? tlv::TargetedBootstrapRequest :
                                                       tlv::TargetedRequest);
    BOOST_CHECK_EQUAL(sent.getProviderToken().empty(), bootstrap);
    if (!bootstrap) BOOST_CHECK(spent.insert(sent.getProviderToken()).second);
    BOOST_CHECK(userTokens.insert(sent.getUserToken()).second);
  };
  const auto waitFor = [&](const std::function<bool()>& done) {
    environment.pumpUntilWithAttributeAuthority([&] { return timeouts || done(); });
    BOOST_REQUIRE_EQUAL(timeouts, 0);
    BOOST_REQUIRE(done());
  };
  const auto finish = [&](uint8_t index, bool status) {
    ResponseMessage result;
    result.setStatus(status);
    if (!status) result.setErrorInfo("business decision");
    completions.at(index)(result);
    completions.at(index)(result);
    waitFor([&] { return results.count(index); });
    BOOST_CHECK_EQUAL(results.at(index).getStatus(), status);
    BOOST_CHECK_EQUAL(results.at(index).getValidatedBatchCount(), index == 1 || index == 6 ? 2 : 1);
    BOOST_CHECK(results.at(index).getValidatedBatchExpiryMs());
  };
  submit(1, true);
  waitFor([&] { return completions.count(1); });
  BOOST_CHECK_EQUAL(InvocationNamesOracle::issued(provider), 0);
  finish(1, false);
  BOOST_CHECK_EQUAL(u.getSeqNo() - u0, 2);
  BOOST_CHECK_EQUAL(p.getSeqNo() - p0, 2);
  BOOST_CHECK_EQUAL(InvocationNamesOracle::issued(provider), 2);
  submit(2, false);
  submit(3, false);
  BOOST_CHECK_EQUAL(InvocationNamesOracle::available(user, target, config.serviceName), 0);
  waitFor([&] { return completions.count(2) && completions.count(3); });
  finish(3, false);
  finish(2, true);
  BOOST_CHECK_EQUAL(u.getSeqNo() - u0, 4);
  BOOST_CHECK_EQUAL(p.getSeqNo() - p0, 4);
  BOOST_CHECK_EQUAL(InvocationNamesOracle::available(user, target, config.serviceName), 2);
  submit(4, false);
  submit(5, false);
  waitFor([&] { return results.count(4) && results.count(5); });
  for (const auto index : {4, 5}) {
    BOOST_CHECK(!results.at(index).getStatus());
    BOOST_CHECK_EQUAL(results.at(index).getValidatedBatchCount(), 0);
    BOOST_CHECK(!results.at(index).getValidatedBatchExpiryMs());
  }
  BOOST_CHECK_EQUAL(InvocationNamesOracle::issued(provider), 0);
  submit(6, true);
  waitFor([&] { return completions.count(6); });
  finish(6, true);
  BOOST_CHECK_EQUAL(executed.size(), 6);
  BOOST_CHECK_EQUAL(u.getSeqNo() - u0, 8);
  BOOST_CHECK_EQUAL(p.getSeqNo() - p0, 8);
  BOOST_CHECK_EQUAL(user.getPendingCallCount(), 0);
  BOOST_CHECK_EQUAL(provider.getPendingProviderTokenCountForTesting(), 0);
}

BOOST_AUTO_TEST_CASE(TargetedPoolRecoversAfterRegistrationChangeAndIssuerStateLoss)
{
  auto config = profile();
  config.deferBridgeDelivery = true;
  size_t executed = 0, delivered = 0, expired = 0;
  test::NdnsfIntegrationEnvironment environment(config);
  environment.bootstrap();
  auto& user = environment.user();
  auto& provider = environment.provider();
  const auto target = provider.getName();
  InvocationNamesOracle::authorize(user, provider);
  user.setHandlerThreads(0);
  provider.setHandlerThreads(0);
  provider.setAckThreads(0);
  const auto handler = [&](const auto&, const auto&, const auto&, const auto&, const RequestMessage&,
                           ServiceProvider::AsyncTargetedCompletion complete) {
    ++executed;
    ResponseMessage response;
    response.setStatus(true);
    complete(response);
  };
  auto registration = provider.addScopedTargetedService(config.serviceName, handler);
  environment.enableProductionIngressForTest();
  BOOST_CHECK_THROW(user.setUseTokens(false), std::invalid_argument);
  BOOST_CHECK_THROW(provider.setUseTokens(false), std::invalid_argument);
  auto& u = environment.userPubSub().getSVSync().getCore();
  auto& p = environment.providerPubSub().getSVSync().getCore();
  const auto exercise = [&](bool bootstrap, bool stale) {
    const auto u0 = u.getSeqNo(), p0 = p.getSeqNo();
    const auto old = executed, oldExpired = expired;
    RequestMessage request;
    request.setTokens({{"targeted.batch_hint", bootstrap ? "3" : "1"}});
    const auto id = user.RequestServiceTargeted(target, config.serviceName, request, stale ? 600 : 5000,
      [&](const auto&) { ++expired; },
      [&](const ResponseMessage& result) {
        BOOST_CHECK(result.getStatus());
        BOOST_CHECK_EQUAL(result.getRegistrationGeneration(), registration.generation());
        BOOST_CHECK_EQUAL(result.getValidatedBatchCount(), bootstrap ? 3U : 1U);
        ++delivered;
      });
    BOOST_REQUIRE(!id.empty());
    BOOST_CHECK_EQUAL(InvocationNamesOracle::request(user, id).getRequestMode(),
                      bootstrap ? tlv::TargetedBootstrapRequest : tlv::TargetedRequest);
    environment.pumpUntilWithAttributeAuthority([&] {
      return delivered > old || expired > oldExpired;
    });
    BOOST_CHECK_EQUAL(u.getSeqNo() - u0, bootstrap ? 2U : 1U);
    BOOST_CHECK_EQUAL(p.getSeqNo() - p0, stale ? 0U : bootstrap ? 2U : 1U);
    BOOST_CHECK_EQUAL(expired, oldExpired + stale);
    BOOST_CHECK_EQUAL(executed, old + !stale);
    BOOST_CHECK_EQUAL(delivered, executed);
    BOOST_CHECK_EQUAL(InvocationNamesOracle::available(user, target, config.serviceName),
                      stale ? 0U : 3U);
    BOOST_REQUIRE_EQUAL(user.getPendingCallCount(), 0U);
  };
  exercise(true, false);
  exercise(false, false);
  const auto generation = registration.generation();
  registration.close();
  registration = provider.addScopedTargetedService(config.serviceName, handler);
  BOOST_REQUIRE_NE(registration.generation(), generation);
  exercise(false, true);
  exercise(true, false);
  exercise(false, false);
  InvocationNamesOracle::loseIssuedTokens(provider);
  exercise(false, true);
  exercise(true, false);
  exercise(false, false);
}

BOOST_AUTO_TEST_CASE(SelectedCollaborationKeepsItsOriginalWorkLimitAcrossStatusRefresh)
{
  auto config = profile();
  test::NdnsfIntegrationEnvironment environment(config);
  environment.bootstrap();
  InvocationNamesOracle::checkWorkDeadline(environment.provider(), config.userIdentity,
                                            config.serviceName);
}

BOOST_AUTO_TEST_CASE(CleanupGraceCannotAuthorizeLateSelection)
{
  for (int offset : {0, -1, 30000}) {
    auto config = profile();
    config.deferBridgeDelivery = true;
    size_t executions = 0, delivered = 0, expired = 0, fetched = 0;
    test::NdnsfIntegrationEnvironment environment(config);
    environment.bootstrap();
    auto& user = environment.user();
    auto& provider = environment.provider();
    InvocationNamesOracle::authorize(user, provider);
    user.setHandlerThreads(0);
    provider.setHandlerThreads(0);
    provider.setAckThreads(0);
    provider.setPendingRequestTimeoutGrace(ndn::time::seconds(10));
    provider.addService(config.serviceName, ServiceProvider::RequestHandler(
      [&](const auto&, const auto&, const auto&, const auto&, const auto& request) {
        ++executions;
        BOOST_CHECK_EQUAL(request.getPayload().size(), 9111U);
        ResponseMessage response;
        response.setStatus(true);
        return response;
      }));
    environment.enableProductionIngressForTest();
    ndn::signal::ScopedConnection watcher(environment.providerFace().onSendInterest.connect(
      [&](const ndn::Interest& interest) {
        if (interest.getName().toUri().find("/NDNSF-DI/input/request/") != std::string::npos)
          ++fetched;
      }));
    const auto ok = offset > 0;
    RequestMessage request;
    auto bytes = makeFilledBuffer(9111, 'w');
    request.setPayload(bytes, bytes.size());
    auto id = user.RequestService({provider.getName()}, config.serviceName, request, 700,
      ServiceUser::AckSelectionStrategy::RandomSelection, ok ? 4000 : 1200,
      [&](const auto&) { ++expired; },
      [&](const ResponseMessage& response) {
        BOOST_CHECK(response.getStatus());
        ++delivered;
      }, ndn::Name("/bounded/offer").appendNumber(expired));
    BOOST_REQUIRE(!id.empty());
    environment.pumpUntilWithAttributeAuthority([&] {
      return !user.getPendingCallCount() || InvocationNamesOracle::hasOffer(user, id);
    });
    BOOST_REQUIRE_EQUAL(user.getPendingCallCount(), 1U);
    const auto key = makeRequestNameV2(user.getName(), config.serviceName, id);
    InvocationNamesOracle::setOfferDeadline(provider, key, offset);
    const auto before = expired;
    BOOST_REQUIRE(InvocationNamesOracle::closeWindow(user, id));
    environment.pumpUntilWithAttributeAuthority([&] { return delivered || expired > before; });
    BOOST_CHECK_EQUAL(delivered, ok ? 1U : 0U);
    BOOST_CHECK_EQUAL(expired, before + !ok);
    BOOST_CHECK_EQUAL(executions, delivered);
    BOOST_CHECK_EQUAL(provider.getTokenConsumeCountForTesting(), delivered);
    BOOST_CHECK_EQUAL(fetched > 0, ok);
    if (!ok) {
      BOOST_CHECK_EQUAL(provider.getPendingProviderTokenCountForTesting(), 1U);
      BOOST_REQUIRE(InvocationNamesOracle::expireOffer(provider, key));
      const auto status = provider.getProviderRequestStatus(id);
      BOOST_REQUIRE(status);
      BOOST_CHECK(status->state == ServiceProvider::ProviderRequestLifecycleState::PROVIDER_REQUEST_EXPIRED);
      BOOST_CHECK_EQUAL(status->serviceName, config.serviceName);
      BOOST_CHECK_EQUAL(status->requestId, id);
    }
    BOOST_CHECK_EQUAL(provider.getPendingProviderTokenCountForTesting(), 0U);
  }
}

BOOST_AUTO_TEST_CASE(CollaborationRetirementIsScopedToRequesterServiceAndId)
{
  auto config = profile();
  config.deferBridgeDelivery = true;
  const ndn::Name id("/session/repeated");
  const std::array<ndn::Name, 2> requesters{config.userIdentity, ndn::Name("/other/user")};
  std::map<ndn::Name, std::function<bool()>> current;
  test::NdnsfIntegrationEnvironment environment(config);
  environment.bootstrap();
  auto& provider = environment.provider();
  InvocationNamesOracle::authorize(environment.user(), provider);
  provider.setHandlerThreads(0);
  provider.addCollaborationHandler(config.serviceName,
    [&](ServiceProvider::CollaborationContext& context, const RequestMessage& request) {
      BOOST_CHECK_EQUAL(context.sessionId(), id.toUri());
      BOOST_CHECK(request.isInvocationV3());
      current[context.requesterName()] = context.assignment().workCurrent;
    });
  environment.enableProductionIngressForTest();
  // Begin at the selected dispatch boundary. Each User owns an independent
  // scope under the same service, session and role.
  for (size_t i = 0; i < requesters.size(); ++i) {
    RequestMessage request, admitted;
    request.setUserToken(makeOneTimeToken());
    request.setControllerVersion({100, 1});
    request.setStrategy(tlv::FirstResponding);
    BOOST_REQUIRE(admitted.wireDecodeV3(request.wireEncodeV3()));
    ServiceProvider::CollaborationAssignment assignment;
    assignment.service = config.serviceName;
    assignment.role = "worker";
    assignment.scopeKeys["input"] = makeFilledBuffer(32, i + 1);
    BOOST_REQUIRE(InvocationNamesOracle::dispatch(provider, requesters[i], id, admitted, assignment));
  }
  environment.pumpUntil([&] { return current.size() == 2; });
  BOOST_REQUIRE_EQUAL(current.size(), 2U);
  const auto a = makeRequestNameV2(requesters[0], config.serviceName, id);
  const auto b = makeRequestNameV2(requesters[1], config.serviceName, id);
  BOOST_REQUIRE(current.at(requesters[0])() && current.at(requesters[1])());
  BOOST_CHECK(InvocationNamesOracle::inputScope(provider, a) == makeFilledBuffer(32, 1));
  BOOST_CHECK(InvocationNamesOracle::inputScope(provider, b) == makeFilledBuffer(32, 2));
  InvocationNamesOracle::retire(provider, a);
  BOOST_CHECK(!current.at(requesters[0])());
  BOOST_CHECK(current.at(requesters[1])());
  BOOST_CHECK(InvocationNamesOracle::inputScope(provider, a).empty());
  BOOST_CHECK(InvocationNamesOracle::inputScope(provider, b) == makeFilledBuffer(32, 2));
  InvocationNamesOracle::complete(provider, requesters[1], config.serviceName, id);
  BOOST_CHECK(!current.at(requesters[1])());
  BOOST_CHECK(InvocationNamesOracle::inputScope(provider, b).empty());
}

BOOST_AUTO_TEST_CASE(SharedInputAndIndependentResults)
{
  auto config = profile();
  config.providerCount = 3;
  config.deferBridgeDelivery = true;
  EnvValue threshold("NDNSF_RESPONSE_LARGE_DATA_THRESHOLD", "1024");
  const auto input = makeFilledBuffer(9201, 0x42);
  const ndn::Buffer discovery{1, 3, 5};
  const std::array<ndn::Buffer, 2> results{makeFilledBuffer(1300, 'a'), makeFilledBuffer(12345, 'b')};
  std::array<int, 3> executions{};
  std::array<int, 3> decisions{};
  std::array<ExternalPayload, 2> inputs;
  std::array<std::string, 2> resultKeys;
  std::vector<ndn::Name> selected;
  size_t delivered = 0;
  bool timedOut = false;
  test::NdnsfIntegrationEnvironment environment(config);
  environment.bootstrap();
  auto& user = environment.user();
  user.setHandlerThreads(0);
  for (size_t i = 0; i < 3; ++i) {
    auto& provider = environment.provider(i);
    InvocationNamesOracle::authorize(user, provider);
    provider.setHandlerThreads(0);
    provider.setAckThreads(0);
    if (i < 2) selected.push_back(provider.getName());
    provider.addService(config.serviceName, ServiceProvider::AckStrategyHandler(
      [&, i](const RequestMessage& request) {
        ++decisions.at(i);
        BOOST_CHECK(!request.getExternalPayload());
        BOOST_CHECK(request.getPayload() == discovery);
        ServiceProvider::AckDecision decision;
        decision.status = i < 2;
        if (i == 1) decision.payload = makeFilledBuffer(12000, 'm');
        return decision;
      }), ServiceProvider::RequestHandler(
      [&, i](const auto& requester, const auto&, const auto& service, const auto& id,
             const RequestMessage& request) {
        ++executions.at(i);
        BOOST_REQUIRE_LT(i, 2);
        BOOST_CHECK(request.hasPayload());
        BOOST_CHECK(request.getPayload() == input);
        BOOST_CHECK(!request.getExternalPayload());
        inputs.at(i) = InvocationNamesOracle::input(environment.provider(i), requester, service, id);
        ResponseMessage response;
        response.setStatus(i == 0);
        if (i == 1) response.setErrorInfo("application rejected");
        auto bytes = results.at(i);
        response.setPayload(bytes, bytes.size());
        return response;
      }), ServiceProvider::ServiceMode::Normal);
  }
  environment.enableProductionIngressForTest();
  const auto ctx = user.prepareServiceRequest(config.serviceName.toUri());
  const auto copy = ctx;
  auto prepared = user.makeRequestWithLargeDataOptimization(ctx,
    std::vector<uint8_t>(input.begin(), input.end()), "image", "application/octet-stream", 1024);
  BOOST_REQUIRE(prepared.success);
  BOOST_CHECK(!prepared.usedLargeDataReference);
  BOOST_CHECK(prepared.largeData.encryptedDataName.empty());
  prepared.requestMessage.setDiscoveryPayload(discovery);
  auto observer = environment.userFace().onSendInterest.connect([&](const ndn::Interest& interest) {
    for (size_t i = 0; i < selected.size(); ++i) {
      const auto prefix = ndn::Name(selected[i]).append("NDNSF").append("LARGE-RESPONSE");
      if (prefix.isPrefixOf(interest.getName()) && resultKeys[i].empty()) {
        BOOST_CHECK(!interest.getCanBePrefix());
        resultKeys[i] = InvocationNamesOracle::resultKey(user, ctx.requestId, selected[i]);
      }
    }
  });
  const auto onTimeout = [&](const ndn::Name&) { timedOut = true; };
  const auto onResult = [&](const ResponseMessage& response) {
    BOOST_CHECK(!response.getExternalPayload());
    BOOST_CHECK(!response.hasAeadEnvelope());
    BOOST_CHECK_EQUAL(response.getAttempt(), 1U);
    BOOST_CHECK(response.getPayload() == results[response.getStatus() ? 0 : 1]);
    if (!response.getStatus()) BOOST_CHECK_EQUAL(response.getErrorInfo(), "application rejected");
    ++delivered;
  };
  auto candidates = selected;
  candidates.push_back(environment.provider(2).getName());
  auto& declining = environment.providerPubSub(2).getSVSync().getCore();
  const auto before = declining.getSeqNo();
  const auto id = user.RequestService(ctx, candidates, prepared.requestMessage, 10000,
                                      onTimeout, onResult, tlv::AllSelected);
  BOOST_REQUIRE_EQUAL(id, ctx.requestId);
  BOOST_CHECK(user.RequestService(copy, prepared.requestMessage, 10000, onTimeout, onResult).empty());
  environment.pumpUntilWithAttributeAuthority([&] { return timedOut || delivered == 2; });
  BOOST_CHECK(!timedOut);
  BOOST_CHECK_EQUAL(delivered, 2);
  BOOST_CHECK_EQUAL(executions[0], 1);
  BOOST_CHECK_EQUAL(executions[1], 1);
  BOOST_CHECK_EQUAL(executions[2], 0);
  BOOST_CHECK_EQUAL(decisions[0], 1);
  BOOST_CHECK_EQUAL(decisions[1], 1);
  BOOST_CHECK_EQUAL(decisions[2], 1);
  BOOST_CHECK_EQUAL(declining.getSeqNo(), before);
  BOOST_CHECK_EQUAL(environment.provider(2).getPendingProviderTokenCountForTesting(), 0U);
  BOOST_CHECK_EQUAL(environment.provider(2).getPendingRequestCountForTesting(), 0U);
  BOOST_REQUIRE(!inputs[0].name.empty());
  BOOST_CHECK(inputs[0].name == inputs[1].name);
  BOOST_CHECK_EQUAL(inputs[0].key.size(), 32);
  BOOST_CHECK(inputs[0].key == inputs[1].key);
  BOOST_CHECK(!resultKeys[0].empty() && !resultKeys[1].empty());
  BOOST_CHECK(resultKeys[0] != resultKeys[1]);
  BOOST_CHECK_EQUAL(user.getPendingCallCount(), 0);
}

BOOST_AUTO_TEST_CASE(SegmentedAckOnlyCompleteAuthenticatedPublicationSelects)
{
  enum class Fault { First, Middle, Missing, OtherSigner };
  for (const auto fault : {Fault::First, Fault::Middle, Fault::Missing, Fault::OtherSigner}) {
    BOOST_TEST_CONTEXT("ACK fault " << static_cast<int>(fault)) {
      auto config = profile();
      config.deferBridgeDelivery = true;
      size_t offers = 0, executions = 0, successes = 0, timeouts = 0;
      std::vector<ndn::Data> attempts;
      std::optional<ndn::Name> publication;
      test::NdnsfIntegrationEnvironment environment(config);
      environment.bootstrap();
      auto& user = environment.user();
      auto& provider = environment.provider();
      InvocationNamesOracle::authorize(user, provider);
      user.setHandlerThreads(0);
      provider.setAckThreads(0);
      provider.setHandlerThreads(0);
      provider.addService(config.serviceName, ServiceProvider::AckStrategyHandler(
        [&](const RequestMessage&) {
          ++offers;
          ServiceProvider::AckDecision decision;
          decision.status = true;
          decision.payload = makeFilledBuffer(21800, 'a');
          return decision;
        }), ServiceProvider::RequestHandler(
        [&](const auto&, const auto&, const auto&, const auto&, const RequestMessage& request) {
          ++executions;
          BOOST_CHECK(!request.hasPayload());
          ResponseMessage result;
          result.setStatus(true);
          return result;
        }), ServiceProvider::ServiceMode::Normal);
      environment.enableProductionIngressForTest();
      const auto before = user.getHybridCryptoCounters().symmetric_decrypt_count.load();
      auto& core = environment.userPubSub().getSVSync().getCore();
      const auto start = core.getSeqNo();
      test::FaultProfile faults;
      faults.dropDataPredicate = [&](const ndn::Data& data) {
        if (data.getContentType() != ndn::tlv::Data) return false;
        ndn::Data inner(data.getContent().blockFromValue());
        const auto& name = inner.getName();
        if (name.size() < 3 || !name[-1].isSegment() || !name[-2].isVersion()) return false;
        const auto base = name.getPrefix(-2);
        if (!parseAckPublicationName(base, config.providerIdentity)) return false;
        if (!publication) publication = base;
        BOOST_CHECK_EQUAL(*publication, base);
        BOOST_REQUIRE(inner.getFinalBlock());
        BOOST_CHECK_GE(inner.getFinalBlock()->toSegment(), 2);
        if (name[-1].toSegment() != (fault == Fault::First ? 0 : 1)) return false;
        attempts.push_back(data);
        if (fault == Fault::OtherSigner) {
          auto changed = data;
          environment.keyChain().sign(inner, ndn::security::signingByIdentity(config.userIdentity));
          changed.setContent(inner.wireEncode());
          environment.keyChain().sign(changed, ndn::security::signingByIdentity(config.providerIdentity));
          boost::asio::post(environment.userFace().getIoContext(), [&environment, changed] {
            environment.userFace().receive(changed);
          });
          return true;
        }
        return fault == Fault::Missing || attempts.size() == 1;
      };
      auto scope = environment.beginRequest("segmented-ack", faults);
      const bool recover = fault == Fault::First || fault == Fault::Middle;
      const auto id = user.RequestService({config.providerIdentity}, config.serviceName,
        RequestMessage(), recover ? 4500 : 950, [&](const auto&) { ++timeouts; },
        [&](const ResponseMessage& result) { BOOST_CHECK(result.getStatus()); ++successes; },
        tlv::FirstResponding);
      BOOST_REQUIRE(!id.empty());
      environment.markRequestPublished(scope);
      environment.pumpUntilWithAttributeAuthority([&] { return successes || timeouts; });
      BOOST_REQUIRE(!attempts.empty());
      BOOST_REQUIRE(publication);
      const auto parsed = parseAckPublicationName(*publication, config.providerIdentity);
      BOOST_REQUIRE(parsed);
      BOOST_CHECK_EQUAL(parsed->requestId, id);
      BOOST_CHECK_EQUAL(offers, 1U);
      BOOST_CHECK_EQUAL(executions, recover ? 1U : 0U);
      BOOST_CHECK_EQUAL(successes, recover ? 1U : 0U);
      BOOST_CHECK_EQUAL(timeouts, recover ? 0U : 1U);
      BOOST_CHECK_EQUAL(core.getSeqNo(), start + (recover ? 2 : 1));
      BOOST_CHECK_EQUAL(user.getHybridCryptoCounters().symmetric_decrypt_count.load() - before,
                        recover ? 2U : 0U);
      if (recover) BOOST_CHECK_GE(attempts.size(), 2U);
      for (const auto& packet : attempts) {
        BOOST_CHECK_EQUAL(packet.getName(), attempts.front().getName());
        BOOST_CHECK(packet.getContent().blockFromValue() ==
                    attempts.front().getContent().blockFromValue());
      }
      environment.userFace().receive(attempts.front());
      const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(30);
      environment.pumpUntil([&] { return std::chrono::steady_clock::now() >= until; });
      BOOST_CHECK_EQUAL(executions, recover ? 1U : 0U);
      BOOST_CHECK_EQUAL(user.getPendingCallCount(), 0U);
      environment.resetRequest(scope);
    }
  }
}

BOOST_AUTO_TEST_CASE(OrdinaryResponseRequiresPublishedSelection)
{
  auto config = profile();
  config.providerCount = 2;
  config.deferBridgeDelivery = true;
  std::promise<void> release;
  auto ready = release.get_future().share();
  std::array<std::atomic<size_t>, 2> executions{};
  size_t deliveries = 0;
  size_t timeouts = 0;
  std::vector<ndn::Name> candidates;
  test::NdnsfIntegrationEnvironment environment(config);
  environment.bootstrap();
  auto& user = environment.user();
  user.setHandlerThreads(0);
  for (size_t i = 0; i < 2; ++i) {
    auto& provider = environment.provider(i);
    candidates.push_back(provider.getName());
    InvocationNamesOracle::authorize(user, provider);
    provider.setAckThreads(0);
    provider.setHandlerThreads(1);
    provider.addService(config.serviceName, ServiceProvider::RequestHandler(
      [&, i](const auto&, const auto&, const auto&, const auto&, const RequestMessage&) {
        ++executions[i];
        ResponseMessage result;
        result.setStatus(ready.wait_for(std::chrono::seconds(4)) == std::future_status::ready);
        result.setPayload(ndn::Buffer{'o', 'k'});
        return result;
      }));
  }
  environment.enableProductionIngressForTest();
  RequestMessage request;
  ndn::Buffer input{'i'};
  request.setPayload(input, input.size());
  const auto id = user.RequestService(candidates, config.serviceName, request, 5000,
    [&](const auto&) { ++timeouts; },
    [&](const ResponseMessage& result) {
      BOOST_CHECK(result.getStatus());
      BOOST_CHECK(result.getPayload() == ndn::Buffer({'o', 'k'}));
      ++deliveries;
    }, tlv::FirstResponding);
  BOOST_REQUIRE(!id.empty());
  environment.pumpUntilWithAttributeAuthority([&] {
    return executions[0].load() || executions[1].load() || timeouts;
  });
  BOOST_REQUIRE_EQUAL(executions[0].load() + executions[1].load(), 1U);
  const size_t chosen = executions[0].load() ? 0 : 1;
  BOOST_REQUIRE_GT(InvocationNamesOracle::committed(user, id), 0U);
  const auto duplicate = InvocationNamesOracle::checkMembers(user, id, candidates[chosen],
                                                           candidates[1 - chosen]);
  BOOST_CHECK_EQUAL(user.getPendingCallCount(), 1U);
  BOOST_CHECK_EQUAL(deliveries, 0U);
  release.set_value();
  environment.pumpUntilWithAttributeAuthority([&] { return deliveries || timeouts; });
  BOOST_CHECK_EQUAL(timeouts, 0U);
  BOOST_CHECK_EQUAL(deliveries, 1U);
  BOOST_CHECK_EQUAL(executions[chosen].load(), 1U);
  BOOST_CHECK_EQUAL(executions[1 - chosen].load(), 0U);
  BOOST_CHECK_EQUAL(user.getPendingCallCount(), 0U);
  BOOST_CHECK(!InvocationNamesOracle::acceptsAfterCompletion(user, id, candidates[chosen],
                                                            duplicate));
}

BOOST_AUTO_TEST_CASE(ReselectionReusesInputAndIgnoresFirstAttemptAfterTimeout)
{
  auto config = profile();
  config.providerCount = 2;
  config.deferBridgeDelivery = true;
  const auto input = makeFilledBuffer(9100, 'i');
  std::vector<ndn::Name> candidates;
  std::array<ExternalPayload, 2> seen;
  std::atomic_size_t started{0}, finished{0};
  std::atomic_bool release{false};
  size_t delivered = 0, timeouts = 0;
  test::NdnsfIntegrationEnvironment environment(config);
  environment.bootstrap();
  auto& user = environment.user();
  user.setHandlerThreads(0);
  user.setResponseRetryOptions({true, 400, 2});
  for (size_t i = 0; i < 2; ++i) {
    auto& provider = environment.provider(i);
    candidates.push_back(provider.getName());
    InvocationNamesOracle::authorize(user, provider);
    provider.setAckThreads(0);
    provider.setHandlerThreads(1);
    provider.addService(config.serviceName, ServiceProvider::RequestHandler(
      [&, i](const auto& requester, const auto&, const auto& service, const auto& id,
             const RequestMessage& request) {
        const auto slot = started.fetch_add(1);
        if (slot >= seen.size()) throw std::runtime_error("extra attempt");
        seen[slot] = InvocationNamesOracle::input(environment.provider(i), requester, service, id);
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(4);
        while (!slot && !release && std::chrono::steady_clock::now() < until)
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
        ResponseMessage response;
        response.setStatus(request.getPayload() == input);
        auto bytes = makeFilledBuffer(slot ? 3 : 9200, slot ? 'b' : 'a');
        response.setPayload(bytes, bytes.size());
        ++finished;
        return response;
      }));
  }
  environment.enableProductionIngressForTest();
  size_t resultFetches = 0;
  auto watcher = environment.userFace().onSendInterest.connect([&](const ndn::Interest& interest) {
    if (interest.getName().toUri().find("/LARGE-RESPONSE/") != std::string::npos)
      ++resultFetches;
  });
  RequestMessage request;
  auto bytes = input;
  request.setPayload(bytes, bytes.size());
  const auto id = user.RequestService(candidates, config.serviceName, request, 5000,
    [&](const auto&) { ++timeouts; }, [&](const ResponseMessage& result) {
      BOOST_CHECK(result.getStatus());
      BOOST_CHECK_EQUAL(result.getAttempt(), 2U);
      BOOST_CHECK(result.getPayload() == makeFilledBuffer(3, 'b'));
      ++delivered;
    }, tlv::FirstResponding);
  BOOST_REQUIRE(!id.empty());
  environment.pumpUntilWithAttributeAuthority([&] { return delivered || timeouts; });
  release = true;
  environment.pumpUntilWithAttributeAuthority([&] { return finished == 2; });
  BOOST_REQUIRE_EQUAL(finished.load(), 2U);
  const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
  environment.pumpUntil([&] { return std::chrono::steady_clock::now() >= until; });
  BOOST_CHECK_EQUAL(started.load(), 2U);
  BOOST_CHECK_EQUAL(delivered, 1U);
  BOOST_CHECK_EQUAL(timeouts, 0U);
  BOOST_CHECK_EQUAL(seen[0].name, seen[1].name);
  BOOST_CHECK(!seen[0].name.empty() && seen[0].key == seen[1].key);
  BOOST_CHECK_EQUAL(resultFetches, 0U);
  BOOST_CHECK_EQUAL(user.getPendingCallCount(), 0U);
}

BOOST_AUTO_TEST_CASE(ConcurrentInvocationsSeparateServiceAndIdAndPreserveEmptyInput)
{
  auto config = profile();
  config.deferBridgeDelivery = true;
  config.serviceName = ndn::Name("/a/b");
  const ndn::Name shorter("/a");
  config.additionalServices = {shorter};
  const std::array<ndn::Name, 2> ids{ndn::Name("/c"), ndn::Name("/b/c")};
  const std::array<ndn::Name, 2> services{config.serviceName, shorter};
  std::vector<ndn::Name> executed, delivered;
  test::NdnsfIntegrationEnvironment environment(config);
  environment.bootstrap();
  auto& user = environment.user();
  auto& provider = environment.provider();
  InvocationNamesOracle::authorize(user, provider);
  provider.setHandlerThreads(0);
  provider.setAckThreads(0);
  user.setHandlerThreads(0);
  for (size_t i = 0; i < services.size(); ++i) {
    provider.addService(services[i], ServiceProvider::RequestHandler(
      [&, i](const auto&, const auto&, const auto& service, const auto& id,
             const RequestMessage& request) {
        BOOST_CHECK_EQUAL(service, services[i]);
        BOOST_CHECK_EQUAL(id, ids[i]);
        BOOST_CHECK_EQUAL(request.hasPayload(), i == 1);
        BOOST_CHECK(request.getPayload().empty());
        executed.push_back(id);
        ResponseMessage result;
        result.setStatus(true);
        return result;
      }));
  }
  environment.enableProductionIngressForTest();
  for (size_t i = 0; i < services.size(); ++i) {
    RequestMessage request;
    if (i == 1) {
      ndn::Buffer empty;
      request.setPayload(empty, 0);
    }
    const auto id = user.RequestService({provider.getName()}, services[i], request, 3000,
      ServiceUser::AckSelectionStrategy::RandomSelection, 5000,
      [](const auto&) { BOOST_FAIL("concurrent invocation expired"); },
      [&, i](const ResponseMessage& response) {
        BOOST_CHECK(response.getStatus());
        delivered.push_back(ids[i]);
      }, ids[i]);
    BOOST_REQUIRE_EQUAL(id, ids[i]);
  }
  environment.pumpUntilWithAttributeAuthority([&] {
    return InvocationNamesOracle::hasOffer(user, ids[0]) &&
           InvocationNamesOracle::hasOffer(user, ids[1]);
  });
  BOOST_REQUIRE_EQUAL(provider.getPendingProviderTokenCountForTesting(), 2U);
  BOOST_CHECK(InvocationNamesOracle::offer(user, ids[0]).getProviderToken() !=
              InvocationNamesOracle::offer(user, ids[1]).getProviderToken());
  // Swap only the Provider credentials at the authenticated plaintext boundary.
  // Rejection must preserve both genuine offers for the reverse-order delivery.
  for (unsigned i : {0U, 1U}) {
    const auto ack = InvocationNamesOracle::offer(user, ids[i]);
    ServiceSelectionMessage swapped;
    swapped.setRequestIDs({ids[i].toUri(ndn::name::UriFormat::CANONICAL)});
    swapped.setAttempt(1);
    swapped.setControllerVersion(ack.getControllerVersion());
    swapped.setPolicyEpoch(ack.getPolicyEpoch());
    swapped.setProviderToken(InvocationNamesOracle::offer(user, ids[1 - i]).getProviderToken());
    const auto wire = swapped.wireEncodeV3();
    provider.OnServiceSelectionMessageDecryptionSuccessCallbackV2(
      user.getName(), provider.getName(), services[i], ids[i], ndn::Buffer(wire.begin(), wire.end()));
    const auto status = provider.getSelectionExecutionStatus(computeSelectionDigest(swapped, true));
    BOOST_REQUIRE(status);
    BOOST_CHECK(status->state == SelectionExecutionState::Rejected);
    BOOST_CHECK_EQUAL(status->message, "provider token mismatch");
    BOOST_CHECK_EQUAL(provider.getPendingProviderTokenCountForTesting(), 2U);
    BOOST_CHECK(executed.empty());
  }
  for (unsigned i : {1U, 0U}) {
    BOOST_REQUIRE(InvocationNamesOracle::closeWindow(user, ids[i]));
    environment.pumpUntilWithAttributeAuthority([&] { return delivered.size() == 2 - i; });
    BOOST_REQUIRE_EQUAL(delivered.size(), 2 - i);
    BOOST_REQUIRE_EQUAL(executed.size(), 2 - i);
    BOOST_CHECK_EQUAL(delivered.back(), ids[i]);
    BOOST_CHECK_EQUAL(executed.back(), ids[i]);
    BOOST_CHECK_EQUAL(provider.getPendingProviderTokenCountForTesting(), i);
  }
}

BOOST_AUTO_TEST_CASE(ActualFourMessageChainKeepsTypedIdAndOriginalRetry)
{ runActualMessageChain(false, false); }

BOOST_AUTO_TEST_CASE(ActualSegmentedSelectionKeepsOriginalWireAndPacketBudget)
{ runActualMessageChain(true, false); }

BOOST_AUTO_TEST_CASE(PostAcceptanceServingFailureKeepsPublishedOriginal)
{ runActualMessageChain(false, true); }

BOOST_AUTO_TEST_SUITE_END()
} // namespace
