#include "tests/boost-test.hpp"

#include "ndnsf-integration-fixture.hpp"
#include "ndn-service-framework/PolicyStatus.hpp"
#include "ndn-service-framework/utils.hpp"

#include <ndn-cxx/security/verification-helpers.hpp>
#include <ndn-cxx/util/scope.hpp>

#include <atomic>
#include <chrono>
#include <future>
#include <string>
#include <vector>

namespace ndn_service_framework::integration_test {
namespace {

PolicyStatusData
currentStatusFor(const ndn::Name& serviceName)
{
  const auto now = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch()).count());
  PolicyStatusData status;
  status.setServiceName(serviceName);
  status.setControllerVersion(ControllerVersion{now, 1});
  status.setValidity(now - 1000, now + 120000);
  status.setPolicyDigest("sha256:" + std::string(64, '0'));
  status.setControllerCertificate(ndn::Name("/controller/spec192/response"));
  return status;
}

void
publish(ndn::svs::SVSPubSub& pubSub, const ndn::Name& name,
        const ndn::Buffer& payload)
{
  pubSub.publish(name, ndn::span<const uint8_t>(payload.data(), payload.size()));
}

} // namespace

BOOST_AUTO_TEST_SUITE(Spec192ResponseProviderIdentity)

BOOST_AUTO_TEST_CASE(ProductionOnResponseRejectsValidDataSignedByWrongProvider)
{
  // Hold the legitimate service result until the observer sees the diagnostic
  // publication. This keeps the real V3 selection and the original call open.
  std::promise<void> release;
  auto ready = release.get_future().share();
  std::atomic<size_t> executions{0};
  size_t deliveries = 0;
  bool timeoutCallbackInvoked = false;
  std::string receivedPayload;
  std::string receivedProviderIdentity;
  test::BootstrapProfile profile;
  profile.deferBridgeDelivery = true;
  profile.providerCount = 2;
  test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  auto scope = environment.beginRequest("spec192-response-provider-identity");

  const auto serviceName = environment.profile().serviceName;
  const auto requesterName = environment.user().getName();
  std::vector<ndn::Name> providers;
  for (size_t index = 0; index < environment.providerCount(); ++index) {
    providers.push_back(environment.provider(index).getName());
  }

  auto status = currentStatusFor(serviceName);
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
  environment.user().setHandlerThreads(0);

  auto& selected = environment.provider(0);
  selected.setHandlerThreads(1);
  selected.setAckThreads(0);
  selected.addService(serviceName, ServiceProvider::RequestHandler(
    [&](const auto&, const auto&, const auto&, const auto&, const RequestMessage&) {
      ++executions;
      ResponseMessage result;
      result.setStatus(ready.wait_for(std::chrono::seconds(4)) == std::future_status::ready);
      result.setPayload(ndn::Buffer{'o', 'k'});
      return result;
    }));

  environment.enableProductionIngressForTest();
  RequestMessage request;
  ndn::Buffer input{'i'};
  request.setPayload(input, input.size());
  const auto requestId = environment.user().RequestService(
      {providers[0]}, serviceName, request, 5000,
      [&] (const ndn::Name&) { timeoutCallbackInvoked = true; },
      [&] (const ResponseMessage& response) {
        BOOST_CHECK(response.getStatus());
        ++deliveries;
        const auto payload = response.getPayload();
        receivedPayload.assign(payload.begin(), payload.end());
        receivedProviderIdentity = response.getProviderIdentity();
      },
      tlv::FirstResponding);
  BOOST_REQUIRE(!requestId.empty());
  BOOST_REQUIRE_EQUAL(environment.user().getPendingCallCount(), 1U);
  environment.markRequestPublished(scope);
  environment.pumpUntilWithAttributeAuthority([&] { return executions.load() != 0; });
  BOOST_REQUIRE_EQUAL(executions.load(), 1U);

  // Observe the signed publication on the User's SVS subscription before
  // checking whether Core admitted it for the named Provider.
  const auto mismatchedResponseName = makeResponseNameV2(
      providers[0], requesterName, serviceName, requestId);
  ResponseMessage response;
  response.setStatus(true);
  response.setPolicyEpoch(status.getControllerVersion().controllerEpoch);
  response.setControllerVersion(status.getControllerVersion());
  ndn::Buffer responsePayload{'d', 'i', 'a', 'g'};
  response.setPayload(responsePayload, responsePayload.size());
  const auto responseWire = response.WireEncode();
  const ndn::Buffer responseContent(
      responseWire.data(), responseWire.data() + responseWire.size());
  const auto signerCertificate = environment.keyChain().getPib().getIdentity(providers[1])
    .getDefaultKey().getDefaultCertificate();
  std::size_t mismatchedDeliveries = 0;
  const auto subscription = environment.userPubSub().subscribeToProducer(
      ndn::Name(providers[1]).append("provider"),
      [&](const ndn::svs::SVSPubSub::SubscriptionData& publication) {
        if (publication.name != mismatchedResponseName) return;
        BOOST_REQUIRE(publication.packet);
        BOOST_CHECK(ndn::security::verifySignature(*publication.packet, signerCertificate));
        // Check the name binding independently. Ingress may stop at the producer
        // check before reaching the KeyLocator check in OnResponse.
        BOOST_REQUIRE(detail::matchResponseProviderIdentity(providers[1],
                                                            signerCertificate.getName()));
        BOOST_CHECK(!detail::matchResponseProviderIdentity(providers[0],
                                                           signerCertificate.getName()));
        ++mismatchedDeliveries;
      }, true);
  const auto unsubscribe = ndn::make_scope_exit([&] {
    environment.userPubSub().unsubscribe(subscription);
  });
  publish(environment.providerPubSub(1), mismatchedResponseName, responseContent);
  environment.pumpUntil([&] { return mismatchedDeliveries > 0; });
  BOOST_REQUIRE_EQUAL(mismatchedDeliveries, 1U);
  BOOST_CHECK_EQUAL(deliveries, 0U);
  BOOST_CHECK(!timeoutCallbackInvoked);
  BOOST_CHECK_EQUAL(environment.user().getPendingCallCount(), 1U);

  release.set_value();
  environment.pumpUntilWithAttributeAuthority([&] { return deliveries || timeoutCallbackInvoked; });
  BOOST_CHECK_EQUAL(executions.load(), 1U);
  BOOST_CHECK_EQUAL(deliveries, 1U);
  BOOST_CHECK(!timeoutCallbackInvoked);
  BOOST_CHECK_EQUAL(environment.user().getPendingCallCount(), 0U);
  BOOST_CHECK_EQUAL(receivedPayload, "ok");
  BOOST_CHECK_EQUAL(receivedProviderIdentity, providers[0].toUri());

  environment.updateRequestResidue(scope, {});
  environment.resetRequest(scope);
}

BOOST_AUTO_TEST_SUITE_END()

} // namespace ndn_service_framework::integration_test
