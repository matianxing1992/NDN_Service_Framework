#pragma once

#include <lp-bootstrap/certificate-bootstrap.hpp>
#include <ndn-service-framework/controller-signer.hpp>

namespace ndn_service_framework {

namespace bootstrap_tlv = lp_bootstrap::bootstrap_tlv;
using lp_bootstrap::CertificateBootstrapRequest;
using lp_bootstrap::CertificateBootstrapResponse;
using lp_bootstrap::EncryptedCertificateBootstrapRequest;
using lp_bootstrap::encryptCertificateBootstrapRequestForCertificate;
using lp_bootstrap::decryptCertificateBootstrapRequestWithKeyChain;
using lp_bootstrap::makeCertificateBootstrapName;
using lp_bootstrap::isCertificateSignedByIdentity;
using lp_bootstrap::requestControllerSignedCertificate;
using lp_bootstrap::ensureControllerSignedCertificate;

} // namespace ndn_service_framework
