#ifndef NDNSF_TESTS_SVS_FIXTURE_SECURITY_HPP
#define NDNSF_TESTS_SVS_FIXTURE_SECURITY_HPP

#include <ndn-cxx/security/key-chain.hpp>
#include <ndn-cxx/security/signing-helpers.hpp>
#include <ndn-cxx/security/verification-helpers.hpp>
#include <ndn-svs/security-options.hpp>

#include <memory>
#include <utility>

namespace ndn_service_framework::test {

/** Verify the synthetic key shared by the Faces in a standalone SVS fixture. */
class FixtureSvsValidator : public ndn::svs::BaseValidator
{
public:
  explicit FixtureSvsValidator(ndn::security::pib::Key key)
    : m_key(std::move(key))
  {
  }

  void
  validate(const ndn::Data& data, const ndn::security::DataValidationSuccessCallback& success,
           const ndn::security::DataValidationFailureCallback& failure) override
  {
    if (ndn::security::verifySignature(data, m_key)) {
      success(data);
    }
    else {
      failure(data, {ndn::security::ValidationError::INVALID_SIGNATURE,
                     "unexpected SVS fixture signature"});
    }
  }

private:
  ndn::security::pib::Key m_key;
};

inline ndn::svs::SecurityOptions
makeVerifiedSvsFixtureOptions(ndn::KeyChain& keyChain)
{
  const auto signer = keyChain.createIdentity("/test/svs-fixture");
  ndn::svs::SecurityOptions options(keyChain);
  options.interestSigner = std::make_shared<ndn::svs::BaseSigner>();
  options.dataSigner->signingInfo = ndn::security::signingByIdentity(signer);
  options.pubSigner->signingInfo = ndn::security::signingByIdentity(signer);
  options.validator = std::make_shared<FixtureSvsValidator>(signer.getDefaultKey());
  options.encapsulatedDataValidator = options.validator;
  return options;
}

} // namespace ndn_service_framework::test

#endif // NDNSF_TESTS_SVS_FIXTURE_SECURITY_HPP
