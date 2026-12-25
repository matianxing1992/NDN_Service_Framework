#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeGroupKeyAdmission.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "ndn-service-framework/ServiceUser.hpp"
#include "ndn-service-framework/HybridMessageCrypto.hpp"
#include "ndn-service-framework/common.hpp"
#include <ndn-cxx/data.hpp>
#include <ndn-cxx/security/key-chain.hpp>
#include <ndn-cxx/security/verification-helpers.hpp>
#include <ndn-cxx/security/transform/public-key.hpp>
#include <algorithm>
#include <cstring>

namespace ndnsf::di {
namespace {
void require(bool value, const char* detail = "unknown")
{
  if (!value) throw std::invalid_argument(std::string("DI_NATIVE_GROUP_KEY_OFFER_REJECTED: ") + detail);
}

constexpr const char* MANIFEST_CATEGORY = "DI-TRAINING-MANIFEST";
constexpr const char* CAPABILITY_CATEGORY = "DI-TRAINING-CAPABILITY";

ndn::security::Certificate
resolveCertificate(ndn::security::KeyChain& keyChain, const ndn::Name& certificateName)
{
  return keyChain.getPib()
    .getIdentity(ndn::security::extractIdentityFromCertName(certificateName))
    .getKey(ndn::security::extractKeyNameFromCertName(certificateName))
    .getCertificate(certificateName);
}

/** One ECDSA receipt under the actual Producer's own prefix. */
ProviderGroupBytes
signReceipt(ndn::security::KeyChain& keyChain, const ndn::security::Certificate& certificate,
            const std::string& category, const ProviderGroupBytes& bytes)
{
  ndn::Data receipt(ndn::Name(certificate.getIdentity()).append(category)
    .append(nativePlanningDigest(std::string(bytes.begin(), bytes.end()))));
  receipt.setContent(ndn::span<const std::uint8_t>(bytes.data(), bytes.size()));
  keyChain.sign(receipt, ndn::security::signingByCertificate(certificate));
  const auto& wire = receipt.wireEncode();
  return ProviderGroupBytes(wire.begin(), wire.end());
}

/** The signer certificate is resolved from the local KeyChain, never from the
 * wire, and must be one of the accepted producer identities. */
bool
verifyReceipt(ndn::security::KeyChain& keyChain, const std::string& category,
              const std::vector<ndn::Name>& acceptedProducers,
              const ProviderGroupBytes& bytes, const ProviderGroupBytes& signature)
{
  try {
    const ndn::Data receipt{
      ndn::Block(ndn::span<const std::uint8_t>(signature.data(), signature.size()))};
    if (receipt.wireEncode().size() != signature.size() ||
        receipt.getSignatureType() != ndn::tlv::SignatureSha256WithEcdsa)
      return false;
    const auto& content = receipt.getContent();
    if (content.value_size() != bytes.size() ||
        std::memcmp(content.value(), bytes.data(), bytes.size()) != 0)
      return false;
    const auto& info = receipt.getSignatureInfo();
    if (!info.hasKeyLocator() || info.getKeyLocator().getType() != ndn::tlv::Name)
      return false;
    const auto certificate = resolveCertificate(keyChain, info.getKeyLocator().getName());
    const auto identity = certificate.getIdentity();
    if (std::find(acceptedProducers.begin(), acceptedProducers.end(), identity) ==
        acceptedProducers.end())
      return false;
    if (receipt.getName() != ndn::Name(identity).append(category)
          .append(nativePlanningDigest(std::string(bytes.begin(), bytes.end()))))
      return false;
    return ndn::security::verifySignature(receipt, certificate);
  }
  catch (const std::exception&) {
    return false;
  }
}
}

std::optional<NativeRecipientKeyMaterialV1>
NativeGroupKeyAdmission::tensorRecipient(const NativeAdmittedOfferV3& offer)
{
  // The authenticated ACK and policy-pinned offer nominate this encryption key.
  // The certificate itself grants no service permission.
  const auto& observed = offer.observation();
  if (observed.tensorRecipientV1.empty())
    return std::nullopt;
  try {
    const auto wire = ndn_service_framework::selectionGatedUnhex(observed.tensorRecipientV1);
    const ndn::security::Certificate cert{ndn::Block(ndn::span<const uint8_t>(wire))};
    if (cert.wireEncode().size() != wire.size() ||
        cert.getIdentity() != ndn::Name(observed.provider) || !cert.isValid() ||
        ndn_service_framework::getCertificateKeyType(cert) != ndn::KeyType::RSA)
      return std::nullopt;
    const auto bytes = cert.getPublicKey();
    auto digest = nativePlanningDigest(
      std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
    return NativeRecipientKeyMaterialV1{cert.getName(), std::move(digest),
      ProviderGroupBytes(bytes.begin(), bytes.end())};
  }
  catch (const std::exception&) {
    return std::nullopt;
  }
}

NativeGroupKeyAdmission::NativeGroupKeyAdmission(const NativeOfferAdmission& admission,
  const std::vector<ndn_service_framework::AckSelectionCandidate>& acks,
  const NativeOfferBindingContext& context, std::uint64_t nowMs,
  ndn::Name sealerCertificateName, ndn::security::KeyChain* sealerKeyChain)
  : m_manifestAuthentication(context.trainingPlan.has_value() ||
                             context.trainingDiscovery.has_value()),
    m_sealerCertificateName(std::move(sealerCertificateName)),
    m_sealerKeyChain(sealerKeyChain)
{
  auto entries = std::make_shared<std::map<std::string, Entry>>();
  for (const auto& ack : acks) {
    auto admitted = admission.verify(ack, context, nowMs);
    const auto& observed = admitted.observation();
    if (context.requireTensorRecipient) {
      auto recipient = tensorRecipient(admitted);
      require(!ack.ack.hasSelectionInputKeyOffer() && recipient.has_value(), "v3-recipient");
      const auto provider = observed.provider;
      require(entries->emplace(provider, Entry{std::move(admitted), provider,
        std::move(*recipient)}).second);
      continue;
    }
    require(observed.tensorRecipientV1.empty(), "unexpected-v3-recipient");
    require(ack.ack.hasSelectionInputKeyOffer() && ack.ack.getSelectionInputKeyOffer().getVersion() == 1,
      "missing-or-wrong-version");
    const auto& fields = ack.ack.getSelectionInputKeyOffer().getFields();
    const auto field = [&](const char* name) -> const std::string& {
      const auto it = fields.find(name);
      require(it != fields.end() && !it->second.empty(), name);
      return it->second;
    };
    require(field("schemaVersion") == "1" && field("recipient") == observed.provider,
      "schema-or-recipient");
    const auto& epoch = field("providerBootEpoch");
    require(epoch == observed.bootEpoch || epoch == observed.provider + ":" + observed.bootEpoch,
      "provider-epoch");
    const auto& cert = field("recipientCertName");
    require(cert.front() == '/' && ndn::Name(observed.provider + "/KEY").isPrefixOf(ndn::Name(cert)),
      "recipient-cert");
    auto prefix = field("ndnsfDataV1EndpointPrefix");
    while (prefix.size() > 1 && prefix.back() == '/') prefix.pop_back();
    require(prefix.front() == '/' && ndn::Name(observed.provider).isPrefixOf(ndn::Name(prefix)),
      "endpoint-prefix");
    const auto& hex = field("recipientPublicKey");
    require(hex.size() % 2 == 0 && hex.size() <= 8192 &&
      std::all_of(hex.begin(), hex.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
      }), "recipient-public-key-hex");
    const auto decoded = ndn_service_framework::selectionGatedUnhex(hex);
    require(field("recipientCertDigest") == nativePlanningDigest(
      std::string(reinterpret_cast<const char*>(decoded.data()), decoded.size())),
      "recipient-cert-digest");
    ndn::security::transform::PublicKey publicKey;
    publicKey.loadPkcs8(decoded);
    require(publicKey.getKeyType() == ndn::KeyType::RSA, "recipient-key-type");
    // No mutable alias to ACK fields or the caller's key map survives admission.
    const auto provider = observed.provider;
    NativeRecipientKeyMaterialV1 recipient{ndn::Name(cert), field("recipientCertDigest"),
      ProviderGroupBytes(decoded.begin(), decoded.end())};
    require(entries->emplace(provider, Entry{std::move(admitted), std::move(prefix),
      std::move(recipient)}).second);
  }
  m_entries = std::move(entries);
}

const NativeAdmittedOfferV3& NativeGroupKeyAdmission::offer(const std::string& provider) const
{
  return m_entries->at(provider).offer;
}
const std::string& NativeGroupKeyAdmission::endpoint(const std::string& provider) const
{
  return m_entries->at(provider).endpoint;
}
const NativeRecipientKeyMaterialV1&
NativeGroupKeyAdmission::recipient(const std::string& provider) const
{
  return m_entries->at(provider).recipient;
}
ProviderGroupCoordinatorOptions NativeGroupKeyAdmission::options() const
{
  ProviderGroupCoordinatorOptions options;
  options.wrapEpochKey = [entries = m_entries](const std::string& provider, const ProviderGroupBytes& key) {
    if (key.size() != 32) throw std::invalid_argument("group epoch key must be 32 bytes");
    const auto& publicKey = entries->at(provider).recipient.publicKey;
    const auto wrapped = ndn_service_framework::wrapSelectionGatedInputKey(
      ndn::Buffer(key.begin(), key.end()), publicKey);
    return ProviderGroupBytes(wrapped.begin(), wrapped.end());
  };
  if (!m_manifestAuthentication)
    return options;
  // Tensor protection for a training capability is ecdsa-manifest only: no
  // group MAC, and the sealer must own an ECDSA certificate in its KeyChain.
  options.groupMac = false;
  if (m_sealerKeyChain == nullptr || m_sealerCertificateName.empty())
    throw std::invalid_argument("DI_TRAINING_CAPABILITY_SIGNER_REQUIRED");
  const auto certificate = resolveCertificate(*m_sealerKeyChain, m_sealerCertificateName);
  if (ndn_service_framework::getCertificateKeyType(certificate) != ndn::KeyType::EC)
    throw std::invalid_argument("DI_TRAINING_CAPABILITY_SIGNER_REQUIRED");
  std::vector<ndn::Name> members;
  for (const auto& entry : *m_entries)
    members.push_back(ndn::Name(entry.first));
  const std::vector<ndn::Name> sealer{certificate.getIdentity()};
  auto* keyChain = m_sealerKeyChain;
  options.signManifest = [keyChain, certificate] (const ProviderGroupBytes& bytes) {
    return signReceipt(*keyChain, certificate, MANIFEST_CATEGORY, bytes);
  };
  options.verifyManifest = [keyChain, members] (const ProviderGroupBytes& bytes,
                                                const ProviderGroupBytes& signature) {
    return verifyReceipt(*keyChain, MANIFEST_CATEGORY, members, bytes, signature);
  };
  options.signCapability = [keyChain, certificate] (const ProviderGroupBytes& bytes) {
    return signReceipt(*keyChain, certificate, CAPABILITY_CATEGORY, bytes);
  };
  options.verifyCapability = [keyChain, sealer] (const ProviderGroupBytes& bytes,
                                                 const ProviderGroupBytes& signature) {
    return verifyReceipt(*keyChain, CAPABILITY_CATEGORY, sealer, bytes, signature);
  };
  return options;
}
} // namespace ndnsf::di
