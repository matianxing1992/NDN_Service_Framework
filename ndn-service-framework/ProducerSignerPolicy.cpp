#include "ProducerSignerPolicy.hpp"
#include <ndn-cxx/security/certificate.hpp>
#include <ndn-cxx/security/pib/key.hpp>
#include <ndn-cxx/util/logger.hpp>

#include <filesystem>
#include <mutex>

namespace ndn_service_framework {

NDN_LOG_INIT(ndn_service_framework.ProducerSignerPolicy);

ProducerSignerPolicy::ProducerSignerPolicy(const std::string& permissionFile)
{
  std::error_code error;
  if (!permissionFile.empty() &&
      std::filesystem::exists(std::filesystem::symlink_status(permissionFile, error))) {
    static std::once_flag warning;
    std::call_once(warning, [] { NDN_LOG_WARN("PRODUCER_SIGNER_POLICY_RETIRED"); });
  }
}

namespace {

std::optional<ndn::Name>
getSigner(const ndn::Data& data)
{
  try {
    const auto& info = data.getSignatureInfo();
    if (info.hasKeyLocator() && info.getKeyLocator().getType() == ndn::tlv::Name) {
      const auto& key = info.getKeyLocator().getName();
      return ndn::security::isValidKeyName(key) ?
        ndn::security::extractIdentityFromKeyName(key) :
        ndn::security::extractIdentityFromCertName(key);
    }
  }
  catch (const std::exception&) {
    return std::nullopt;
  }
  return std::nullopt;
}

} // namespace

bool
ProducerSignerPolicy::allowsValidatedSigner(const ndn::Data& data, const ndn::Name& producer) const
{
  return !producer.empty() && producer.isPrefixOf(data.getName()) && getSigner(data) == producer;
}

std::optional<ndn::Name>
ProducerSignerPolicy::findValidatedInvocationProducer(const ndn::Data& data) const
{
  const auto& name = data.getName();
  const auto signer = getSigner(data);
  if (data.getContentType() == ndn::tlv::Data || !signer || signer->empty() ||
      !signer->isPrefixOf(name) || name.size() <= signer->size() + 1 ||
      name[signer->size()] != ndn::name::Component("NDNSF")) {
    return std::nullopt;
  }
  const auto& category = name[signer->size() + 1];
  if (category == ndn::name::Component("REQUEST") || category == ndn::name::Component("ACK") ||
      category == ndn::name::Component("SELECTION") || category == ndn::name::Component("RESPONSE")) {
    return signer;
  }
  return std::nullopt;
}

} // namespace ndn_service_framework
