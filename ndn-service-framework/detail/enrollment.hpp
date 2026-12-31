#ifndef NDNSF_DETAIL_ENROLLMENT_HPP
#define NDNSF_DETAIL_ENROLLMENT_HPP

#include <ndn-cxx/face.hpp>
#include <ndn-cxx/security/key-chain.hpp>

namespace ndn_service_framework::detail {

/** Reject unsupported options before an application creates a local identity. */
void
checkEnrollmentOption(const std::string& value);

ndn::security::Certificate
enroll(ndn::Face& face, ndn::KeyChain& keys, const ndn::Name& authority,
       const ndn::Name& identity, const ndn::Name& subject, const std::string& token);

} // namespace ndn_service_framework::detail

#endif
