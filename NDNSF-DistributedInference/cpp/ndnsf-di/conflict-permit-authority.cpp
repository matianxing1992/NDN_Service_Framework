#include "detail/conflict-permit-authority.hpp"

#include "NativeArtifactPolicyAuthority.hpp"
#include "NativePlanning.hpp"

#include <ndn-cxx/name.hpp>

#include <algorithm>
#include <charconv>
#include <set>

namespace ndnsf::di::detail {
namespace {

constexpr std::size_t MAX_PENDING_ATTEMPTS = 4096;
constexpr std::uint64_t MAX_REQUEST_HORIZON_MS = 60000;

std::uint64_t
positiveField(const NativeJson& object, const char* key)
{
  const auto& value = object.at(key);
  if (!value.is_number_unsigned() || value.get<std::uint64_t>() == 0)
    throw std::invalid_argument("invalid conflict authority integer");
  return value.get<std::uint64_t>();
}

void
requireName(const std::string& name)
{
  if (name.empty() || name.front() != '/' || ndn::Name(name).empty())
    throw std::invalid_argument("conflict authority requires a nonempty NDN name");
}

std::uint64_t
bootSequence(const std::string& boot)
{
  std::uint64_t value = 0;
  const auto end = boot.data() + boot.size();
  const auto parsed = std::from_chars(boot.data(), end, value);
  if (parsed.ec != std::errc{} || parsed.ptr != end || value == 0 || boot.front() == '0')
    throw std::invalid_argument("invalid Provider boot sequence");
  return value;
}

} // namespace

ConflictPermitAuthority::ConflictPermitAuthority(const NativeJson& config, std::string identity,
  std::shared_ptr<EVP_PKEY> privateKey,
  std::map<std::string, std::shared_ptr<EVP_PKEY>> providerKeys)
  : m_authority{{"scope", config.at("scope")}, {"authority_identity", std::move(identity)},
                {"epoch", positiveField(config, "epoch")}, {"boot_epoch", config.at("boot_epoch")}}
  , m_privateKey(std::move(privateKey))
  , m_maxTtl(positiveField(config, "max_permit_ms"))
{
  requireName(m_authority.at("scope").get<std::string>());
  requireName(m_authority.at("authority_identity").get<std::string>());
  if (m_authority.at("boot_epoch").get<std::string>().empty() || !m_privateKey ||
      m_maxTtl > MAX_REQUEST_HORIZON_MS)
    throw std::invalid_argument("invalid conflict authority configuration");
  signNativeGrantBytes(*m_privateKey, "ndnsf-di-conflict-permit-key-preflight");
  const auto& resources = config.at("resources");
  if (!resources.is_object() || resources.empty() || resources.size() > MAX_PENDING_ATTEMPTS)
    throw std::invalid_argument("invalid conflict authority resource registry");
  for (const auto& entry : resources.items()) {
    const auto& declaration = entry.value();
    auto provider = declaration.at("provider").get<std::string>();
    requireName(provider);
    auto boot = declaration.value("provider_boot", std::string{});
    const auto key = providerKeys.find(entry.key());
    if (entry.key().empty() || (boot.empty() != (key != providerKeys.end())))
      throw std::invalid_argument("conflict authority resource needs a pinned boot or offer key");
    if (key != providerKeys.end()) {
      const auto service = declaration.at("service").get<std::string>();
      requireName(service);
      if (declaration.contains("provider_boot") ||
          !key->second || EVP_PKEY_id(key->second.get()) != EVP_PKEY_ED25519)
        throw std::invalid_argument("invalid conflict authority Provider offer key binding");
      m_resourceProofKeys.emplace(entry.key(), std::make_pair(service, std::move(key->second)));
    }
    m_targets.emplace(entry.key(), std::make_pair(std::move(provider), std::move(boot)));
    m_limits.emplace(entry.key(), std::make_pair(positiveField(declaration, "capacity"),
                                               declaration.at("exclusive").get<bool>()));
  }
}

NativeJson
ConflictPermitAuthority::process(std::string_view requester, const NativeJson& request,
                                 std::uint64_t now)
{
  if (!request.is_object() || requester.empty())
    throw std::invalid_argument("invalid conflict authority request");
  const auto operation = request.at("operation").get<std::string>();
  std::lock_guard<std::mutex> lock(m_mutex);
  for (auto it = m_attempts.begin(); it != m_attempts.end();) {
    if (it->second.deadline <= now) {
      it = m_attempts.erase(it);
    }
    else {
      ++it;
    }
  }
  if (operation == "RELEASE") {
    const auto permitId = request.at("permitId").get<std::string>();
    const auto match = std::find_if(m_attempts.begin(), m_attempts.end(), [&] (const auto& item) {
      const auto& attempt = item.second;
      return std::get<0>(item.first) == requester && !attempt.permit.is_null() &&
             attempt.permit.at("permitId") == permitId;
    });
    const bool released = match != m_attempts.end() &&
      !match->second.released && now < match->second.expires;
    if (released)
      match->second.released = true;
    return {{"released", released}};
  }
  if (operation != "ACQUIRE" || request.at("requesterIdentity").get<std::string>() != requester)
    throw std::invalid_argument("conflict permit requester binding mismatch");

  const auto requestId = request.at("requestId").get<std::string>();
  const auto planDigest = request.at("planDigest").get<std::string>();
  const auto attemptNumber = positiveField(request, "attempt");
  const auto deadline = positiveField(request, "absoluteDeadline");
  const auto ttl = std::min(m_maxTtl, positiveField(request, "permitMs"));
  const auto& claimsJson = request.at("claims");
  const auto proofs = request.value("resourceProofs", NativeJson::object());
  if (requestId.empty() || planDigest.size() != 71 || planDigest.rfind("sha256:", 0) != 0 ||
      planDigest.find_first_not_of("0123456789abcdef", 7) != std::string::npos ||
      deadline <= now || deadline - now > MAX_REQUEST_HORIZON_MS ||
      !claimsJson.is_array() || claimsJson.empty() || claimsJson.size() > m_limits.size() ||
      !proofs.is_object() || proofs.size() > claimsJson.size())
    throw std::invalid_argument("invalid conflict admission attempt");
  ConflictAdmissionRequest claims;
  std::map<std::string, std::string> boots;
  std::set<std::string> seen;
  for (const auto& claim : claimsJson) {
    const auto resource = claim.at("resource").get<std::string>();
    const auto quantity = positiveField(claim, "quantity");
    const auto exclusive = claim.at("exclusive").get<bool>();
    const auto limit = m_limits.find(resource);
    if (!seen.insert(resource).second || limit == m_limits.end() ||
        quantity > limit->second.first || (limit->second.second && !exclusive))
      throw std::invalid_argument("claim exceeds the Authority's resource declaration");
    claims.emplace_back(resource, quantity, exclusive);
    const auto& [provider, currentBoot] = m_targets.at(resource);
    auto boot = currentBoot;
    const auto proofPolicy = m_resourceProofKeys.find(resource);
    if (proofPolicy != m_resourceProofKeys.end()) {
      const auto& [service, key] = proofPolicy->second;
      if (!proofs.contains(resource))
        throw std::invalid_argument("conflict resource proof is required");
      auto proof = proofs.at(resource);
      const auto signature = proof.at("signature").get<std::string>();
      proof.erase("signature");
      if (proof.size() != 12 || signature.size() != 128 ||
          !verifyNativeGrantBytes(*key, nativeCanonicalJson(proof), signature) ||
          proof.at("schema") != CONFLICT_RESOURCE_PROOF || proof.at("authority") != m_authority ||
          proof.at("requester") != requester || proof.at("request_id") != requestId ||
          positiveField(proof, "attempt") != attemptNumber ||
          proof.at("resource") != resource || positiveField(proof, "quantity") != quantity ||
          proof.at("provider") != provider || proof.at("service") != service)
        throw std::invalid_argument("invalid conflict resource proof binding");
      const auto issued = positiveField(proof, "issued_at_ms");
      const auto expires = positiveField(proof, "expires_at_ms");
      boot = proof.at("provider_boot").get<std::string>();
      const auto sequence = bootSequence(boot);
      if (issued > now || expires <= issued || expires - issued > MAX_REQUEST_HORIZON_MS ||
          expires < deadline || sequence / 1000 > issued)
        throw std::invalid_argument("conflict resource proof is outside its validity window");
      if (!currentBoot.empty() && sequence < bootSequence(currentBoot))
        return {{"admitted", false}, {"state", "STALE_PROVIDER_BOOT"}};
    }
    boots.emplace(resource, std::move(boot));
  }
  const auto digest = nativePlanningDigest(nativeCanonicalJson(request)).substr(7);
  const RequestKey key{std::string(requester), requestId, attemptNumber};
  auto entry = m_attempts.find(key);
  if (entry == m_attempts.end()) {
    // A whole-plan client cannot use a shorter grant. Do not queue it or take capacity.
    if (request.value("requireFullDeadline", false) && ttl < deadline - now)
      return {{"admitted", false}, {"state", "PERMIT_TOO_SHORT"}};
    if (m_attempts.size() >= MAX_PENDING_ATTEMPTS)
      return {{"admitted", false}, {"state", "CAPACITY"}};
    entry = m_attempts.emplace(
      key, Attempt{++m_sequence, deadline, ttl, digest, planDigest, std::move(claims),
                   boots, nullptr}).first;
  }
  else if (entry->second.digest != digest) {
    throw std::invalid_argument("conflicting duplicate request attempt");
  }

  // Apply a complete, verified group only after checking the immutable attempt.
  for (const auto& [resource, boot] : boots)
    m_targets.at(resource).second = boot;
  grant(now);
  const auto& attempt = entry->second;
  if (!hasCurrentBoots(attempt))
    return {{"admitted", false}, {"state", "STALE_PROVIDER_BOOT"}};
  if (attempt.released || (attempt.expires != 0 && attempt.expires <= now))
    return {{"admitted", false}, {"state", "TERMINAL"}};
  if (attempt.permit.is_null())
    return {{"admitted", false}, {"state", "QUEUED"}};
  return {{"admitted", true}, {"permit", attempt.permit}};
}

bool
ConflictPermitAuthority::hasCurrentBoots(const Attempt& attempt) const
{
  return std::all_of(attempt.boots.begin(), attempt.boots.end(), [this] (const auto& binding) {
    return m_targets.at(binding.first).second == binding.second;
  });
}

void
ConflictPermitAuthority::grant(std::uint64_t now)
{
  std::vector<decltype(m_attempts)::iterator> pending;
  std::vector<ConflictAdmissionRequest> active;
  for (auto entry = m_attempts.begin(); entry != m_attempts.end(); ++entry) {
    const auto& attempt = entry->second;
    if (attempt.permit.is_null() && hasCurrentBoots(attempt))
      pending.push_back(entry);
    else if (!attempt.released && now < attempt.expires)
      active.push_back(attempt.claims);
  }
  std::sort(pending.begin(), pending.end(), [] (const auto& a, const auto& b) {
    return a->second.sequence < b->second.sequence;
  });
  std::vector<ConflictAdmissionRequest> queued;
  for (const auto& entry : pending)
    queued.push_back(entry->second.claims);
  for (const auto index : selectConflictAdmissions(queued, active, m_limits)) {
    auto& [key, attempt] = *pending[index];
    const auto& [requester, requestId, attemptNumber] = key;
    auto claims = NativeJson::array();
    for (const auto& claim : attempt.claims) {
      const auto& resource = std::get<0>(claim);
      const auto& provider = m_targets.at(resource).first;
      claims.push_back({{"resource", resource}, {"providerIdentity", provider},
                        {"providerBootEpoch", attempt.boots.at(resource)},
                        {"quantity", std::get<1>(claim)}});
    }
    const auto expires = now + std::min(attempt.ttl, attempt.deadline - now);
    NativeJson permit = {{"schema", NATIVE_CONFLICT_PERMIT_SCHEMA}, {"authority", m_authority},
      {"permitId", nativePlanningDigest(nativeCanonicalJson(NativeJson::array(
        {m_authority, attempt.digest, attempt.sequence}))).substr(7, 32)},
      {"requesterIdentity", requester}, {"requestId", requestId}, {"attempt", attemptNumber},
      {"planDigest", attempt.planDigest},
      {"requestDigest", attempt.digest}, {"issuedAt", now}, {"expiresAt", expires},
      {"claims", std::move(claims)}};
    permit["signature"] = signNativeConflictPermit(permit, *m_privateKey);
    attempt.permit = std::move(permit);
    attempt.expires = expires;
  }
}

} // namespace ndnsf::di::detail
