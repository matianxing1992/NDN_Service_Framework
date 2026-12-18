#ifndef NDNSF_TESTS_INTEGRATION_FIXTURE_CONTROLLER_STATUS_HPP
#define NDNSF_TESTS_INTEGRATION_FIXTURE_CONTROLLER_STATUS_HPP

#include "ndnsf-integration-fixture.hpp"
#include "ndn-service-framework/utils.hpp"

#include <ndn-cxx/security/signing-helpers.hpp>
#include <ndn-cxx/security/verification-helpers.hpp>
#include <boost/test/unit_test.hpp>

namespace ndn_service_framework::test {

/** Sign a local policy snapshot with the fixture authority, keeping its CP parameters. */
inline ndn_service_framework::ControllerVersion
installSignedFixtureStatus(NdnsfIntegrationEnvironment& environment,
                           std::optional<size_t> revokedProvider = std::nullopt,
                           std::optional<ndn::Name> serviceOverride = std::nullopt,
                           std::optional<ndn_service_framework::ControllerVersion> version = std::nullopt)
{
  using namespace ndn_service_framework;
  const auto service = serviceOverride.value_or(environment.profile().serviceName);
  const auto current = environment.user().getControllerVersion(service);
  const auto now = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::system_clock::now().time_since_epoch()).count());
  const ControllerVersion next = version.value_or(current
    ? ControllerVersion{current->controllerGenerationTimestamp, current->controllerEpoch + 1}
    : ControllerVersion{now, 1});
  const auto certificate = environment.keyChain().getPib()
    .getIdentity(environment.profile().attributeAuthority).getDefaultKey().getDefaultCertificate();
  PolicyStatusData status;
  status.setServiceName(service);
  status.setControllerVersion(next);
  status.setValidity(now - 1000, now + 120000);
  status.setPolicyDigest("sha256:" + std::string(64, revokedProvider ? 'b' : 'a'));
  status.setAbePublicParametersName(environment.attributeAuthorityPublicParametersName());
  status.setAbePublicParametersDigest(environment.attributeAuthorityPublicParametersDigest());
  status.setControllerCertificate(certificate.getName());
  if (revokedProvider) {
    RevocationTarget target;
    target.kind = RevocationKind::IDENTITY;
    target.targetIdentity = environment.provider(*revokedProvider).getName();
    status.addRevocation(target);
  }
  ndn::Data packet(makePolicyStatusName(certificate.getIdentity(), service, next));
  packet.setContent(status.wireEncode());
  environment.keyChain().sign(packet, ndn::security::signingByCertificate(certificate));
  const auto valid = ndn::security::verifySignature(packet, certificate);
  BOOST_REQUIRE(valid);
  if (revokedProvider) {
    BOOST_REQUIRE(environment.provider(*revokedProvider).installControllerStatus(status, valid));
    BOOST_CHECK(environment.provider(*revokedProvider).getControllerVersion(service) == next);
  }
  else {
    BOOST_REQUIRE(environment.user().installControllerStatus(status, valid));
    for (size_t i = 0; i < environment.providerCount(); ++i)
      BOOST_REQUIRE(environment.provider(i).installControllerStatus(status, valid));
  }
  return next;
}

} // namespace ndn_service_framework::test

#endif // NDNSF_TESTS_INTEGRATION_FIXTURE_CONTROLLER_STATUS_HPP
