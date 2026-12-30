#include "tests/integration-tests/isolated-test-trust.hpp"
#include "tests/unit-tests/encrypted-ack-user.hpp"

#include <ndn-cxx/security/signing-helpers.hpp>
#include <ndn-cxx/security/verification-helpers.hpp>

#include <boost/asio/post.hpp>

#include <functional>
#include <optional>
#include <stdexcept>
#include <vector>

namespace ndn_service_framework::test {

BOOST_AUTO_TEST_SUITE(Spec190AckWindow)

namespace {

class AckWindowUser final : public EncryptedAckUser
{
public:
  using EncryptedAckUser::EncryptedAckUser;
  using ServiceUser::finalizeTimedOutPendingCall;

  void
  markAckDecryptInFlight(const ndn::Name& requestId)
  {
    const auto pending = m_pendingCalls.find(requestId);
    if (pending == m_pendingCalls.end()) {
      throw std::logic_error("missing Spec190 pending collaboration");
    }
    pending->second.ackDecryptsInFlight = 1;
  }

  bool
  hasDeferredAckSelection(const ndn::Name& requestId) const
  {
    return m_pendingCalls.at(requestId).ackSelectionDeferrals != 0;
  }

  bool
  expireAckWindowForTest(const ndn::Name& requestId)
  {
    return handleAckCollectionTimeout(requestId);
  }

  std::string
  closedAckDigest(const ndn::Name& requestId) const
  {
    const auto pending = m_pendingCalls.find(requestId);
    return pending == m_pendingCalls.end() ? std::string() :
                                             pending->second.collaborationAckClosedDigest;
  }

  size_t
  closedAckCount(const ndn::Name& requestId) const
  {
    const auto pending = m_pendingCalls.find(requestId);
    return pending == m_pendingCalls.end() ? 0 :
                                               pending->second.collaborationClosedAcks.size();
  }

  int
  ackTimeoutMs(const ndn::Name& requestId) const
  {
    const auto pending = m_pendingCalls.find(requestId);
    if (pending == m_pendingCalls.end()) {
      throw std::logic_error("missing Spec190 pending collaboration");
    }
    return pending->second.ackTimeoutMs;
  }

  std::pair<uint64_t, uint64_t>
  ackWindowBounds(const ndn::Name& requestId) const
  {
    const auto pending = m_pendingCalls.find(requestId);
    if (pending == m_pendingCalls.end()) {
      throw std::logic_error("missing Spec190 pending collaboration");
    }
    return {pending->second.publishedAtUs,
            pending->second.ackWindowDeadlineUs};
  }

  int
  scheduledTimeoutMs(const ndn::Name& id) const
  {
    const auto& call = m_pendingCalls.at(id);
    return call.requestTimeoutScheduled ? call.timeoutMs : 0;
  }

  uint64_t
  requestDeadline(const ndn::Name& requestId) const
  {
    const auto pending = m_pendingCalls.find(requestId);
    if (pending == m_pendingCalls.end()) {
      throw std::logic_error("missing Spec190 pending collaboration");
    }
    return pending->second.requestDeadlineUs;
  }

  void ingestAckPublication(const ndn::svs::SVSPubSub::SubscriptionData& publication)
  {
    OnRequestAck(publication);
  }

  size_t learnedCount(const ndn::Name& requestId) const
  {
    return m_pendingCalls.at(requestId).learnedAckProviderCountAtPublish;
  }

  size_t ackDecryptsInFlight(const ndn::Name& requestId) const
  {
    const auto pending = m_pendingCalls.find(requestId);
    return pending == m_pendingCalls.end() ? 0 : pending->second.ackDecryptsInFlight;
  }

  bool
  planCommitted(const ndn::Name& requestId) const
  {
    const auto pending = m_pendingCalls.find(requestId);
    return pending != m_pendingCalls.end() && pending->second.collaborationPlanCommitted;
  }

  std::string
  committedDigest(const ndn::Name& requestId) const
  {
    const auto pending = m_pendingCalls.find(requestId);
    return pending == m_pendingCalls.end() ? std::string{} :
      pending->second.collaborationCommittedPlanDigest;
  }
};

struct AckWindowFixture
{
  AckWindowFixture()
    : keyChain("pib-memory:spec190-ack-window",
               "tpm-memory:spec190-ack-window")
    , face(keyChain)
    , requester("/spec190/user")
    , providerA("/spec190/provider/a")
    , providerB("/spec190/provider/b")
    , service("/spec190/service")
    , userCert(makeRsaIdentity(keyChain, requester))
    , authorityCert(makeRsaIdentity(keyChain, "/spec190/authority"))
    , providerACert(makeRsaIdentity(keyChain, providerA))
    , providerBCert(makeRsaIdentity(keyChain, providerB))
    , trust{userCert, authorityCert, providerACert, providerBCert}
    , user(face, "/spec190/group", userCert, authorityCert, trust.schemaPath())
  {
    user.deliverCpParameters(face, keyChain, authorityCert.getIdentity());
    installUserPermissions(user, requester, service, {providerA, providerB});
  }

  ndn::security::KeyChain keyChain;
  ndn::DummyClientFace face;
  ndn::Name requester;
  ndn::Name providerA;
  ndn::Name providerB;
  ndn::Name service;
  ndn::security::Certificate userCert;
  ndn::security::Certificate authorityCert;
  ndn::security::Certificate providerACert;
  ndn::security::Certificate providerBCert;
  IsolatedTestTrust trust;
  AckWindowUser user;
};

AckAuthenticationEvidence
makeValidatedAckEvidence(const ndn::Name& provider)
{
  AckAuthenticationEvidence evidence;
  evidence.signerIdentity = provider.toUri();
  evidence.signerKeyLocator = provider.toUri() + "/KEY/spec190";
  evidence.wireDigest = "sha256:spec190-ack-wire";
  evidence.trustSchemaValidated = true;
  return evidence;
}

struct ControlledClock
{
  explicit ControlledClock(uint64_t initialUs)
    : nowUs(initialUs)
  {
    ServiceUser::setTestClockForUnitTests([this] { return nowUs; });
  }

  ~ControlledClock()
  {
    ServiceUser::setTestClockForUnitTests({});
  }

  uint64_t nowUs;
};

/** A deliberately mechanical policy; admission remains in the production Core. */
class Spec231PlanSelection final : public ParticipantSelectionPolicy
{
public:
  explicit Spec231PlanSelection(ndn::Name overrideProvider = {})
    : m_overrideProvider(std::move(overrideProvider))
  {
  }

  std::vector<SelectedParticipant>
  select(const std::vector<AckCandidate>& candidates,
         const std::vector<CollaborationRoleSpec>& roles) const override
  {
    if (candidates.empty() || roles.empty()) return {};
    const auto& candidate = candidates.front();
    SelectedParticipant selected;
    selected.role = roles.front().role;
    selected.service = roles.front().service;
    selected.provider = m_overrideProvider.empty() ? candidate.providerName : m_overrideProvider;
    selected.assignmentPayload = roles.front().assignmentPayload;
    selected.ack = candidate;
    return {selected};
  }

private:
  ndn::Name m_overrideProvider;
};

class Spec301PlanSelection final : public ParticipantSelectionPolicy
{
public:
  std::vector<SelectedParticipant>
  select(const std::vector<AckCandidate>& candidates,
         const std::vector<CollaborationRoleSpec>& roles) const override
  {
    auto participants = Spec231PlanSelection().select(candidates, roles);
    if (participants.empty()) return {};
    ++calls;
    participants.front().artifactDataName = artifactDataName;
    if (!secondProvider.empty()) {
      auto second = participants.front();
      second.role = roles.at(1).role;
      second.provider = secondProvider;
      participants.push_back(std::move(second));
    }
    if (onSelect) {
      onSelect(calls);
    }
    return participants;
  }

  ndn::Name secondProvider;
  ndn::Name artifactDataName;
  std::function<void(size_t)> onSelect;
  mutable size_t calls = 0;
};

CollaborationPlan
spec231Plan(const ndn::Name& service, ndn::Name overrideProvider = {})
{
  CollaborationPlan plan;
  plan.ackCollectionTimeMs = 1000;
  plan.timeoutMs = 5000;
  CollaborationRoleSpec role;
  role.role = "worker";
  role.service = service;
  role.assignmentPayload = ndn::Buffer{'o', 'p', 'a', 'q', 'u', 'e'};
  plan.roles.push_back(std::move(role));
  plan.participantSelector = std::make_shared<Spec231PlanSelection>(std::move(overrideProvider));
  return plan;
}

/** Deliver authenticated bytes through OnRequestAck, not an invented ACK evidence record. */
void
spec231DeliverAck(AckWindowFixture& fixture, const RequestMessage& request,
                  const ndn::Name& requestId, const ndn::Name& provider,
                  bool corruptAuthenticationTag = false,
                  const ProviderCapabilityOffer* offer = nullptr)
{
  const auto certificate = makeRsaIdentity(fixture.keyChain, provider);
  auto ack = makeSuccessAckForRequest(request, "spec231-token-" + provider.toUri());
  if (offer) {
    ack.setProviderCapabilityOffer(*offer);
  }
  fixture.user.deliverEncryptedAckPublicationForTest(provider, fixture.service, requestId, ack,
    fixture.keyChain, certificate, corruptAuthenticationTag);
}

struct Spec301DeferredFixture : AckWindowFixture
{
  void
  collectAcks(const std::vector<ndn::Name>& providers,
              const std::optional<StreamRequestOptions>& stream = std::nullopt,
              const ProviderCapabilityOffer* offer = nullptr)
  {
    closure.reset();
    user.setRequestPublisher(
      [this] (const auto&, const auto&, const auto&, const auto&,
              const RequestMessage& request, size_t) { published = request; });
    id = user.BeginCollaborationWithProviders(service, ndn::Buffer{1}, 1000, 5000,
      [this] (const CollaborationAckClosure& value) { closure = value; },
      [] (const ResponseMessage&) {}, [] (const ndn::Name&) {}, {},
      [count = providers.size()] (const auto& candidates) { return candidates.size() == count; },
      {}, stream, {}, {}, {}, providers);
    BOOST_REQUIRE(!id.empty());
    for (const auto& provider : providers) {
      spec231DeliverAck(*this, published, id, provider, false, offer);
    }
    pumpFace(face, ndn::time::milliseconds(50));
    BOOST_REQUIRE(closure.has_value());
    BOOST_REQUIRE_EQUAL(closure->candidates.size(), providers.size());
  }

  RequestMessage published;
  ndn::Name id;
  std::optional<CollaborationAckClosure> closure;
};

struct Spec301AdmissionFixture : Spec301DeferredFixture
{
  void
  checkAdmission(const CollaborationPlan& rejected, const std::string& reason,
                 const CollaborationPlan& accepted, const SelectedParticipant& worker)
  {
    std::vector<ndn::Buffer> publications;
    user.setLocalPublicationHandler([&] (const auto&, const ndn::Buffer& wire) {
      publications.push_back(wire);
    });
    const auto digest = closure->digest;
    BOOST_CHECK_EXCEPTION(user.CommitCollaborationPlan(id, digest, rejected),
      std::invalid_argument, [&] (const auto& e) { return e.what() == reason; });
    BOOST_REQUIRE(!user.planCommitted(id));
    BOOST_CHECK(user.committedDigest(id).empty());
    BOOST_CHECK_EQUAL(user.closedAckDigest(id), digest);
    BOOST_CHECK_EQUAL(user.requestDeadline(id), closure->requestDeadlineUs);
    BOOST_CHECK(user.getSelectionPublishedProviders(id).empty());
    BOOST_REQUIRE(publications.empty());

    BOOST_REQUIRE(user.CommitCollaborationPlan(id, digest, accepted));
    BOOST_REQUIRE(user.planCommitted(id));
    BOOST_REQUIRE_EQUAL(publications.size(), 1U);
    ServiceSelectionMessage selection;
    BOOST_REQUIRE(selection.WireDecode(ndn::Block(publications.front())));
    BOOST_REQUIRE_EQUAL(selection.getProviderEntries().size(), 1U);
    const auto& entry = selection.getProviderEntries().front();
    BOOST_CHECK_EQUAL(entry.providerName, worker.provider);
    CollaborationAssignmentEnvelope envelope;
    BOOST_REQUIRE(decodeCollaborationAssignmentEnvelope(entry.assignmentPayload, envelope));
    BOOST_CHECK_EQUAL(envelope.role, worker.role);
    BOOST_CHECK(envelope.opaquePayload == worker.assignmentPayload);
    BOOST_REQUIRE(user.CommitCollaborationPlan(id, digest, accepted));
    BOOST_CHECK_EQUAL(publications.size(), 1U);
    BOOST_CHECK(user.CancelCollaboration(id));
    user.setLocalPublicationHandler({});
  }

  void
  checkMissingEndpoint(const std::string& producer, const std::string& consumer)
  {
    ControlledClock clock(10'000'000);
    collectAcks({providerA, providerB});
    auto plan = spec231Plan(service);
    auto reader = plan.roles.front();
    reader.role = "reader";
    reader.minProviders = 0;
    plan.roles.push_back(reader);
    const auto worker = Spec231PlanSelection().select(closure->candidates, plan.roles).at(0);
    plan.setSelectedParticipants({worker});
    plan.dependencies.push_back({{producer}, {consumer}, "frame", ndn::Name("/frame"), true});
    auto optional = plan;
    optional.dependencies.front().required = false;
    checkAdmission(plan, "invalid collaboration plan: missing dependency role reader for scope frame",
                   optional, worker);
  }
};

struct Spec301ReplacementFixture : AckWindowFixture
{
  void
  start(CollaborationAckCoverageHandler coverage)
  {
    user.setRequestPublisher(
      [this] (const auto&, const auto&, const auto&, const auto&,
              const RequestMessage& request, size_t) { published = request; });
    id = user.BeginCollaborationWithProviders(service, ndn::Buffer{1}, 1000, 5000,
      [this] (const CollaborationAckClosure&) { ++originalClosures; },
      [] (const ResponseMessage&) {}, [] (const ndn::Name&) {}, {}, std::move(coverage),
      {}, std::nullopt, {}, {}, {}, {providerA});
    BOOST_REQUIRE(!id.empty());
  }

  void
  replace()
  {
    // Keep the same service, request ID, creation time and publication time.
    if (!user.CancelCollaboration(id)) {
      return;
    }
    replacement = user.BeginCollaborationWithProviders(service, ndn::Buffer{2}, 1000, 5000,
      [this] (const CollaborationAckClosure& value) { closures.push_back(value); },
      [] (const ResponseMessage&) {}, [] (const ndn::Name&) {}, id,
      [this] (const auto& candidates) {
        ++replacementCoverage;
        return !candidates.empty();
      },
      {}, std::nullopt, {}, {}, {}, {providerB});
  }

  void
  checkReplacement()
  {
    BOOST_REQUIRE_EQUAL(replacement, id);
    BOOST_REQUIRE_EQUAL(user.getPendingCallCount(), 1U);
    BOOST_CHECK_EQUAL(originalClosures, 0U);
    BOOST_CHECK_EQUAL(replacementCoverage, 0U);
    BOOST_CHECK_EQUAL(user.getPendingRequestAckCount(id), 0U);
    BOOST_CHECK(user.closedAckDigest(id).empty());
    BOOST_REQUIRE(closures.empty());

    spec231DeliverAck(*this, published, id, providerB);
    pumpFace(face, ndn::time::milliseconds(30));
    BOOST_CHECK_EQUAL(originalClosures, 0U);
    BOOST_CHECK_EQUAL(replacementCoverage, 1U);
    BOOST_REQUIRE_EQUAL(closures.size(), 1U);
    BOOST_REQUIRE_EQUAL(closures.front().candidates.size(), 1U);
    BOOST_CHECK_EQUAL(closures.front().candidates.front().providerName, providerB);
    BOOST_CHECK(user.CancelCollaboration(id));
  }

  ControlledClock clock{10'000'000};
  RequestMessage published;
  ndn::Name id;
  ndn::Name replacement;
  size_t originalClosures = 0;
  size_t replacementCoverage = 0;
  std::vector<CollaborationAckClosure> closures;
};

/** Seed the per-service recent-ACK count through the production offer path. */
void
seedLearnedAckProvider(AckWindowFixture& fixture, ControlledClock& clock,
                           RequestMessage& published, const ndn::Name& provider)
{
  fixture.user.setRequestPublisher(
    [&] (const auto&, const auto&, const auto&, const auto&,
         const RequestMessage& request, size_t) { published = request; });
  const auto id = fixture.user.RequestService({provider}, fixture.service, {}, 250,
    ServiceUser::AckCandidatesHandler(
      [] (const auto&) { return std::vector<AckSelectionCandidate>{}; }),
    2000, [] (const auto&) {}, [] (const auto&) {});
  BOOST_REQUIRE(!id.empty());
  spec231DeliverAck(fixture, published, id, provider);
  pumpFace(fixture.face, ndn::time::milliseconds(30));
  clock.nowUs = fixture.user.ackWindowBounds(id).second;
  fixture.user.expireAckWindowForTest(id);
}

} // namespace

BOOST_AUTO_TEST_CASE(CollaborationAssignmentCarriesWideScopeKeySet)
{
  CollaborationAssignmentEnvelope assignment;
  assignment.role = "/vae/rank-0";
  assignment.opaquePayload = ndn::Buffer{0x41};
  const ndn::Buffer key(HybridMessageCrypto::MESSAGE_KEY_SIZE);
  for (size_t i = 0; i < 1307; ++i) {
    assignment.scopeKeys.emplace("vae/edge-" + std::to_string(i), key);
  }

  const auto wire = encodeCollaborationAssignmentEnvelope(assignment);
  BOOST_REQUIRE_GT(wire.size(), 64U * 1024);
  CollaborationAssignmentEnvelope decoded;
  BOOST_REQUIRE(decodeCollaborationAssignmentEnvelope(wire, decoded));
  BOOST_CHECK(decoded.scopeKeys == assignment.scopeKeys);
  BOOST_CHECK(decoded.opaquePayload == assignment.opaquePayload);

  for (size_t i = 1307; i < 2400; ++i) {
    assignment.scopeKeys.emplace("vae/edge-" + std::to_string(i), key);
  }
  const auto isScopeKeyLimit = [] (const std::exception& error) {
    return std::string(error.what()) == "collaboration assignment scope-key set exceeds bounds";
  };
  BOOST_CHECK_EXCEPTION(encodeCollaborationAssignmentEnvelope(assignment), std::invalid_argument,
                        isScopeKeyLimit);

  ndn::Block oversized(tlv::CollaborationAssignmentEnvelopeType);
  const ndn::Buffer oversizedKeys(128U * 1024 + 1);
  oversized.push_back(ndn::makeBinaryBlock(tlv::CollaborationScopeKeysType, oversizedKeys));
  oversized.encode();
  BOOST_CHECK_EXCEPTION(decodeCollaborationAssignmentEnvelope(
    ndn::Buffer(oversized.begin(), oversized.end()), decoded), std::runtime_error, isScopeKeyLimit);
}

BOOST_FIXTURE_TEST_CASE(Spec231PlanRejectsInvalidCommitWithoutSelection, AckWindowFixture)
{
  RequestMessage published;
  ndn::Name selectionRequest;
  std::vector<ServiceSelectionMessage> selections;
  user.setLocalPublicationHandler([&] (const ndn::Name& name, const ndn::Buffer& wire) {
    BOOST_REQUIRE(name == makeServiceSelectionNameV2(requester, providerA, service,
                                                     selectionRequest));
    ServiceSelectionMessage selection;
    BOOST_REQUIRE(selection.WireDecode(ndn::Block(wire)));
    BOOST_REQUIRE_EQUAL(selection.getProviderEntries().size(), 1U);
    const auto& entry = selection.getProviderEntries().front();
    BOOST_CHECK_EQUAL(entry.providerName, providerA);
    CollaborationAssignmentEnvelope assignment;
    BOOST_REQUIRE(decodeCollaborationAssignmentEnvelope(entry.assignmentPayload, assignment));
    BOOST_CHECK_EQUAL(assignment.role, "worker");
    BOOST_CHECK(assignment.opaquePayload == spec231Plan(service).roles.front().assignmentPayload);
    selections.push_back(std::move(selection));
  });
  user.setRequestPublisher(
    [&] (const ndn::Name&, const ndn::Name&, const std::vector<ndn::Name>&,
         const ndn::Name&, const RequestMessage& request, size_t) { published = request; });
  std::optional<CollaborationAckClosure> closure;
  const auto id = user.BeginCollaborationWithProviders(service, ndn::Buffer{1}, 1000, 5000,
    [&] (const CollaborationAckClosure& value) { closure = value; },
    [] (const ResponseMessage&) {}, [] (const ndn::Name&) {}, {},
    [] (const std::vector<AckCandidate>& candidates) { return !candidates.empty(); },
    {}, std::nullopt, {}, {}, {}, {providerA});
  selectionRequest = id;
  const auto uncommitted = [&] {
    BOOST_CHECK(!user.planCommitted(id));
    BOOST_CHECK(user.getSelectedProvider(id).empty());
    BOOST_CHECK(user.getSelectionPublishedProviders(id).empty());
    BOOST_CHECK(selections.empty());
  };
  BOOST_CHECK_THROW(user.CommitCollaborationPlan(id, "not-closed", spec231Plan(service)),
                    std::logic_error);
  uncommitted();
  spec231DeliverAck(*this, published, id, providerA);
  pumpFace(face, ndn::time::milliseconds(30));
  BOOST_REQUIRE(closure.has_value());
  BOOST_REQUIRE_EQUAL(closure->candidates.size(), 1U);
  BOOST_CHECK(closure->candidates.front().authenticationEvidence.trustSchemaValidated);
  BOOST_CHECK_THROW(user.CommitCollaborationPlan(id, "wrong", spec231Plan(service)),
                    std::invalid_argument);
  uncommitted();
  BOOST_CHECK_THROW(user.CommitCollaborationPlan(id, closure->digest,
                    spec231Plan(service, providerB)), std::invalid_argument);
  uncommitted();
  auto missingRole = spec231Plan(service);
  auto secondRole = missingRole.roles.front();
  secondRole.role = "missing";
  missingRole.roles.push_back(secondRole);
  BOOST_CHECK_THROW(user.CommitCollaborationPlan(id, closure->digest, missingRole),
                    std::invalid_argument);
  uncommitted();
  auto missingDependency = spec231Plan(service);
  missingDependency.dependencies.push_back({{"missing"}, {"worker"}, "input", ndn::Name("/input"), true});
  BOOST_CHECK_THROW(user.CommitCollaborationPlan(id, closure->digest, missingDependency),
                    std::invalid_argument);
  uncommitted();
  auto changedDeadline = spec231Plan(service);
  ++changedDeadline.timeoutMs;
  BOOST_CHECK_THROW(user.CommitCollaborationPlan(id, closure->digest, changedDeadline),
                    std::invalid_argument);
  uncommitted();
  BOOST_REQUIRE(user.CommitCollaborationPlan(id, closure->digest, spec231Plan(service)));
  BOOST_REQUIRE_EQUAL(selections.size(), 1U);
  BOOST_REQUIRE(user.planCommitted(id));
  const auto digest = user.committedDigest(id);
  const auto selected = user.getSelectionPublishedProviders(id);
  BOOST_REQUIRE_EQUAL(selected.size(), 1U);
  BOOST_REQUIRE(!digest.empty());
  BOOST_CHECK_EQUAL(user.getSelectedProvider(id), providerA);
  BOOST_REQUIRE(user.CommitCollaborationPlan(id, closure->digest, spec231Plan(service)));
  BOOST_CHECK_EQUAL(selections.size(), 1U);
  BOOST_CHECK_EQUAL(user.committedDigest(id), digest);
  BOOST_CHECK(user.getSelectionPublishedProviders(id) == selected);
  auto conflict = spec231Plan(service);
  conflict.roles.front().assignmentPayload.push_back('x');
  BOOST_CHECK_THROW(user.CommitCollaborationPlan(id, closure->digest, conflict), std::logic_error);
  BOOST_CHECK_EQUAL(selections.size(), 1U);
  BOOST_CHECK_EQUAL(user.committedDigest(id), digest);
  BOOST_CHECK(user.CancelCollaboration(id));
}

BOOST_FIXTURE_TEST_CASE(Spec301PreplannedRejectsPartialSelection, AckWindowFixture)
{
  ControlledClock clock(10'000'000);
  RequestMessage published;
  user.setRequestPublisher(
    [&] (const auto&, const auto&, const auto&, const auto&,
         const RequestMessage& request, size_t) { published = request; });
  size_t publications = 0;
  user.setLocalPublicationHandler([&] (const auto&, const auto&) { ++publications; });
  auto plan = spec231Plan(service);
  auto secondRole = plan.roles.front();
  secondRole.role = "collector";
  plan.roles.push_back(secondRole);
  auto policy = std::make_shared<Spec301PlanSelection>();
  policy->secondProvider = providerB;
  plan.participantSelector = policy;
  const auto id = user.RequestCollaboration(service, ndn::Buffer{1}, plan,
    [] (const ResponseMessage&) {}, [] (const ndn::Name&) {});
  BOOST_REQUIRE(!id.empty());
  spec231DeliverAck(*this, published, id, providerA);
  pumpFace(face, ndn::time::milliseconds(50));
  // A alone must not satisfy early coverage or authorize even A's assignment.
  BOOST_CHECK_EQUAL(policy->calls, 1U);
  BOOST_CHECK_EQUAL(publications, 0U);
  clock.nowUs = user.ackWindowBounds(id).second;
  user.expireAckWindowForTest(id);
  BOOST_CHECK_EQUAL(policy->calls, 2U);
  BOOST_CHECK_EQUAL(publications, 0U);
  BOOST_CHECK(user.getSelectedProvider(id).empty());
  BOOST_CHECK(user.getSelectionPublishedProviders(id).empty());
  BOOST_CHECK(user.CancelCollaboration(id));
}

BOOST_FIXTURE_TEST_CASE(Spec301EarlyPolicyExceptionAllowsFinalSelection, AckWindowFixture)
{
  ControlledClock clock(10'000'000);
  RequestMessage published;
  user.setRequestPublisher(
    [&] (const auto&, const auto&, const auto&, const auto&,
         const RequestMessage& request, size_t) { published = request; });
  size_t publications = 0;
  user.setLocalPublicationHandler([&] (const auto&, const auto&) { ++publications; });
  auto plan = spec231Plan(service);
  auto policy = std::make_shared<Spec301PlanSelection>();
  policy->onSelect = [] (size_t call) {
    if (call == 1) throw std::runtime_error("temporary policy failure");
  };
  plan.participantSelector = policy;
  const auto id = user.RequestCollaboration(service, ndn::Buffer{1}, plan,
    [] (const ResponseMessage&) {}, [] (const ndn::Name&) {});
  BOOST_REQUIRE(!id.empty());
  spec231DeliverAck(*this, published, id, providerA);
  pumpFace(face, ndn::time::milliseconds(50));
  BOOST_REQUIRE_EQUAL(policy->calls, 1U);
  BOOST_CHECK_EQUAL(publications, 0U);
  clock.nowUs = user.ackWindowBounds(id).second;
  BOOST_REQUIRE(user.expireAckWindowForTest(id));
  BOOST_CHECK_EQUAL(user.getSelectedProvider(id), providerA);
  BOOST_CHECK_EQUAL(publications, 1U);
  BOOST_CHECK(user.CancelCollaboration(id));
}

BOOST_FIXTURE_TEST_CASE(Spec301DeferredArtifactRootBindsCommit, Spec301DeferredFixture)
{
  std::vector<ndn::Name> roots;
  user.setLocalPublicationHandler([&] (const auto&, const ndn::Buffer& wire) {
    ServiceSelectionMessage selection;
    BOOST_REQUIRE(selection.WireDecode(ndn::Block(wire)));
    BOOST_REQUIRE_EQUAL(selection.getProviderEntries().size(), 1U);
    const auto& entry = selection.getProviderEntries().front();
    CollaborationAssignmentEnvelope assignment;
    BOOST_REQUIRE(decodeCollaborationAssignmentEnvelope(entry.assignmentPayload, assignment));
    roots.push_back(assignment.artifactDataName);
  });
  collectAcks({providerA});
  auto plan = spec231Plan(service);
  auto policy = std::make_shared<Spec301PlanSelection>();
  policy->artifactDataName = ndn::Name(requester).append("artifact").appendVersion(1);
  plan.participantSelector = policy;
  BOOST_REQUIRE(user.CommitCollaborationPlan(id, closure->digest, plan));
  const auto digest = user.committedDigest(id);
  BOOST_REQUIRE(!digest.empty());
  BOOST_REQUIRE_EQUAL(roots.size(), 1U);
  BOOST_CHECK_EQUAL(roots.front(), policy->artifactDataName);
  BOOST_REQUIRE(user.CommitCollaborationPlan(id, closure->digest, plan));
  BOOST_CHECK_EQUAL(roots.size(), 1U);
  policy->artifactDataName = ndn::Name(requester).append("artifact").appendVersion(2);
  BOOST_CHECK_THROW(user.CommitCollaborationPlan(id, closure->digest, plan), std::logic_error);
  BOOST_CHECK_EQUAL(roots.size(), 1U);
  BOOST_CHECK_EQUAL(user.committedDigest(id), digest);
  BOOST_CHECK(user.CancelCollaboration(id));
}

BOOST_FIXTURE_TEST_CASE(Spec301PreplannedSelectorCanCancel, AckWindowFixture)
{
  ControlledClock clock(10'000'000);
  RequestMessage published;
  user.setRequestPublisher(
    [&] (const auto&, const auto&, const auto&, const auto&,
         const RequestMessage& request, size_t) { published = request; });
  size_t publications = 0;
  user.setLocalPublicationHandler([&] (const auto&, const auto&) { ++publications; });
  for (const size_t cancelAt : {1U, 2U}) {
    BOOST_TEST_CONTEXT("cancel in selector call " << cancelAt) {
      ndn::Name id;
      bool cancelled = false;
      auto policy = std::make_shared<Spec301PlanSelection>();
      policy->onSelect = [&] (size_t call) {
        if (call != cancelAt) {
          throw std::runtime_error("defer to the ACK deadline");
        }
        cancelled = user.CancelCollaboration(id);
      };
      auto plan = spec231Plan(service);
      plan.participantSelector = policy;
      id = user.RequestCollaboration(service, ndn::Buffer{1}, std::move(plan),
        [] (const ResponseMessage&) {}, [] (const ndn::Name&) {});
      BOOST_REQUIRE(!id.empty());
      spec231DeliverAck(*this, published, id, providerA);
      pumpFace(face, ndn::time::milliseconds(50));
      if (cancelAt == 2) {
        clock.nowUs = user.ackWindowBounds(id).second;
        BOOST_CHECK(!user.expireAckWindowForTest(id));
      }
      BOOST_CHECK(cancelled);
      BOOST_CHECK_EQUAL(policy->calls, cancelAt);
      BOOST_CHECK_EQUAL(publications, 0U);
      BOOST_CHECK_EQUAL(user.getPendingCallCount(), 0U);
    }
  }
}

BOOST_FIXTURE_TEST_CASE(Spec301CommitRechecksLivenessAfterSelector, Spec301DeferredFixture)
{
  ControlledClock clock(10'000'000);
  size_t publications = 0;
  user.setLocalPublicationHandler([&] (const auto&, const auto&) { ++publications; });
  for (const bool cancel : {true, false}) {
    BOOST_TEST_CONTEXT((cancel ? "cancel in selector" : "deadline during selector")) {
      collectAcks({providerA});
      auto plan = spec231Plan(service);
      auto policy = std::make_shared<Spec301PlanSelection>();
      policy->onSelect = [&] (size_t) {
        if (cancel) {
          BOOST_CHECK(user.CancelCollaboration(id));
        }
        else {
          clock.nowUs = user.requestDeadline(id);
        }
      };
      plan.participantSelector = policy;
      BOOST_CHECK_THROW(user.CommitCollaborationPlan(id, closure->digest, plan), std::runtime_error);
      BOOST_CHECK_EQUAL(policy->calls, 1U);
      BOOST_CHECK_EQUAL(publications, 0U);
      BOOST_CHECK(!user.planCommitted(id));
      if (!cancel) user.CancelCollaboration(id);
      BOOST_CHECK_EQUAL(user.getPendingCallCount(), 0U);
    }
  }
}

BOOST_FIXTURE_TEST_CASE(Spec301CancellationKeepsReplacementCall, Spec301DeferredFixture)
{
  using State = ServiceUser::RequestLifecycleState;
  ControlledClock clock(10'000'000);
  user.setLocalPublicationHandler([] (const auto&, const auto&) {});
  for (const auto target : {State::SELECTION_PUBLISHED, State::PROVIDER_SELECTED}) {
    collectAcks({providerA});
    bool replaced = false;
    user.setRequestLifecycleCallback([&](const auto& event) {
      if (event.state != target || event.requestId != id || replaced) {
        return;
      }
      BOOST_REQUIRE(user.CancelCollaboration(id));
      // A new invocation can start in the same clock tick. Cleanup belonging
      // to the first commit must never cancel the replacement.
      const auto next = user.BeginCollaboration(service, ndn::Buffer{2}, 1000, 5000,
        [] (const CollaborationAckClosure&) {}, [] (const ResponseMessage&) {},
        [] (const ndn::Name&) {}, id);
      replaced = next == id;
    });
    BOOST_CHECK_THROW(user.CommitCollaborationPlan(id, closure->digest, spec231Plan(service)),
                      std::runtime_error);
    user.setRequestLifecycleCallback({});
    BOOST_REQUIRE(replaced);
    pumpFace(face, ndn::time::milliseconds(20));
    BOOST_REQUIRE_EQUAL(user.getPendingCallCount(), 1U);
    BOOST_CHECK(!user.planCommitted(id));
    BOOST_CHECK(user.CancelCollaboration(id));
  }
}

BOOST_FIXTURE_TEST_CASE(Spec301MissingConsumer, Spec301AdmissionFixture)
{
  checkMissingEndpoint("worker", "reader");
}

BOOST_FIXTURE_TEST_CASE(Spec301MissingProducer, Spec301AdmissionFixture)
{
  checkMissingEndpoint("reader", "worker");
}

BOOST_FIXTURE_TEST_CASE(Spec301ChangedSlotCount, Spec301AdmissionFixture)
{
  ControlledClock clock(10'000'000);
  ProviderCapabilityOffer offer;
  offer.setField("availableSlots", "2");
  collectAcks({providerA}, std::nullopt, &offer);
  auto plan = spec231Plan(service);
  const auto worker = Spec231PlanSelection().select(closure->candidates, plan.roles).at(0);
  plan.setSelectedParticipants({worker});

  // Change only the selector's copy. Keep both tokens and the real closure digest.
  auto changed = worker;
  auto slots = worker.ack.ack.getProviderCapabilityOffer();
  BOOST_REQUIRE_EQUAL(slots.getField("availableSlots"), "2");
  slots.setField("availableSlots", "3");
  changed.ack.ack.setProviderCapabilityOffer(slots);
  BOOST_REQUIRE(!(changed.ack.ack.WireEncode() == worker.ack.ack.WireEncode()));
  auto restored = changed.ack.ack;
  slots.setField("availableSlots", "2");
  restored.setProviderCapabilityOffer(slots);
  BOOST_REQUIRE(restored.WireEncode() == worker.ack.ack.WireEncode());
  auto substituted = plan;
  substituted.setSelectedParticipants({changed});
  checkAdmission(substituted, "collaboration plan selected outside ACK_CLOSED", plan, worker);
}

BOOST_FIXTURE_TEST_CASE(Spec301DependencyScopeAdmission, Spec301DeferredFixture)
{
  std::map<ndn::Name, CollaborationAssignmentEnvelope> received;
  size_t publications = 0;
  user.setLocalPublicationHandler([&] (const auto&, const ndn::Buffer& wire) {
    ++publications;
    ServiceSelectionMessage selection;
    BOOST_REQUIRE(selection.WireDecode(ndn::Block(wire)));
    BOOST_REQUIRE_EQUAL(selection.getProviderEntries().size(), 1U);
    const auto& entry = selection.getProviderEntries().front();
    BOOST_REQUIRE(decodeCollaborationAssignmentEnvelope(
      entry.assignmentPayload, received[entry.providerName]));
  });
  collectAcks({providerA, providerB});
  auto plan = spec231Plan(service);
  auto reader = plan.roles.front();
  reader.role = "reader";
  reader.minProviders = 0;
  plan.roles.push_back(reader);
  auto producer = Spec231PlanSelection().select(closure->candidates, plan.roles).at(0);
  auto consumer = producer;
  consumer.role = reader.role;
  consumer.ack = closure->candidates.back();
  consumer.provider = consumer.ack.providerName;
  BOOST_REQUIRE_NE(producer.provider, consumer.provider);
  plan.dependencies.push_back({{"worker"}, {"reader"}, "frame", ndn::Name("/frame"), true});
  plan.setSelectedParticipants({producer, consumer});
  const auto reject = [&] (const CollaborationPlan& proposed) {
    BOOST_CHECK_THROW(user.CommitCollaborationPlan(id, closure->digest, proposed),
                      std::invalid_argument);
    BOOST_REQUIRE(!user.planCommitted(id));
    BOOST_REQUIRE_EQUAL(publications, 0U);
  };
  auto missing = plan;
  missing.setSelectedParticipants({producer});
  reject(missing); // Optional role, but the dependency requires it.
  auto partial = plan;
  partial.keyScopes.push_back({"frame", {"worker"}});
  reject(partial); // Do not silently add the excluded consumer.
  auto unknown = plan;
  unknown.keyScopes.push_back({"control", {"typo"}});
  reject(unknown);
  auto duplicate = plan;
  duplicate.keyScopes = {{"frame", {"worker", "reader"}}, {"frame", {"worker"}}};
  reject(duplicate);

  // A required role-only dependency adds no second scope. A feedback
  // edge is legal and may use the same material in the other direction.
  plan.dependencies.push_back({{"reader"}, {"worker"}, "frame", ndn::Name("/ack"), true});
  plan.dependencies.push_back({{"worker"}, {"reader"}, {}, ndn::Name("/manifest"), true});
  plan.keyScopes.push_back({"control", {"reader"}});
  const std::string ref = "scopeKeyData.frame=/user/frame-key;";
  plan.sharedAssignmentMetadata = ndn::Buffer(ref.begin(), ref.end());
  BOOST_REQUIRE(user.CommitCollaborationPlan(id, closure->digest, plan));
  BOOST_REQUIRE_EQUAL(received.size(), 2U);
  const auto& a = received.at(producer.provider);
  const auto& b = received.at(consumer.provider);
  BOOST_CHECK_EQUAL(a.scopeKeys.size(), 1U);
  BOOST_CHECK_EQUAL(b.scopeKeys.size(), 2U);
  BOOST_CHECK(b.scopeKeys.count("control"));
  BOOST_CHECK(a.scopeKeys.at("frame") == b.scopeKeys.at("frame"));
  BOOST_CHECK_EQUAL(a.scopeKeyDataNames.at("frame"), ndn::Name("/user/frame-key"));
  BOOST_CHECK_EQUAL(b.scopeKeyDataNames.at("frame"), ndn::Name("/user/frame-key"));
  BOOST_CHECK(user.CommitCollaborationPlan(id, closure->digest, plan));
  BOOST_CHECK_EQUAL(publications, 2U);
  BOOST_CHECK(user.CancelCollaboration(id));
}

BOOST_FIXTURE_TEST_CASE(Spec301StreamRequiresOneSelectedTerminal, Spec301DeferredFixture)
{
  size_t publications = 0;
  user.setLocalPublicationHandler([&] (const auto&, const auto&) { ++publications; });
  collectAcks({providerA, providerB}, StreamRequestOptions{});
  auto plan = spec231Plan(service);
  auto& terminal = plan.roles.front();
  terminal.terminalResponseOwner = true;
  terminal.minProviders = 0;
  terminal.maxProviders = 2;
  auto a = Spec231PlanSelection().select(closure->candidates, plan.roles).at(0);
  auto b = a;
  b.ack = closure->candidates.back();
  b.provider = b.ack.providerName;
  BOOST_REQUIRE(a.provider != b.provider);
  plan.setSelectedParticipants({a, b});
  BOOST_CHECK_THROW(user.CommitCollaborationPlan(id, closure->digest, plan), std::invalid_argument);
  auto helper = terminal;
  helper.role = "helper";
  helper.terminalResponseOwner = false;
  plan.roles.push_back(helper);
  a.role = helper.role;
  plan.setSelectedParticipants({a});
  BOOST_CHECK_THROW(user.CommitCollaborationPlan(id, closure->digest, plan), std::invalid_argument);
  BOOST_CHECK(!user.planCommitted(id));
  BOOST_CHECK_EQUAL(publications, 0U);
  BOOST_CHECK(user.CancelCollaboration(id));
}

BOOST_FIXTURE_TEST_CASE(Spec301FrozenAssignmentsValidateBeforeCommit, Spec301DeferredFixture)
{
  std::vector<ndn::Buffer> publishedAssignments;
  user.setLocalPublicationHandler([&] (const auto&, const ndn::Buffer& wire) {
    ServiceSelectionMessage selection;
    BOOST_REQUIRE(selection.WireDecode(ndn::Block(wire)));
    BOOST_REQUIRE_EQUAL(selection.getProviderEntries().size(), 1U);
    const auto& entry = selection.getProviderEntries().front();
    BOOST_CHECK_EQUAL(entry.providerName, providerA);
    publishedAssignments.push_back(entry.assignmentPayload);
  });
  collectAcks({providerA});
  auto plan = spec231Plan(service);
  const auto worker = Spec231PlanSelection().select(closure->candidates, plan.roles).at(0);
  const auto reject = [&] (CollaborationPlan proposed,
                           std::vector<SelectedParticipant> participants) {
    proposed.setSelectedParticipants(std::move(participants));
    BOOST_CHECK_THROW(user.CommitCollaborationPlan(id, closure->digest, proposed),
                      std::invalid_argument);
    BOOST_CHECK(!user.planCommitted(id));
    BOOST_CHECK(user.getSelectionPublishedProviders(id).empty());
    BOOST_CHECK(publishedAssignments.empty());
  };
  auto optional = plan;
  optional.roles.front().minProviders = 0;
  reject(optional, {});
  auto needsPair = plan;
  needsPair.roles.front().minProviders = needsPair.roles.front().maxProviders = 2;
  reject(needsPair, {worker, worker});
  auto collector = worker;
  collector.role = "collector";
  reject(plan, {worker, collector});
  auto wrongService = plan;
  wrongService.roles.front().service = ndn::Name("/spec190/other");
  reject(wrongService, {worker});
  auto changed = worker;
  ProviderCapabilityOffer offer;
  offer.setField("collaborationInputProfiles", "data-admission-v1");
  changed.ack.ack.setProviderCapabilityOffer(offer);
  BOOST_REQUIRE(!(changed.ack.ack.WireEncode() == worker.ack.ack.WireEncode()));
  reject(plan, {changed});

  // Two roles on A need one Selection carrying both exact assignments.
  auto second = plan.roles.front();
  second.role = collector.role;
  plan.roles.push_back(second);
  collector.assignmentPayload = ndn::Buffer{'c'};
  std::vector<SelectedParticipant> selected{worker, collector};
  plan.setSelectedParticipants(selected);
  selected.clear();
  BOOST_REQUIRE(user.CommitCollaborationPlan(id, closure->digest, plan));
  BOOST_REQUIRE(user.CommitCollaborationPlan(id, closure->digest, plan));
  BOOST_REQUIRE_EQUAL(publishedAssignments.size(), 1U);
  const auto items = decodeOpaqueAssignmentSet(publishedAssignments.front());
  BOOST_REQUIRE_EQUAL(items.size(), 2U);
  CollaborationAssignmentEnvelope envelope;
  BOOST_REQUIRE(decodeCollaborationAssignmentEnvelope(items[0], envelope));
  BOOST_CHECK_EQUAL(envelope.role, worker.role);
  BOOST_CHECK(envelope.opaquePayload == worker.assignmentPayload);
  BOOST_REQUIRE(decodeCollaborationAssignmentEnvelope(items[1], envelope));
  BOOST_CHECK_EQUAL(envelope.role, collector.role);
  BOOST_CHECK(envelope.opaquePayload == collector.assignmentPayload);
  BOOST_CHECK(user.CancelCollaboration(id));
}

BOOST_FIXTURE_TEST_CASE(DeferredCommitRejectsSubstitutedUnofferedProvider, AckWindowFixture)
{
  RequestMessage published;
  user.setRequestPublisher(
    [&] (const auto&, const auto&, const auto&, const auto&, const RequestMessage& request, size_t) {
      published = request;
    });
  ndn::Name active;
  size_t selections = 0;
  user.setLocalPublicationHandler([&] (const ndn::Name& name, const ndn::Buffer& wire) {
    ++selections;
    BOOST_REQUIRE(name == makeServiceSelectionNameV2(requester, providerA, service, active));
    ServiceSelectionMessage selection;
    BOOST_REQUIRE(selection.WireDecode(ndn::Block(wire)));
    BOOST_REQUIRE_EQUAL(selection.getProviderEntries().size(), 1U);
    BOOST_CHECK_EQUAL(selection.getProviderEntries().front().providerName, providerA);
  });

  std::optional<CollaborationAckClosure> closure;
  const auto collectA = [&] {
    closure.reset();
    active = user.BeginCollaborationWithProviders(
      service, ndn::Buffer{1}, 1000, 5000,
      [&] (const CollaborationAckClosure& value) { closure = value; },
      [] (const ResponseMessage&) {}, [] (const ndn::Name&) {}, {},
      [] (const std::vector<AckCandidate>& candidates) { return !candidates.empty(); },
      {}, std::nullopt, {}, {}, {}, {providerA, providerB});
    BOOST_REQUIRE(!active.empty());
    spec231DeliverAck(*this, published, active, providerA);
    pumpFace(face, ndn::time::milliseconds(50));
    BOOST_REQUIRE(closure.has_value());
    BOOST_REQUIRE_EQUAL(closure->requestId, active);
    BOOST_REQUIRE_EQUAL(closure->candidates.size(), 1U);
    BOOST_REQUIRE_EQUAL(closure->candidates.front().providerName, providerA);
    BOOST_REQUIRE(closure->candidates.front().authenticationEvidence.trustSchemaValidated);
    BOOST_REQUIRE_EQUAL(user.ackDecryptsInFlight(active), 0U);
    BOOST_REQUIRE(!user.planCommitted(active));
    BOOST_REQUIRE_EQUAL(selections, 0U);
  };

  collectA();
  const auto invalidId = active;
  BOOST_CHECK_EXCEPTION(
    user.CommitCollaborationPlan(invalidId, closure->digest, spec231Plan(service, providerB)),
    std::invalid_argument, [] (const std::exception& error) {
      return std::string(error.what()) == "collaboration plan selected outside ACK_CLOSED";
    });
  BOOST_CHECK(!user.planCommitted(invalidId));
  BOOST_CHECK(user.getSelectedProvider(invalidId).empty());
  BOOST_CHECK(user.getSelectionPublishedProviders(invalidId).empty());
  BOOST_CHECK(user.committedDigest(invalidId).empty());
  BOOST_CHECK_EQUAL(selections, 0U);

  const auto firstDigest = closure->digest;
  collectA();
  BOOST_REQUIRE(active != invalidId);
  // Same service, payload and authenticated provider. Only this request's closure may commit.
  BOOST_REQUIRE(!firstDigest.empty());
  BOOST_REQUIRE(closure->digest != firstDigest);
  BOOST_CHECK_EXCEPTION(
    user.CommitCollaborationPlan(active, firstDigest, spec231Plan(service)),
    std::invalid_argument, [] (const std::exception& error) {
      return std::string(error.what()) == "collaboration ACK_CLOSED digest mismatch";
    });
  BOOST_CHECK(!user.planCommitted(active));
  BOOST_CHECK(user.committedDigest(active).empty());
  BOOST_CHECK(user.getSelectedProvider(active).empty());
  BOOST_CHECK(user.getSelectionPublishedProviders(active).empty());
  BOOST_CHECK_EQUAL(selections, 0U);

  BOOST_REQUIRE(user.CommitCollaborationPlan(active, closure->digest, spec231Plan(service)));
  BOOST_CHECK_EQUAL(selections, 1U);
  BOOST_CHECK(user.planCommitted(active));
  BOOST_CHECK_EQUAL(user.getSelectedProvider(active), providerA);
  BOOST_CHECK_EQUAL(user.getSelectionPublishedProviders(active).size(), 1U);
  BOOST_CHECK(!user.committedDigest(active).empty());
  BOOST_CHECK(user.getSelectionPublishedProviders(invalidId).empty());
  BOOST_CHECK(user.CancelCollaboration(invalidId));
  BOOST_CHECK(user.CancelCollaboration(active));
}

BOOST_FIXTURE_TEST_CASE(DeferredCommitDistinguishesOffersWithSameIdAndDeadline, AckWindowFixture)
{
  ControlledClock clock(10'000'000);
  const ndn::Name id("/same-offer-id");
  RequestMessage published;
  user.setRequestPublisher(
    [&] (const auto&, const auto&, const auto&, const auto&, const RequestMessage& request, size_t) {
      published = request;
    });
  size_t selections = 0;
  user.setLocalPublicationHandler([&] (const ndn::Name& name, const ndn::Buffer&) {
    ++selections;
    BOOST_CHECK(name == makeServiceSelectionNameV2(requester, providerA, service, id));
  });

  std::optional<CollaborationAckClosure> closure;
  const auto collect = [&] {
    closure.reset();
    const auto active = user.BeginCollaborationWithProviders(
      service, ndn::Buffer{1}, 1000, 5000,
      [&] (const CollaborationAckClosure& value) { closure = value; },
      [] (const ResponseMessage&) {}, [] (const ndn::Name&) {}, id,
      [] (const auto& candidates) { return !candidates.empty(); },
      {}, std::nullopt, {}, {}, {}, {providerA});
    BOOST_REQUIRE_EQUAL(active, id);
    spec231DeliverAck(*this, published, id, providerA);
    pumpFace(face, ndn::time::milliseconds(50));
    BOOST_REQUIRE(closure.has_value());
    BOOST_REQUIRE_EQUAL(closure->requestId, id);
    BOOST_REQUIRE_EQUAL(closure->candidates.size(), 1U);
    BOOST_REQUIRE_EQUAL(closure->candidates.front().providerName, providerA);
    BOOST_REQUIRE(!closure->digest.empty());
  };

  collect();
  const auto first = *closure;
  BOOST_REQUIRE(user.CancelCollaboration(id));
  collect();
  BOOST_REQUIRE_GT(first.requestDeadlineUs, clock.nowUs);
  BOOST_REQUIRE_EQUAL(first.requestDeadlineUs, closure->requestDeadlineUs);
  // Both offers came through admission. Compare copies to isolate the echoed user token.
  auto normalized = first.candidates.front().ack;
  const auto& current = closure->candidates.front().ack;
  BOOST_REQUIRE(normalized.getUserToken() != current.getUserToken());
  normalized.setUserToken(current.getUserToken());
  BOOST_REQUIRE(normalized.WireEncode() == current.WireEncode());
  BOOST_REQUIRE(first.digest != closure->digest);

  const auto plan = spec231Plan(service);
  BOOST_CHECK_EXCEPTION(user.CommitCollaborationPlan(id, first.digest, plan),
    std::invalid_argument, [] (const std::exception& e) {
      return std::string(e.what()) == "collaboration ACK_CLOSED digest mismatch";
    });
  BOOST_CHECK(!user.planCommitted(id));
  BOOST_CHECK(user.committedDigest(id).empty());
  BOOST_CHECK(user.getSelectionPublishedProviders(id).empty());
  BOOST_CHECK_EQUAL(selections, 0U);
  BOOST_REQUIRE(user.CommitCollaborationPlan(id, closure->digest, plan));
  BOOST_CHECK_EQUAL(user.getSelectedProvider(id), providerA);
  BOOST_CHECK_EQUAL(selections, 1U);
  BOOST_CHECK(user.CancelCollaboration(id));
}

BOOST_FIXTURE_TEST_CASE(CustomAckCollectionUsesLearnedProvidersAndDeadline, AckWindowFixture)
{
  ControlledClock clock(10'000'000);
  RequestMessage published;
  user.setRequestPublisher(
    [&] (const auto&, const auto&, const auto&, const auto&, const RequestMessage& request, size_t) {
      published = request;
    });
  size_t decisions = 0;
  uint64_t decidedAt = 0;
  std::vector<AckCandidate> offers;
  const auto observe = [&] (size_t learned, const std::vector<ndn::Name>& arrivals, bool early) {
    const auto before = decisions;
    const auto id = user.RequestService({providerA, providerB}, service, {}, 250,
      ServiceUser::AckCandidatesHandler([&] (const auto& candidates) {
        ++decisions;
        decidedAt = clock.nowUs;
        offers = candidates;
        return std::vector<AckSelectionCandidate>{};
      }), 2000, [] (const auto&) {}, [] (const auto&) {});
    BOOST_REQUIRE(!id.empty());
    const auto [publishedAt, deadline] = user.ackWindowBounds(id);
    BOOST_REQUIRE_EQUAL(deadline - publishedAt, 250000U);
    BOOST_REQUIRE_EQUAL(user.scheduledTimeoutMs(id), 2000);
    BOOST_REQUIRE_EQUAL(user.learnedCount(id), learned);
    for (const auto& provider : arrivals) {
      BOOST_REQUIRE_EQUAL(decisions, before);
      clock.nowUs += 50000;
      spec231DeliverAck(*this, published, id, provider);
      pumpFace(face, ndn::time::milliseconds(30));
      BOOST_REQUIRE_EQUAL(user.ackDecryptsInFlight(id), 0U);
    }
    BOOST_REQUIRE_EQUAL(decisions, before + (early ? 1 : 0));
    const auto expected = early ? clock.nowUs : deadline;
    clock.nowUs = deadline;
    user.expireAckWindowForTest(id);
    BOOST_REQUIRE_EQUAL(decisions, before + 1);
    BOOST_CHECK_EQUAL(decidedAt, expected);
    BOOST_CHECK(user.getSelectionPublishedProviders(id).empty());
    BOOST_REQUIRE_EQUAL(offers.size(), arrivals.size());
    for (size_t i = 0; i < arrivals.size(); ++i) {
      BOOST_CHECK_EQUAL(offers[i].providerName, arrivals[i]);
      BOOST_CHECK_EQUAL(offers[i].serviceName, service);
      BOOST_CHECK_EQUAL(offers[i].requestId, id);
      BOOST_CHECK(offers[i].ack.getStatus());
      BOOST_CHECK(offers[i].authenticationEvidence.trustSchemaValidated);
    }
    user.expireAckWindowForTest(id);
    BOOST_CHECK_EQUAL(decisions, before + 1);
  };

  // One recent provider sets a count, not a requirement that the same identity reply.
  observe(0, {providerA}, false);
  observe(1, {providerA}, true);
  observe(1, {providerB}, true);
  observe(2, {providerA}, false);
  observe(2, {providerA, providerB}, true);
  observe(2, {}, false);
}

BOOST_FIXTURE_TEST_CASE(CustomCoverageFalseKeepsLearnedOfferWindowOpen, AckWindowFixture)
{
  ControlledClock clock(10'000'000);
  RequestMessage published;
  seedLearnedAckProvider(*this, clock, published, providerA);

  size_t decisions = 0;
  size_t coverageCalls = 0;
  std::vector<size_t> coverageSizes;
  user.setRequestPublisher(
    [&] (const auto&, const auto&, const auto&, const auto&,
         const RequestMessage& request, size_t) { published = request; });
  const auto id = user.RequestService({providerA, providerB}, service, {}, 250,
    ServiceUser::AckCandidatesHandler([&] (const auto&) {
      ++decisions;
      return std::vector<AckSelectionCandidate>{};
    }),
    ndn_service_framework::CollaborationAckCoverageHandler(
      [&] (const std::vector<AckCandidate>& candidates) {
        ++coverageCalls;
        coverageSizes.push_back(candidates.size());
        return false;
      }),
    2000, [] (const auto&) {}, [] (const auto&) {});
  BOOST_REQUIRE(!id.empty());
  BOOST_REQUIRE_EQUAL(user.learnedCount(id), 1U);
  const auto [publishedAt, deadline] = user.ackWindowBounds(id);
  BOOST_REQUIRE_EQUAL(deadline - publishedAt, 250000U);

  clock.nowUs += 50000;
  spec231DeliverAck(*this, published, id, providerA);
  pumpFace(face, ndn::time::milliseconds(30));
  BOOST_REQUIRE_EQUAL(coverageCalls, 1U);
  BOOST_REQUIRE_EQUAL(coverageSizes.front(), 1U);
  BOOST_CHECK_EQUAL(decisions, 0U);
  BOOST_CHECK(user.getSelectionPublishedProviders(id).empty());

  clock.nowUs = deadline;
  BOOST_CHECK(!user.expireAckWindowForTest(id));
  BOOST_CHECK_EQUAL(decisions, 1U);

  // A late offer and a repeated deadline must not reopen the decision.
  clock.nowUs = deadline + 1000;
  spec231DeliverAck(*this, published, id, providerB);
  pumpFace(face, ndn::time::milliseconds(30));
  user.expireAckWindowForTest(id);
  BOOST_CHECK_EQUAL(decisions, 1U);
  BOOST_CHECK_EQUAL(coverageCalls, 1U);
  BOOST_CHECK(user.getSelectionPublishedProviders(id).empty());
}

BOOST_FIXTURE_TEST_CASE(CustomCoverageExceptionUsesDeadline, AckWindowFixture)
{
  ControlledClock clock(10'000'000);
  RequestMessage published;
  seedLearnedAckProvider(*this, clock, published, providerA);

  size_t decisions = 0;
  size_t coverageCalls = 0;
  user.setRequestPublisher(
    [&] (const auto&, const auto&, const auto&, const auto&,
         const RequestMessage& request, size_t) { published = request; });
  const auto id = user.RequestService({providerA, providerB}, service, {}, 250,
    ServiceUser::AckCandidatesHandler([&] (const auto&) {
      ++decisions;
      return std::vector<AckSelectionCandidate>{};
    }),
    ndn_service_framework::CollaborationAckCoverageHandler(
      [&] (const std::vector<AckCandidate>&) -> bool {
        ++coverageCalls;
        throw std::runtime_error("coverage unavailable");
      }),
    2000, [] (const auto&) {}, [] (const auto&) {});
  BOOST_REQUIRE(!id.empty());
  BOOST_REQUIRE_EQUAL(user.learnedCount(id), 1U);
  const auto deadline = user.ackWindowBounds(id).second;

  clock.nowUs += 50000;
  spec231DeliverAck(*this, published, id, providerA);
  pumpFace(face, ndn::time::milliseconds(30));
  BOOST_REQUIRE_EQUAL(coverageCalls, 1U);
  BOOST_CHECK_EQUAL(decisions, 0U);
  BOOST_CHECK(user.getSelectionPublishedProviders(id).empty());

  clock.nowUs = deadline;
  BOOST_CHECK(!user.expireAckWindowForTest(id));
  BOOST_CHECK_EQUAL(decisions, 1U);
  user.expireAckWindowForTest(id);
  BOOST_CHECK_EQUAL(decisions, 1U);
}

BOOST_FIXTURE_TEST_CASE(CustomCoverageTrueClosesBeforeDeadline, AckWindowFixture)
{
  ControlledClock clock(10'000'000);
  RequestMessage published;
  seedLearnedAckProvider(*this, clock, published, providerA);

  size_t decisions = 0;
  size_t coverageCalls = 0;
  uint64_t decidedAt = 0;
  std::vector<AckCandidate> offers;
  user.setRequestPublisher(
    [&] (const auto&, const auto&, const auto&, const auto&,
         const RequestMessage& request, size_t) { published = request; });
  const auto id = user.RequestService({providerA, providerB}, service, {}, 250,
    ServiceUser::AckCandidatesHandler([&] (const auto& candidates) {
      ++decisions;
      decidedAt = clock.nowUs;
      offers = candidates;
      return std::vector<AckSelectionCandidate>{};
    }),
    ndn_service_framework::CollaborationAckCoverageHandler(
      [&] (const std::vector<AckCandidate>& candidates) {
        ++coverageCalls;
        return !candidates.empty();
      }),
    2000, [] (const auto&) {}, [] (const auto&) {});
  BOOST_REQUIRE(!id.empty());
  const auto deadline = user.ackWindowBounds(id).second;

  clock.nowUs += 50000;
  spec231DeliverAck(*this, published, id, providerA);
  pumpFace(face, ndn::time::milliseconds(30));
  BOOST_REQUIRE_EQUAL(coverageCalls, 1U);
  BOOST_REQUIRE_EQUAL(decisions, 1U);
  BOOST_CHECK_LT(decidedAt, deadline);
  BOOST_REQUIRE_EQUAL(offers.size(), 1U);
  BOOST_CHECK_EQUAL(offers.front().providerName, providerA);

  // A later valid offer cannot make a second custom decision.
  clock.nowUs = deadline - 100000;
  spec231DeliverAck(*this, published, id, providerB);
  pumpFace(face, ndn::time::milliseconds(30));
  clock.nowUs = deadline;
  user.expireAckWindowForTest(id);
  BOOST_CHECK_EQUAL(decisions, 1U);
  BOOST_CHECK_EQUAL(coverageCalls, 1U);
  BOOST_CHECK(user.getSelectionPublishedProviders(id).empty());
}

BOOST_FIXTURE_TEST_CASE(CustomCoverageTrueDrainsInFlightBeforeOneDecision, AckWindowFixture)
{
  ControlledClock clock(10'000'000);
  RequestMessage published;
  seedLearnedAckProvider(*this, clock, published, providerA);

  size_t decisions = 0;
  size_t coverageCalls = 0;
  std::vector<AckCandidate> offers;
  user.setRequestPublisher(
    [&] (const auto&, const auto&, const auto&, const auto&,
         const RequestMessage& request, size_t) { published = request; });
  const auto id = user.RequestService({providerA, providerB}, service, {}, 250,
    ServiceUser::AckCandidatesHandler([&] (const auto& candidates) {
      ++decisions;
      offers = candidates;
      return std::vector<AckSelectionCandidate>{};
    }),
    ndn_service_framework::CollaborationAckCoverageHandler(
      [&] (const std::vector<AckCandidate>& candidates) {
        ++coverageCalls;
        return !candidates.empty();
      }),
    2000, [] (const auto&) {}, [] (const auto&) {});
  BOOST_REQUIRE(!id.empty());
  const auto deadline = user.ackWindowBounds(id).second;

  clock.nowUs += 50000;
  spec231DeliverAck(*this, published, id, providerA);
  spec231DeliverAck(*this, published, id, providerB);
  BOOST_REQUIRE_EQUAL(user.ackDecryptsInFlight(id), 2U);
  BOOST_CHECK_EQUAL(decisions, 0U);
  pumpFace(face, ndn::time::milliseconds(30));
  BOOST_REQUIRE_EQUAL(user.ackDecryptsInFlight(id), 0U);
  BOOST_REQUIRE_EQUAL(decisions, 1U);
  BOOST_CHECK_LT(clock.nowUs, deadline);
  BOOST_REQUIRE_EQUAL(coverageCalls, 1U);
  BOOST_REQUIRE_EQUAL(offers.size(), 2U);
  const auto offered = [&offers] (const ndn::Name& provider) {
    return std::any_of(offers.begin(), offers.end(),
      [&provider] (const AckCandidate& candidate) {
        return candidate.providerName == provider;
      });
  };
  BOOST_CHECK(offered(providerA));
  BOOST_CHECK(offered(providerB));

  clock.nowUs = deadline;
  user.expireAckWindowForTest(id);
  BOOST_CHECK_EQUAL(decisions, 1U);
  BOOST_CHECK(user.getSelectionPublishedProviders(id).empty());
}

BOOST_FIXTURE_TEST_CASE(CustomCoverageRejectsMissingCandidateHandler, AckWindowFixture)
{
  size_t coverageCalls = 0;
  const auto id = user.RequestService({providerA}, service, {}, 250,
    ServiceUser::AckCandidatesHandler(),
    ndn_service_framework::CollaborationAckCoverageHandler(
      [&] (const std::vector<AckCandidate>&) {
        ++coverageCalls;
        return true;
      }),
    2000, [] (const auto&) {}, [] (const auto&) {});
  BOOST_CHECK(id.empty());
  BOOST_CHECK_EQUAL(coverageCalls, 0U);
  BOOST_CHECK_EQUAL(user.getPendingCallCount(), 0U);
}

BOOST_FIXTURE_TEST_CASE(CustomCoverageReevaluatesAfterNegativeAck, AckWindowFixture)
{
  ControlledClock clock(10'000'000);
  RequestMessage published;
  user.setRequestPublisher(
    [&] (const auto&, const auto&, const auto&, const auto&,
         const RequestMessage& request, size_t) { published = request; });
  size_t decisions = 0;
  size_t coverageCalls = 0;
  uint64_t decidedAt = 0;
  std::vector<AckCandidate> offers;
  const auto id = user.RequestService({providerA, providerB}, service, {}, 250,
    ServiceUser::AckCandidatesHandler([&] (const auto& candidates) {
      ++decisions;
      decidedAt = clock.nowUs;
      offers = candidates;
      return std::vector<AckSelectionCandidate>{};
    }),
    ndn_service_framework::CollaborationAckCoverageHandler(
      [&] (const std::vector<AckCandidate>& candidates) {
        ++coverageCalls;
        const auto positiveB = std::any_of(candidates.begin(), candidates.end(),
          [&] (const AckCandidate& candidate) {
            return candidate.providerName == providerB && candidate.ack.getStatus();
          });
        const auto negativeA = std::any_of(candidates.begin(), candidates.end(),
          [&] (const AckCandidate& candidate) {
            return candidate.providerName == providerA && !candidate.ack.getStatus();
          });
        return positiveB && negativeA;
      }),
    2000, [] (const auto&) {}, [] (const auto&) {});
  BOOST_REQUIRE(!id.empty());
  const auto deadline = user.ackWindowBounds(id).second;

  clock.nowUs += 50000;
  spec231DeliverAck(*this, published, id, providerB);
  pumpFace(face, ndn::time::milliseconds(30));
  BOOST_REQUIRE_EQUAL(coverageCalls, 1U);
  BOOST_CHECK_EQUAL(decisions, 0U);

  auto negativeAck = makeSuccessAckForRequest(published, "token-negative-a");
  negativeAck.setStatus(false);
  negativeAck.setMessage("MODEL_UNAVAILABLE");
  BOOST_REQUIRE(user.handleRequestAckByName(
    makeRequestAckNameV2(providerA, requester, service, id), negativeAck,
    makeValidatedAckEvidence(providerA)));
  BOOST_CHECK_EQUAL(coverageCalls, 2U);
  BOOST_REQUIRE_EQUAL(decisions, 1U);
  BOOST_CHECK_LT(decidedAt, deadline);
  BOOST_REQUIRE_EQUAL(offers.size(), 2U);
  BOOST_CHECK(user.getSelectionPublishedProviders(id).empty());
}

BOOST_FIXTURE_TEST_CASE(CollaborationAckMatchedCancelStopsAckProcessing, AckWindowFixture)
{
  ControlledClock clock(10'000'000);
  RequestMessage published;
  user.setRequestPublisher(
    [&] (const auto&, const auto&, const auto&, const auto&,
         const RequestMessage& request, size_t) { published = request; });
  std::optional<CollaborationAckClosure> closure;
  size_t selections = 0;
  size_t coverageCalls = 0;
  user.setLocalPublicationHandler(
    [&] (const ndn::Name&, const ndn::Buffer&) { ++selections; });
  ndn::Name active;
  bool cancelled = false;
  user.setRequestLifecycleCallback(
    [&] (const ServiceUser::RequestLifecycleStatus& status) {
      if (!cancelled &&
          status.state == ServiceUser::RequestLifecycleState::ACK_MATCHED &&
          status.requestId == active) {
        cancelled = user.CancelCollaboration(status.requestId);
      }
    });
  active = user.BeginCollaborationWithProviders(
    service, ndn::Buffer{1}, 1000, 5000,
    [&] (const CollaborationAckClosure& value) { closure = value; },
    [] (const ResponseMessage&) {}, [] (const ndn::Name&) {}, {},
    [&] (const std::vector<AckCandidate>&) {
      ++coverageCalls;
      return true;
    },
    {}, std::nullopt, {}, {}, {}, {providerA});
  BOOST_REQUIRE(!active.empty());
  spec231DeliverAck(*this, published, active, providerA);
  pumpFace(face, ndn::time::milliseconds(30));
  BOOST_CHECK(cancelled);
  BOOST_CHECK(!closure.has_value());
  BOOST_CHECK_EQUAL(coverageCalls, 0U);
  BOOST_CHECK_EQUAL(selections, 0U);
  BOOST_CHECK_EQUAL(user.getPendingCallCount(), 0U);
  user.setRequestLifecycleCallback({});
}

BOOST_FIXTURE_TEST_CASE(CollaborationCoverageCancelStopsAckProcessing, AckWindowFixture)
{
  ControlledClock clock(10'000'000);
  RequestMessage published;
  user.setRequestPublisher(
    [&] (const auto&, const auto&, const auto&, const auto&,
         const RequestMessage& request, size_t) { published = request; });
  std::optional<CollaborationAckClosure> closure;
  size_t selections = 0;
  user.setLocalPublicationHandler(
    [&] (const ndn::Name&, const ndn::Buffer&) { ++selections; });
  ndn::Name active;
  bool cancelled = false;
  const auto id = user.BeginCollaborationWithProviders(
    service, ndn::Buffer{1}, 1000, 5000,
    [&] (const CollaborationAckClosure& value) { closure = value; },
    [] (const ResponseMessage&) {}, [] (const ndn::Name&) {}, {},
    [&] (const std::vector<AckCandidate>&) {
      cancelled = user.CancelCollaboration(active);
      return true;
    },
    {}, std::nullopt, {}, {}, {}, {providerA});
  BOOST_REQUIRE(!id.empty());
  active = id;
  spec231DeliverAck(*this, published, active, providerA);
  pumpFace(face, ndn::time::milliseconds(30));
  BOOST_CHECK(cancelled);
  BOOST_CHECK(!closure.has_value());
  BOOST_CHECK_EQUAL(selections, 0U);
  BOOST_CHECK_EQUAL(user.getPendingCallCount(), 0U);
}

BOOST_FIXTURE_TEST_CASE(Spec301AckMatchedKeepsReplacementWindow, Spec301ReplacementFixture)
{
  start([] (const auto&) { return true; });
  user.setRequestLifecycleCallback([this] (const auto& event) {
    if (event.state == ServiceUser::RequestLifecycleState::ACK_MATCHED && event.requestId == id) {
      replace();
    }
  });
  spec231DeliverAck(*this, published, id, providerA);
  pumpFace(face, ndn::time::milliseconds(30));
  user.setRequestLifecycleCallback({});
  checkReplacement();
}

BOOST_FIXTURE_TEST_CASE(Spec301CoverageKeepsReplacementWindow, Spec301ReplacementFixture)
{
  start([this] (const auto&) {
    replace();
    return true;
  });
  spec231DeliverAck(*this, published, id, providerA);
  pumpFace(face, ndn::time::milliseconds(30));
  checkReplacement();
}

BOOST_FIXTURE_TEST_CASE(Spec301DeferredTimerKeepsReplacementWindow, Spec301ReplacementFixture)
{
  start([] (const auto&) { return true; });
  // One other decrypt keeps early coverage waiting on the 20 ms retry.
  user.markAckDecryptInFlight(id);
  spec231DeliverAck(*this, published, id, providerA);
  pumpFace(face, ndn::time::milliseconds(30));
  BOOST_REQUIRE_EQUAL(user.ackDecryptsInFlight(id), 1U);
  BOOST_REQUIRE(user.hasDeferredAckSelection(id));
  replace();
  pumpFace(face, ndn::time::milliseconds(50));
  checkReplacement();
}

BOOST_FIXTURE_TEST_CASE(Spec301QueuedAckKeepsSameProviderWindow, Spec301ReplacementFixture)
{
  for (bool corrupt : {false, true}) {
    BOOST_TEST_CONTEXT("old ACK authentication failure " << corrupt) {
      closures.clear();
      start({});
      spec231DeliverAck(*this, published, id, providerA, corrupt);
      BOOST_REQUIRE_EQUAL(user.ackDecryptsInFlight(id), 1U);
      BOOST_REQUIRE(user.CancelCollaboration(id));
      replacement = user.BeginCollaborationWithProviders(service, ndn::Buffer{2}, 1000, 5000,
        [this] (const CollaborationAckClosure& value) { closures.push_back(value); },
        [] (const ResponseMessage&) {}, [] (const ndn::Name&) {}, id, {},
        {}, std::nullopt, {}, {}, {}, {providerA});
      BOOST_REQUIRE_EQUAL(replacement, id);

      // Both requests name A. Its new ACK must keep the replacement
      // window open until its own authenticated completion reaches the Face.
      const auto deliverNew = [this] {
        const auto ack = makeSuccessAckForRequest(published, "replacement-offer");
        user.deliverEncryptedAckPublicationForTest(providerA, service, id, ack,
                                                   keyChain, providerACert);
        BOOST_REQUIRE_EQUAL(user.ackDecryptsInFlight(id), 1U);
        clock.nowUs = user.ackWindowBounds(id).second;
        BOOST_CHECK(!user.expireAckWindowForTest(id));
        BOOST_REQUIRE(closures.empty());
      };
      // Authentication failures take an extra trip through the Face queue.
      // In either order the old completion runs before the new one.
      if (corrupt) {
        boost::asio::post(face.getIoContext(), deliverNew);
      }
      else {
        deliverNew();
      }
      pumpFace(face, ndn::time::milliseconds(50));
      BOOST_CHECK_EQUAL(originalClosures, 0U);
      BOOST_CHECK_EQUAL(user.ackDecryptsInFlight(id), 0U);
      BOOST_REQUIRE_EQUAL(closures.size(), 1U);
      BOOST_REQUIRE_EQUAL(closures.front().candidates.size(), 1U);
      const auto& only = closures.front().candidates.front();
      BOOST_CHECK_EQUAL(only.providerName, providerA);
      BOOST_CHECK_EQUAL(only.ack.getProviderToken(), "replacement-offer");
      BOOST_REQUIRE(user.CancelCollaboration(id));
    }
  }
}

BOOST_FIXTURE_TEST_CASE(CustomEmptyDecisionReleasesAdmission, AckWindowFixture)
{
  ControlledClock clock(10'000'000);
  ServiceUser::AdaptiveAdmissionOptions options;
  options.initialWindow = options.maxWindow = options.hardInflightLimit = 1;
  user.setAdaptiveAdmissionControl(options);
  std::vector<ndn::Name> published;
  RequestMessage request;
  user.setRequestPublisher(
    [&] (const auto& id, const auto&, const auto&, const auto&, const auto& value, size_t) {
      published.push_back(id);
      request = value;
    });
  std::vector<ndn::Name> timeouts;
  const auto timeout = [&] (const auto& id) { timeouts.push_back(id); };
  const auto response = [] (const auto&) { BOOST_FAIL("unexpected response"); };
  std::vector<size_t> offerCounts;
  const auto submit = [&] {
    return user.RequestService({providerA, providerB}, service, {}, 250,
      ServiceUser::AckCandidatesHandler([&] (const auto& offers) {
        offerCounts.push_back(offers.size());
        return std::vector<AckSelectionCandidate>{};
      }), 2000, timeout, response);
  };
  const auto first = submit();
  const auto second = submit();
  BOOST_REQUIRE_EQUAL(published.size(), 1U);
  BOOST_REQUIRE_EQUAL(published.front(), first);
  BOOST_REQUIRE_EQUAL(user.getAdaptiveAdmissionQueueDepth(), 1U);
  const auto firstRequest = request;

  // With no offers the selector still makes a final decision.
  clock.nowUs = user.ackWindowBounds(first).second;
  BOOST_CHECK(!user.expireAckWindowForTest(first));
  BOOST_REQUIRE_EQUAL(offerCounts.size(), 1U);
  BOOST_CHECK_EQUAL(offerCounts.front(), 0U);
  BOOST_REQUIRE_EQUAL(published.size(), 2U);
  BOOST_CHECK_EQUAL(published.back(), second);
  BOOST_CHECK_EQUAL(user.getAdaptiveAdmissionQueueDepth(), 0U);
  BOOST_CHECK_EQUAL(user.getAdaptiveAdmissionInflight(), 1U);
  BOOST_CHECK_EQUAL(user.scheduledTimeoutMs(first), 2000);
  BOOST_CHECK(timeouts.empty());

  const auto third = user.RequestService({providerA, providerB}, service, {}, 250,
    ServiceUser::AckSelectionStrategy::RandomSelection, 5000, timeout, response);
  spec231DeliverAck(*this, firstRequest, first, providerB);
  BOOST_CHECK(!user.expireAckWindowForTest(first));
  BOOST_REQUIRE_EQUAL(published.size(), 2U);
  BOOST_CHECK(user.getSelectionPublishedProviders(first).empty());

  // A positive offer may still be filtered out. Wait for authentication first.
  spec231DeliverAck(*this, request, second, providerA);
  BOOST_REQUIRE_EQUAL(user.ackDecryptsInFlight(second), 1U);
  clock.nowUs = user.ackWindowBounds(second).second;
  BOOST_CHECK(!user.expireAckWindowForTest(second));
  BOOST_CHECK_EQUAL(published.size(), 2U);
  pumpFace(face, ndn::time::milliseconds(30));
  BOOST_REQUIRE_EQUAL(offerCounts.size(), 2U);
  BOOST_CHECK_EQUAL(offerCounts.back(), 1U);
  BOOST_CHECK(user.getSelectionPublishedProviders(second).empty());
  BOOST_REQUIRE_EQUAL(published.size(), 3U);
  BOOST_CHECK_EQUAL(published.back(), third);

  // Built-in random selection can still accept a late ACK and owns the slot.
  clock.nowUs = user.ackWindowBounds(third).second;
  BOOST_CHECK(!user.expireAckWindowForTest(third));
  BOOST_CHECK_EQUAL(user.getAdaptiveAdmissionInflight(), 1U);
  BOOST_CHECK(timeouts.empty());
  clock.nowUs = 12'000'000;
  user.finalizeTimedOutPendingCall(first);
  user.finalizeTimedOutPendingCall(second);
  BOOST_REQUIRE_EQUAL(timeouts.size(), 2U);
  BOOST_CHECK_EQUAL(timeouts.front(), first);
  BOOST_CHECK_EQUAL(timeouts.back(), second);
  BOOST_CHECK_EQUAL(user.getAdaptiveAdmissionInflight(), 1U);
  spec231DeliverAck(*this, request, third, providerB);
  pumpFace(face, ndn::time::milliseconds(30));
  BOOST_CHECK_EQUAL(user.getSelectedProvider(third), providerB);
  BOOST_CHECK_EQUAL(user.getSelectionPublishedProviders(third).size(), 1U);
}

BOOST_FIXTURE_TEST_CASE(CustomEmptyDecisionRespectsQueueLimit, AckWindowFixture)
{
  ControlledClock clock(10'000'000);
  ServiceUser::AdaptiveAdmissionOptions options;
  options.initialWindow = options.maxWindow = options.hardInflightLimit = 1;
  options.hardQueueLimit = 1;
  user.setAdaptiveAdmissionControl(options);
  std::vector<ndn::Name> published;
  user.setRequestPublisher(
    [&] (const auto& id, const auto&, const auto&, const auto&, const auto&, size_t) {
      published.push_back(id);
    });
  const auto submit = [&] (int timeoutMs = 2000) {
    return user.RequestService({providerA}, service, {}, 250,
      ServiceUser::AckCandidatesHandler([] (const auto&) {
        return std::vector<AckSelectionCandidate>{};
      }), timeoutMs, [] (const auto&) {}, [] (const auto&) {});
  };
  const auto first = submit();
  clock.nowUs = user.ackWindowBounds(first).second;
  user.expireAckWindowForTest(first);
  BOOST_CHECK_EQUAL(user.getAdaptiveAdmissionInflight(), 0U);

  // One request is already waiting for its timeout. The second request
  // keeps the slot occupied and only one more request can queue.
  const auto second = submit();
  const auto third = submit(5000);
  clock.nowUs = user.ackWindowBounds(second).second;
  user.expireAckWindowForTest(second);
  BOOST_REQUIRE_EQUAL(published.size(), 2U);
  BOOST_CHECK_EQUAL(user.getAdaptiveAdmissionInflight(), 1U);
  BOOST_CHECK_EQUAL(user.getAdaptiveAdmissionQueueDepth(), 1U);
  const auto rejected = user.getRequestStatus(submit());
  BOOST_REQUIRE(rejected);
  BOOST_CHECK(rejected->state == ServiceUser::RequestLifecycleState::ADMISSION_REJECTED);

  clock.nowUs = 12'000'000;
  user.finalizeTimedOutPendingCall(first);
  BOOST_CHECK_EQUAL(published.size(), 2U);
  clock.nowUs += 250'000;
  user.finalizeTimedOutPendingCall(second);
  BOOST_REQUIRE_EQUAL(published.size(), 3U);
  BOOST_CHECK_EQUAL(published.back(), third);
  BOOST_CHECK_EQUAL(user.getAdaptiveAdmissionQueueDepth(), 0U);
  clock.nowUs = user.ackWindowBounds(third).second;
  user.expireAckWindowForTest(third);
  BOOST_CHECK_EQUAL(user.getAdaptiveAdmissionInflight(), 0U);
}

BOOST_FIXTURE_TEST_CASE(CustomInvalidDecisionKeepsAdmission, AckWindowFixture)
{
  ControlledClock clock(10'000'000);
  user.setRequestPublisher([] (const auto&, const auto&, const auto&, const auto&,
                               const auto&, size_t) {});
  for (bool fail : {false, true}) {
    const auto id = user.RequestService({providerA}, service, {}, 250,
      ServiceUser::AckCandidatesHandler([fail] (const auto&) {
        if (fail) {
          throw std::runtime_error("selector failed");
        }
        return std::vector<AckSelectionCandidate>(1);
      }), 2000, [] (const auto&) {}, [] (const auto&) {});
    clock.nowUs = user.ackWindowBounds(id).second;
    BOOST_CHECK(!user.expireAckWindowForTest(id));
    BOOST_CHECK(user.getSelectionPublishedProviders(id).empty());
    BOOST_CHECK_EQUAL(user.getAdaptiveAdmissionInflight(), 1U);
    clock.nowUs += 1'750'000;
    user.finalizeTimedOutPendingCall(id);
    BOOST_CHECK_EQUAL(user.getAdaptiveAdmissionInflight(), 0U);
  }
}

BOOST_FIXTURE_TEST_CASE(Spec231ExpiredPlanCannotPublishSelection, AckWindowFixture)
{
  ControlledClock clock(1000000);
  RequestMessage published;
  user.setRequestPublisher(
    [&] (const ndn::Name&, const ndn::Name&, const std::vector<ndn::Name>&,
         const ndn::Name&, const RequestMessage& request, size_t) { published = request; });
  std::optional<CollaborationAckClosure> closure;
  const auto id = user.BeginCollaborationWithProviders(service, ndn::Buffer{1}, 1000, 5000,
    [&] (const CollaborationAckClosure& value) { closure = value; },
    [] (const ResponseMessage&) {}, [] (const ndn::Name&) {}, {},
    [] (const std::vector<AckCandidate>& candidates) { return !candidates.empty(); },
    {}, std::nullopt, {}, {}, {}, {providerA});
  spec231DeliverAck(*this, published, id, providerA);
  pumpFace(face, ndn::time::milliseconds(30));
  BOOST_REQUIRE(closure.has_value());
  clock.nowUs = user.requestDeadline(id);
  BOOST_CHECK_THROW(user.CommitCollaborationPlan(id, closure->digest, spec231Plan(service)),
                    std::runtime_error);
  BOOST_CHECK(!user.planCommitted(id));
  BOOST_CHECK(user.getSelectionPublishedProviders(id).empty());
  BOOST_CHECK(user.CancelCollaboration(id));
}

BOOST_FIXTURE_TEST_CASE(Spec231ValidSignatureDoesNotReplaceServicePermission, AckWindowFixture)
{
  RequestMessage published;
  user.setRequestPublisher(
    [&] (const ndn::Name&, const ndn::Name&, const std::vector<ndn::Name>&,
         const ndn::Name&, const RequestMessage& request, size_t) { published = request; });
  std::optional<CollaborationAckClosure> closure;
  const auto id = user.BeginCollaborationWithProviders(service, ndn::Buffer{1}, 1000, 5000,
    [&] (const CollaborationAckClosure& value) { closure = value; },
    [] (const ResponseMessage&) {}, [] (const ndn::Name&) {}, {},
    [] (const std::vector<AckCandidate>& candidates) { return !candidates.empty(); },
    {}, std::nullopt, {}, {}, {}, {providerA, providerB});
  // Replace the permission table after solicitation, before admitting either ACK.
  installUserPermissions(user, requester, service, {providerB}, 2);
  spec231DeliverAck(*this, published, id, providerA);
  pumpFace(face, ndn::time::milliseconds(30));
  BOOST_CHECK(!closure.has_value());
  BOOST_CHECK_EQUAL(user.getPendingRequestAckCount(id), 0U);
  BOOST_CHECK(!user.planCommitted(id));
  BOOST_CHECK(user.getSelectionPublishedProviders(id).empty());
  spec231DeliverAck(*this, published, id, providerB);
  pumpFace(face, ndn::time::milliseconds(30));
  BOOST_REQUIRE(closure.has_value());
  BOOST_REQUIRE_EQUAL(closure->candidates.size(), 1U);
  BOOST_CHECK_EQUAL(closure->candidates.front().providerName, providerB);
  BOOST_CHECK(user.CancelCollaboration(id));
}

BOOST_FIXTURE_TEST_CASE(UnrequestedEncryptedAckDoesNotConsumeCollectionBudget,
                        AckWindowFixture)
{
  const auto certificateA = makeRsaIdentity(keyChain, providerA);
  const auto certificateB = makeRsaIdentity(keyChain, providerB);
  RequestMessage published;
  user.setRequestPublisher(
    [&] (const ndn::Name&, const ndn::Name&, const std::vector<ndn::Name>&,
         const ndn::Name&, const RequestMessage& request, size_t) { published = request; });
  const ndn::Buffer payload(1, 0x62);
  std::optional<CollaborationAckClosure> closure;
  bool mismatchedSignerObserved = false;
  const auto begin = [&] (const std::vector<ndn::Name>& providers) {
    return user.BeginCollaborationWithProviders(service, payload, 1000, 5000,
      [&] (const CollaborationAckClosure& value) { closure = value; },
      [] (const ResponseMessage&) {}, [] (const ndn::Name&) {}, ndn::Name(),
      [&] (const std::vector<AckCandidate>& candidates) {
        for (const auto& candidate : candidates) {
          mismatchedSignerObserved = mismatchedSignerObserved ||
            candidate.authenticationEvidence.signerIdentity != candidate.providerName.toUri();
        }
        return std::any_of(candidates.begin(), candidates.end(), [] (const auto& candidate) {
          return candidate.ack.getStatus() &&
                 candidate.authenticationEvidence.trustSchemaValidated &&
                 candidate.authenticationEvidence.signerIdentity == candidate.providerName.toUri();
        });
      },
      RequestCapabilities(), std::nullopt, {}, {}, {}, providers);
  };
  const auto deliver = [&] (const ndn::Name& provider, const ndn::Name& signer,
                            const ndn::security::Certificate& certificate,
                            const ndn::Name& requestId) {
    BOOST_REQUIRE_EQUAL(signer, certificate.getIdentity());
    const auto ack = makeSuccessAckForRequest(published, "spec202-token-" + provider.toUri());
    user.deliverEncryptedAckPublicationForTest(provider, service, requestId, ack, keyChain, certificate);
  };
  const auto requestId = begin({providerA});
  BOOST_REQUIRE(!requestId.empty());
  const auto bounds = user.ackWindowBounds(requestId);
  const auto decrypts = user.getHybridCryptoCounters().symmetric_decrypt_count.load();
  deliver(providerB, providerB, certificateB, requestId);
  BOOST_CHECK_EQUAL(user.ackDecryptsInFlight(requestId), 0U);
  pumpFace(face, ndn::time::milliseconds(10));
  // Authorized reader observation has its own bounded lease. It may decrypt
  // this ACK, but cannot consume the candidate collection lease or close it.
  BOOST_CHECK_EQUAL(user.getHybridCryptoCounters().symmetric_decrypt_count.load(), decrypts + 1);
  BOOST_CHECK(user.ackWindowBounds(requestId) == bounds);
  BOOST_CHECK(!closure);
  BOOST_CHECK_EQUAL(user.getPendingRequestAckCount(requestId), 0U);
  BOOST_CHECK(user.getSelectionPublishedProviders(requestId).empty());
  deliver(providerA, providerA, certificateA, requestId);
  pumpFace(face, ndn::time::milliseconds(10));
  BOOST_REQUIRE(closure);
  BOOST_REQUIRE_EQUAL(closure->candidates.size(), 1U);
  BOOST_CHECK(closure->candidates.front().providerName == providerA);
  BOOST_CHECK(closure->candidates.front().authenticationEvidence.trustSchemaValidated);
  BOOST_CHECK(user.CancelCollaboration(requestId));
  closure.reset();
  // A valid signature from another Provider cannot authorize A's namespace.
  // Core must reject it before decryption or the caller's coverage predicate.
  const auto forged = begin({providerA});
  const auto decryptsBeforeForgery =
    user.getHybridCryptoCounters().symmetric_decrypt_count.load();
  deliver(providerA, providerB, certificateB, forged);
  pumpFace(face, ndn::time::milliseconds(10));
  BOOST_CHECK(!mismatchedSignerObserved);
  BOOST_CHECK_EQUAL(user.getHybridCryptoCounters().symmetric_decrypt_count.load(),
                    decryptsBeforeForgery);
  BOOST_CHECK_EQUAL(user.ackDecryptsInFlight(forged), 0U);
  BOOST_CHECK_EQUAL(user.getPendingRequestAckCount(forged), 0U);
  BOOST_CHECK(!closure);
  BOOST_CHECK(user.CancelCollaboration(forged));
  const auto discovery = begin({});
  deliver(providerB, providerB, certificateB, discovery);
  pumpFace(face, ndn::time::milliseconds(10));
  BOOST_REQUIRE(closure);
  BOOST_REQUIRE_EQUAL(closure->candidates.size(), 1U);
  BOOST_CHECK(closure->candidates.front().providerName == providerB);
  BOOST_CHECK(user.CancelCollaboration(discovery));
}

BOOST_FIXTURE_TEST_CASE(RejectsInvalidAndAcceptsBoundaryAckWindows,
                        AckWindowFixture)
{
  const ndn::Buffer payload(reinterpret_cast<const uint8_t*>("payload"), 7);
  ControlledClock clock(1'000'000);

  const auto expectRejected = [&] (int ackMs, int timeoutMs, int suffix) {
    BOOST_CHECK_THROW(
      user.BeginCollaboration(
        service, payload, ackMs, timeoutMs,
        [] (const CollaborationAckClosure&) {},
        [] (const ResponseMessage&) {},
        [] (const ndn::Name&) {},
        ndn::Name("/spec190/invalid").append(std::to_string(suffix))),
      std::invalid_argument);
  };

  expectRejected(0, 5000, 0);
  expectRejected(-1, 5000, 1);
  expectRejected(5000, 5000, 2);
  expectRejected(5001, 5000, 3);

  for (const int ackMs : {999, 1000, 1001}) {
    std::optional<CollaborationAckClosure> closure;
    const auto requestId = user.BeginCollaboration(
      service, payload, ackMs, 5000,
      [&] (const CollaborationAckClosure& value) { closure = value; },
      [] (const ResponseMessage&) {},
      [] (const ndn::Name&) {},
      ndn::Name());
    BOOST_REQUIRE(!requestId.empty());
    BOOST_CHECK_EQUAL(user.ackTimeoutMs(requestId), ackMs);
    const auto [publishedAtUs, deadlineUs] = user.ackWindowBounds(requestId);
    BOOST_REQUIRE_EQUAL(deadlineUs - publishedAtUs,
                        static_cast<uint64_t>(ackMs) * 1000);
    BOOST_CHECK(!closure.has_value());
    clock.nowUs = deadlineUs - 1;
    BOOST_CHECK(!user.expireAckWindowForTest(requestId));
    BOOST_CHECK(!closure.has_value());
    clock.nowUs = deadlineUs;
    // Drive the production timer callback at the controlled deadline instead
    // of depending on one millisecond wall-clock scheduling slack.
    BOOST_CHECK(user.expireAckWindowForTest(requestId));
    BOOST_REQUIRE(closure.has_value());
    BOOST_CHECK(user.CancelCollaboration(requestId));
  }
}

BOOST_FIXTURE_TEST_CASE(OneSecondWindowFreezesAuthenticatedSnapshot,
                        AckWindowFixture)
{
  const ndn::Buffer payload(reinterpret_cast<const uint8_t*>("payload"), 7);
  RequestMessage published;
  user.setRequestPublisher(
    [&] (const ndn::Name&, const ndn::Name&, const std::vector<ndn::Name>&,
         const ndn::Name&, const RequestMessage& request, size_t) {
      published = request;
    });

  std::optional<CollaborationAckClosure> closure;
  size_t closureCount = 0;
  const auto requestId = user.BeginCollaboration(
    service, payload, 1000, 5000,
    [&] (const CollaborationAckClosure& value) {
      ++closureCount;
      closure = value;
    },
    [] (const ResponseMessage&) {},
    [] (const ndn::Name&) {});
  BOOST_REQUIRE(!requestId.empty());
  BOOST_REQUIRE(!published.getPayload().empty());

  const auto firstAck = makeSuccessAckForRequest(published, "token-a");
  BOOST_REQUIRE(user.handleRequestAckByName(
    makeRequestAckNameV2(providerA, requester, service, requestId), firstAck,
    makeValidatedAckEvidence(providerA)));
  BOOST_CHECK(!user.isAckWindowExpired(requestId));

  // The replay is rejected before it can change the candidate snapshot.
  BOOST_CHECK(!user.handleRequestAckByName(
    makeRequestAckNameV2(providerA, requester, service, requestId), firstAck,
    makeValidatedAckEvidence(providerA)));

  pumpFace(face, ndn::time::milliseconds(1100));
  BOOST_REQUIRE(closure.has_value());
  BOOST_CHECK_EQUAL(closureCount, 1U);
  BOOST_REQUIRE_EQUAL(closure->candidates.size(), 1U);
  BOOST_CHECK_EQUAL(closure->candidates.front().providerName, providerA);
  BOOST_CHECK(closure->candidates.front().authenticationEvidence.trustSchemaValidated);
  BOOST_CHECK(user.isAckWindowExpired(requestId));
  const auto frozenDigest = user.closedAckDigest(requestId);
  const auto frozenCount = user.closedAckCount(requestId);
  BOOST_REQUIRE(!frozenDigest.empty());
  BOOST_CHECK_EQUAL(frozenCount, 1U);

  // An unauthorized Provider is rejected after the deadline and cannot
  // reopen or mutate ACK_CLOSED.
  const ndn::Name unauthorized("/spec190/provider/unauthorized");
  const auto unauthorizedAck = makeSuccessAckForRequest(published, "token-x");
  BOOST_CHECK(!user.handleRequestAckByName(
    makeRequestAckNameV2(unauthorized, requester, service, requestId),
    unauthorizedAck));

  // A valid late ACK may reach the request handler, but the immutable
  // ACK_CLOSED candidate set remains the one-second snapshot.
  const auto lateAck = makeSuccessAckForRequest(published, "token-b");
  BOOST_CHECK(!user.handleRequestAckByName(
    makeRequestAckNameV2(providerB, requester, service, requestId), lateAck,
    makeValidatedAckEvidence(providerB)));
  BOOST_CHECK_EQUAL(closureCount, 1U);
  BOOST_REQUIRE_EQUAL(closure->candidates.size(), 1U);
  BOOST_CHECK_EQUAL(closure->candidates.front().providerName, providerA);
  BOOST_CHECK_EQUAL(user.closedAckDigest(requestId), frozenDigest);
  BOOST_CHECK_EQUAL(user.closedAckCount(requestId), frozenCount);
  BOOST_CHECK(user.CancelCollaboration(requestId));
}

BOOST_FIXTURE_TEST_CASE(ExplicitProviderCoverageClosesBeforeDeadline,
                        AckWindowFixture)
{
  const ndn::Buffer payload(reinterpret_cast<const uint8_t*>("payload"), 7);
  RequestMessage published;
  user.setRequestPublisher(
    [&] (const ndn::Name&, const ndn::Name&, const std::vector<ndn::Name>&,
         const ndn::Name&, const RequestMessage& request, size_t) {
      published = request;
    });

  const std::vector<ndn::Name> expectedProviders{providerA, providerB};
  std::optional<CollaborationAckClosure> closure;
  size_t coverageChecks = 0;
  const auto requestId = user.BeginCollaborationWithProviders(
    service, payload, 1000, 5000,
    [&] (const CollaborationAckClosure& value) { closure = value; },
    [] (const ResponseMessage&) {},
    [] (const ndn::Name&) {},
    ndn::Name(),
    [&] (const std::vector<AckCandidate>& candidates) {
      ++coverageChecks;
      return std::all_of(expectedProviders.begin(), expectedProviders.end(),
        [&candidates] (const ndn::Name& expectedProvider) {
          return std::any_of(candidates.begin(), candidates.end(),
            [&expectedProvider] (const auto& candidate) {
              return candidate.providerName == expectedProvider &&
                     candidate.ack.getStatus();
            });
        });
    },
    RequestCapabilities(), std::nullopt, {}, {}, {}, expectedProviders);
  BOOST_REQUIRE(!requestId.empty());
  BOOST_REQUIRE(!published.getPayload().empty());

  const auto firstAck = makeSuccessAckForRequest(published, "token-a");
  BOOST_REQUIRE(user.handleRequestAckByName(
    makeRequestAckNameV2(providerA, requester, service, requestId), firstAck,
    makeValidatedAckEvidence(providerA)));
  BOOST_CHECK(!closure.has_value());

  const auto secondAck = makeSuccessAckForRequest(published, "token-b");
  BOOST_REQUIRE(user.handleRequestAckByName(
    makeRequestAckNameV2(providerB, requester, service, requestId), secondAck,
    makeValidatedAckEvidence(providerB)));
  BOOST_REQUIRE(closure.has_value());
  BOOST_CHECK_EQUAL(closure->candidates.size(), 2U);
  BOOST_CHECK_GE(coverageChecks, 2U);
  BOOST_CHECK(user.isAckWindowExpired(requestId));
  BOOST_CHECK(user.CancelCollaboration(requestId));
}

BOOST_FIXTURE_TEST_CASE(ExplicitProviderCoverageWaitsForMissingProvider,
                        AckWindowFixture)
{
  const ndn::Buffer payload(reinterpret_cast<const uint8_t*>("payload"), 7);
  RequestMessage published;
  user.setRequestPublisher(
    [&] (const ndn::Name&, const ndn::Name&, const std::vector<ndn::Name>&,
         const ndn::Name&, const RequestMessage& request, size_t) {
      published = request;
    });

  const std::vector<ndn::Name> expectedProviders{providerA, providerB};
  std::optional<CollaborationAckClosure> closure;
  const auto requestId = user.BeginCollaborationWithProviders(
    service, payload, 20, 1000,
    [&] (const CollaborationAckClosure& value) { closure = value; },
    [] (const ResponseMessage&) {},
    [] (const ndn::Name&) {},
    ndn::Name(),
    [&] (const std::vector<AckCandidate>& candidates) {
      return std::all_of(expectedProviders.begin(), expectedProviders.end(),
        [&candidates] (const ndn::Name& expectedProvider) {
          return std::any_of(candidates.begin(), candidates.end(),
            [&expectedProvider] (const auto& candidate) {
              return candidate.providerName == expectedProvider &&
                     candidate.ack.getStatus();
            });
        });
    },
    RequestCapabilities(), std::nullopt, {}, {}, {}, expectedProviders);
  BOOST_REQUIRE(!requestId.empty());
  BOOST_REQUIRE(!published.getPayload().empty());

  const auto firstAck = makeSuccessAckForRequest(published, "token-a");
  BOOST_REQUIRE(user.handleRequestAckByName(
    makeRequestAckNameV2(providerA, requester, service, requestId), firstAck,
    makeValidatedAckEvidence(providerA)));
  BOOST_CHECK(!closure.has_value());

  pumpFace(face, ndn::time::milliseconds(30));
  BOOST_REQUIRE(closure.has_value());
  BOOST_REQUIRE_EQUAL(closure->candidates.size(), 1U);
  BOOST_CHECK(user.CancelCollaboration(requestId));
}

BOOST_FIXTURE_TEST_CASE(DelayedAuthenticationDrainsBeforeAckClosed,
                        AckWindowFixture)
{
  const ndn::Buffer payload(reinterpret_cast<const uint8_t*>("payload"), 7);
  ControlledClock clock(2'000'000);
  RequestMessage published;
  user.setRequestPublisher(
    [&] (const ndn::Name&, const ndn::Name&, const std::vector<ndn::Name>&,
         const ndn::Name&, const RequestMessage& request, size_t) {
      published = request;
    });

  std::optional<CollaborationAckClosure> closure;
  const auto requestId = user.BeginCollaboration(
    service, payload, 20, 1000,
    [&] (const CollaborationAckClosure& value) { closure = value; },
    [] (const ResponseMessage&) {},
    [] (const ndn::Name&) {});
  BOOST_REQUIRE(!requestId.empty());
  BOOST_REQUIRE(!published.getPayload().empty());
  const auto bounds = user.ackWindowBounds(requestId);

  // Model the production ACK decrypt/auth callback already admitted by the
  // SVS path but not yet drained when the timer fires.
  user.markAckDecryptInFlight(requestId);
  for (int deferral = 0; deferral < 6; ++deferral) {
    clock.nowUs = bounds.second + static_cast<uint64_t>(deferral) * 20'000;
    BOOST_CHECK(!user.expireAckWindowForTest(requestId));
    BOOST_CHECK(!closure.has_value());
  }

  auto authenticatedAck = makeSuccessAckForRequest(published, "token-auth");
  BOOST_REQUIRE(user.handleRequestAckByName(
    makeRequestAckNameV2(providerA, requester, service, requestId),
    authenticatedAck, makeValidatedAckEvidence(providerA)));
  // Completing the last admitted decryption closes the window synchronously.
  BOOST_REQUIRE(closure.has_value());
  const auto digest = closure->digest;
  pumpFace(face, ndn::time::milliseconds(30));
  BOOST_CHECK_EQUAL(closure->digest, digest);
  BOOST_REQUIRE_EQUAL(closure->candidates.size(), 1U);
  BOOST_CHECK(closure->candidates.front().authenticationEvidence.trustSchemaValidated);
  BOOST_CHECK_EQUAL(user.closedAckCount(requestId), 1U);
  BOOST_CHECK(user.CancelCollaboration(requestId));
}

BOOST_FIXTURE_TEST_CASE(DeferredAckClosedWaitsForAuthenticationOrRequestTimeout,
                        AckWindowFixture)
{
  const ndn::Buffer payload(reinterpret_cast<const uint8_t*>("payload"), 7);
  ControlledClock clock(4'000'000);
  RequestMessage published;
  user.setRequestPublisher(
    [&] (const ndn::Name&, const ndn::Name&, const std::vector<ndn::Name>&,
         const ndn::Name&, const RequestMessage& request, size_t) {
      published = request;
    });
  const std::vector<ndn::Name> providers{providerA};
  const auto beginDeferred = [&] (std::optional<CollaborationAckClosure>& closure,
                                  bool& timedOut) {
    return user.BeginCollaborationWithProviders(
      service, payload, 20, 1000,
      [&] (const CollaborationAckClosure& value) { closure = value; },
      [] (const ResponseMessage&) {},
      [&] (const ndn::Name&) { timedOut = true; },
      ndn::Name(),
      [] (const std::vector<AckCandidate>&) { return false; },
      RequestCapabilities(), std::nullopt, {}, {}, {}, providers);
  };

  std::optional<CollaborationAckClosure> closure;
  bool timedOut = false;
  const auto requestId = beginDeferred(closure, timedOut);
  BOOST_REQUIRE(!requestId.empty());
  BOOST_REQUIRE(!published.getPayload().empty());
  const auto bounds = user.ackWindowBounds(requestId);
  BOOST_CHECK_GT(user.requestDeadline(requestId), bounds.second + 100'000);
  user.markAckDecryptInFlight(requestId);
  for (int deferral = 0; deferral < 6; ++deferral) {
    clock.nowUs = bounds.second + static_cast<uint64_t>(deferral) * 20'000;
    BOOST_CHECK(!user.expireAckWindowForTest(requestId));
    BOOST_CHECK(!closure.has_value());
  }
  const auto ack = makeSuccessAckForRequest(published, "token-auth");
  BOOST_REQUIRE(user.handleRequestAckByName(
    makeRequestAckNameV2(providerA, requester, service, requestId), ack,
    makeValidatedAckEvidence(providerA)));
  pumpFace(face, ndn::time::milliseconds(30));
  BOOST_REQUIRE(closure.has_value());
  BOOST_REQUIRE_EQUAL(closure->candidates.size(), 1U);
  BOOST_CHECK(!timedOut);
  BOOST_CHECK(user.CancelCollaboration(requestId));

  std::optional<CollaborationAckClosure> expiredClosure;
  bool expiredTimedOut = false;
  const auto expiredRequestId = beginDeferred(expiredClosure, expiredTimedOut);
  BOOST_REQUIRE(!expiredRequestId.empty());
  user.markAckDecryptInFlight(expiredRequestId);
  clock.nowUs = user.requestDeadline(expiredRequestId);
  BOOST_CHECK(!user.expireAckWindowForTest(expiredRequestId));
  BOOST_CHECK(!expiredClosure.has_value());
  pumpFace(face, ndn::time::milliseconds(1100));
  BOOST_CHECK(expiredTimedOut);
  BOOST_CHECK(!expiredClosure.has_value());
}

BOOST_FIXTURE_TEST_CASE(CancelAtAckDeadlineSuppressesDeferredClosure,
                        AckWindowFixture)
{
  const ndn::Buffer payload(reinterpret_cast<const uint8_t*>("payload"), 7);
  ControlledClock clock(3'000'000);
  std::optional<CollaborationAckClosure> closure;
  const auto requestId = user.BeginCollaboration(
    service, payload, 10, 1000,
    [&] (const CollaborationAckClosure& value) { closure = value; },
    [] (const ResponseMessage&) {},
    [] (const ndn::Name&) {});
  BOOST_REQUIRE(!requestId.empty());
  const auto bounds = user.ackWindowBounds(requestId);
  user.markAckDecryptInFlight(requestId);
  clock.nowUs = bounds.second;
  BOOST_CHECK(!user.expireAckWindowForTest(requestId));
  BOOST_CHECK(user.CancelCollaboration(requestId));
  // The opposite same-tick ordering (cancel first, timer callback second)
  // must also be a no-op after the PendingCall has been removed.
  BOOST_CHECK(!user.expireAckWindowForTest(requestId));
  pumpFace(face, ndn::time::milliseconds(40));
  BOOST_CHECK(!closure.has_value());
}

BOOST_FIXTURE_TEST_CASE(InvalidUserTokenCannotBecomeAckCandidate,
                        AckWindowFixture)
{
  const ndn::Buffer payload(reinterpret_cast<const uint8_t*>("payload"), 7);
  RequestMessage published;
  user.setRequestPublisher(
    [&] (const ndn::Name&, const ndn::Name&, const std::vector<ndn::Name>&,
         const ndn::Name&, const RequestMessage& request, size_t) {
      published = request;
    });

  std::optional<CollaborationAckClosure> closure;
  const auto requestId = user.BeginCollaboration(
    service, payload, 20, 1000,
    [&] (const CollaborationAckClosure& value) { closure = value; },
    [] (const ResponseMessage&) {},
    [] (const ndn::Name&) {});
  BOOST_REQUIRE(!requestId.empty());
  BOOST_REQUIRE(!published.getUserToken().empty());

  auto invalidAck = makeSuccessAckForRequest(published, "token-invalid");
  invalidAck.setUserToken("wrong-user-token");
  BOOST_CHECK(!user.handleRequestAckByName(
    makeRequestAckNameV2(providerA, requester, service, requestId), invalidAck,
    makeValidatedAckEvidence(providerA)));
  pumpFace(face, ndn::time::milliseconds(40));
  BOOST_REQUIRE(closure.has_value());
  BOOST_CHECK(closure->candidates.empty());
  BOOST_CHECK(user.getSelectedProvider(requestId).empty());
  BOOST_CHECK(user.CancelCollaboration(requestId));
}

BOOST_FIXTURE_TEST_CASE(DecryptionFailureCannotBecomeAckCandidate,
                        AckWindowFixture)
{
  const ndn::Buffer payload(reinterpret_cast<const uint8_t*>("payload"), 7);
  RequestMessage published;
  user.setRequestPublisher(
    [&] (const ndn::Name&, const ndn::Name&, const std::vector<ndn::Name>&,
         const ndn::Name&, const RequestMessage& request, size_t) { published = request; });
  std::optional<CollaborationAckClosure> closure;
  const auto requestId = user.BeginCollaboration(
    service, payload, 20, 1000,
    [&] (const CollaborationAckClosure& value) { closure = value; },
    [] (const ResponseMessage&) {},
    [] (const ndn::Name&) {});
  BOOST_REQUIRE(!requestId.empty());

  // The signature and canonical actor are valid. Only GCM authentication is
  // invalid, so the failure counter proves arrival beyond the ingress filter.
  const auto failures = user.getHybridCryptoCounters().auth_decrypt_failure_count.load();
  const auto successes = user.getHybridCryptoCounters().symmetric_decrypt_count.load();
  spec231DeliverAck(*this, published, requestId, providerA, true);
  for (size_t attempt = 0; attempt < 200 && !closure; ++attempt) {
    pumpFace(face, ndn::time::milliseconds(5));
  }
  BOOST_CHECK_EQUAL(user.getHybridCryptoCounters().auth_decrypt_failure_count.load(), failures + 1);
  BOOST_CHECK_EQUAL(user.getHybridCryptoCounters().symmetric_decrypt_count.load(), successes);
  BOOST_CHECK_EQUAL(user.ackDecryptsInFlight(requestId), 0U);

  BOOST_REQUIRE(closure.has_value());
  BOOST_CHECK(closure->candidates.empty());
  BOOST_CHECK(user.getSelectedProvider(requestId).empty());
  BOOST_CHECK(user.getSelectionPublishedProviders(requestId).empty());
  BOOST_CHECK(user.CancelCollaboration(requestId));
}

BOOST_FIXTURE_TEST_CASE(NegativeAckIsRetainedForClosedSnapshotWithoutSelection,
                        AckWindowFixture)
{
  const ndn::Buffer payload(reinterpret_cast<const uint8_t*>("payload"), 7);
  RequestMessage published;
  user.setRequestPublisher(
    [&] (const ndn::Name&, const ndn::Name&, const std::vector<ndn::Name>&,
         const ndn::Name&, const RequestMessage& request, size_t) {
      published = request;
    });

  std::optional<CollaborationAckClosure> closure;
  const auto requestId = user.BeginCollaboration(
    service, payload, 20, 1000,
    [&] (const CollaborationAckClosure& value) { closure = value; },
    [] (const ResponseMessage&) {},
    [] (const ndn::Name&) {});
  BOOST_REQUIRE(!requestId.empty());

  auto negativeAck = makeSuccessAckForRequest(published, "token-negative");
  negativeAck.setStatus(false);
  negativeAck.setMessage("MODEL_UNAVAILABLE");
  BOOST_REQUIRE(user.handleRequestAckByName(
    makeRequestAckNameV2(providerA, requester, service, requestId), negativeAck,
    makeValidatedAckEvidence(providerA)));
  pumpFace(face, ndn::time::milliseconds(40));

  BOOST_REQUIRE(closure.has_value());
  BOOST_REQUIRE_EQUAL(closure->candidates.size(), 1U);
  BOOST_CHECK(!closure->candidates.front().ack.getStatus());
  BOOST_CHECK(user.getSelectedProvider(requestId).empty());
  BOOST_CHECK(user.CancelCollaboration(requestId));
}

BOOST_FIXTURE_TEST_CASE(RandomFreezesActualPublicationArrivals, AckWindowFixture)
{
  ControlledClock clock(5000000);
  RequestMessage published;
  user.setRequestPublisher(
    [&] (const ndn::Name&, const ndn::Name&, const std::vector<ndn::Name>&,
         const ndn::Name&, const RequestMessage& value, size_t) { published = value; });
  const auto begin = [&] {
    return user.RequestService({providerA, providerB}, service, {}, 500,
      ServiceUser::AckSelectionStrategy::RandomSelection, 3000, [](const auto&) {}, [](const auto&) {});
  };
  const auto first = begin();
  BOOST_REQUIRE(!first.empty());
  auto bad = published;
  bad.setUserToken("wrong");
  spec231DeliverAck(*this, bad, first, providerB);
  pumpFace(face, ndn::time::milliseconds(10));
  BOOST_CHECK_EQUAL(user.getPendingRequestAckCount(first), 0U);
  const auto second = begin();
  BOOST_CHECK_EQUAL(user.learnedCount(second), 0U);
  auto bounds = user.ackWindowBounds(second);
  BOOST_CHECK_EQUAL(bounds.second - bounds.first, 500000U);
  clock.nowUs = bounds.second - 1;
  spec231DeliverAck(*this, published, second, providerA);
  BOOST_REQUIRE_EQUAL(user.ackDecryptsInFlight(second), 1U);
  clock.nowUs = bounds.second;
  spec231DeliverAck(*this, published, second, providerB);
  BOOST_CHECK(!user.expireAckWindowForTest(second));
  pumpFace(face, ndn::time::milliseconds(30));
  BOOST_CHECK_EQUAL(user.getSelectedProvider(second), providerA);
  BOOST_CHECK_EQUAL(user.getPendingRequestAckCount(second), 1U);
  BOOST_CHECK(!user.expireAckWindowForTest(second));
  BOOST_CHECK_EQUAL(user.getSelectionPublishedProviders(second).size(), 1U);

  const auto empty = begin();
  BOOST_CHECK_EQUAL(user.learnedCount(empty), 1U);
  clock.nowUs = user.ackWindowBounds(empty).second;
  user.expireAckWindowForTest(empty);
  BOOST_CHECK(user.getSelectedProvider(empty).empty());
  spec231DeliverAck(*this, published, empty, providerB);
  pumpFace(face, ndn::time::milliseconds(20));
  BOOST_CHECK_EQUAL(user.getSelectedProvider(empty), providerB);
  spec231DeliverAck(*this, published, empty, providerA);
  pumpFace(face, ndn::time::milliseconds(20));
  BOOST_CHECK_EQUAL(user.getSelectionPublishedProviders(empty).size(), 1U);

  size_t decisions = 0;
  const auto custom = user.RequestService(service, {}, 300,
    ServiceUser::AckCandidatesHandler([&] (const auto&) {
      ++decisions;
      return std::vector<AckSelectionCandidate>{};
    }), 2000, [](const auto&) {}, [](const auto&) {});
  clock.nowUs = user.ackWindowBounds(custom).second;
  user.expireAckWindowForTest(custom);
  spec231DeliverAck(*this, published, custom, providerB);
  pumpFace(face, ndn::time::milliseconds(15));
  BOOST_CHECK_LE(decisions, 1U);
  BOOST_CHECK(user.getSelectionPublishedProviders(custom).empty());
}

BOOST_AUTO_TEST_CASE(PublicationHistoryEvictsLeastRecentlyAcceptedName)
{
  PublicationHistory history;
  const ndn::Name node("/p/provider/8");
  BOOST_REQUIRE(history.accept(node, "/renewed", 1));
  BOOST_REQUIRE(history.accept(node, "/duplicate", 1));
  for (unsigned i = 0; i < 510; ++i) {
    BOOST_REQUIRE(history.accept(node, ndn::Name("/other").appendNumber(i), 1));
  }
  BOOST_REQUIRE(history.accept(node, "/renewed", 2));
  BOOST_CHECK(!history.accept(node, "/duplicate", 1));
  BOOST_REQUIRE(history.accept(node, "/new", 1));
  BOOST_CHECK(!history.accept(node, "/renewed", 1));
  BOOST_CHECK(history.accept(node, "/duplicate", 1));
  BOOST_CHECK(history.accept("/p/provider/9", "/renewed", 1));
  BOOST_CHECK(!history.accept(node, "/new", 2));
}

BOOST_AUTO_TEST_CASE(PublicationHistoryKeepsIndependentNamesAndSessions)
{
  PublicationHistory history;
  const ndn::Name node("/p/provider/8");
  BOOST_REQUIRE(history.accept(node, "/a", 8));
  BOOST_CHECK(history.accept(node, "/b", 6));
  BOOST_CHECK(!history.accept(node, "/a", 8));
  BOOST_CHECK(!history.accept(node, "/a", 7));
  BOOST_CHECK(history.accept("/p/provider/9", "/a", 1));
  BOOST_CHECK(!history.accept(node, "/b", 9));
  BOOST_CHECK(!history.accept("/p/provider/bad", "/b", 12));
}

BOOST_AUTO_TEST_SUITE_END()

} // namespace ndn_service_framework::test
