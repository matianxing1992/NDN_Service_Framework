#include "device-pairing.hpp"

#include "CertificateBootstrap.hpp"

#include <ndn-cxx/security/signing-helpers.hpp>
#include <ndn-cxx/security/verification-helpers.hpp>
#include <ndn-cxx/util/random.hpp>
#include <ndn-cxx/util/string-helper.hpp>
#include <openssl/crypto.h>
#include <openssl/hmac.h>
#include <openssl/sha.h>

#include <optional>
#include <set>
#include <stdexcept>

namespace ndn_service_framework {
namespace {

using ndn::security::Certificate;

void
require(bool ok, const char* reason)
{
  if (!ok) {
    throw std::runtime_error(reason);
  }
}

bool
issuedBy(const Certificate& cert, const Certificate& anchor)
{
  return isCertificateSignedByIdentity(cert, anchor.getIdentity()) &&
         ndn::security::verifySignature(cert, anchor.getPublicKey());
}

// The full Interest name binds the Controller, subject, device nonce and public key.
// The two response tags have distinct purposes and cover both nonces and the anchor.
using Bytes = ndn::span<const uint8_t>;
constexpr size_t SIZE = 32;
constexpr size_t MAX_DEVICES = 64;

void
checkSecret(const std::string& secret)
{
  require(secret.size() == 64 && secret.find_first_not_of("0123456789abcdef") == std::string::npos,
          "expected a 256-bit device secret in lowercase hex");
}

ndn::Buffer
nonce()
{
  ndn::Buffer value(SIZE);
  ndn::random::generateSecureBytes(value);
  return value;
}

ndn::Buffer
authenticate(const std::string& secret, const char* purpose, const ndn::Name& name,
             Bytes challenge = {}, Bytes anchor = {})
{
  auto transcript = name;
  transcript.append(purpose).append(challenge).append(anchor);
  const auto& wire = transcript.wireEncode();
  ndn::Buffer tag(SIZE);
  require(HMAC(EVP_sha256(), secret.data(), secret.size(), wire.data(), wire.size(),
               tag.data(), nullptr) != nullptr, "pairing authentication failed");
  return tag;
}

bool
matches(Bytes expected, Bytes received)
{
  return expected.size() == received.size() &&
         CRYPTO_memcmp(expected.data(), received.data(), expected.size()) == 0;
}

ndn::Name
pairPrefix(const ndn::Name& controller)
{
  return ndn::Name(controller).append("NDNSF").append("PAIR").appendVersion(1);
}

} // namespace

std::map<ndn::Name, std::string>
servePairingChallenges(ndn::KeyChain& keys, const ndn::Name& controller,
                       const std::map<ndn::Name, std::string>& secrets,
                       const std::function<void()>& onReady)
{
  require(!controller.empty() && !secrets.empty() && secrets.size() <= MAX_DEVICES,
          "invalid pairing roster");
  const auto anchor = keys.getPib().getIdentity(controller).getDefaultKey().getDefaultCertificate();
  require(anchor.isValid() && issuedBy(anchor, anchor), "invalid Controller anchor");

  std::map<ndn::name::Component, ndn::Name> pending;
  std::set<std::string> unique;
  for (const auto& [subject, secret] : secrets) {
    checkSecret(secret);
    require(!subject.empty() && subject != controller && unique.insert(secret).second,
            "invalid pairing subject or repeated secret");
    const auto& wire = subject.wireEncode();
    pending.emplace(ndn::name::Component(Bytes(wire.data(), wire.size())), subject);
  }

  std::map<ndn::Name, std::string> tokens;
  const auto& wire = anchor.wireEncode();
  const Bytes certificate(wire.data(), wire.size());
  const auto prefix = pairPrefix(anchor.getIdentity());
  ndn::Face face;
  face.setInterestFilter(prefix,
    [&] (const auto&, const ndn::Interest& interest) {
      const auto& name = interest.getName();
      if (name.size() != prefix.size() + 4 || name[-3].value_size() != SIZE ||
          name[-2].value_size() != SIZE || name[-1].value_size() != SIZE) {
        return;
      }
      auto it = pending.find(name[-4]);
      if (it == pending.end()) {
        return;
      }
      const auto& key = secrets.at(it->second);
      if (!matches(authenticate(key, "request", name.getPrefix(-1)), name[-1].value_bytes())) {
        return;
      }
      const auto challenge = nonce();
      auto content = challenge;
      auto tag = authenticate(key, "anchor", name, challenge, certificate);
      content.insert(content.end(), tag.begin(), tag.end());
      content.insert(content.end(), certificate.begin(), certificate.end());
      ndn::Data reply(name);
      reply.setContent(content);
      keys.sign(reply, ndn::signingByIdentity(anchor.getIdentity()));
      const auto token = authenticate(key, "enroll", name, challenge, certificate);
      tokens.emplace(it->second, ndn::toHex(token));
      pending.erase(it);
      face.put(reply);
    },
    [&] (const auto&) {
      if (onReady) {
        onReady();
      }
    },
    [] (const auto&, const auto&) { throw std::runtime_error("pair prefix unavailable"); });
  const auto end = ndn::time::steady_clock::now() + ndn::time::seconds(45);
  while (!pending.empty() && ndn::time::steady_clock::now() < end) {
    face.processEvents(ndn::time::milliseconds(50));
  }
  require(pending.empty(), "pairing window closed");
  return tokens;
}

PairingResult
discoverPairingController(const ndn::security::Certificate& local, const ndn::Name& controller,
                          const std::string& secret)
{
  checkSecret(secret);
  require(!controller.empty() && !local.getIdentity().empty() && local.getIdentity() != controller,
          "invalid pairing identities");
  const auto subject = local.getIdentity();
  const auto& wire = subject.wireEncode();
  const auto key = local.getPublicKey();
  ndn::Buffer digest(SIZE);
  require(SHA256(key.data(), key.size(), digest.data()) != nullptr, "key digest failed");
  auto name = pairPrefix(controller);
  name.append(Bytes(wire.data(), wire.size())).append(nonce()).append(digest);
  name.append(authenticate(secret, "request", name));
  ndn::Interest request(name);
  request.setCanBePrefix(false).setMustBeFresh(true).setInterestLifetime(ndn::time::seconds(3));
  std::optional<PairingResult> result;
  ndn::Face face;
  face.expressInterest(request,
    [&] (const auto&, const ndn::Data& data) {
      const auto content = data.getContent().value_bytes();
      require(data.getName() == name && content.size() > 2 * SIZE, "invalid anchor response");
      const auto challenge = content.first(SIZE);
      const auto certificate = content.subspan(2 * SIZE);
      require(matches(authenticate(secret, "anchor", name, challenge, certificate),
                      content.subspan(SIZE, SIZE)), "unauthenticated Controller");
      const Certificate anchor{ndn::Block(certificate)};
      require(anchor.getIdentity() == controller && anchor.isValid() && issuedBy(anchor, anchor) &&
              ndn::security::verifySignature(data, anchor.getPublicKey()), "invalid Controller");
      auto token = authenticate(secret, "enroll", name, challenge, certificate);
      result = PairingResult{anchor, ndn::toHex(token)};
    },
    [] (const auto&, const auto&) { throw std::runtime_error("pairing unavailable"); },
    [] (const auto&) { throw std::runtime_error("pairing timed out"); });
  const auto deadline = ndn::time::steady_clock::now() + ndn::time::seconds(4);
  while (!result && ndn::time::steady_clock::now() < deadline) {
    face.processEvents(ndn::time::milliseconds(50));
  }
  require(result.has_value(), "no authenticated response");
  return std::move(*result);
}

} // namespace ndn_service_framework
