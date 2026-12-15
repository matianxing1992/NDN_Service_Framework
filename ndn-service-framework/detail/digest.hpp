#ifndef NDN_SERVICE_FRAMEWORK_DETAIL_DIGEST_HPP
#define NDN_SERVICE_FRAMEWORK_DETAIL_DIGEST_HPP

#include <ndn-cxx/util/sha256.hpp>
#include <ndn-cxx/util/string-helper.hpp>
#include <openssl/sha.h>

#include <algorithm>
#include <functional>
#include <stdexcept>
#include <string>

namespace ndn_service_framework::detail {

inline std::string
hexEncode(ndn::span<const uint8_t> bytes)
{
  std::string result;
  result.reserve(bytes.size() * 2);
  for (uint8_t b : bytes) {
    result.push_back(ndn::toHexChar(b >> 4, false));
    result.push_back(ndn::toHexChar(b, false));
  }
  return result;
}

/** Both peers bind the same lowercase SHA-256 text, including for an empty payload. */
inline std::string
sha256DigestString(ndn::span<const uint8_t> payload,
                   const std::function<void()>& requireActive = {})
{
  if (!requireActive) {
    uint8_t digest[SHA256_DIGEST_LENGTH];
    if (!SHA256(payload.data(), payload.size(), digest)) {
      throw std::runtime_error("SHA-256 computation failed");
    }
    return "sha256:" + hexEncode(digest);
  }

  constexpr size_t CHUNK_SIZE = 1024 * 1024;
  ndn::util::Sha256 digest;
  while (!payload.empty()) {
    requireActive();
    const auto size = std::min(CHUNK_SIZE, payload.size());
    digest.update(payload.first(size));
    payload = payload.subspan(size);
  }
  return "sha256:" + hexEncode(*digest.computeDigest());
}

} // namespace ndn_service_framework::detail

#endif // NDN_SERVICE_FRAMEWORK_DETAIL_DIGEST_HPP
