#ifndef NDNSF_DI_DETAIL_CONFLICT_PERMIT_AUTHORITY_HPP
#define NDNSF_DI_DETAIL_CONFLICT_PERMIT_AUTHORITY_HPP

#include "conflict-admission-order.hpp"
#include "conflict-permit.hpp"

#include <map>
#include <memory>
#include <mutex>
#include <tuple>

namespace ndnsf::di::detail {

/** In-process owner of an Authority boot's queued requests and issued permits. */
class ConflictPermitAuthority
{
public:
  ConflictPermitAuthority(const NativeJson& config, std::string identity,
                          std::shared_ptr<EVP_PKEY> privateKey,
                          std::map<std::string, std::shared_ptr<EVP_PKEY>> providerKeys);

  NativeJson
  process(std::string_view requester, const NativeJson& request, std::uint64_t now);

private:
  using RequestKey = std::tuple<std::string, std::string, std::uint64_t>;

  struct Attempt
  {
    std::uint64_t sequence;
    std::uint64_t deadline;
    std::uint64_t ttl;
    std::string digest;
    std::string planDigest;
    ConflictAdmissionRequest claims;
    std::map<std::string, std::string> boots;
    NativeJson permit;
    std::uint64_t expires = 0;
    bool released = false;
  };

  void
  grant(std::uint64_t now);

  bool
  hasCurrentBoots(const Attempt& attempt) const;

  NativeJson m_authority;
  std::shared_ptr<EVP_PKEY> m_privateKey;
  std::uint64_t m_maxTtl;
  ConflictAdmissionLimits m_limits;
  std::map<std::string, std::pair<std::string, std::string>> m_targets;
  std::map<std::string, std::pair<std::string, std::shared_ptr<EVP_PKEY>>> m_resourceProofKeys;
  std::uint64_t m_sequence = 0;
  std::map<RequestKey, Attempt> m_attempts;
  std::mutex m_mutex;
};

} // namespace ndnsf::di::detail

#endif // NDNSF_DI_DETAIL_CONFLICT_PERMIT_AUTHORITY_HPP
