#include "controller-signer.hpp"

#include <ndn-cxx/security/certificate.hpp>
#include <ndn-cxx/security/verification-helpers.hpp>
#include <ndn-cxx/util/io.hpp>

#include <cstdlib>

namespace ndn_service_framework {

bool
matchesConfiguredControllerSigner(const ndn::Data& data, const ndn::Name& identity,
                                  const ndn::Name* declaredCertificate)
{
  const char* path = std::getenv("NDNSF_CONTROLLER_CERT_FILE");
  if (path == nullptr || *path == '\0') {
    return true;
  }
  try {
    const auto certificate = ndn::io::load<ndn::security::Certificate>(path);
    const auto& info = data.getSignatureInfo();
    if (!certificate || !certificate->isValid() || certificate->getIdentity() != identity ||
        (declaredCertificate && *declaredCertificate != certificate->getName()) ||
        !info.hasKeyLocator() || info.getKeyLocator().getType() != ndn::tlv::Name) {
      return false;
    }
    const auto& locator = info.getKeyLocator().getName();
    return (locator == certificate->getKeyName() || locator == certificate->getName()) &&
           ndn::security::verifySignature(data, certificate->getPublicKey());
  }
  catch (const std::exception&) {
    return false;
  }
}

} // namespace ndn_service_framework
