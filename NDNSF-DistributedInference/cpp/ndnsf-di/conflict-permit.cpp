#include "detail/conflict-permit.hpp"

#include "NativeArtifactPolicyAuthority.hpp"

#include <ndn-cxx/name.hpp>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/pem.h>
#include <openssl/sha.h>

#include <array>
#include <fstream>
#include <limits>
#include <utility>

namespace ndnsf::di::detail {
namespace {

constexpr auto CONFLICT_PERMIT_SCHEMA = "ndnsf-di-conflict-permit-v1";
constexpr auto HEX_DIGITS = "0123456789abcdef";

std::uint64_t
unsignedField(const NativeJson& object, const char* name)
{
  const auto value = object.find(name);
  if (value == object.end() || !value->is_number_integer() ||
      (!value->is_number_unsigned() && value->get<std::int64_t>() < 0))
    throw std::invalid_argument("invalid conflict permit integer");
  return value->get<std::uint64_t>();
}

std::string_view
textField(const NativeJson& object, const char* name)
{
  const auto value = object.find(name);
  if (value == object.end() || !value->is_string())
    throw std::invalid_argument("invalid conflict permit string");
  return value->get_ref<const std::string&>();
}

std::string
takeSignature(NativeJson& envelope)
{
  const auto signature = envelope.find("signature");
  if (!envelope.is_object() || signature == envelope.end() || !signature->is_string())
    throw ConflictPermitSignatureError("conflict permit signature mismatch");
  const auto signatureText = signature->get<std::string>();
  envelope.erase(signature);
  return signatureText;
}

VerifiedConflictPermit
verifyBinding(const NativeJson& envelope, std::string_view schema,
              const ConflictPermitBinding& binding, std::uint64_t now)
{
  if (textField(envelope, "schema") != schema)
    throw std::invalid_argument("conflict permit schema mismatch");
  if (envelope.find("authority") == envelope.end() || envelope.at("authority") != binding.authority)
    throw std::runtime_error("conflict permit authority epoch mismatch");
  if (textField(envelope, "requesterIdentity") != binding.requester ||
      textField(envelope, "requestId") != binding.requestId ||
      unsignedField(envelope, "attempt") != binding.attempt)
    throw std::runtime_error("conflict permit request binding mismatch");
  const auto expiresAt = unsignedField(envelope, "expiresAt");
  if (now < unsignedField(envelope, "issuedAt") || now >= expiresAt)
    throw std::runtime_error("conflict permit is not live");

  const auto claims = envelope.find("claims");
  std::uint64_t quantity = 0;
  std::size_t matches = 0;
  if (claims != envelope.end() && claims->is_array()) {
    for (const auto& claim : *claims) {
      if (textField(claim, "resource") == binding.resource &&
          textField(claim, "providerIdentity") == binding.provider &&
          textField(claim, "providerBootEpoch") == binding.providerBoot) {
        ++matches;
        quantity = unsignedField(claim, "quantity");
      }
    }
  }
  if (matches != 1 || quantity == 0)
    throw std::runtime_error("conflict permit lacks exact target claim");
  const auto permitId = textField(envelope, "permitId");
  if (permitId.empty())
    throw std::invalid_argument("invalid conflict permit identifier");
  return {std::string(permitId), quantity};
}

} // namespace

std::shared_ptr<const ConflictLeasePolicy>
loadConflictLeasePolicy(const std::filesystem::path& configPath)
{
  std::array<char, 4097> bytes{};
  std::ifstream input(configPath, std::ios::binary);
  if (!input)
    throw std::invalid_argument("conflict permit policy file is unavailable");
  input.read(bytes.data(), bytes.size());
  if (!input.eof() || input.bad() || input.gcount() == 0)
    throw std::invalid_argument("conflict permit policy exceeds its size bound");
  const auto config = nativeParseJson(std::string(bytes.data(), input.gcount()), 4);
  const auto& authority = config.at("authority");
  const auto keyPath = configPath.parent_path() / config.at("verification_key_file").get<std::string>();
  const auto resource = config.at("resource").get<std::string>();
  const auto quantity = unsignedField(config, "quantity");
  const auto advertiseResourceProof = config.value("advertise_resource_proof", false);
  if (config.size() != (config.contains("advertise_resource_proof") ? 6 : 5) ||
      textField(config, "schema") != "ndnsf-di-conflict-lease-policy-v1" ||
      !authority.is_object() || authority.size() != 4 ||
      ndn::Name(std::string(textField(authority, "scope"))).empty() ||
      ndn::Name(std::string(textField(authority, "authority_identity"))).empty() ||
      textField(authority, "boot_epoch").empty() || unsignedField(authority, "epoch") == 0 ||
      resource.empty() || quantity == 0) {
    throw std::invalid_argument("invalid conflict permit policy fields");
  }
  const std::unique_ptr<BIO, decltype(&BIO_free)> inputKey(
    BIO_new_file(keyPath.c_str(), "rb"), BIO_free);
  auto key = std::shared_ptr<EVP_PKEY>(
    inputKey ? PEM_read_bio_PUBKEY(inputKey.get(), nullptr, nullptr, nullptr) : nullptr,
    EVP_PKEY_free);
  if (!key || EVP_PKEY_id(key.get()) != EVP_PKEY_ED25519)
    throw std::invalid_argument("conflict permit policy requires an Ed25519 public key");
  return std::make_shared<const ConflictLeasePolicy>(
    ConflictLeasePolicy{authority, std::move(key), resource, quantity, advertiseResourceProof});
}

std::string
signConflictPermit(const NativeJson& body, std::string_view key)
{
  if (key.empty() || key.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
    throw std::invalid_argument("invalid conflict permit key size");
  if (!body.is_object() || body.contains("signature"))
    throw std::invalid_argument("invalid unsigned conflict permit body");
  const auto wire = nativeCanonicalJson(body);
  std::array<unsigned char, SHA256_DIGEST_LENGTH> mac{};
  unsigned int size = 0;
  if (HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()),
           reinterpret_cast<const unsigned char*>(wire.data()), wire.size(),
           mac.data(), &size) == nullptr || size != mac.size()) {
    throw std::runtime_error("could not sign conflict permit");
  }
  std::string signature;
  signature.reserve(2 * mac.size());
  for (const auto byte : mac) {
    signature.push_back(HEX_DIGITS[byte >> 4]);
    signature.push_back(HEX_DIGITS[byte & 0xf]);
  }
  return signature;
}

VerifiedConflictPermit
verifyConflictPermit(NativeJson envelope, std::string_view key,
                     const ConflictPermitBinding& binding, std::uint64_t now)
{
  const auto signature = takeSignature(envelope);
  const auto expected = signConflictPermit(envelope, key);
  if (signature.size() != expected.size() ||
      CRYPTO_memcmp(signature.data(), expected.data(), expected.size()) != 0)
    throw ConflictPermitSignatureError("conflict permit signature mismatch");
  return verifyBinding(envelope, CONFLICT_PERMIT_SCHEMA, binding, now);
}

std::string
signNativeConflictPermit(const NativeJson& body, EVP_PKEY& privateKey)
{
  if (body.contains("signature") || textField(body, "schema") != NATIVE_CONFLICT_PERMIT_SCHEMA)
    throw std::invalid_argument("invalid unsigned native conflict permit body");
  return signNativeGrantBytes(privateKey, nativeCanonicalJson(body));
}

VerifiedNativeConflictPermit
verifyNativeConflictPermit(NativeJson envelope, EVP_PKEY& publicKey,
                           const ConflictPermitBinding& binding, std::string_view planDigest,
                           std::uint64_t now)
{
  const auto signature = takeSignature(envelope);
  if (!verifyNativeGrantBytes(publicKey, nativeCanonicalJson(envelope), signature))
    throw ConflictPermitSignatureError("conflict permit signature mismatch");
  if (planDigest.empty() || textField(envelope, "planDigest") != planDigest)
    throw std::runtime_error("conflict permit plan binding mismatch");
  auto verified = verifyBinding(envelope, NATIVE_CONFLICT_PERMIT_SCHEMA, binding, now);
  return {std::move(verified.permitId), verified.quantity, unsignedField(envelope, "expiresAt")};
}

} // namespace ndnsf::di::detail
