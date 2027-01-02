#ifndef NDNSF_CONTROLLER_SIGNER_HPP
#define NDNSF_CONTROLLER_SIGNER_HPP

#include <ndn-cxx/data.hpp>

namespace ndn_service_framework {

/** Supplement trust-schema validation of current control Data with the deployed
 * Controller signing certificate, when one is configured. */
bool
matchesConfiguredControllerSigner(const ndn::Data& data, const ndn::Name& identity,
                                  const ndn::Name* declaredCertificate = nullptr);

} // namespace ndn_service_framework

#endif
