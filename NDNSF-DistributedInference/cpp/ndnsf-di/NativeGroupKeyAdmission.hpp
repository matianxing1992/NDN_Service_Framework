#pragma once
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeOfferAdmission.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ProviderGroupCoordinator.hpp"

#include <ndn-cxx/name.hpp>
#include <ndn-cxx/security/certificate.hpp>

namespace ndn::security { class KeyChain; }

namespace ndnsf::di {
struct NativeRecipientKeyMaterialV1
{
  ndn::Name certificateName;
  std::string publicKeyDigest;
  ProviderGroupBytes publicKey;
};

/** Immutable key offers extracted from the same Core-authenticated ACK as V3.
 * Group membership/operation authorization remains the sealed-plan owner's job.
 */
class NativeGroupKeyAdmission
{
public:
  /** Read only the recipient bound by the authenticated v3 offer. */
  static std::optional<NativeRecipientKeyMaterialV1>
  tensorRecipient(const NativeAdmittedOfferV3& offer);

  /** `sealerCertificateName` and `sealerKeyChain` supply the ECDSA sealer for a
   * manifest-authenticated (training) capability. Ordinary inference keeps the
   * default request-scoped group authenticator. */
  NativeGroupKeyAdmission(const NativeOfferAdmission& admission,
    const std::vector<ndn_service_framework::AckSelectionCandidate>& acks,
    const NativeOfferBindingContext& context, std::uint64_t nowMs,
    ndn::Name sealerCertificateName = {}, ndn::security::KeyChain* sealerKeyChain = nullptr);
  const NativeAdmittedOfferV3& offer(const std::string& provider) const;
  const std::string& endpoint(const std::string& provider) const;
  const NativeRecipientKeyMaterialV1& recipient(const std::string& provider) const;
  ProviderGroupCoordinatorOptions options() const;
private:
  struct Entry {
    NativeAdmittedOfferV3 offer;
    std::string endpoint;
    NativeRecipientKeyMaterialV1 recipient;
  };
  std::shared_ptr<const std::map<std::string, Entry>> m_entries;
  /** Tensor protection for this request is ecdsa-manifest only; no group MAC. */
  bool m_manifestAuthentication = false;
  ndn::Name m_sealerCertificateName;
  ndn::security::KeyChain* m_sealerKeyChain = nullptr;
};
} // namespace ndnsf::di
