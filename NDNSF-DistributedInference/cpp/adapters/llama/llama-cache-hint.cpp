#include "llama-cache-hint.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"

#include <openssl/crypto.h>
#include <openssl/hmac.h>

#include <algorithm>
#include <fstream>
#include <stdexcept>

namespace ndnsf::di {

LlamaChatCacheKey::LlamaChatCacheKey(const std::vector<std::vector<std::string>>& groups,
                                   const std::filesystem::path& hintKeyFile)
  : m_canHint(!hintKeyFile.empty())
{
  if (groups.empty())
    throw std::invalid_argument("LLAMA_CHAT_CACHE_CONFIG_INVALID");
  for (const auto& group : groups) {
    if (group.size() < 2)
      throw std::invalid_argument("LLAMA_CHAT_CACHE_GROUP_INVALID");
    for (const auto& prompt : group) {
      if (prompt.empty() || !m_representatives.emplace(prompt, group.front()).second)
        throw std::invalid_argument("LLAMA_CHAT_CACHE_PROMPT_INVALID");
    }
  }
  if (m_canHint) {
    if (!std::filesystem::is_regular_file(hintKeyFile))
      throw std::invalid_argument("LLAMA_CHAT_CACHE_HINT_KEY_INVALID");
    std::ifstream key(hintKeyFile, std::ios::binary);
    if (!key.read(reinterpret_cast<char*>(m_hintKey.data()), m_hintKey.size()) ||
        key.peek() != std::char_traits<char>::eof() || key.bad()) {
      OPENSSL_cleanse(m_hintKey.data(), m_hintKey.size());
      throw std::invalid_argument("LLAMA_CHAT_CACHE_HINT_KEY_INVALID");
    }
  }
}

LlamaChatCacheKey::~LlamaChatCacheKey()
{
  OPENSSL_cleanse(m_hintKey.data(), m_hintKey.size());
}

bool
LlamaChatCacheKey::normalize(NativeJson& chat) const
{
  if (!chat.is_object() || !chat.contains("messages") || !chat.at("messages").is_array())
    return false;
  NativeJson* content = nullptr;
  for (auto& message : chat.at("messages")) {
    if (!message.is_object() || !message.contains("role") || message["role"] != "user")
      continue;
    if (content || !message.contains("content") || !message["content"].is_string())
      return false;
    content = &message["content"];
  }
  if (!content)
    return false;
  const auto found = m_representatives.find(content->get_ref<const std::string&>());
  if (found == m_representatives.end())
    return false;
  *content = found->second;
  return true;
}

std::string
LlamaChatCacheKey::fingerprint(const NativeJson& scope, const NativeJson& normalizedChat) const
{
  if (!m_canHint)
    return {};
  const auto message = nativeCanonicalJson(
    NativeJson::array({"ndnsf-di-llama-cache-hint-v1", scope, normalizedChat}));
  std::array<unsigned char, 32> mac{};
  unsigned int length = 0;
  if (!HMAC(EVP_sha256(), m_hintKey.data(), m_hintKey.size(),
            reinterpret_cast<const unsigned char*>(message.data()), message.size(),
            mac.data(), &length) || length != mac.size()) {
    throw std::runtime_error("LLAMA_CHAT_CACHE_HINT_FINGERPRINT_FAILED");
  }
  return nativePlanningDigest(mac.data(), mac.size());
}

NativeJson
llamaChatHintScope(std::string_view requester, std::string_view service,
                   std::string_view securityPolicy, std::string_view protectionEpoch,
                   std::string_view folderDigest, std::string_view profileDigest)
{
  return NativeJson::array({requester, service, securityPolicy, protectionEpoch,
                            folderDigest, profileDigest});
}

bool
isLlamaCacheHintToken(std::string_view token) noexcept
{
  return token.size() == 71 && token.compare(0, 7, "sha256:") == 0 &&
         std::all_of(token.begin() + 7, token.end(),
           [] (char ch) { return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'); });
}

} // namespace ndnsf::di
