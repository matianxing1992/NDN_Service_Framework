#ifndef NDNSF_DI_DETAIL_CONFLICT_PERMIT_HPP
#define NDNSF_DI_DETAIL_CONFLICT_PERMIT_HPP

#include "../NativeCanonicalJson.hpp"

#include <openssl/evp.h>

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

namespace ndnsf::di::detail {

struct ConflictPermitBinding
{
  NativeJson authority;
  std::string_view requester;
  std::string_view requestId;
  std::uint64_t attempt;
  std::string_view resource;
  std::string_view provider;
  std::string_view providerBoot;
};

struct VerifiedConflictPermit
{
  std::string permitId;
  std::uint64_t quantity;
};

struct VerifiedNativeConflictPermit
{
  std::string permitId;
  std::uint64_t quantity;
  std::uint64_t expiresAt;
};

inline constexpr auto NATIVE_CONFLICT_PERMIT_SCHEMA = "ndnsf-di-conflict-permit-v2";
inline constexpr auto NATIVE_CONFLICT_LEASE_CAPABILITY = "execution-lease-conflict-permit-v2";
inline constexpr auto NATIVE_CONFLICT_SERVICE_NAME = "/Inference/Control/Conflict";
inline constexpr auto CONFLICT_RESOURCE_PROOF = "ndnsf-di-conflict-resource-proof-v1";
inline constexpr auto CONFLICT_RESOURCE_PROOF_FIELD = "ndnsf.di.conflict-resource-proof";

struct ConflictAdmissionConfig
{
  struct Claim
  {
    std::string resource;
    std::uint64_t quantity;
    bool exclusive;
  };

  NativeJson authority;
  std::string authorityIdentity;
  std::shared_ptr<EVP_PKEY> publicKey;
  std::map<std::string, Claim> providers;
};

/** Operator-pinned authority and admission charge for this Provider. */
struct ConflictLeasePolicy
{
  NativeJson authority;
  std::shared_ptr<EVP_PKEY> publicKey;
  std::string resource;
  std::uint64_t quantity;
  bool advertiseResourceProof = false;
};

std::shared_ptr<const ConflictLeasePolicy>
loadConflictLeasePolicy(const std::filesystem::path& configPath);

class ConflictPermitSignatureError : public std::runtime_error
{
public:
  using std::runtime_error::runtime_error;
};

/** Sign the canonical body of a Spec 130 v1 permit. */
std::string
signConflictPermit(const NativeJson& body, std::string_view key);

/** Verify the protected permit and bind one claim to the caller's local target. */
VerifiedConflictPermit
verifyConflictPermit(NativeJson envelope, std::string_view key,
                     const ConflictPermitBinding& binding, std::uint64_t now);

/** Use the Authority's Ed25519 key to sign the native permit. */
std::string
signNativeConflictPermit(const NativeJson& body, EVP_PKEY& privateKey);

/** Validate the native permit using the Authority's public key. */
VerifiedNativeConflictPermit
verifyNativeConflictPermit(NativeJson envelope, EVP_PKEY& publicKey,
                           const ConflictPermitBinding& binding, std::string_view planDigest,
                           std::uint64_t now);

} // namespace ndnsf::di::detail

#endif // NDNSF_DI_DETAIL_CONFLICT_PERMIT_HPP
