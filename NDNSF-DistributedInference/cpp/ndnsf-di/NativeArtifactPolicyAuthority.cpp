#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeArtifactPolicyAuthority.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include <ndn-cxx/name.hpp>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <algorithm>
#include <stdexcept>

namespace ndnsf::di {
namespace {
std::runtime_error reject(const char* message)
{
  return std::runtime_error(std::string("DI_PROTECTED_GRANT_REJECTED: ") + message);
}
std::string
identityKey(const std::string& identity)
{
  if (identity.empty() || identity.front() != '/')
    throw reject("identity requires an absolute NDN name");
  const ndn::Name name(identity);
  if (name.empty()) throw reject("requester identity is empty");
  return name.toUri(ndn::name::UriFormat::CANONICAL);
}
bool digest(const std::string& v)
{
  return v.size() == 71 && v.substr(0, 7) == "sha256:" &&
    std::all_of(v.begin() + 7, v.end(), [](char c) {
      return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}
}

std::string NativeSignedGrantRequest::signingBytes() const
{
  if (providerIdentity.empty() || requestId.empty() || requesterIdentity.empty() ||
      attempt == 0 || !digest(planCoreDigest) || !digest(grantViewDigest) ||
      !digest(modelManifestDigest) || protectionEpoch.empty() ||
      purpose != "DISK_CIPHERTEXT_ASSEMBLED" || allowedResidencyTiers.empty() ||
      std::any_of(allowedResidencyTiers.begin(), allowedResidencyTiers.end(),
                  [](const auto& tier) { return tier.empty(); }))
    throw reject("signed request is incomplete");
  auto value = NativeJson{{"providerIdentity", providerIdentity}, {"requestId", requestId},
    {"attempt", attempt}, {"planCoreDigest", planCoreDigest}, {"grantViewDigest", grantViewDigest},
    {"modelManifestDigest", modelManifestDigest}, {"protectionEpoch", protectionEpoch},
    {"requesterIdentity", requesterIdentity}, {"issuedAtMs", issuedAtMs},
    {"allowedResidencyTiers", allowedResidencyTiers}, {"purpose", purpose}};
  const auto bytes = value.dump();
  if (bytes.size() > 65536) throw reject("signed request exceeds wire limit");
  return bytes;
}

NativeSignedGrantRequest NativeSignedGrantRequest::sign(EVP_PKEY& key) const
{
  auto result = *this;
  result.requesterSignature = detail::signNativeGrantBytes(key, signingBytes());
  return result;
}

NativeArtifactGrantIssuer::NativeArtifactGrantIssuer(NativeGrantIssuerConfig config)
  : m_config(std::move(config))
{
  if (!m_config.requesterIdentity.empty() || m_config.requesterPublicKey) {
    if (!m_config.requesterPublicKeys.empty() || m_config.requesterIdentity.empty() ||
        !m_config.requesterPublicKey)
      throw reject("use either the requester registry or a complete legacy requester");
    m_config.requesterPublicKeys.emplace(m_config.requesterIdentity, m_config.requesterPublicKey);
  }
  if (m_config.authorityIdentity.empty() || m_config.keyId.empty() ||
      m_config.protectionEpoch.empty() || !m_config.authorityPrivateKey ||
      m_config.requesterPublicKeys.empty() || m_config.requesterPublicKeys.size() > 4096 ||
      !m_config.contentKey ||
      EVP_PKEY_id(m_config.authorityPrivateKey.get()) != EVP_PKEY_ED25519 ||
      m_config.allowedModelManifests.empty() || m_config.allowedResidencyTiers.empty() ||
      m_config.allowedResidencyTiers.count("") ||
      std::any_of(m_config.allowedModelManifests.begin(), m_config.allowedModelManifests.end(),
                  [](const auto& value) { return !digest(value); }))
    throw reject("operator issuer configuration is incomplete or not independent");
  std::map<std::string, std::shared_ptr<EVP_PKEY>> requesters;
  for (const auto& [identity, key] : m_config.requesterPublicKeys) {
    if (identityKey(identity) == identityKey(m_config.authorityIdentity) || !key ||
        EVP_PKEY_id(key.get()) != EVP_PKEY_ED25519 ||
        EVP_PKEY_cmp(m_config.authorityPrivateKey.get(), key.get()) == 1)
      throw reject("requester registry entry is incomplete or not independent");
    if (!requesters.emplace(identityKey(identity), key).second)
      throw reject("duplicate requester identity");
  }
  m_config.requesterPublicKeys = std::move(requesters);
  // Fail configuration before any request can consume a content key.
  for (const auto& entry : m_config.recipientPublicKeys)
    if (entry.first.empty() || !entry.second)
      throw reject("recipient registry entry is incomplete");
  for (const auto& source : m_config.publicationSources) {
    const auto& value = source.second;
    if (!m_config.allowedModelManifests.count(source.first) || value.modelName.empty() ||
        value.modelName.size() > 1024 ||
        !digest(value.modelContentDigest) || !digest(value.canonicalSourceDigest) ||
        !digest(value.artifactProfileDigest) ||
        (!value.initializerObjectDigest.empty() && !digest(value.initializerObjectDigest)) ||
        (!value.tokenizerDigest.empty() && !digest(value.tokenizerDigest)))
      throw reject("publication source policy is incomplete");
  }
  detail::signNativeGrantBytes(*m_config.authorityPrivateKey, "issuer-key-preflight");
}

bool
NativeArtifactGrantIssuer::isRequesterAuthorized(const std::string& identity) const noexcept
{
  try {
    return m_config.requesterPublicKeys.count(identityKey(identity)) != 0;
  }
  catch (const std::exception&) {
    return false;
  }
}

NativeKeyGrant NativeArtifactGrantIssuer::issue(const NativeSignedGrantRequest& request,
  std::uint64_t nowMs, std::uint64_t expiresAtMs) const
{
  return issue(request, nowMs, expiresAtMs, {});
}

NativeKeyGrant NativeArtifactGrantIssuer::issue(const NativeSignedGrantRequest& request,
  std::uint64_t nowMs, std::uint64_t expiresAtMs, const std::string& publishedManifestJson) const
{
  const auto bytes = request.signingBytes();
  const auto requester = m_config.requesterPublicKeys.find(identityKey(request.requesterIdentity));
  if (requester == m_config.requesterPublicKeys.end() ||
      identityKey(request.providerIdentity) == identityKey(request.requesterIdentity) ||
      request.protectionEpoch != m_config.protectionEpoch ||
      expiresAtMs <= nowMs || request.issuedAtMs > nowMs ||
      std::any_of(request.allowedResidencyTiers.begin(), request.allowedResidencyTiers.end(),
        [&](const auto& tier) { return !m_config.allowedResidencyTiers.count(tier); }) ||
      !detail::verifyNativeGrantBytes(*requester->second, bytes, request.requesterSignature))
    throw reject("request signature or operator policy rejected");
  std::string keyManifest = request.modelManifestDigest;
  if (!m_config.allowedModelManifests.count(keyManifest)) {
    if (publishedManifestJson.empty() ||
        publishedManifestJson.size() > NativeGrantInlineManifestMaxBytes ||
        nativePlanningDigest(publishedManifestJson) != request.modelManifestDigest)
      throw reject("published manifest is not bound to the signed request");
    const auto root = nativeParseJson(publishedManifestJson);
    const auto& metadata = root.at("metadata");
    keyManifest = metadata.at("packageManifestDigest").get<std::string>();
    const auto source = m_config.publicationSources.find(keyManifest);
    if (source == m_config.publicationSources.end()) throw reject("published source is not authorized");
    const auto& policy = source->second;
    if (metadata.value("tokenizerDigest", std::string{}) != policy.tokenizerDigest)
      throw reject("published tokenizer differs from authorized source");
    if (root.at("schema") != "ndnsf-di-canonical-model-manifest-v1" || root.at("state") != "ACTIVE" ||
        root.at("modelName") != policy.modelName || root.at("modelIdentityDigest") != policy.modelContentDigest ||
        root.at("artifactProfileDigest") != policy.artifactProfileDigest ||
        metadata.at("canonicalSourceDigest") != policy.canonicalSourceDigest ||
        metadata.value("canonicalInitializerObjectDigest", std::string{}) != policy.initializerObjectDigest) {
      const auto text = [](const NativeJson& value, const char* key) {
        return value.contains(key) && value.at(key).is_string() ?
          value.at(key).get<std::string>() : std::string{"<missing>"};
      };
      const std::string detail = "published manifest differs from authorized source: schema=" + text(root, "schema") +
        " state=" + text(root, "state") +
        " modelName=" + text(root, "modelName") + " expected=" + policy.modelName +
        " modelIdentity=" + text(root, "modelIdentityDigest") + " expected=" + policy.modelContentDigest +
        " profile=" + text(root, "artifactProfileDigest") + " expected=" + policy.artifactProfileDigest +
        " source=" + text(metadata, "canonicalSourceDigest") + " expected=" + policy.canonicalSourceDigest +
        " initializer=" + text(metadata, "canonicalInitializerObjectDigest") +
        " expected=" + policy.initializerObjectDigest;
      throw std::runtime_error(detail);
    }
  }
  const auto recipient = m_config.recipientPublicKeys.find(request.providerIdentity);
  if (recipient == m_config.recipientPublicKeys.end()) throw reject("recipient key is not configured");
  auto secret = m_config.contentKey(keyManifest, request.protectionEpoch);
  struct Cleanse { std::vector<std::uint8_t>& v; ~Cleanse() { OPENSSL_cleanse(v.data(), v.size()); } } guard{secret};
  if (secret.empty() || secret.size() > 256) throw reject("content key is empty or oversized");
  const auto source = m_config.publicationSources.find(keyManifest);
  return detail::issueNativeGrantWire(request, m_config.authorityIdentity, m_config.keyId,
    *m_config.authorityPrivateKey, *recipient->second, secret, nowMs, expiresAtMs,
    source == m_config.publicationSources.end() ? std::string{} : source->second.modelName);
}
} // namespace ndnsf::di
