#ifndef NDNSF_DI_LLAMA_CACHE_HINT_HPP
#define NDNSF_DI_LLAMA_CACHE_HINT_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"

#include <array>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace ndnsf::di {

inline constexpr auto LLAMA_CACHE_HINT_CAPABILITY = "NativeLlamaCacheHintV1";
inline constexpr auto LLAMA_CACHE_HINT_INPUT_FIELD = "_ndnsf_cache_hint";

/** Shared canonicalization for a local response cache and an opaque query. */
class LlamaChatCacheKey
{
public:
  explicit LlamaChatCacheKey(const std::vector<std::vector<std::string>>& groups,
                             const std::filesystem::path& hintKeyFile = {});
  ~LlamaChatCacheKey();

  LlamaChatCacheKey(const LlamaChatCacheKey&) = delete;
  LlamaChatCacheKey& operator=(const LlamaChatCacheKey&) = delete;

  bool normalize(NativeJson& chat) const;
  std::string fingerprint(const NativeJson& scope, const NativeJson& normalizedChat) const;

private:
  std::map<std::string, std::string> m_representatives;
  std::array<unsigned char, 32> m_hintKey{};
  bool m_canHint;
};

NativeJson
llamaChatHintScope(std::string_view requester, std::string_view service,
                   std::string_view securityPolicy, std::string_view protectionEpoch,
                   std::string_view folderDigest, std::string_view profileDigest);

bool
isLlamaCacheHintToken(std::string_view token) noexcept;

} // namespace ndnsf::di

#endif // NDNSF_DI_LLAMA_CACHE_HINT_HPP
