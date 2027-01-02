#include "tests/fixtures/test-resource-paths.hpp"
#include "tests/fixtures/fixed-keychain-trust.hpp"
#include "tests/unit-tests/generic-dynamic-api-fixture.hpp"
#include "isolated-test-trust.hpp"
#include "ndn-service-framework/HybridMessageCrypto.hpp"
#include "ndn-service-framework/ProducerDataNaming.hpp"
#include "ndn-service-framework/ServiceAuthorizationTable.hpp"
#include "ndn-service-framework/CertificatePublisher.hpp"
#include "ndn-service-framework/ServiceController.hpp"
#include "ndn-service-framework/ProducerSignerPolicy.hpp"
#include "tests/fixtures/naming-wire-oracle.hpp"

#include <ndn-cxx/security/signing-helpers.hpp>
#include <ndn-cxx/security/verification-helpers.hpp>
#include <ndn-cxx/security/validator-null.hpp>
#include "ndn-service-framework/AbeHistoricalContent.hpp"
#include "ndn-service-framework/AbeHistoricalKey.hpp"
#include "ndn-service-framework/AbeHistoricalKeyRequest.hpp"
#include "ndn-service-framework/historical-object-publisher.hpp"
#include "ndn-service-framework/detail/nac-consumer-transport.hpp"
#include <nac-abe/algo/abe-support.hpp>
#include <nac-abe/attribute-authority.hpp>
#include <ndn-cxx/util/io.hpp>
#include <ndn-cxx/util/sha256.hpp>
#include <ndn-cxx/util/string-helper.hpp>
#include <ndn-cxx/util/time-unit-test-clock.hpp>
#include <ndn-cxx/lp/nack.hpp>
#include <openssl/sha.h>
#include <fstream>
#include <iomanip>
#include <filesystem>
#include <thread>
#include <array>
#include <atomic>
#include <chrono>
#include <algorithm>
#include <sstream>
#include <cstdlib>
#include <unistd.h>

namespace ndn_service_framework::test {
// Existing private oracle friendship: no production layout or public API.
struct InvocationNamesOracle {
  template<typename Runtime>
  static std::optional<ndn::Interest> policyStatusQuery(Runtime& runtime,
      const ndn::Name& controller, const ndn::Name& service)
  {
    runtime.fetchPolicyStatusFromController(controller, service);
    const auto found = runtime.m_policyStatusFetchInFlight.find(service.toUri());
    return found == runtime.m_policyStatusFetchInFlight.end() ? std::optional<ndn::Interest>() :
                                                              found->second->query;
  }
  template<typename Runtime>
  static void policyStatus(Runtime& runtime, const ndn::Interest& query, const ndn::Data& packet)
  {
    uint64_t ticket = 0;
    int attempt = 1;
    for (const auto& entry : runtime.m_policyStatusFetchInFlight) {
      // A null entry cannot be a live fetch; skipping it keeps the oracle from dereferencing one.
      if (!entry.second)
        continue;
      if (entry.second->query && entry.second->query->getName() == query.getName()) {
        ticket = entry.second->ticket;
        attempt = entry.second->attempts;
      }
    }
    runtime.onPolicyStatusData(query, packet, attempt, ticket);
  }
  template<typename Runtime>
  static uint64_t policyStatusTicket(const Runtime& runtime, const ndn::Name& service)
  {
    const auto found = runtime.m_policyStatusFetchInFlight.find(service.toUri());
    return found == runtime.m_policyStatusFetchInFlight.end() ? 0 : found->second->ticket;
  }
  template<typename Runtime>
  static void evictPreparedControlQueries(Runtime& runtime)
  {
    // Isolate cache eviction from transport ownership; timed expiry is tested separately.
    runtime.m_preparedControlInterests.clear();
  }
  template<typename Runtime>
  static void configureController(Runtime& runtime, const ndn::Name& controller)
  {
    runtime.m_controllerPrefix = controller;
  }
  template<typename Runtime>
  static void authenticatedVersionHint(Runtime& runtime, const ndn::Name& service,
                                       const ControllerVersion& version)
  {
    // Enter after the caller's authentication boundary; packet authentication
    // itself is covered by the production invocation fixtures.
    runtime.maybeRefreshControllerVersionHint(service, version);
  }
  template<typename Runtime>
  static std::optional<ndn::Interest> retryPolicyStatusQuery(Runtime& runtime,
      const ndn::Name& controller, const ndn::Name& service)
  {
    const auto found = runtime.m_policyStatusFetchInFlight.find(service.toUri());
    if (found == runtime.m_policyStatusFetchInFlight.end()) return std::nullopt;
    runtime.dispatchPolicyStatusFetch(controller, service, found->second->attempts + 1,
                                     std::nullopt, false);
    const auto next = runtime.m_policyStatusFetchInFlight.find(service.toUri());
    return next == runtime.m_policyStatusFetchInFlight.end() ? std::nullopt : next->second->query;
  }
  template<typename Runtime>
  static std::optional<ndn::Interest> replacePolicyStatusQuery(Runtime& runtime,
      const ndn::Name& controller, const ndn::Name& service)
  {
    runtime.dispatchPolicyStatusFetch(controller, service, 1, std::nullopt, true);
    const auto found = runtime.m_policyStatusFetchInFlight.find(service.toUri());
    return found == runtime.m_policyStatusFetchInFlight.end() ? std::optional<ndn::Interest>() :
                                                              found->second->query;
  }
  template<typename Runtime>
  static void latePolicyStatusCallbacks(Runtime& runtime, const ndn::Interest& query,
                                       const ndn::Data& data, uint64_t ticket)
  {
    runtime.onPolicyStatusData(query, data, 1, ticket);
    runtime.onPolicyStatusTimeout(query, 1, ticket);
  }
  static bool ready(ServiceUser& user, const ndn::Interest& interest)
  { return user.handleProviderReadyInterest(interest); }
  static bool activate(ServiceProvider& provider, const ndn::Interest& interest)
  { return provider.handleExecutionActivateInterest(interest); }
  static bool statusReply(ServiceProvider& provider, const ndn::Interest& interest)
  { return provider.replySelectionExecutionStatus(interest); }
  template<typename Runtime>
  static void bindConfiguredValidator(Runtime& user, ndn::Face& face,
                                      const ndn::Name& group, const std::string& schema)
  { user.validator = std::make_shared<MessageValidator>(schema, group, &face); }
  static void status(ServiceProvider& provider, const ndn::Name& actor, const ndn::Name& service,
                     const std::string& digest, SelectionExecutionState state)
  { provider.updateSelectionExecutionStatus(digest, state, actor, service, ndn::Name("/status/request")); }
  static void retireActivation(ServiceProvider& provider, const std::string& selection)
  { provider.m_preparedDeployments.erase(selection); }

  static DeploymentPlan prepareReadyOwner(ServiceUser& user, const ndn::Name& id,
                                         const ndn::Name& provider, const std::string& handle)
  {
    DeploymentPlan plan;
    plan.setField("member.0.provider", provider.toUri());
    plan.setField("member.0.role", "/role");
    plan.setField("member.0.statusHandle", handle);
    // Keep another real declared member unready; this test observes readiness
    // admission and ACK retry without starting an unrelated activation.
    plan.setField("member.1.provider", provider.toUri());
    plan.setField("member.1.role", "/waiting-role");
    plan.setField("member.1.statusHandle", handle);
    auto& pending = user.m_pendingCalls[id];
    pending.serviceName = ndn::Name("/service");
    pending.deploymentPlan = plan;
    pending.selectionDigestsByProvider[provider.toUri()] = "selection";
    return plan;
  }
  static size_t readyCount(const ServiceUser& user, const ndn::Name& id)
  { return user.m_pendingCalls.at(id).deploymentReadyByMember.size(); }
  static void terminal(ServiceUser& user, const ndn::Name& id, bool value)
  { user.m_pendingCalls.at(id).timedOut = value; }
  static void revokeReadyOwner(ServiceUser& user)
  {
    const ndn::Name service("/service");
    const auto now = static_cast<uint64_t>(ndn::time::duration_cast<ndn::time::milliseconds>(
        ndn::time::system_clock::now().time_since_epoch()).count());
    PolicyStatusData status;
    status.setServiceName(service);
    status.setControllerVersion(ControllerVersion{1, 1});
    status.setValidity(now - 1, now + 60000);
    status.setPolicyDigest("sha256:" + std::string(64, 'a'));
    status.setControllerCertificate(ndn::Name("/controller/KEY/key/issuer").appendVersion(1));
    ndn::Buffer signature(1); signature[0] = 1; status.setSignature(signature);
    RevocationTarget target;
    target.kind = RevocationKind::IDENTITY; target.targetIdentity = user.identity;
    status.addRevocation(target);
    user.m_controllerPrefix = ndn::Name("/controller");
    auto inserted = user.m_revocationStates.emplace(service.toUri(), RevocationState(service));
    BOOST_REQUIRE(inserted.first->second.acceptStatus(status, now));
  }
};
}

namespace {

/** Read one TLV out of a block's value, by type, for the ABE content envelopes.
 *
 * The library writes its envelope with NDN TLV types in the long form (`0xFD` + two bytes), so this
 * walks both the type and the length encodings instead of assuming one byte each.
 */
std::optional<ndn::Buffer>
abeTlvField(const ndn::Block& block, std::uint32_t wanted)
{
  block.parse();
  const auto found = block.find(wanted);
  if (found == block.elements_end())
    return std::nullopt;
  return ndn::Buffer(found->value_begin(), found->value_end());
}

using namespace ndn_service_framework;
using namespace ndn_service_framework::test;
using namespace ndn_service_framework::test::naming_oracle;

// Keep hierarchical authorization identical in both ndn-cxx URI profiles.
constexpr const char* HIERARCHICAL_TEST_RULE = R"SCHEMA(
rule {
  id reply
  for data
  checker {
    type customized
    sig-type rsa-sha256
    key-locator {
      type name
      hyper-relation {
        k-regex "^(<>*)<KEY|8=KEY><>{1,3}$"
        k-expand "\\1"
        h-relation is-prefix-of
        p-regex "^(<>*)$"
        p-expand "\\1"
      }
    }
  }
}
)SCHEMA";

void pump(boost::asio::io_context& io, const std::function<bool()>& finished,
          std::chrono::seconds budget = std::chrono::seconds(3))
{
  const auto deadline = std::chrono::steady_clock::now() + budget;
  while (!finished() && std::chrono::steady_clock::now() < deadline) {
    io.poll(); io.restart(); std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  BOOST_REQUIRE(finished());
}
}

BOOST_AUTO_TEST_SUITE(NamingControlAuthorization, *boost::unit_test::fixture<ControllerSealFixture>())

BOOST_AUTO_TEST_CASE(DurableApplicationObjectRequiresAuthenticatedReceiptBeforeCommit)
{
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  const auto producer = keys.createIdentity(ndn::Name("/publication/producer")).getDefaultKey()
                          .getDefaultCertificate();
  const auto controller = keys.createIdentity(ndn::Name("/publication/authority")).getDefaultKey()
                            .getDefaultCertificate();
  ndn::DummyClientFace face(keys);
  const ndn::Name service("/test-service");
  const ndn::Name prefix = ndn::Name(producer.getIdentity()).append("OBJECT");
  const auto paramName = ndn::Name(controller.getIdentity()).append(ndn::nacabe::PUBLIC_PARAMS)
                          .append(ndn::nacabe::ABE_TYPE_KP_ABE).appendVersion(7);
  auto& abe = ndn::nacabe::algo::ABESupport::getInstance();
  ndn::nacabe::algo::PublicParams params;
  ndn::nacabe::algo::MasterKey master;
  abe.kpInit(params, master);
  const auto paramWire = params.toBuffer();
  ndn::util::Sha256 hash;
  hash << ndn::span<const uint8_t>(paramWire);
  const auto clockMs = [] {
    return ndn::time::duration_cast<ndn::time::milliseconds>(
      ndn::time::system_clock::now().time_since_epoch()).count();
  };
  const auto now = clockMs();
  PolicyStatusData status;
  status.setServiceName(service);
  status.setControllerCertificate(controller.getName());
  status.setControllerVersion({static_cast<uint64_t>(now), 2});
  status.setAbeMaterialVersion({static_cast<uint64_t>(now), 1});
  status.setAbePublicParametersName(paramName);
  status.setAbePublicParametersDigest("sha256:" + ndn::toHex(*hash.computeDigest(), false));
  status.setPolicyDigest("sha256:" + std::string(64, 'a'));
  bool wrongSigner = true;
  ndn::Name expectedReceipt;
  ndn::signal::ScopedConnection answer = face.onSendInterest.connect([&] (const ndn::Interest& i) {
    ndn::Data response(i.getName());
    auto signer = controller;
    if (i.getName() == paramName)
      response.setContent(paramWire);
    else if (i.getName().toUri().find("POLICY-STATUS") != std::string::npos) {
      const auto issued = clockMs();
      status.setValidity(issued - 1, issued + 4500);
      response.setContent(status.wireEncode());
    }
    else {
      const auto& body = i.getApplicationParameters();
      const ndn::Data mapping(ndn::Block(ndn::span<const uint8_t>(body.value(), body.value_size())));
      const auto receipt = makeHistoricalPublicationReceipt(mapping, producer, status, controller,
                                                            keys, clockMs());
      expectedReceipt = receipt.getFullName();
      response.setContent(expectedReceipt.wireEncode());
      if (wrongSigner)
        signer = producer;
    }
    keys.sign(response, ndn::security::signingByCertificate(signer));
    face.receive(response);
  });
  const ndn::Buffer bytes(170, 0x41);
  size_t commits = 0;
  const auto publish = [&] {
    publishHistoricalObject(face, keys, producer, controller, service, prefix, bytes,
      [&] (const HistoricalObjectPublication& object) {
        ++commits;
        BOOST_CHECK(object.receiptFullName == expectedReceipt);
        const auto binding = decodeHistoricalPublication(object.mapping);
        BOOST_REQUIRE(binding);
        BOOST_CHECK(binding->ckFullName == object.ck.getFullName());
        const auto ckRoot = object.ck.getName().getPrefix(-1);
        BOOST_REQUIRE(detail::isNacCkLocator(ckRoot, producer.getIdentity()));
        BOOST_CHECK(object.ck.getName()[-1] == ndn::name::Component::fromSegment(0));
        BOOST_REQUIRE(object.ck.getFinalBlock());
        BOOST_CHECK(*object.ck.getFinalBlock() == ndn::name::Component::fromSegment(0));
        BOOST_CHECK_EQUAL(binding->policy, "/PERMISSION/test-service");
        BOOST_REQUIRE_GT(object.segments.size(), 1U);
        BOOST_REQUIRE_EQUAL(binding->segments, object.segments.size());
        std::string encrypted;
        for (size_t i = 0; i < object.segments.size(); ++i) {
          const auto& packet = *object.segments[i];
          BOOST_CHECK(packet.getName() == ndn::Name(binding->objectName).appendSegment(i));
          const auto& content = packet.getContent();
          encrypted.append(reinterpret_cast<const char*>(content.value()), content.value_size());
        }
        HistoricalCkContent ck;
        HistoricalPayloadContent payload;
        const auto& content = object.ck.getContent();
        BOOST_REQUIRE(parseHistoricalCkContent(
          std::string(reinterpret_cast<const char*>(content.value()), content.value_size()), ck));
        BOOST_REQUIRE(parseHistoricalPayloadContent(encrypted, payload));
        auto key = abe.kpPrvKeyGen(params, master, binding->policy);
        const auto plain = decryptHistoricalPayload(std::string(paramWire.begin(), paramWire.end()),
                                                    ck, payload, key.toBuffer());
        BOOST_REQUIRE(plain);
        BOOST_CHECK_EQUAL(*plain, std::string(bytes.begin(), bytes.end()));
      }, 64);
  };
  BOOST_CHECK_EXCEPTION(publish(), std::runtime_error, [] (const auto& error) {
    return std::string(error.what()) == "Controller did not acknowledge the historical publication";
  });
  BOOST_CHECK_EQUAL(commits, 0U);
  wrongSigner = false;
  BOOST_REQUIRE_NO_THROW(publish());
  BOOST_CHECK_EQUAL(commits, 1U);
}

BOOST_AUTO_TEST_CASE(StatusQueryLifetimePreservesOtherRpcAndClockSkewBoundaries)
{
  struct ClockGuard
  {
    std::shared_ptr<ndn::time::UnitTestSystemClock> system =
      std::make_shared<ndn::time::UnitTestSystemClock>();

    ClockGuard()
    {
      system->setNow(ndn::time::milliseconds(1700000000000ULL));
      ndn::time::setCustomClocks(nullptr, system);
    }

    ~ClockGuard()
    {
      ndn::time::setCustomClocks();
    }
  } clock;
  const ndn::Name controller("/test/controller");
  constexpr uint64_t NOW_MS = 1700000000000ULL;
  const auto generatedNonce = makeControlQueryNonce();
  const auto opaqueSuffix = generatedNonce.substr(generatedNonce.find('-'));
  const auto query = [&] (const std::string& operation, uint64_t minted) {
    const auto parameters = encodeControlQueryParameters(
      {{}, operation == "POLICY-STATUS" ? ndn::Name("/HELLO") : ndn::Name(), 0, 0});
    ndn::Interest interest(makeControlRpcName(controller, operation, parameters,
      std::to_string(minted) + opaqueSuffix));
    interest.setApplicationParameters(parameters);
    return interest;
  };

  const auto status = query("POLICY-STATUS", NOW_MS - 9999);
  BOOST_REQUIRE(parseControlRpcName(status, controller, "POLICY-STATUS"));
  const auto expiry = controlNonceExpiry(controller, status);
  BOOST_REQUIRE(expiry);
  BOOST_CHECK_EQUAL(*expiry, NOW_MS + 1);
  clock.system->advance(ndn::time::milliseconds(1));
  BOOST_CHECK(!controlNonceExpiry(controller, status));
  clock.system->setNow(ndn::time::milliseconds(NOW_MS));
  BOOST_CHECK(!controlNonceExpiry(controller, query("POLICY-STATUS", NOW_MS - 10000)));

  const auto manifestExpiry = controlNonceExpiry(
    controller, query("POLICY-MANIFEST", NOW_MS - 299999));
  BOOST_REQUIRE(manifestExpiry);
  BOOST_CHECK_EQUAL(*manifestExpiry, NOW_MS + 1);
  BOOST_CHECK(!controlNonceExpiry(controller, query("POLICY-MANIFEST", NOW_MS - 300000)));

  const auto future = query("POLICY-STATUS", NOW_MS + 30000);
  const auto futureExpiry = controlNonceExpiry(controller, future);
  BOOST_REQUIRE(futureExpiry);
  BOOST_CHECK_EQUAL(*futureExpiry, NOW_MS + 40000);
  BOOST_CHECK(!controlNonceExpiry(controller, query("POLICY-STATUS", NOW_MS + 30001)));
  clock.system->advance(ndn::time::milliseconds(39999));
  BOOST_REQUIRE(controlNonceExpiry(controller, future));
  clock.system->advance(ndn::time::milliseconds(1));
  BOOST_CHECK(!controlNonceExpiry(controller, future));
}

BOOST_AUTO_TEST_CASE(UnconfiguredStatusRepliesRequireExactPreparedOwnerAndSigner)
{
  struct TransportBoundaryGuard
  {
    std::optional<std::string> previousAttempts;
    std::shared_ptr<ndn::time::UnitTestSteadyClock> steady =
      std::make_shared<ndn::time::UnitTestSteadyClock>();
    TransportBoundaryGuard()
    {
      if (const auto* value = ::getenv("NDNSF_PERMISSION_FETCH_MAX_ATTEMPTS")) {
        previousAttempts = value;
      }
      ::setenv("NDNSF_PERMISSION_FETCH_MAX_ATTEMPTS", "3", 1);
      ndn::time::setCustomClocks(steady, nullptr);
    }
    ~TransportBoundaryGuard()
    {
      ndn::time::setCustomClocks();
      if (previousAttempts) {
        ::setenv("NDNSF_PERMISSION_FETCH_MAX_ATTEMPTS", previousAttempts->c_str(), 1);
      }
      else ::unsetenv("NDNSF_PERMISSION_FETCH_MAX_ATTEMPTS");
    }
  } transportBoundary;
  struct GenerationState {
    std::optional<std::string> previous;
    std::filesystem::path path = std::filesystem::temp_directory_path() /
        ("spec201-status-query-owner-" + std::to_string(::getpid()) + ".bin");
    GenerationState() {
      if (const auto* value = ::getenv("NDNSF_CONTROLLER_GENERATION_STATE")) previous = value;
      ::setenv("NDNSF_CONTROLLER_GENERATION_STATE", path.c_str(), 1);
    }
    ~GenerationState() {
      if (previous) ::setenv("NDNSF_CONTROLLER_GENERATION_STATE", previous->c_str(), 1);
      else ::unsetenv("NDNSF_CONTROLLER_GENERATION_STATE");
      std::error_code ignored;
      std::filesystem::remove(path, ignored);
      std::filesystem::remove(path.string() + ".lock", ignored);
    }
  } state;
  // Reserved labels inside the Producer prefix must retain their boundary.
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  const auto issuer = makeRsaIdentity(keys, ndn::Name("/spec201/query-owner/NDNSF/RPC/controller"));
  const auto foreign = makeRsaIdentity(keys, ndn::Name("/spec201/query-owner/foreign"));
  const auto userCert = makeRsaIdentity(keys, ndn::Name("/spec201/query-owner/user"));
  const auto providerCert = makeRsaIdentity(keys, ndn::Name("/spec201/query-owner/provider"));
  IsolatedTestTrust statusTrust({issuer, foreign});
  ndn::DummyClientFace face(keys);
  ndn::ValidatorConfig validator(face);
  ServiceController controller(face, issuer, validator, ndnsf::test::testFixturePath("controller-policies.conf").string());
  const ndn::Name service("/HELLO"), producer = issuer.getIdentity();
  const auto status = controller.getPolicyStatus(service);
  ServiceUser user(ServiceUser::LocalMockTag{}, face, ndn::Name("/spec201/query-owner"),
                   userCert, issuer, statusTrust.schemaPath());
  ServiceProvider provider(ServiceProvider::LocalMockTag{}, face, ndn::Name("/spec201/query-owner"),
                           providerCert, issuer, statusTrust.schemaPath());
  const auto packet = [&](const ndn::Interest& query, const ndn::security::Certificate& signer) {
    ndn::Data data(query.getName());
    data.setContent(status.wireEncode());
    keys.sign(data, ndn::security::signingByCertificate(signer));
    return data;
  };
  const auto exercise = [&](auto& runtime) {
    const auto parameters = encodeControlQueryParameters({{}, service, 0, 0});
    ndn::Interest unowned(makeControlRpcName(producer, "POLICY-STATUS", parameters, makeControlQueryNonce()));
    unowned.setApplicationParameters(parameters);
    InvocationNamesOracle::policyStatus(runtime, unowned, packet(unowned, issuer));
    BOOST_REQUIRE(!runtime.getControllerVersion());
    auto prepared = InvocationNamesOracle::policyStatusQuery(runtime, producer, service);
    BOOST_REQUIRE(prepared);
    const auto oldQuery = *prepared;
    const auto oldTicket = InvocationNamesOracle::policyStatusTicket(runtime, service);
    prepared = InvocationNamesOracle::replacePolicyStatusQuery(runtime, producer, service);
    BOOST_REQUIRE(prepared);
    BOOST_CHECK(prepared->getName() != oldQuery.getName());
    const auto replacementTicket = InvocationNamesOracle::policyStatusTicket(runtime, service);
    BOOST_REQUIRE(replacementTicket != oldTicket);
    InvocationNamesOracle::latePolicyStatusCallbacks(
      runtime, oldQuery, packet(oldQuery, issuer), oldTicket);
    BOOST_CHECK_EQUAL(InvocationNamesOracle::policyStatusTicket(runtime, service), replacementTicket);
    BOOST_REQUIRE(!runtime.getControllerVersion());
    // Bootstrap must retain the exact Controller even after the short-lived
    // prepared-query cache is evicted, without accepting a different signer.
    InvocationNamesOracle::evictPreparedControlQueries(runtime);
    // Same call identity with a different nonce is still unowned.
    InvocationNamesOracle::policyStatus(runtime, unowned, packet(unowned, issuer));
    BOOST_REQUIRE(!runtime.getControllerVersion());
    // This foreign signer is explicitly anchored, so rejection must retain
    // the exact requested Controller binding after cryptographic validation.
    InvocationNamesOracle::policyStatus(runtime, *prepared, packet(*prepared, foreign));
    BOOST_REQUIRE(!runtime.getControllerVersion());
    InvocationNamesOracle::policyStatus(runtime, *prepared, packet(*prepared, issuer));
    BOOST_REQUIRE(runtime.getControllerVersion());
    BOOST_CHECK(*runtime.getControllerVersion() == status.getControllerVersion());
    BOOST_CHECK_EQUAL(InvocationNamesOracle::policyStatusTicket(runtime, service), 0);
    InvocationNamesOracle::latePolicyStatusCallbacks(
      runtime, oldQuery, packet(oldQuery, issuer), oldTicket);
    BOOST_CHECK_EQUAL(InvocationNamesOracle::policyStatusTicket(runtime, service), 0);

    // Exercise the production dispatcher with steady time, independently of
    // wall-clock query timestamps. This is not a scheduler-delivery test.
    const auto first = InvocationNamesOracle::policyStatusQuery(runtime, producer, service);
    BOOST_REQUIRE(first);
    const auto firstTicket = InvocationNamesOracle::policyStatusTicket(runtime, service);
    transportBoundary.steady->advance(ndn::time::milliseconds(9999));
    const auto second = InvocationNamesOracle::retryPolicyStatusQuery(runtime, producer, service);
    BOOST_REQUIRE(second);
    BOOST_CHECK(first->getName() == second->getName());
    BOOST_CHECK(first->getNonce() != second->getNonce());
    transportBoundary.steady->advance(ndn::time::milliseconds(1));
    InvocationNamesOracle::evictPreparedControlQueries(runtime);
    const auto third = InvocationNamesOracle::retryPolicyStatusQuery(runtime, producer, service);
    BOOST_REQUIRE(third);
    BOOST_CHECK(third->getName() != second->getName());
    const auto thirdTicket = InvocationNamesOracle::policyStatusTicket(runtime, service);
    InvocationNamesOracle::latePolicyStatusCallbacks(runtime, *first, packet(*first, issuer),
                                                    firstTicket);
    BOOST_CHECK_EQUAL(InvocationNamesOracle::policyStatusTicket(runtime, service), thirdTicket);
    // Renewing the name cannot reset the three-attempt transport budget.
    BOOST_CHECK(!InvocationNamesOracle::retryPolicyStatusQuery(runtime, producer, service));
    BOOST_CHECK_EQUAL(InvocationNamesOracle::policyStatusTicket(runtime, service), 0);

    const auto rebound = InvocationNamesOracle::policyStatusQuery(runtime, producer, service);
    BOOST_REQUIRE(rebound);
    const auto reboundTicket = InvocationNamesOracle::policyStatusTicket(runtime, service);
    InvocationNamesOracle::configureController(runtime, foreign.getIdentity());
    InvocationNamesOracle::policyStatus(runtime, *rebound, packet(*rebound, issuer));
    BOOST_CHECK_EQUAL(InvocationNamesOracle::policyStatusTicket(runtime, service), 0);
    InvocationNamesOracle::configureController(runtime, producer);
    const auto restarted = InvocationNamesOracle::policyStatusQuery(runtime, producer, service);
    BOOST_REQUIRE(restarted);
    const auto restartedTicket = InvocationNamesOracle::policyStatusTicket(runtime, service);
    InvocationNamesOracle::latePolicyStatusCallbacks(runtime, *rebound, packet(*rebound, issuer),
                                                    reboundTicket);
    BOOST_CHECK_EQUAL(InvocationNamesOracle::policyStatusTicket(runtime, service), restartedTicket);
    InvocationNamesOracle::policyStatus(runtime, *restarted, packet(*restarted, issuer));
    BOOST_REQUIRE_EQUAL(InvocationNamesOracle::policyStatusTicket(runtime, service), 0);

    auto higher = status.getControllerVersion();
    ++higher.controllerEpoch;
    auto highest = higher;
    ++highest.controllerEpoch;
    InvocationNamesOracle::authenticatedVersionHint(runtime, service, higher);
    const auto hinted = InvocationNamesOracle::policyStatusQuery(runtime, producer, service);
    BOOST_REQUIRE(hinted);
    const auto hintedTicket = InvocationNamesOracle::policyStatusTicket(runtime, service);
    InvocationNamesOracle::authenticatedVersionHint(runtime, service, highest);
    const auto latest = InvocationNamesOracle::policyStatusQuery(runtime, producer, service);
    BOOST_REQUIRE(latest);
    const auto latestTicket = InvocationNamesOracle::policyStatusTicket(runtime, service);
    BOOST_CHECK(latestTicket != hintedTicket);
    BOOST_CHECK(latest->getName() != hinted->getName());
    const auto currentQuery = decodeControlQueryParameters(latest->getApplicationParameters());
    BOOST_REQUIRE(currentQuery);
    BOOST_CHECK_EQUAL(currentQuery->generation, 0);
    BOOST_CHECK_EQUAL(currentQuery->epoch, 0);
    InvocationNamesOracle::authenticatedVersionHint(runtime, service, highest);
    InvocationNamesOracle::authenticatedVersionHint(runtime, service, higher);
    BOOST_CHECK_EQUAL(InvocationNamesOracle::policyStatusTicket(runtime, service), latestTicket);
    // A correctly signed old status cannot satisfy the higher coalesced hint.
    InvocationNamesOracle::policyStatus(runtime, *latest, packet(*latest, issuer));
    BOOST_REQUIRE(runtime.getControllerVersion());
    BOOST_CHECK(*runtime.getControllerVersion() == status.getControllerVersion());
    BOOST_CHECK_EQUAL(InvocationNamesOracle::policyStatusTicket(runtime, service), latestTicket);
    auto advancedStatus = status;
    advancedStatus.setControllerVersion(highest);
    ndn::Data advanced(latest->getName());
    advanced.setContent(advancedStatus.wireEncode());
    keys.sign(advanced, ndn::security::signingByCertificate(issuer));
    InvocationNamesOracle::policyStatus(runtime, *latest, advanced);
    BOOST_REQUIRE(runtime.getControllerVersion());
    BOOST_CHECK(*runtime.getControllerVersion() == highest);
    BOOST_CHECK_EQUAL(InvocationNamesOracle::policyStatusTicket(runtime, service), 0);

    // Real MessageValidator posts validation on the Face and returns first.
    // Change authority before delivering that queued validation work.
    InvocationNamesOracle::bindConfiguredValidator(runtime, face,
      ndn::Name("/spec201/query-owner"), statusTrust.schemaPath());
    const auto delayed = InvocationNamesOracle::policyStatusQuery(runtime, producer, service);
    BOOST_REQUIRE(delayed);
    auto later = highest;
    ++later.controllerEpoch;
    advancedStatus.setControllerVersion(later);
    ndn::Data delayedData(delayed->getName());
    delayedData.setContent(advancedStatus.wireEncode());
    keys.sign(delayedData, ndn::security::signingByCertificate(issuer));
    InvocationNamesOracle::policyStatus(runtime, *delayed, delayedData);
    BOOST_REQUIRE(InvocationNamesOracle::policyStatusTicket(runtime, service) != 0);
    InvocationNamesOracle::configureController(runtime, foreign.getIdentity());
    const auto validationDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (InvocationNamesOracle::policyStatusTicket(runtime, service) != 0 &&
           std::chrono::steady_clock::now() < validationDeadline) {
      face.processEvents(ndn::time::milliseconds(-1));
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    BOOST_CHECK_EQUAL(InvocationNamesOracle::policyStatusTicket(runtime, service), 0);
    BOOST_REQUIRE(runtime.getControllerVersion());
    BOOST_CHECK(*runtime.getControllerVersion() == highest);
    // Positive control: the same status/signer succeeds through the asynchronous
    // validator when the Controller binding remains unchanged.
    InvocationNamesOracle::configureController(runtime, producer);
    const auto control = InvocationNamesOracle::policyStatusQuery(runtime, producer, service);
    BOOST_REQUIRE(control);
    ndn::Data controlData(control->getName());
    controlData.setContent(advancedStatus.wireEncode());
    keys.sign(controlData, ndn::security::signingByCertificate(issuer));
    InvocationNamesOracle::policyStatus(runtime, *control, controlData);
    const auto controlDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (InvocationNamesOracle::policyStatusTicket(runtime, service) != 0 &&
           std::chrono::steady_clock::now() < controlDeadline) {
      face.processEvents(ndn::time::milliseconds(-1));
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    BOOST_CHECK_EQUAL(InvocationNamesOracle::policyStatusTicket(runtime, service), 0);
    BOOST_REQUIRE(runtime.getControllerVersion());
    BOOST_CHECK(*runtime.getControllerVersion() == later);
  };
  exercise(user);
  exercise(provider);
}

BOOST_AUTO_TEST_CASE(LegacyHybridMessageCategoriesUseComponentValuesInBothUriProfiles)
{
  for (const auto* type : {"REQUEST", "ACK", "SELECTION", "RESPONSE", "EVENT"}) {
    const auto name = ndn::Name("/producer").append("NDNSF").append(type).append("tail");
    BOOST_CHECK_EQUAL(hybridMessageTypeForName(name), type);
    BOOST_CHECK_EQUAL(hybridMessageTypeForName(
      ndn::Name(name.toUri(ndn::name::UriFormat::CANONICAL))), type);
    BOOST_CHECK_EQUAL(hybridMessageTypeForName(
      ndn::Name(name.toUri(ndn::name::UriFormat::ALTERNATE))), type);
  }
}

BOOST_AUTO_TEST_CASE(DeploymentControlCarriersContainExactlyOneCanonicalMessage)
{
  ProviderReadyMessage original;
  original.setField("requestId", "/request");
  original.setField("providerIdentity", "/provider");
  const auto encoded = original.WireEncode();
  ndn::Data packet(ndn::Name("/provider/control"));
  packet.setContent(encoded);
  ndn::Interest query(ndn::Name("/user/control"));
  query.setApplicationParameters(encoded);
  for (const auto& carrier : {encoded, packet.getContent(), query.getApplicationParameters()}) {
    ProviderReadyMessage decoded;
    BOOST_REQUIRE(decoded.WireDecode(carrier));
    BOOST_CHECK(decoded.WireEncode() == encoded);
    BOOST_CHECK_EQUAL(decoded.computeDigest(), original.computeDigest());
  }
  ndn::Block siblings(ndn::tlv::Content);
  siblings.push_back(encoded); siblings.push_back(encoded); siblings.encode();
  ndn::Block nested(ndn::tlv::Content);
  nested.push_back(query.getApplicationParameters()); nested.encode();
  ndn::Block wrong(ndn::tlv::InterestSignatureInfo);
  wrong.push_back(encoded); wrong.encode();
  Bytes trailingBytes(encoded.begin(), encoded.end()); trailingBytes.push_back(0);
  const auto trailing = ndn::makeBinaryBlock(ndn::tlv::Content, trailingBytes.begin(), trailingBytes.end());
  Bytes oversized(DeploymentControlMessage::MAX_WIRE_SIZE + 1, 0);
  const auto tooLarge = ndn::makeBinaryBlock(ndn::tlv::Content, oversized.begin(), oversized.end());
  for (const auto& invalid : {siblings, nested, wrong, trailing, tooLarge}) {
    ProviderReadyMessage decoded;
    BOOST_REQUIRE(decoded.WireDecode(encoded));
    BOOST_CHECK(!decoded.WireDecode(invalid));
    BOOST_CHECK(decoded.WireEncode() == encoded);
  }
}

BOOST_AUTO_TEST_CASE(CurrentRpcNamesBindExactParameterWireAndActor)
{
  const ndn::Name producer("/spec201/NDNSF/POLICY-MANIFEST/controller");
  ControlQueryParameters query{ndn::Name("/org/user"), ndn::Name(), 0, 0};
  const auto parameters = encodeControlQueryParameters(query);
  ndn::Interest normalized; normalized.setApplicationParameters(parameters);
  const auto& parameterWire = normalized.getApplicationParameters();
  auto expected = producer;
  expected.append("NDNSF").append("RPC").append("USER-PERMISSIONS")
    .append(commitment("ndnsf-naming/control-call", {
      {1, 2, utf8("USER-PERMISSIONS")},
      {2, 4, {parameterWire.data(), parameterWire.data() + parameterWire.size()}}}))
    .append("independent-query");
  const auto logical = makeControlRpcName(producer, "USER-PERMISSIONS", parameters, "independent-query");
  BOOST_CHECK(logical.wireEncode() == expected.wireEncode());
  ndn::Interest interest(logical); interest.setApplicationParameters(parameters);
  BOOST_REQUIRE(parseControlRpcName(interest, producer, "USER-PERMISSIONS"));
  BOOST_CHECK(!parseControlRpcName(interest, ndn::Name("/spec201"), "USER-PERMISSIONS"));
  BOOST_CHECK(!parseControlRpcName(interest, producer, "PROVIDER-PERMISSIONS"));
  auto changed = interest;
  changed.setApplicationParameters(encodeControlQueryParameters({ndn::Name("/foreign"), {}, 0, 0}));
  BOOST_CHECK(!parseControlRpcName(changed, producer, "USER-PERMISSIONS"));
  BOOST_REQUIRE(decodeControlQueryParameters(interest.getApplicationParameters()));
  BOOST_CHECK(decodeControlQueryParameters(interest.getApplicationParameters())->subject == query.subject);
}

BOOST_AUTO_TEST_CASE(AuthorityReadinessRpcBindsOriginalChallengeAndFinalParametersDigest)
{
  const ndn::Name actor("/authority/complete");
  const std::string challenge = "/8=authority/8=PUBPARAMS|sha256:" + std::string(64, 'a');
  const auto parameters = ndn::makeStringBlock(ndn::tlv::Content, challenge);
  ndn::Interest query(makeControlRpcName(actor, "AA-READY", parameters, "challenge"));
  query.setApplicationParameters(parameters); query.setHopLimit(1); query.setCanBePrefix(false);
  auto expected = actor;
  const auto app = query.getApplicationParameters();
  expected.append("NDNSF").append("RPC").append("AA-READY")
    .append(commitment("ndnsf-naming/control-call", {
      {1, 2, utf8("AA-READY")}, {2, 4, Bytes(app.data(), app.data() + app.size())}}))
    .append("challenge").append(query.getName()[-1]);
  BOOST_CHECK(expected.wireEncode() == query.getName().wireEncode());
  BOOST_REQUIRE(parseControlRpcName(query, actor, "AA-READY"));
  BOOST_CHECK(query.isParametersDigestValid());
  auto changed = query; changed.setApplicationParameters(ndn::makeStringBlock(ndn::tlv::Content, "changed"));
  changed.setName(query.getName()); BOOST_CHECK(!parseControlRpcName(changed, actor, "AA-READY"));
}

BOOST_AUTO_TEST_CASE(DeploymentRecordsMatchIndependentPaperComponentWire)
{
  const ndn::Name producer("/org/NDNSF/GRANT/user");
  const ndn::Name application("/app/NDNSF/DEPLOYMENT/demo");
  auto definition = producer;
  definition.append("NDNSF").append("DEPLOYMENT")
    .append(ndn::name::Component("name=" + application.toUri(ndn::name::UriFormat::CANONICAL)))
    .append(commitment("ndnsf-naming/deployment", {{1, 1, wire(application)}, {2, 2, utf8("deployment/one")}}));
  auto activation = definition;
  activation.append("REVISION").append(repeatedDigest(0xbb)).append("ACTIVATION").append(repeatedDigest(0xcc));
  definition.append("DEFINITION").append(repeatedDigest(0xcc));
  BOOST_CHECK(makeDeploymentRecordName(producer, application, "deployment/one", "DEFINITION", "", 0,
                                      digestText('c')).wireEncode() == definition.wireEncode());
  BOOST_CHECK(makeDeploymentRecordName(producer, application, "deployment/one", "ACTIVATION", digestText('b'), 0,
                                      digestText('c')).wireEncode() == activation.wireEncode());
  auto revocation = activation.getPrefix(-2);
  revocation.append("REVOCATION").append("EPOCH").append("257").append(repeatedDigest(0xcc));
  BOOST_CHECK(makeDeploymentRecordName(producer, application, "deployment/one", "REVOCATION", digestText('b'), 257,
                                      digestText('c')).wireEncode() == revocation.wireEncode());
  BOOST_CHECK_THROW(makeDeploymentRecordName(producer, application, "deployment/one", "ACTIVATION", digestText('b'), 1,
                                           digestText('c')), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(PermissionTableUsesCompleteNameWireAndKeepsEpochFence)
{
  ServiceAuthorizationTable table;
  const ndn::Name providerService("/org/provider/SERVICE/service"), service("/service");
  BOOST_REQUIRE(table.replacePermissions(tlv::UserPermission, 7, {{
    providerService.toUri(ndn::name::UriFormat::ALTERNATE),
    service.toUri(ndn::name::UriFormat::CANONICAL), tlv::UserPermission, 7}}));
  BOOST_CHECK(table.contains(providerService.toUri(ndn::name::UriFormat::CANONICAL),
                            service.toUri(ndn::name::UriFormat::ALTERNATE), tlv::UserPermission));
  BOOST_CHECK(!table.upsert({providerService.toUri(), service.toUri(), tlv::UserPermission, 6}));
  BOOST_CHECK(!table.replacePermissions(tlv::UserPermission, 8, {
    {providerService.toUri(ndn::name::UriFormat::CANONICAL), service.toUri(), tlv::UserPermission, 8},
    {providerService.toUri(ndn::name::UriFormat::ALTERNATE), "/foreign", tlv::UserPermission, 8}}));
  BOOST_REQUIRE(table.find(providerService.toUri()));
  BOOST_CHECK_EQUAL(table.find(providerService.toUri())->policyEpoch, 7);
  BOOST_CHECK(!table.find("/"));
  BOOST_CHECK(!table.contains(providerService.toUri(), "/", tlv::UserPermission));
}

BOOST_AUTO_TEST_CASE(PrefixOnlyControllerBootstrapCannotAdmitForgedData)
{
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  const ndn::Name controller("/spec201/control/controller"), foreign("/spec201/control/user");
  const ndn::Name root("/spec201/control");
  const auto rootIdentity = keys.createIdentity(root, ndn::RsaKeyParams(2048));
  const auto controllerKey = keys.createIdentity(controller, ndn::RsaKeyParams(2048)).getDefaultKey();
  const auto foreignKey = keys.createIdentity(foreign, ndn::RsaKeyParams(2048)).getDefaultKey();
  for (const auto& key : {controllerKey, foreignKey}) {
    const auto issued = keys.makeCertificate(key, ndn::security::signingByIdentity(root));
    keys.addCertificate(key, issued); keys.setDefaultCertificate(key, issued);
    BOOST_REQUIRE(ndn::security::verifySignature(issued, rootIdentity.getDefaultKey()));
  }
  IsolatedTestTrust trust;
  const auto schema = ndnsf_distributed_repo::tests::writeFixedKeychainTrust(
    std::filesystem::path(trust.schemaPath()).parent_path(),
    {rootIdentity.getDefaultKey().getDefaultCertificate()});
  boost::asio::io_context io;
  ndn::DummyClientFace face(io, keys);
  auto validator = std::make_shared<MessageValidator>(schema, std::nullopt, &face);
  ndn::Data original(ndn::Name(controller).append("NDNSF").append("POLICY-MANIFEST"));
  original.setContent("original"); keys.sign(original, ndn::security::signingByIdentity(controller));
  auto certificateRequests = std::make_shared<std::vector<std::string>>();
  auto certificateReplies = std::make_shared<size_t>(0);
  const std::vector<ndn::security::Certificate> originalCertificates{
    controllerKey.getDefaultCertificate(), foreignKey.getDefaultCertificate()};
  ndn::signal::ScopedConnection observeRequests = face.onSendInterest.connect(
    [certificateRequests, certificateReplies, originalCertificates, &face](const ndn::Interest& interest) {
      certificateRequests->push_back(interest.getName().toUri(ndn::name::UriFormat::CANONICAL) +
        " CanBePrefix=" + (interest.getCanBePrefix() ? "true" : "false"));
      for (const auto& certificate : originalCertificates) {
        if (interest.matchesData(certificate)) {
          ++*certificateReplies; face.receive(certificate); return;
        }
      }
    });
  auto validate = [&](const ndn::Data& packet, bool success) {
    bool done = false;
    validator->validate(packet,
      [&](const ndn::Data&) { BOOST_CHECK(success); done = true; },
      [&](const ndn::Data&, const auto&) { BOOST_CHECK(!success); done = true; });
    pump(io, [&] { return done; });
  };
  validate(original, true);
  auto tampered = original; tampered.setContent("forged without signature");
  validate(tampered, false);
  auto invalidSignature = original;
  const auto& signature = original.getSignatureValue();
  Bytes damaged(signature.value(), signature.value() + signature.value_size());
  BOOST_REQUIRE(!damaged.empty()); damaged.front() ^= 1;
  invalidSignature.setSignatureValue(ndn::span<const uint8_t>(damaged.data(), damaged.size()));
  validate(invalidSignature, false);
  auto wrongActor = original;
  keys.sign(wrongActor, ndn::security::signingByIdentity(foreign));
  BOOST_REQUIRE(ndn::security::verifySignature(wrongActor,
      keys.getPib().getIdentity(foreign).getDefaultKey()));
  // Keep test assertions outside the asynchronous validator callback stack.
  auto validateConfigured = [&](const ndn::Data& packet, bool expected) {
    struct Result { bool done = false; bool accepted = false; std::string error; };
    auto result = std::make_shared<Result>();
    validator->validateWithConfiguredTrustSchema(packet,
      [result](const ndn::Data&) { result->accepted = true; result->done = true; },
      [result](const ndn::Data&, const ndn::security::ValidationError& error) {
        std::ostringstream text; text << error;
        result->error = text.str(); result->done = true;
      });
    pump(io, [result] { return result->done; });
    std::ostringstream diagnostic;
    diagnostic << "configured result=" << result->accepted << " error=" << result->error;
    for (const auto& request : *certificateRequests) diagnostic << " certificate Interest=" << request;
    BOOST_REQUIRE_MESSAGE(result->accepted == expected, diagnostic.str());
  };
  validateConfigured(original, true);
  BOOST_CHECK_GT(*certificateReplies, 0U);
  validateConfigured(tampered, false);
  validateConfigured(invalidSignature, false);
  validateConfigured(wrongActor, false);
}

BOOST_AUTO_TEST_CASE(AsyncValidatorOwnerSurvivesCallerReleaseAndTerminates)
{
  for (bool configured : {false, true}) {
    for (unsigned mode : {0U, 1U, 2U, 3U, 4U}) {
      // The configured path additionally observes the installed 4x4s retry
      // timeout. Both entry points observe completion and Face cancellation.
      if (!configured && mode >= 2) continue;
      ndn::KeyChain keys("pib-memory:", "tpm-memory:");
      const ndn::Name root("/spec201/control");
      const auto rootIdentity = keys.createIdentity(root, ndn::RsaKeyParams(2048));
      auto actor = root; actor.append("retained-owner")
        .append(configured ? "configured" : "ordinary").append(std::to_string(mode).c_str());
      const auto actorKey = keys.createIdentity(actor, ndn::RsaKeyParams(2048)).getDefaultKey();
      const auto certificate = keys.makeCertificate(actorKey, ndn::security::signingByIdentity(root));
      keys.addCertificate(actorKey, certificate); keys.setDefaultCertificate(actorKey, certificate);
      IsolatedTestTrust trust;
      const auto schema = ndnsf_distributed_repo::tests::writeFixedKeychainTrust(
        std::filesystem::path(trust.schemaPath()).parent_path(),
        {rootIdentity.getDefaultKey().getDefaultCertificate()});
      boost::asio::io_context io;
      ndn::DummyClientFace face(io, keys);
      const auto parameters = ndn::makeStringBlock(ndn::tlv::Content, "owner-lifetime");
      ndn::Interest query(makeControlRpcName(actor, "POLICY-MANIFEST", parameters,
          makeControlQueryNonce()));
      query.setApplicationParameters(parameters);
      ndn::Data packet(query.getName());
      packet.setContent("original"); keys.sign(packet, ndn::security::signingByIdentity(actor));
      struct Result {
        bool requested = false; bool matchesOriginal = false; bool done = false;
        size_t success = 0; size_t failure = 0; size_t interestCount = 0; std::string error;
        std::optional<ndn::Interest> certificateInterest;
      };
      auto result = std::make_shared<Result>();
      ndn::signal::ScopedConnection observe = face.onSendInterest.connect(
        [result, certificate, &face, mode](const ndn::Interest& interest) {
          result->requested = true; result->matchesOriginal = interest.matchesData(certificate);
          result->certificateInterest = interest;
          ++result->interestCount;
          if (mode == 4 && result->interestCount == 2 && result->matchesOriginal)
            face.receive(certificate);
        });
      auto validator = std::make_shared<MessageValidator>(schema, std::nullopt, &face);
      const std::weak_ptr<MessageValidator> weakOwner(validator);
      auto success = [result](const ndn::Data&) { ++result->success; result->done = true; };
      auto failure = [result](const ndn::Data&, const ndn::security::ValidationError& error) {
        ++result->failure; result->done = true;
        std::ostringstream text; text << error; result->error = text.str();
      };
      if (configured) validator->validateWithConfiguredTrustSchema(packet, success, failure);
      else validator->validate(packet, success, failure);
      pump(io, [result] { return result->requested || result->done; });
      BOOST_REQUIRE_MESSAGE(result->requested && !result->done, result->error);
      BOOST_REQUIRE(result->matchesOriginal);
      BOOST_REQUIRE_GT(face.getNPendingInterests(), 0U);
      validator.reset();
      BOOST_CHECK(!weakOwner.expired());
      if (mode == 0) face.receive(certificate);
      else if (mode == 1) face.shutdown();
      else if (mode == 3 || mode == 4) {
        // Face.shutdown does not cancel a separate Scheduler. Keep the
        // borrowed Face alive while the original Nack retry reaches its PIT;
        // cancellation of that pending Face operation must release the owner.
        BOOST_REQUIRE(result->certificateInterest.has_value());
        ndn::lp::Nack nack(*result->certificateInterest);
        nack.setReason(ndn::lp::NackReason::NO_ROUTE);
        face.receive(nack);
        if (mode == 3) {
          face.shutdown();
          pump(io, [result] { return result->interestCount == 2; }, std::chrono::seconds(3));
          BOOST_REQUIRE(!result->done);
          BOOST_REQUIRE(!weakOwner.expired());
          BOOST_REQUIRE_GT(face.getNPendingInterests(), 0U);
          face.shutdown();
        }
      }
      pump(io, [result, weakOwner] { return result->done && weakOwner.expired(); },
           mode == 2 ? std::chrono::seconds(20) : std::chrono::seconds(3));
      const bool completesSuccessfully = mode == 0 || mode == 4;
      BOOST_CHECK_EQUAL(result->success, completesSuccessfully ? 1U : 0U);
      BOOST_CHECK_EQUAL(result->failure, completesSuccessfully ? 0U : 1U);
      if (mode == 2) BOOST_CHECK_MESSAGE(result->error.find("Timeout after exhausting") != std::string::npos,
                                       result->error);
      if (mode == 3 || mode == 4) BOOST_CHECK_EQUAL(result->interestCount, 2U);
      BOOST_CHECK_EQUAL(face.getNPendingInterests(), 0U);
      BOOST_CHECK(weakOwner.expired());
    }
  }
}

BOOST_AUTO_TEST_CASE(StackValidatorRejectsEscapingCertificateValidation)
{
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  const ndn::Name root("/spec201/control"), actor("/spec201/control/stack-owner");
  const auto rootIdentity = keys.createIdentity(root, ndn::RsaKeyParams(2048));
  const auto key = keys.createIdentity(actor, ndn::RsaKeyParams(2048)).getDefaultKey();
  const auto certificate = keys.makeCertificate(key, ndn::security::signingByIdentity(root));
  keys.addCertificate(key, certificate); keys.setDefaultCertificate(key, certificate);
  IsolatedTestTrust trust;
  const auto schema = ndnsf_distributed_repo::tests::writeFixedKeychainTrust(
    std::filesystem::path(trust.schemaPath()).parent_path(),
    {rootIdentity.getDefaultKey().getDefaultCertificate()});
  boost::asio::io_context io; ndn::DummyClientFace face(io, keys);
  MessageValidator validator(schema, std::nullopt, &face);
  ndn::Data packet(ndn::Name(actor).append("NDNSF").append("POLICY-MANIFEST"));
  packet.setContent("original"); keys.sign(packet, ndn::security::signingByIdentity(actor));
  size_t successes = 0, failures = 0;
  auto success = [&](const ndn::Data&) { ++successes; };
  auto failure = [&](const ndn::Data&, const ndn::security::ValidationError& error) {
    ++failures; BOOST_CHECK_EQUAL(error.getCode(), ndn::security::ValidationError::IMPLEMENTATION_ERROR);
  };
  validator.validateWithConfiguredTrustSchema(packet, success, failure);
  validator.validate(packet, success, failure);
  BOOST_CHECK_EQUAL(successes, 0U); BOOST_CHECK_EQUAL(failures, 2U);
  BOOST_CHECK_EQUAL(face.getNPendingInterests(), 0U);
}

BOOST_AUTO_TEST_CASE(ActualSelectionStatusQueryPreservesOriginalAndRefreshesCurrentState)
{
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  boost::asio::io_context io;
  ndn::DummyClientFace providerFace(io, keys), userFace(io, keys);
  const ndn::Name root("/spec201/control");
  const auto rootIdentity = keys.createIdentity(root, ndn::RsaKeyParams(2048));
  const auto issue = [&](const ndn::Name& name) {
    const auto key = keys.createIdentity(name, ndn::RsaKeyParams(2048)).getDefaultKey();
    const auto certificate = keys.makeCertificate(key, ndn::security::signingByIdentity(root));
    keys.addCertificate(key, certificate); keys.setDefaultCertificate(key, certificate);
    BOOST_REQUIRE(ndn::security::verifySignature(certificate, rootIdentity.getDefaultKey()));
    return certificate;
  };
  const auto actor = issue(ndn::Name("/spec201/control/NDNSF/SELECTION-STATUS/provider"));
  const auto requester = issue(ndn::Name("/spec201/control/status/user"));
  const auto aa = issue(ndn::Name("/spec201/control/status/authority"));
  const auto foreign = issue(ndn::Name("/spec201/control/status/foreign"));
  IsolatedTestTrust trust;
  const auto schema = ndnsf_distributed_repo::tests::writeFixedKeychainTrust(
    std::filesystem::path(trust.schemaPath()).parent_path(),
    {rootIdentity.getDefaultKey().getDefaultCertificate()});
  const ndn::Name service("/service/NDNSF/REQUEST/tail");
  const std::string digest = "selection-digest/full";
  LocalServiceProvider provider(providerFace, ndn::Name("/spec201/status/group"), actor, aa,
                                schema);
  LocalServiceUser user(userFace, ndn::Name("/spec201/status/group"), requester, aa,
                        schema);
  provider.useSigningKeyChainForTest(keys);
  user.useSigningKeyChainForSigningOnlyForTest(keys);
  InvocationNamesOracle::bindConfiguredValidator(user, userFace,
      ndn::Name("/spec201/status/group"), schema);
  provider.setSelectionStatusQueryable(service, true);
  InvocationNamesOracle::status(provider, actor.getIdentity(), service, digest, SelectionExecutionState::Received);
  enum class Fault { None, Signature, ForeignSigner };
  Fault fault = Fault::None;
  size_t originalCertificateReplies = 0;
  std::vector<ndn::Interest> queries;
  std::vector<ndn::Data> replies;
  ndn::signal::ScopedConnection toProvider = userFace.onSendInterest.connect([&](const ndn::Interest& interest) {
    for (const auto& certificate : {actor, requester, aa, foreign,
                                   rootIdentity.getDefaultKey().getDefaultCertificate()}) {
      if (interest.matchesData(certificate)) {
        ++originalCertificateReplies;
        userFace.receive(certificate);
        return;
      }
    }
    if (!parseSelectionStatusQueryName(interest, actor.getIdentity())) return;
    queries.push_back(interest);
    BOOST_REQUIRE(InvocationNamesOracle::statusReply(provider, interest));
  });
  ndn::signal::ScopedConnection toUser = providerFace.onSendData.connect([&](const ndn::Data& data) {
    if (!actor.getIdentity().isPrefixOf(data.getName())) return;
    replies.push_back(data);
    auto delivered = data;
    if (fault == Fault::Signature) {
      const auto& originalSignature = data.getSignatureValue();
      Bytes damaged(originalSignature.value(), originalSignature.value() + originalSignature.value_size());
      BOOST_REQUIRE(!damaged.empty()); damaged.front() ^= 1;
      delivered.setSignatureValue(ndn::span<const uint8_t>(damaged.data(), damaged.size()));
    }
    else if (fault == Fault::ForeignSigner) {
      keys.sign(delivered, ndn::security::signingByCertificate(foreign));
      BOOST_REQUIRE(ndn::security::verifySignature(delivered, foreign));
    }
    userFace.receive(delivered);
  });
  auto query = [&] (SelectionExecutionState expected) {
    bool complete = false;
    user.QuerySelectionStatus(actor.getIdentity(), service, digest,
      [&](const SelectionExecutionStatus& status) { BOOST_CHECK(status.state == expected); complete = true; },
      [](const ndn::Name&) { BOOST_FAIL("actual status query timed out or failed validation"); }, 1000);
    pump(io, [&] { return complete; });
  };
  query(SelectionExecutionState::Received);
  BOOST_REQUIRE_EQUAL(queries.size(), 1);
  BOOST_REQUIRE_EQUAL(replies.size(), 1);
  BOOST_CHECK_GT(originalCertificateReplies, 0);
  const auto original = replies.front().wireEncode();
  BOOST_CHECK(ndn::security::verifySignature(replies.front(), actor));
  InvocationNamesOracle::status(provider, actor.getIdentity(), service, digest, SelectionExecutionState::Completed);
  BOOST_REQUIRE(InvocationNamesOracle::statusReply(provider, queries.front()));
  io.restart(); io.poll();
  BOOST_REQUIRE_EQUAL(replies.size(), 2);
  BOOST_CHECK(replies.back().wireEncode() == original);
  query(SelectionExecutionState::Completed);
  BOOST_REQUIRE_EQUAL(queries.size(), 2);
  BOOST_CHECK(queries.front().getName() != queries.back().getName());
  BOOST_CHECK(!(replies.back().wireEncode() == original));
  auto changed = queries.front();
  changed.setApplicationParameters(encodeSelectionStatusQueryParameters(service, digest + "-changed"));
  changed.setName(queries.front().getName());
  BOOST_CHECK(!InvocationNamesOracle::statusReply(provider, changed));
  const auto params = encodeSelectionStatusQueryParameters(service, digest);
  const auto oldMs = static_cast<uint64_t>(ndn::time::duration_cast<ndn::time::milliseconds>(
    ndn::time::system_clock::now().time_since_epoch()).count()) - 300001;
  ndn::Interest expired(makeControlRpcName(actor.getIdentity(), "SELECTION-STATUS", params,
    std::to_string(oldMs) + "-" + makeOpaqueControlHandle(16)));
  expired.setApplicationParameters(params);
  BOOST_CHECK(!InvocationNamesOracle::statusReply(provider, expired));
  io.restart(); io.poll();
  BOOST_CHECK_EQUAL(replies.size(), 3);
  for (const auto negative : {Fault::Signature, Fault::ForeignSigner}) {
    fault = negative;
    bool rejected = false;
    size_t accepted = 0;
    user.QuerySelectionStatus(actor.getIdentity(), service, digest,
      [&](const SelectionExecutionStatus&) { ++accepted; },
      [&](const ndn::Name&) { rejected = true; }, 10000);
    pump(io, [&] { return rejected; });
    BOOST_CHECK_EQUAL(accepted, 0);
  }
}

BOOST_AUTO_TEST_CASE(WrappedKeySingleFetchRejectsSignerGeometryAndMalformedBlock)
{
  enum class Fault { None, Signer, FinalBlock, Block, TrailingBlock, Timeout };
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  const auto owner = makeRsaIdentity(keys, ndn::Name("/spec201/wrapper/owner"));
  const auto foreign = makeRsaIdentity(keys, ndn::Name("/spec201/wrapper/foreign"));
  IsolatedTestTrust trust({owner, foreign},
    "rule { id wrapper for data checker { type customized sig-type rsa-sha256 "
    "key-locator { type name regex ^<>*$ } } }");
  const ndn::Name service("/service"), producer = owner.getIdentity();
  const auto attribute = makeAbeServiceAttribute(service, "SERVICE");
  const auto locator = makeHybridMessageKeyDataName(service, producer, attribute, "epoch");
  auto expectedLocator = producer;
  expectedLocator.append("NDNSF").append("KEY").append("kind=HYBRID-MESSAGE")
    .append("SCOPE").append("SERVICE")
    .append(commitment("ndnsf-naming/hybrid-key-scope", {
      {1, 1, wire(service)}, {2, 1, wire(producer)}, {3, 2, utf8(attribute)}}))
    .append("EPOCH").append(commitment("ndnsf-naming/opaque/protection-epoch", {{1, 4, utf8("epoch")}}))
    .append("OBJECT");
  BOOST_CHECK(locator.wireEncode() == expectedLocator.wireEncode());
  for (const auto fault : {Fault::None, Fault::Signer, Fault::FinalBlock, Fault::Block, Fault::TrailingBlock, Fault::Timeout}) {
    bool completed = false, succeeded = false;
    std::string failure;
    size_t outgoing = 0;
    std::vector<ndn::Name> expressedNames;
    boost::asio::io_context io;
    ndn::DummyClientFace face(io, keys);
    ndn::ValidatorConfig validator(face);
    validator.load(trust.schemaPath());
    Bytes plaintext(9000, 0x33);
    ndn::Block envelope(128);
    envelope.push_back(ndn::makeBinaryBlock(129, plaintext.begin(), plaintext.end()));
    envelope.encode();
    Bytes cipher(envelope.data(), envelope.data() + envelope.size());
    if (fault == Fault::Block) cipher = {0x80, 0x03, 0x01};
    if (fault == Fault::TrailingBlock) cipher.push_back(0);
    auto packets = prepareHybridMessageKeyPackets(service, producer, attribute, "epoch",
        ndn::span<const uint8_t>(cipher.data(), cipher.size()), keys,
        ndn::security::signingByIdentity(producer), ndn::time::milliseconds(1000), ndn::tlv::ContentType_Blob);
    BOOST_REQUIRE(!packets.empty());
    BOOST_CHECK(packets.front()->getName().getPrefix(-1) == ndn::Name(locator).append(rawHash(cipher)));
    if (fault == Fault::FinalBlock) {
      BOOST_REQUIRE_EQUAL(packets.size(), 2);
      packets.back()->setFinalBlock(ndn::name::Component::fromSegment(2));
      keys.sign(*packets.back(), ndn::security::signingByIdentity(producer));
    }
    if (fault == Fault::Signer)
      for (auto& packet : packets) keys.sign(*packet, ndn::security::signingByIdentity(foreign.getIdentity()));
    ndn::signal::ScopedConnection connection = face.onSendInterest.connect([&](const ndn::Interest& interest) {
      ++outgoing; expressedNames.push_back(interest.getName());
      if (fault == Fault::Timeout) return;
      if (interest.getName() == locator) face.receive(*packets.front());
      else for (const auto& packet : packets)
        if (interest.getName() == packet->getName()) { face.receive(*packet); break; }
    });
    fetchHybridMessageKeyWrapper(face, validator, locator,
      [producer](const ndn::Data& packet) { return ProducerSignerPolicy().allowsValidatedSigner(packet, producer); },
      [&](const ndn::Name& name, const ndn::Block& block) {
        succeeded = true; completed = true;
        BOOST_CHECK(name == ndn::Name(locator).append(rawHash(cipher)));
        BOOST_CHECK(block == envelope);
      },
      [&](const std::string& error) { failure = error; completed = true; });
    pump(io, [&] { return completed; }, fault == Fault::Timeout ?
        std::chrono::seconds(65) : std::chrono::seconds(3));
    // Failure acknowledgement follows stop's posted self release. This
    // dedicated Face has no SVS or NAC background Interests to confound it.
    io.poll(); io.restart();
    BOOST_CHECK_EQUAL(face.getNPendingInterests(), 0);
    BOOST_CHECK_EQUAL(succeeded, fault == Fault::None);
    if (fault == Fault::FinalBlock) {
      // SegmentFetcher continues its signal stack after stop() posts self
      // release. The inconsistent last packet advertises one additional
      // segment; require that exact same-object request and final pending0.
      BOOST_REQUIRE_EQUAL(expressedNames.size(), packets.size() + 1);
      BOOST_CHECK(expressedNames.back() == ndn::Name(packets.back()->getName().getPrefix(-1)).appendSegment(2));
    }
    else if (fault != Fault::Timeout) BOOST_CHECK_MESSAGE(outgoing <= packets.size(),
      "single-fetch packet bound: fault=" << static_cast<unsigned>(fault)
      << " Interests=" << outgoing << " packets=" << packets.size());
    else { BOOST_CHECK_GT(outgoing, 0); BOOST_CHECK(failure.find("Timeout exceeded") != std::string::npos); }
    if (fault == Fault::Signer) BOOST_CHECK(failure.find("signer is not authorized for Producer") != std::string::npos);
    if (fault == Fault::FinalBlock) BOOST_CHECK(failure.find("FinalBlock") != std::string::npos);
    if (fault == Fault::Block || fault == Fault::TrailingBlock) BOOST_CHECK(failure.find("valid NAC Block") != std::string::npos);
  }
}

BOOST_AUTO_TEST_CASE(StrictCkConsumerValidatesCertificateChainBeforeProducerAuthorization)
{
  // The event loop, keys, certificates and packet collections outlive all
  // native actors and scoped handlers; there is no detached fixture worker.
  boost::asio::io_context io;
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  auto pattern = (std::filesystem::temp_directory_path() / "spec210-ck-ca-XXXXXX").string();
  std::vector<char> directory(pattern.begin(), pattern.end());
  directory.push_back('\0');
  const auto* created = ::mkdtemp(directory.data());
  BOOST_REQUIRE(created != nullptr);
  struct Cleanup {
    std::filesystem::path path;
    ~Cleanup() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
  } cleanup{created};
  const ndn::Name rootName("/spec210/ck-chain");
  const auto root = makeRsaIdentity(keys, rootName);
  const auto issue = [&](const ndn::Name& name) {
    const auto key = keys.createIdentity(name, ndn::RsaKeyParams(2048)).getDefaultKey();
    const auto certificate = keys.makeCertificate(key, ndn::security::signingByCertificate(root));
    keys.addCertificate(key, certificate);
    keys.setDefaultCertificate(key, certificate);
    return certificate;
  };
  const auto authorityCertificate = issue(ndn::Name(rootName).append("aa"));
  const auto producerCertificate = issue(ndn::Name(rootName).append("producer"));
  const auto consumerCertificate = makeRsaIdentity(keys, ndn::Name(rootName).append("consumer"));
  BOOST_REQUIRE(ndn::security::verifySignature(authorityCertificate, root));
  BOOST_REQUIRE(ndn::security::verifySignature(producerCertificate, root));
  const auto producerName = producerCertificate.getIdentity();
  const auto rogueKey = keys.createKey(keys.getPib().getIdentity(producerName), ndn::RsaKeyParams(2048));
  const auto rogueKeySelfCertificate = rogueKey.getDefaultCertificate();
  const auto rogueCertificate = keys.makeCertificate(rogueKey, ndn::security::signingByKey(rogueKey));
  keys.addCertificate(rogueKey, rogueCertificate);
  BOOST_REQUIRE(rogueCertificate.getIdentity() == producerName);
  BOOST_REQUIRE(rogueCertificate.getKeyName() != producerCertificate.getKeyName());
  BOOST_REQUIRE(rogueCertificate.getName() != producerCertificate.getName());
  BOOST_REQUIRE(ndn::security::verifySignature(rogueCertificate, rogueCertificate));
  BOOST_REQUIRE(!ndn::security::verifySignature(rogueCertificate, root));

  const auto anchorPath = cleanup.path / "root.cert";
  const auto schemaPath = cleanup.path / "trust.conf";
  ndn::io::save(root, anchorPath.string());
  {
    std::ofstream schema(schemaPath);
    schema << HIERARCHICAL_TEST_RULE
           << "trust-anchor { type file file-name " << std::quoted(anchorPath.string()) << " }\n";
  }
  ndn::DummyClientFace authorityFace(io, keys, {false, true});
  ndn::DummyClientFace producerFace(io, keys, {false, true});
  ndn::DummyClientFace consumerFace(io, keys, {false, true});
  producerFace.linkTo(authorityFace);
  producerFace.linkTo(consumerFace);
  ndn::security::ValidatorNull bootstrapValidator;
  ndn::ValidatorConfig validator(consumerFace);
  validator.load(schemaPath.string());
  // Serve the rogue key's self-signed certificate so Validator can complete
  // chain retrieval and reject it against the isolated root.
  const std::vector<ndn::security::Certificate> certificates{
    root, authorityCertificate, producerCertificate, rogueCertificate,
    rogueKeySelfCertificate};
  ndn::nacabe::SPtrVector<ndn::Data> dataPackets, originalCk, rogueCk;
  size_t ckRequests = 0, rogueCertificateRequests = 0;
  size_t rogueKeyCertificateRequests = 0, rogueKeyCertificateResponses = 0;
  size_t authorizations = 0, successes = 0, errors = 0;
  std::string failure;
  bool serveRogue = false;
  const ndn::Buffer expected(513, 0x5a);
  ndn::signal::ScopedConnection serveCertificates = consumerFace.onSendInterest.connect(
    [&](const ndn::Interest& interest) {
      for (const auto& certificate : certificates) {
        if (interest.matchesData(certificate)) {
          if (certificate.getName() == rogueCertificate.getName()) ++rogueCertificateRequests;
          if (certificate.getName() == rogueKeySelfCertificate.getName())
            ++rogueKeyCertificateRequests;
          consumerFace.receive(certificate);
          if (certificate.getName() == rogueKeySelfCertificate.getName())
            ++rogueKeyCertificateResponses;
          return;
        }
      }
    });
  ndn::nacabe::KpAttributeAuthority authority(authorityCertificate, authorityFace,
                                            bootstrapValidator, keys);
  authority.addNewPolicy(consumerCertificate, "attr1 AND attr2");
  // DummyClientFace completes PrefixRegistration through the io_context. Drain
  // that registration before Consumer's constructor requests /PUBPARAMS.
  io.poll();
  io.restart();
  ndn::nacabe::Producer producer(producerFace, keys, bootstrapValidator,
                                producerCertificate, authorityCertificate, producerCertificate);
  ndn::nacabe::Consumer consumer(consumerFace, keys, validator,
                                consumerCertificate, authorityCertificate);
  ndn::ScopedInterestFilterHandle serveCk = producerFace.setInterestFilter(producerName,
    [&](const ndn::InterestFilter&, const ndn::Interest& interest) {
      for (const auto& packet : (serveRogue ? rogueCk : originalCk)) {
        if (interest.matchesData(*packet)) {
          ++ckRequests;
          producerFace.put(*packet);
          return;
        }
      }
    });
  consumer.obtainDecryptionKey();
  pump(io, [&] { return consumer.readyForDecryption() && !producer.getPublicParamsDigest().empty(); });
  std::tie(dataPackets, originalCk) = producer.produce(ndn::Name("/payload"),
    std::vector<std::string>{"attr1", "attr2"}, expected,
    ndn::security::signingByCertificate(producerCertificate));
  BOOST_REQUIRE(!dataPackets.empty());
  BOOST_REQUIRE(!originalCk.empty());
  // Use the SDK's original packets and standard CK locator in the history
  // path. The multi-attribute CK used elsewhere in this test must not match.
  const ndn::Name historicalService("/HELLO");
  const std::string historicalAttribute("/PERMISSION/HELLO");
  const auto [historyData, historyCk] = producer.produce(ndn::Name("/NDNSF/OBJECT/history"),
    std::vector<std::string>{historicalAttribute}, expected,
    ndn::security::signingByCertificate(producerCertificate));
  BOOST_REQUIRE(!historyData.empty());
  BOOST_REQUIRE_EQUAL(historyCk.size(), 1U);
  PolicyStatusData status;
  status.setServiceName(historicalService);
  status.setControllerVersion({700, 3});
  status.setAbeMaterialVersion({700, 1});
  status.setControllerCertificate(authorityCertificate.getName());
  status.setAbePublicParametersName(producer.getPublicParamsDataName());
  status.setAbePublicParametersDigest(producer.getPublicParamsDigest());
  status.setPolicyDigest("sha256:" + std::string(64, 'a'));
  status.setValidity(1000, 6000);
  const auto publication = makeHistoricalPublicationData(status, historicalAttribute,
    *historyCk.front(), historyData, producerCertificate, authorityCertificate, keys, 1001);
  const auto binding = decodeHistoricalPublication(publication);
  BOOST_REQUIRE(binding);
  BOOST_CHECK(binding->ckFullName == historyCk.front()->getFullName());
  BOOST_CHECK_EQUAL(binding->segments, historyData.size());
  const auto receipt = makeHistoricalPublicationReceipt(publication, producerCertificate,
    status, authorityCertificate, keys, 1001);
  BOOST_CHECK(verifyHistoricalPublicationReceipt(receipt, publication, authorityCertificate));
  BOOST_CHECK_THROW(makeHistoricalPublicationData(status, historicalAttribute,
    *originalCk.front(), historyData, producerCertificate, authorityCertificate, keys, 1001),
    std::invalid_argument);
  const auto encoded = mergeDataContents(dataPackets);
  const ndn::Block cipher(ndn::span<const uint8_t>(encoded.data(), encoded.size()));
  const auto dataName = dataPackets.front()->getName().getPrefix(-1);
  const auto read = [&] {
    consumer.consumeWithCkAuthorization(dataName, cipher, producerName,
      [&](const ndn::Data& packet) {
        ++authorizations;
        return ProducerSignerPolicy().allowsValidatedSigner(packet, producerName);
      }, [] { return true; },
      [&](const ndn::Buffer& plaintext) { BOOST_CHECK(plaintext == expected); ++successes; },
      [&](const std::string& reason) { failure = reason; ++errors; });
  };
  read();
  pump(io, [&] { return successes + errors == 1; });
  BOOST_REQUIRE_MESSAGE(errors == 0, failure);
  BOOST_REQUIRE_EQUAL(successes, 1U);
  BOOST_REQUIRE_GT(ckRequests, 0U);
  BOOST_REQUIRE_GT(authorizations, 0U);

  // Reassemble the same packets the Consumer just decrypted, from only what a receiver can see, and
  // require the same plaintext. This is the Core-side path historical reads would use.
  {
    const auto& ckPacket = *originalCk.front();
    const auto ckContent = ndn::Block(ndn::span<const uint8_t>(ckPacket.getContent().value(),
                                                               ckPacket.getContent().value_size()));
    const auto wrapped = abeTlvField(ckContent, 0x0259);
    BOOST_REQUIRE(wrapped);
    const auto payloadContent = ndn::Block(ndn::span<const uint8_t>(encoded.data(),
                                                                    encoded.size()));
    const auto content = abeTlvField(payloadContent, 0x025A);
    const auto sizeField = abeTlvField(payloadContent, 0x025B);
    BOOST_REQUIRE(content);
    BOOST_REQUIRE(sizeField);
    BOOST_REQUIRE_EQUAL(sizeField->size(), 2u);
    ndn::nacabe::algo::CipherText rebuilt;
    rebuilt.m_contentKey = std::make_shared<ndn::nacabe::algo::ContentKey>(
      std::string(), *wrapped);
    rebuilt.m_content = *content;
    rebuilt.m_plainTextSize = ndn::readNonNegativeInteger(payloadContent.get(0x025B));
    // Mint the key the policy allows directly from the authority's own material (HAVE_TESTS exposes
    // it), which is the same key the Consumer received over the network.
    const auto dkey = ndn::nacabe::algo::ABESupport::getInstance().kpPrvKeyGen(
      authority.m_pubParams, authority.m_masterKey, "attr1 AND attr2");
    const auto corePlaintext = ndn::nacabe::algo::ABESupport::getInstance().kpDecrypt(
      authority.m_pubParams, dkey, rebuilt);
    BOOST_CHECK(corePlaintext == expected);

    // The same packets through the library-facing helpers a historical read would use.
    ndn_service_framework::HistoricalCkContent parsedCk;
    ndn_service_framework::HistoricalPayloadContent parsedPayload;
    const std::string ckText(reinterpret_cast<const char*>(ckPacket.getContent().value()),
                             ckPacket.getContent().value_size());
    const std::string payloadText(reinterpret_cast<const char*>(encoded.data()), encoded.size());
    BOOST_REQUIRE(ndn_service_framework::parseHistoricalCkContent(ckText, parsedCk));
    BOOST_REQUIRE(ndn_service_framework::parseHistoricalPayloadContent(payloadText, parsedPayload));
    BOOST_CHECK(parsedCk.wrappedKey == std::string(reinterpret_cast<const char*>(wrapped->data()),
                                                   wrapped->size()));
    BOOST_CHECK_EQUAL(parsedPayload.plainTextSize, expected.size());
    const auto asText = [] (const ndn::Block& block) {
      return std::string(block.begin(), block.end());
    };
    auto duplicateCk = ckContent;
    duplicateCk.push_back(ckContent.get(0x0259));
    duplicateCk.encode();
    BOOST_CHECK(!ndn_service_framework::parseHistoricalCkContent(asText(duplicateCk), parsedCk));
    auto missingKeyName = payloadContent;
    missingKeyName.remove(ndn::tlv::Name);
    missingKeyName.encode();
    BOOST_CHECK(!ndn_service_framework::parseHistoricalPayloadContent(
      asText(missingKeyName), parsedPayload));
    auto duplicateSize = payloadContent;
    duplicateSize.push_back(payloadContent.get(0x025B));
    duplicateSize.encode();
    BOOST_CHECK(!ndn_service_framework::parseHistoricalPayloadContent(
      asText(duplicateSize), parsedPayload));
    BOOST_CHECK(!ndn_service_framework::parseHistoricalPayloadContent(
      payloadText + '\0', parsedPayload));
    const auto paramsWire = authority.getPublicParametersWire();
    const std::string paramsText(reinterpret_cast<const char*>(paramsWire.data()),
                                 paramsWire.size());
    const auto wireKey = ndn_service_framework::issueHistoricalDecryptionKey(
      ndn_service_framework::HistoricalAbeMaterial{paramsText, authority.m_masterKey.m_msk},
      "attr1 AND attr2");
    const auto viaHelpers = ndn_service_framework::decryptHistoricalPayload(
      paramsText, parsedCk, parsedPayload, wireKey);
    BOOST_REQUIRE(viaHelpers);
    BOOST_CHECK_EQUAL(viaHelpers->size(), expected.size());
    BOOST_CHECK(std::equal(viaHelpers->begin(), viaHelpers->end(), expected.begin()));

    // And through the historical issuance path: material captured as an archive, a key minted from it,
    // and the same rebuilt object decrypted with that key.
    ndn_service_framework::HistoricalAbeMaterial archived;
    const auto wire = authority.getPublicParametersWire();
    archived.publicParameters.assign(wire.begin(), wire.end());
    archived.masterSecret = authority.m_masterKey.m_msk;
    const auto historicalWire =
      ndn_service_framework::issueHistoricalDecryptionKey(archived, "attr1 AND attr2");
    ndn::nacabe::algo::PrivateKey historicalKey;
    historicalKey.fromBuffer(ndn::Buffer(historicalWire.data(), historicalWire.size()));
    const auto historicalPlaintext = ndn::nacabe::algo::ABESupport::getInstance().kpDecrypt(
      authority.m_pubParams, historicalKey, rebuilt);
    BOOST_CHECK(historicalPlaintext == expected);
  }
  const auto authorizedBefore = authorizations;
  const auto requestedBefore = ckRequests;
  for (const auto& original : originalCk) {
    auto forged = std::make_shared<ndn::Data>(*original);
    keys.sign(*forged, ndn::security::signingByCertificate(rogueCertificate));
    BOOST_REQUIRE(forged->getName() == original->getName());
    BOOST_REQUIRE(forged->getContent() == original->getContent());
    BOOST_REQUIRE(forged->getFinalBlock() == original->getFinalBlock());
    BOOST_REQUIRE(ndn::security::verifySignature(*forged, rogueCertificate));
    // Counterfactual identity policy accepts this same-identity key. The real
    // callback above must never receive it unless its chain was validated.
    BOOST_REQUIRE(ProducerSignerPolicy().allowsValidatedSigner(*forged, producerName));
    rogueCk.push_back(std::move(forged));
  }
  serveRogue = true;
  read();
  pump(io, [&] { return successes + errors == 2; });
  BOOST_CHECK_GT(ckRequests, requestedBefore);
  BOOST_CHECK_GT(rogueCertificateRequests, 0U);
  BOOST_REQUIRE_GT(rogueKeyCertificateRequests, 0U);
  BOOST_REQUIRE_EQUAL(rogueKeyCertificateResponses, rogueKeyCertificateRequests);
  BOOST_CHECK_EQUAL(successes, 1U);
  BOOST_CHECK_EQUAL(errors, 1U);
  BOOST_CHECK_EQUAL(authorizations, authorizedBefore);
  BOOST_REQUIRE_MESSAGE(failure.find("Segment validation failed:") != std::string::npos,
                        "Expected Validator to reject the rogue CK certificate chain, got: " << failure);
  BOOST_REQUIRE_MESSAGE(failure.find("certification chain") != std::string::npos,
                        "Expected a certificate-chain validation error, got: " << failure);
  // A rotation afterwards must not take the old packets away: the archived material still issues a
  // key that opens them, and the current generation no longer does.
  {
    ndn_service_framework::HistoricalAbeMaterial archivedBeforeRotation;
    const auto oldWire = authority.getPublicParametersWire();
    archivedBeforeRotation.publicParameters.assign(oldWire.begin(), oldWire.end());
    archivedBeforeRotation.masterSecret = authority.m_masterKey.m_msk;

    authority.rotateKeyGeneration(2);
    const auto& currentParams = authority.m_pubParams;
    const auto historicalWire =
      ndn_service_framework::issueHistoricalDecryptionKey(archivedBeforeRotation, "attr1 AND attr2");
    ndn::nacabe::algo::PrivateKey historicalKey;
    historicalKey.fromBuffer(ndn::Buffer(historicalWire.data(), historicalWire.size()));

    const auto& ckPacket = *originalCk.front();
    const auto ckContent = ndn::Block(ndn::span<const uint8_t>(ckPacket.getContent().value(),
                                                               ckPacket.getContent().value_size()));
    const auto wrapped = abeTlvField(ckContent, 0x0259);
    const auto payloadContent = ndn::Block(ndn::span<const uint8_t>(encoded.data(),
                                                                    encoded.size()));
    const auto content = abeTlvField(payloadContent, 0x025A);
    const auto sizeField = abeTlvField(payloadContent, 0x025B);
    BOOST_REQUIRE(wrapped && content && sizeField);
    ndn::nacabe::algo::CipherText rebuilt;
    rebuilt.m_contentKey = std::make_shared<ndn::nacabe::algo::ContentKey>(std::string(), *wrapped);
    rebuilt.m_content = *content;
    rebuilt.m_plainTextSize = ndn::readNonNegativeInteger(payloadContent.get(0x025B));

    auto archivedParams = ndn::nacabe::algo::PublicParams{};
    archivedParams.fromBuffer(ndn::Buffer(
      reinterpret_cast<const uint8_t*>(archivedBeforeRotation.publicParameters.data()),
      archivedBeforeRotation.publicParameters.size()));
    BOOST_CHECK(ndn::nacabe::algo::ABESupport::getInstance().kpDecrypt(
      archivedParams, historicalKey, rebuilt) == expected);

    const auto currentKey = ndn::nacabe::algo::ABESupport::getInstance().kpPrvKeyGen(
      authority.m_pubParams, authority.m_masterKey, "attr1 AND attr2");
    BOOST_CHECK_THROW(ndn::nacabe::algo::ABESupport::getInstance().kpDecrypt(
      currentParams, currentKey, rebuilt), std::exception);
  }

  consumer.stop();
  producer.stop();
  io.poll(); io.restart();
}

BOOST_AUTO_TEST_CASE(WrappedKeyOperationFenceCancelsBeforeStartAndDuringFetch)
{
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  const auto owner = makeRsaIdentity(keys, ndn::Name("/spec210/wrapper/owner"));
  IsolatedTestTrust trust({owner}, HIERARCHICAL_TEST_RULE);
  const ndn::Name service("/service"), producer = owner.getIdentity();
  const auto attribute = makeAbeServiceAttribute(service, "SERVICE");
  const auto locator = makeHybridMessageKeyDataName(service, producer, attribute, "epoch");
  Bytes plaintext(9000, 0x33);
  ndn::Block envelope(128);
  envelope.push_back(ndn::makeBinaryBlock(129, plaintext.begin(), plaintext.end()));
  envelope.encode();
  const auto packets = prepareHybridMessageKeyPackets(service, producer, attribute, "epoch",
      ndn::span<const uint8_t>(envelope.data(), envelope.size()), keys,
      ndn::security::signingByIdentity(producer), ndn::time::milliseconds(1000), ndn::tlv::ContentType_Blob);
  BOOST_REQUIRE_GT(packets.size(), 1U);
  for (const unsigned cancelAt : {0U, 1U, 2U}) {
    boost::asio::io_context io;
    ndn::DummyClientFace face(io, keys);
    ndn::ValidatorConfig validator(face);
    validator.load(trust.schemaPath());
    bool current = cancelAt != 0;
    unsigned interests = 0, successes = 0, failures = 0;
    ndn::signal::ScopedConnection connection = face.onSendInterest.connect([&](const ndn::Interest& interest) {
      ++interests;
      if (interests >= cancelAt) { current = false; return; }
      if (interest.getName() == locator) face.receive(*packets.front());
    });
    fetchHybridMessageKeyWrapper(face, validator, locator,
      [producer](const ndn::Data& packet) { return ProducerSignerPolicy().allowsValidatedSigner(packet, producer); },
      [&](const ndn::Name&, const ndn::Block&) { ++successes; },
      [&](const std::string& reason) {
        BOOST_CHECK(reason.find("canceled") != std::string::npos);
        ++failures;
      }, [&] { return current; });
    pump(io, [&] { return failures != 0; }, std::chrono::seconds(3));
    BOOST_REQUIRE_EQUAL(failures, 1U);
    BOOST_CHECK_EQUAL(successes, 0U);
    BOOST_CHECK_EQUAL(face.getNPendingInterests(), 0U);
    if (cancelAt == 0) BOOST_CHECK_EQUAL(interests, 0U);
    const auto terminalInterests = interests;
    for (const auto& packet : packets) face.receive(*packet);
    io.poll(); io.restart();
    BOOST_CHECK_EQUAL(successes, 0U);
    BOOST_CHECK_EQUAL(failures, 1U);
    BOOST_CHECK_EQUAL(interests, terminalInterests);
  }
}

BOOST_AUTO_TEST_CASE(ActualReadyHandlerReplaysAuthenticatedQueryWithoutNonceRevalidation)
{
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  const auto owner = makeRsaIdentity(keys, ndn::Name("/spec201/ack/user"));
  const auto provider = makeRsaIdentity(keys, ndn::Name("/spec201/ack/provider"));
  const auto authority = makeRsaIdentity(keys, ndn::Name("/spec201/ack/authority"));
  IsolatedTestTrust trust({owner, provider},
    std::string("rule { id signed-call for interest checker { type customized sig-type rsa-sha256 "
                "key-locator { type name regex ^<>*$ } } }\n") + HIERARCHICAL_TEST_RULE);
  boost::asio::io_context io;
  ndn::DummyClientFace face(io, keys);
  LocalServiceUser user(face, ndn::Name("/spec201/ack/group"), owner, authority, trust.schemaPath());
  user.useSigningKeyChainForTest(keys);
  const ndn::Name id = ndn::Name("/request/tail").appendVersion(257);
  const auto handle = makeOpaqueControlHandle(16);
  const auto plan = InvocationNamesOracle::prepareReadyOwner(user, id, provider.getIdentity(), handle);
  const auto now = static_cast<uint64_t>(ndn::time::duration_cast<ndn::time::microseconds>(
      ndn::time::system_clock::now().time_since_epoch()).count());
  ProviderReadyMessage ready;
  for (const auto& field : std::vector<std::pair<std::string, std::string>>{
      {"requestId", id.toUri()}, {"attempt", "1"}, {"selectionDigest", "selection"},
      {"deploymentPlanDigest", plan.computeDigest()}, {"providerIdentity", provider.getIdentity().toUri(ndn::name::UriFormat::ALTERNATE)},
      {"providerBootEpoch", "boot"}, {"role", "/role"}, {"deploymentInstanceId", "deployment"},
      {"operationId", "operation"}, {"readySequence", "1"}, {"issuedAtUs", std::to_string(now)},
      {"expiresAtUs", std::to_string(now + 60000000)}}) ready.setField(field.first, field.second);
  ndn::security::InterestSigner signer(keys);
  const auto prepare = [&](const ProviderReadyMessage& message, const ndn::Name& caller) {
    const auto parameters = message.WireEncode();
    ndn::Interest request(makeControlRpcName(owner.getIdentity(), "PROVIDER-READY", parameters, handle));
    request.setApplicationParameters(parameters);
    signer.makeSignedInterest(request, ndn::security::signingByIdentity(caller));
    return request;
  };
  const auto request = prepare(ready, provider.getIdentity());
  BOOST_REQUIRE(parseControlRpcName(request, owner.getIdentity(), "PROVIDER-READY"));
  BOOST_REQUIRE(InvocationNamesOracle::ready(user, request));
  pump(io, [&] { return !face.sentData.empty(); });
  BOOST_REQUIRE_EQUAL(InvocationNamesOracle::readyCount(user, id), 1);
  const auto first = face.sentData.back();
  BOOST_CHECK(first.getName() == request.getName());
  BOOST_REQUIRE(ndn::security::verifySignature(first, owner));
  ReadyAcknowledgement acknowledgement;
  BOOST_REQUIRE(acknowledgement.WireDecode(first.getContent()));
  BOOST_CHECK_EQUAL(acknowledgement.getField("accepted"), "true");
  const auto count = face.sentData.size();
  auto retry = request; retry.refreshNonce(); retry.setInterestLifetime(ndn::time::milliseconds(700));
  BOOST_REQUIRE(InvocationNamesOracle::ready(user, retry));
  pump(io, [&] { return face.sentData.size() == count + 1; });
  BOOST_CHECK(face.sentData.back().wireEncode() == first.wireEncode());
  BOOST_CHECK_EQUAL(InvocationNamesOracle::readyCount(user, id), 1);
  const auto noReply = [&] (const ndn::Interest& invalid) {
    const auto before = face.sentData.size();
    InvocationNamesOracle::ready(user, invalid);
    io.poll(); io.restart();
    BOOST_CHECK_EQUAL(face.sentData.size(), before);
    BOOST_CHECK_EQUAL(InvocationNamesOracle::readyCount(user, id), 1);
  };
  auto changed = request;
  changed.setApplicationParameters(encodeControlQueryParameters({ndn::Name("/changed"), {}, 0, 0}));
  changed.setName(request.getName()); // Neither complete digest nor call commitment matches.
  noReply(changed);
  auto badSignature = request;
  const auto signature = request.getSignatureValue();
  Bytes damaged(signature.value(), signature.value() + signature.value_size());
  BOOST_REQUIRE(!damaged.empty()); damaged.front() ^= 1;
  badSignature.setSignatureValue(ndn::span<const uint8_t>(damaged.data(), damaged.size()));
  noReply(badSignature);
  noReply(prepare(ready, owner.getIdentity())); // Crypto-valid, wrong caller.
  auto expired = ready; expired.setField("expiresAtUs", std::to_string(now - 1));
  noReply(prepare(expired, provider.getIdentity()));
  InvocationNamesOracle::terminal(user, id, true);
  noReply(request);
  InvocationNamesOracle::terminal(user, id, false);
  InvocationNamesOracle::revokeReadyOwner(user);
  noReply(request);
}


BOOST_AUTO_TEST_CASE(ActualActivationHandlerExecutesOnceAndReplaysOriginalAuthenticatedAck)
{
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  const auto user = makeRsaIdentity(keys, ndn::Name("/spec201/activate/user"));
  const auto actor = makeRsaIdentity(keys, ndn::Name("/spec201/activate/provider"));
  const auto aa = makeRsaIdentity(keys, ndn::Name("/spec201/activate/authority"));
  IsolatedTestTrust trust({user, actor},
    std::string("rule { id call for interest checker { type customized sig-type rsa-sha256 "
                "key-locator { type name regex ^<>*$ } } }\n") + HIERARCHICAL_TEST_RULE);
  boost::asio::io_context io;
  ndn::DummyClientFace face(io, keys);
  const ndn::Name service("/service"), id("/activate/request/tail");
  size_t prepared = 0, ready = 0;
  std::atomic<size_t> executed{0};
  LocalServiceProvider provider(face, ndn::Name("/spec201/activate/group"), actor, aa,
                                trust.schemaPath());
  provider.useSigningKeyChainForTest(keys);
  provider.setUseTokens(false);
  provider.addService(service, ServiceProvider::RequestHandler(
    [&](const ndn::Name&, const ndn::Name&, const ndn::Name&, const ndn::Name&,
        const RequestMessage&) { ++executed; ResponseMessage response; response.setStatus(true); return response; }));
  provider.setDeploymentPrepareHandler(
    [&](const ndn::Name&, const ndn::Name&, const ndn::Name&, const ndn::Name&,
        const RequestMessage&, const DeploymentPlan&, const std::string&) {
      ++prepared; ProviderReadyMessage result;
      result.setField("artifactDigest", digestText('a'));
      result.setField("deploymentInstanceId", "instance"); result.setField("operationId", "prepare");
      return result;
    });
  provider.setProviderReadyPublisher([&](const ndn::Name&, const ProviderReadyMessage&) { ++ready; });
  DeploymentIntent intent; intent.setField("artifactDigest", digestText('a'));
  RequestMessage request; request.setDeploymentIntent(intent);
  provider.addPendingRequestForTokenTest(user.getIdentity(), service, id, request, "");
  DeploymentPlan plan;
  plan.setField("requestId", id.toUri()); plan.setField("attempt", "1");
  plan.setField("requesterIdentity", user.getIdentity().toUri());
  plan.setField("intentDigest", intent.computeDigest());
  plan.setField("member.0.provider", actor.getIdentity().toUri()); plan.setField("member.0.role", "worker");
  ServiceSelectionMessage selection; selection.setRequestIDs({id.toUri()}); selection.setDeploymentPlan(plan);
  const auto selectionBlock = selection.WireEncode();
  provider.OnServiceSelectionMessageDecryptionSuccessCallbackV2(user.getIdentity(), actor.getIdentity(),
      service, id, ndn::Buffer(selectionBlock.data(), selectionBlock.size()));
  BOOST_REQUIRE_EQUAL(prepared, 1); BOOST_REQUIRE_EQUAL(ready, 1); BOOST_CHECK_EQUAL(executed.load(), 0);
  ExecutionActivateMessage activation;
  const auto now = static_cast<uint64_t>(ndn::time::duration_cast<ndn::time::microseconds>(
      ndn::time::system_clock::now().time_since_epoch()).count());
  for (const auto& field : std::vector<std::pair<std::string, std::string>>{
      {"requestId", id.toUri(ndn::name::UriFormat::ALTERNATE)}, {"selectionDigest", computeSelectionDigest(selection)},
      {"deploymentPlanDigest", plan.computeDigest()}, {"readySetDigest", "ready-set"},
      {"memberSetDigest", "members"}, {"requesterIdentity", user.getIdentity().toUri(ndn::name::UriFormat::ALTERNATE)},
      {"activationSequence", "1"}, {"expiresAtUs", std::to_string(now + 60000000)}})
    activation.setField(field.first, field.second);
  ndn::security::InterestSigner signer(keys);
  const auto handle = makeOpaqueControlHandle(16);
  const auto prepare = [&](const ExecutionActivateMessage& value, const ndn::Name& caller) {
    const auto params = value.WireEncode();
    ndn::Interest call(makeControlRpcName(actor.getIdentity(), "EXECUTION-ACTIVATE", params, handle));
    call.setApplicationParameters(params); signer.makeSignedInterest(call, ndn::security::signingByIdentity(caller));
    return call;
  };
  const auto call = prepare(activation, user.getIdentity());
  BOOST_REQUIRE(InvocationNamesOracle::activate(provider, call));
  pump(io, [&] { return std::any_of(face.sentData.begin(), face.sentData.end(),
    [&](const ndn::Data& data) { return data.getName() == call.getName(); }); });
  const auto findAck = [&]() -> ndn::Data {
    for (auto it = face.sentData.rbegin(); it != face.sentData.rend(); ++it)
      if (it->getName() == call.getName()) return *it;
    throw std::runtime_error("activation ACK absent");
  };
  const auto original = findAck();
  BOOST_REQUIRE(ndn::security::verifySignature(original, actor));
  ReadyAcknowledgement ack; BOOST_REQUIRE(ack.WireDecode(original.getContent()));
  BOOST_CHECK_EQUAL(ack.getField("accepted"), "true");
  pump(io, [&] { return executed.load() == 1; });
  auto retry = call; retry.refreshNonce(); retry.setInterestLifetime(ndn::time::milliseconds(500));
  const auto acknowledgementCount = [&] {
    return std::count_if(face.sentData.begin(), face.sentData.end(), [&](const ndn::Data& packet) {
      const auto parsed = parseProducerDataName(packet.getName(), actor.getIdentity());
      return parsed && parsed->category == "RPC" && !parsed->suffix.empty() &&
        parsed->suffix[0] == ndn::name::Component("EXECUTION-ACTIVATE");
    });
  };
  const auto count = acknowledgementCount();
  BOOST_REQUIRE(InvocationNamesOracle::activate(provider, retry));
  pump(io, [&] { return acknowledgementCount() == count + 1; });
  BOOST_CHECK(findAck().wireEncode() == original.wireEncode()); BOOST_CHECK_EQUAL(executed.load(), 1);
  const auto noAck = [&](const ndn::Interest& invalid) {
    const auto before = acknowledgementCount();
    InvocationNamesOracle::activate(provider, invalid); io.poll(); io.restart();
    BOOST_CHECK_EQUAL(acknowledgementCount(), before); BOOST_CHECK_EQUAL(executed.load(), 1);
  };
  auto changed = call; changed.setApplicationParameters(encodeControlQueryParameters({ndn::Name("/changed"), {}, 0, 0}));
  changed.setName(call.getName()); noAck(changed);
  auto bad = call; const auto signature = bad.getSignatureValue();
  Bytes damaged(signature.value(), signature.value() + signature.value_size());
  BOOST_REQUIRE(!damaged.empty()); damaged.front() ^= 1;
  bad.setSignatureValue(ndn::span<const uint8_t>(damaged.data(), damaged.size())); noAck(bad);
  noAck(prepare(activation, actor.getIdentity()));
  auto expired = activation; expired.setField("expiresAtUs", std::to_string(now - 1)); noAck(prepare(expired, user.getIdentity()));
  InvocationNamesOracle::retireActivation(provider, computeSelectionDigest(selection)); noAck(call);
}


BOOST_AUTO_TEST_CASE(CertificatePublisherServesOriginalControllerIssuedSubjectWire)
{
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  const auto controller = keys.createIdentity(ndn::Name("/spec201/cert/controller"), ndn::RsaKeyParams(2048));
  const auto subject = keys.createIdentity(ndn::Name("/spec201/cert/provider"), ndn::RsaKeyParams(2048));
  const auto foreign = keys.createIdentity(ndn::Name("/spec201/cert/foreign"), ndn::RsaKeyParams(2048));
  const auto certificate = keys.makeCertificate(subject.getDefaultKey(),
      ndn::security::signingByIdentity(controller.getName()));
  keys.addCertificate(subject.getDefaultKey(), certificate);
  keys.setDefaultCertificate(subject.getDefaultKey(), certificate);
  const auto namesController = [&] (const auto& cert) {
    const auto locator = cert.getKeyLocator();
    const auto key = controller.getDefaultKey();
    return locator && locator->getType() == ndn::tlv::Name &&
           (locator->getName() == key.getName() ||
            locator->getName() == key.getDefaultCertificate().getName());
  };
  BOOST_REQUIRE(namesController(certificate));
  BOOST_REQUIRE(ndn::security::verifySignature(certificate, controller.getDefaultKey()));
  const auto wrong = keys.makeCertificate(subject.getDefaultKey(),
      ndn::security::signingByIdentity(foreign.getName()));
  BOOST_CHECK(!namesController(wrong));
  BOOST_CHECK(!ndn::security::verifySignature(wrong, controller.getDefaultKey()));
  boost::asio::io_context io;
  ndn::DummyClientFace::Options options; options.enableRegistrationReply = true;
  ndn::DummyClientFace publisherFace(io, keys, options), consumerFace(io, keys, options);
  publisherFace.linkTo(consumerFace);
  std::ostringstream rules;
  rules << "rule { id issued-certificate for data filter { type name name \""
        << certificate.getName().toUri(ndn::name::UriFormat::CANONICAL)
        << "\" relation equal } checker { type customized sig-type rsa-sha256 "
           "key-locator { type name name \""
        << controller.getName().toUri(ndn::name::UriFormat::CANONICAL)
        << "\" relation equal } } }";
  IsolatedTestTrust trust({controller.getDefaultKey().getDefaultCertificate(),
                           foreign.getDefaultKey().getDefaultCertificate()}, rules.str());
  auto configured = std::make_shared<MessageValidator>(trust.schemaPath(),
                                                       std::nullopt, &consumerFace);
  size_t rejected = 0;
  auto forged = certificate;
  keys.sign(forged, ndn::security::signingByIdentity(foreign.getName()));
  BOOST_REQUIRE(ndn::security::verifySignature(forged, foreign.getDefaultKey()));
  configured->validateWithConfiguredTrustSchema(forged,
      [](const ndn::Data&) { BOOST_FAIL("foreign signer admitted for issued subject certificate"); },
      [&](const ndn::Data&, const ndn::security::ValidationError&) { ++rejected; });
  pump(io, [&] { return rejected == 1; });
  CertificatePublisher publisher(publisherFace, keys, certificate.getName());
  // Drain the actual DummyFace registration reply before sending the first
  // consumer Interest; the broadcast link has no NFD PIT to retain it.
  io.poll(); io.restart();
  size_t received = 0;
  const auto fetch = [&] {
    consumerFace.expressInterest(ndn::Interest(certificate.getName()).setCanBePrefix(false),
      [&](const ndn::Interest&, const ndn::Data& packet) {
        configured->validateWithConfiguredTrustSchema(packet,
          [&](const ndn::Data& validated) {
            BOOST_CHECK(validated.wireEncode() == certificate.wireEncode()); ++received;
          }, [](const ndn::Data&, const ndn::security::ValidationError& error) {
            BOOST_FAIL("original issued certificate validation failed: " << error);
          });
      }, [](const ndn::Interest&, const ndn::lp::Nack&) { BOOST_FAIL("certificate Nack"); },
      [](const ndn::Interest&) { BOOST_FAIL("certificate timeout"); });
  };
  fetch(); pump(io, [&] { return received == 1; });
  fetch(); pump(io, [&] { return received == 2; });
  BOOST_CHECK(publisher.getRegisteredPrefix() == certificate.getKeyName());
}

BOOST_AUTO_TEST_SUITE_END()
