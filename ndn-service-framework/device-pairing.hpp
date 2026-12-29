#ifndef NDNSF_DEVICE_PAIRING_HPP
#define NDNSF_DEVICE_PAIRING_HPP

#include <ndn-cxx/security/certificate.hpp>
#include <ndn-cxx/security/key-chain.hpp>

#include <functional>
#include <map>
#include <string>

namespace ndn_service_framework {

struct PairingResult
{
  ndn::security::Certificate controllerCertificate;
  std::string enrollmentToken;
};

/**
 * Serve a bounded first-contact round on a dedicated Face (blocking, 45 seconds).
 * Each subject needs a distinct, fresh, privately provisioned 256-bit secret
 * encoded as 64 lowercase hexadecimal characters. Keep the returned tokens
 * private and give them only to the matching CERTBOOTSTRAP issuer.
 * Throws on invalid input, registration failure or an incomplete round.
 */
std::map<ndn::Name, std::string>
servePairingChallenges(ndn::KeyChain& keys, const ndn::Name& controller,
                       const std::map<ndn::Name, std::string>& secrets,
                       const std::function<void()>& onReady = {});

/**
 * Authenticate the Controller on a dedicated Face before installing any pin.
 * The device certificate supplies its identity and public key. A successful
 * exchange does not issue a certificate, modify the PIB or grant permissions.
 * Check any existing pin before using the result for CERTBOOTSTRAP.
 */
PairingResult
discoverPairingController(const ndn::security::Certificate& device,
                          const ndn::Name& controller, const std::string& secret);

} // namespace ndn_service_framework

#endif // NDNSF_DEVICE_PAIRING_HPP
