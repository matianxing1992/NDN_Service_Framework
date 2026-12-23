#include "HybridMessageCrypto.hpp"
#include "utils.hpp"
#include "TimelineTrace.hpp"
#include "detail/TargetedRequestRouting.hpp"
#include <ndn-cxx/util/string-helper.hpp>
#include "ProducerDataNaming.hpp"
#include "ProtectedBlobManifest.hpp"
#include <ndn-cxx/util/segmenter.hpp>
#include <ndn-cxx/util/segment-fetcher.hpp>
#include <ndn-cxx/util/scheduler.hpp>
#include <ndn-cxx/util/scope.hpp>
#include <ndn-cxx/util/sha256.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/scope_exit.hpp>
#include <nac-abe/consumer.hpp>
#include <nac-abe/algo/abe-support.hpp>
#include <charconv>

#include <iomanip>
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <sstream>
#include <stdexcept>

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <ndn-cxx/security/transform/public-key.hpp>

namespace ndn_service_framework {
namespace {

struct ThreadLocalAesGcmContext
{
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();

    ~ThreadLocalAesGcmContext()
    {
        if (ctx != nullptr) {
            EVP_CIPHER_CTX_free(ctx);
        }
    }
};

EVP_CIPHER_CTX*
aesGcmContext()
{
    static thread_local ThreadLocalAesGcmContext holder;
    return holder.ctx;
}

ndn::Buffer
randomBuffer(size_t size)
{
    ndn::Buffer buffer(size);
    if (RAND_bytes(buffer.data(), static_cast<int>(buffer.size())) != 1) {
        OPENSSL_cleanse(buffer.data(), buffer.size());
        throw std::runtime_error("RAND_bytes failed");
    }
    return buffer;
}

std::string
hexEncode(ndn::span<const uint8_t> bytes)
{
    std::ostringstream os;
    os << std::hex << std::setfill('0');
    for (uint8_t b : bytes) {
        os << std::setw(2) << static_cast<unsigned>(b);
    }
    return os.str();
}

std::string
wrappedCipherDigest(ndn::span<const uint8_t> cipher)
{
    uint8_t digest[SHA256_DIGEST_LENGTH];
    if (!SHA256(cipher.data(), cipher.size(), digest))
        throw std::runtime_error("hybrid wrapper digest failed");
    return hexEncode(ndn::span<const uint8_t>(digest, sizeof(digest)));
}

HybridMessageKey
createMessageKey(const ndn::Name& serviceName, const ndn::Name& senderPrefix,
                 const std::string& accessAttribute)
{
  const auto epochBytes = randomBuffer(8);
  HybridMessageKey key;
  key.epochId = hexEncode(ndn::span<const uint8_t>(epochBytes.data(), epochBytes.size()));
  key.keyName = makeHybridMessageKeyName(serviceName, senderPrefix, accessAttribute, key.epochId);
  key.keyId = key.keyName.toUri(ndn::name::UriFormat::CANONICAL);
  key.createdAt = std::chrono::steady_clock::now();
  key.key = randomBuffer(HybridMessageCrypto::MESSAGE_KEY_SIZE);
  return key;
}

bool
isCompactHexKeyId(const std::string& value)
{
    if (value.size() != 16) {
        return false;
    }
    return std::all_of(value.begin(), value.end(), [] (unsigned char c) {
        return std::isxdigit(c) != 0;
    });
}

} // namespace

std::string
makeOneTimeToken()
{
  const auto bytes = randomBuffer(16);
  return hexEncode({bytes.data(), bytes.size()});
}

std::string
hybridCompactKeyId(const std::string& keyId)
{
    if (isCompactHexKeyId(keyId)) {
        std::string normalized = keyId;
        std::transform(normalized.begin(), normalized.end(), normalized.begin(),
                       [] (unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return normalized;
    }
    uint8_t digest[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const uint8_t*>(keyId.data()), keyId.size(), digest);
    return hexEncode(ndn::span<const uint8_t>(digest, 8));
}

std::string
HybridMessageCrypto::makeScope(const ndn::Name& serviceName,
                               const ndn::Name& senderPrefix,
                               const std::string& accessAttribute,
                               const std::string& direction)
{
    return direction + "|" + serviceName.toUri(ndn::name::UriFormat::CANONICAL) + "|" +
           senderPrefix.toUri(ndn::name::UriFormat::CANONICAL) + "|" + accessAttribute;
}

HybridMessageKey
HybridMessageCrypto::getOrCreateSendKey(const ndn::Name& serviceName,
                                        const ndn::Name& senderPrefix,
                                        const std::string& accessAttribute,
                                        const std::string& direction,
                                        HybridCryptoCounters& counters)
{
    const auto now = std::chrono::steady_clock::now();
    const auto scope = makeScope(serviceName, senderPrefix, accessAttribute, direction);

    std::lock_guard<std::mutex> lock(m_mutex);
    const bool sweep = now >= m_nextExpiry || m_sendKeys.size() >= MAX_SCOPES;
    if (sweep) {
        expirePublicationsLocked(now);
        m_nextExpiry = now + std::chrono::seconds(1);
    }
    for (auto it = sweep ? m_sendKeys.begin() : m_sendKeys.find(scope);
         it != m_sendKeys.end();) {
        const bool aged = now - it->second.createdAt >= MAX_EPOCH_AGE;
        if (!aged && it->second.uses < MAX_EPOCH_USES) {
            if (!sweep) break;
            ++it;
            continue;
        }
        if (aged) ++counters.hybrid_key_rotation_age;
        else ++counters.hybrid_key_rotation_uses;
        const auto& service = m_sendKeyServices.at(it->first);
        releaseWrappedKeyLocked(service, it->second.keyId);
        OPENSSL_cleanse(it->second.key.data(), it->second.key.size());
        m_sendKeyServices.erase(it->first);
        it = m_sendKeys.erase(it);
        if (!sweep) break;
    }
    auto it = m_sendKeys.find(scope);
    if (it == m_sendKeys.end()) {
        if (m_sendKeys.size() >= MAX_SCOPES)
            throw std::runtime_error("hybrid send key capacity exhausted");
        it = m_sendKeys.emplace(scope, createMessageKey(serviceName, senderPrefix, accessAttribute)).first;
        m_sendKeyServices[scope] = serviceName;
        ++counters.hybrid_key_epoch_created;
    }

    ++it->second.uses;
    return it->second;
}

HybridMessageKey
HybridMessageCrypto::createIsolatedSendKey(const ndn::Name& serviceName,
                                           const ndn::Name& senderPrefix,
                                           const std::string& accessAttribute,
                                           HybridCryptoCounters& counters)
{
  auto key = createMessageKey(serviceName, senderPrefix, accessAttribute);
  key.uses = 1;
  ++counters.hybrid_key_epoch_created;
  return key;
}

HybridMessageKey
HybridMessageCrypto::getOrCreateStatusSendKey(const ndn::Name& requesterIdentity,
                                              const std::string& statusHandle,
                                              const std::string& recipientKeyId,
                                              HybridCryptoCounters& counters)
{
    if (!isValidOpaqueControlHandle(statusHandle) || recipientKeyId.empty()) {
        throw std::invalid_argument("invalid requester-scoped status key binding");
    }
    // A distinct STATUS scope prevents service invocation token/key material
    // from becoming status encryption authority.
    return getOrCreateSendKey(ndn::Name("/NDNSF/SECURE-STATUS"), requesterIdentity,
                              statusHandle + "|" + recipientKeyId, "STATUS", counters);
}

void
HybridMessageCrypto::cacheReceiveKey(const std::string& keyId,
                                     const std::string& epochId,
                                     const ndn::Buffer& key)
{
    cacheReceiveKey(ndn::Name(), keyId, epochId, key);
}

void
HybridMessageCrypto::cacheReceiveKey(const ndn::Name& serviceName,
                                     const std::string& keyId,
                                     const std::string& epochId,
                                     const ndn::Buffer& key,
                                     const std::string& invocationScope)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto now = std::chrono::steady_clock::now();
    const ReceiveId id{invocationScope, invocationScope.empty() ? hybridCompactKeyId(keyId) : keyId};
    if (m_receiveKeys.size() >= MAX_SCOPES) {
        for (auto it = m_receiveKeys.begin(); it != m_receiveKeys.end();) {
            if (now - it->second.createdAt >= MAX_EPOCH_AGE || it->second.uses >= MAX_EPOCH_USES) {
                OPENSSL_cleanse(it->second.key.data(), it->second.key.size());
                it = m_receiveKeys.erase(it);
            }
            else ++it;
        }
        if (m_receiveKeys.size() >= MAX_SCOPES && !m_receiveKeys.count(id))
            return; // A cache miss remains safe. Never evict a live key to admit a new peer.
    }
    auto& slot = m_receiveKeys[id];
    OPENSSL_cleanse(slot.key.data(), slot.key.size());
    slot = CachedKey{serviceName, epochId, key, now, 0};
}

bool
HybridMessageCrypto::findReceiveKey(const std::string& keyId,
                                    ndn::Buffer& key,
                                    HybridCryptoCounters& counters,
                                    const std::string& invocationScope)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_receiveKeys.find({invocationScope,
                                 invocationScope.empty() ? hybridCompactKeyId(keyId) : keyId});
    if (it == m_receiveKeys.end()) {
        ++counters.key_cache_miss_count;
        return false;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - it->second.createdAt >= MAX_EPOCH_AGE ||
        it->second.uses >= MAX_EPOCH_USES) {
        OPENSSL_cleanse(it->second.key.data(), it->second.key.size());
        m_receiveKeys.erase(it);
        ++counters.key_cache_miss_count;
        return false;
    }
    ++it->second.uses;
    key = it->second.key;
    ++counters.key_cache_hit_count;
    return true;
}

void
HybridMessageCrypto::markSendKeyWrapped(const std::string& keyId)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_wrappedSendKeys.insert(keyId);
}

void
HybridMessageCrypto::cacheWrappedSendKey(const std::string& keyId,
                                         const ndn::Buffer& wrappedKey)
{
    cacheWrappedSendKey(ndn::Name(), keyId, wrappedKey);
}

void
HybridMessageCrypto::cacheWrappedSendKey(const ndn::Name& serviceName,
                                         const std::string& keyId,
                                         const ndn::Buffer& wrappedKey)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto existing = m_wrappedSendKeysById.find(keyId);
    if (existing != m_wrappedSendKeysById.end() && existing->second != wrappedKey)
        throw std::invalid_argument("immutable wrapped key ciphertext conflict");
    const auto owner = m_wrappedSendKeyServices.find(keyId);
    if (!serviceName.empty() && owner != m_wrappedSendKeyServices.end() && owner->second != serviceName)
        throw std::invalid_argument("immutable wrapped key service conflict");
    m_wrappedSendKeysById.emplace(keyId, wrappedKey);
    m_wrappedSendKeys.insert(keyId);
    if (!serviceName.empty()) {
        m_wrappedSendKeyServices[keyId] = serviceName;
        ++m_wrappedSendKeyReferences[keyId];
    }
}

void
HybridMessageCrypto::cacheWrappedSendPackets(const ndn::Name& service, const std::string& keyId, const ndn::Buffer& wrappedKey,
  const std::vector<std::shared_ptr<ndn::Data>>& content,
  const std::vector<std::shared_ptr<ndn::Data>>& contentKeys)
{
    if (service.empty() || keyId.empty() || wrappedKey.empty() || content.empty() || contentKeys.empty())
        throw std::invalid_argument("incomplete original wrapped key publication");
    OriginalWrappedPackets prepared;
    prepared.service = service;
    const auto retain = [&prepared](const auto& input, auto& output) {
        for (const auto& packet : input) {
            if (!packet || packet->wireEncode().size() > ndn::MAX_NDN_PACKET_SIZE)
                throw std::invalid_argument("invalid original wrapped key packet");
            prepared.wireBytes += packet->wireEncode().size();
            output.push_back(std::make_shared<const ndn::Data>(*packet));
        }
    };
    retain(content, prepared.content);
    retain(contentKeys, prepared.contentKeys);
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto existing = m_wrappedSendPackets.find(keyId);
    if (existing != m_wrappedSendPackets.end()) {
        const auto same = [](const auto& a, const auto& b) {
            if (a.size() != b.size()) return false;
            for (std::size_t i = 0; i < a.size(); ++i)
                if (!(a[i]->wireEncode() == b[i]->wireEncode())) return false;
            return true;
        };
        const auto cipher = m_wrappedSendKeysById.find(keyId);
        if (cipher == m_wrappedSendKeysById.end() || cipher->second != wrappedKey ||
            existing->second.service != service || !same(existing->second.content, prepared.content) ||
            !same(existing->second.contentKeys, prepared.contentKeys))
            throw std::invalid_argument("immutable wrapped key original publication conflict");
        return;
    }
    const auto count = prepared.content.size() + prepared.contentKeys.size();
    if (prepared.wireBytes > 64ULL * 1024 * 1024 - m_wrappedPacketBytes ||
        count > 8192 - m_wrappedPacketCount)
        expirePublicationsLocked(std::chrono::steady_clock::now());
    if (prepared.wireBytes > 64ULL * 1024 * 1024 - m_wrappedPacketBytes ||
        count > 8192 - m_wrappedPacketCount)
        throw std::runtime_error("original wrapped key publication capacity exhausted");
    const auto oldCipher = m_wrappedSendKeysById.find(keyId);
    const auto oldService = m_wrappedSendKeyServices.find(keyId);
    if ((oldCipher != m_wrappedSendKeysById.end() && oldCipher->second != wrappedKey) ||
        (oldService != m_wrappedSendKeyServices.end() && oldService->second != service))
        throw std::invalid_argument("immutable wrapped key context conflict");
    bool insertedCipher = false, insertedWrapped = false, insertedService = false, insertedReference = false;
    try {
        insertedCipher = m_wrappedSendKeysById.emplace(keyId, wrappedKey).second;
        insertedWrapped = m_wrappedSendKeys.insert(keyId).second;
        insertedService = m_wrappedSendKeyServices.emplace(keyId, service).second;
        insertedReference = m_wrappedSendKeyReferences.emplace(keyId, 0).second;
        // Allocate all metadata before acceptance; any allocation failure rolls
        // back only this attempt's entries, preserving previously held owners.
        m_wrappedSendPackets.emplace(keyId, std::move(prepared));
    }
    catch (...) {
        if (insertedCipher) m_wrappedSendKeysById.erase(keyId);
        if (insertedWrapped) m_wrappedSendKeys.erase(keyId);
        if (insertedService) m_wrappedSendKeyServices.erase(keyId);
        if (insertedReference) m_wrappedSendKeyReferences.erase(keyId);
        throw;
    }
    m_wrappedPacketBytes += m_wrappedSendPackets.at(keyId).wireBytes;
    m_wrappedPacketCount += count;
    ++m_wrappedSendKeyReferences.at(keyId);
}

std::shared_ptr<void>
HybridMessageCrypto::pinPublication(const std::string& keyId)
{
  std::lock_guard lock(m_mutex);
  auto& pin = m_wrappedSendPackets.at(keyId).publication;
  if (!pin) {
    pin = std::make_shared<std::chrono::steady_clock::time_point>();
    ++m_wrappedSendKeyReferences.at(keyId);
  }
  *pin = std::chrono::steady_clock::now() + MAX_EPOCH_AGE;
  return pin;
}

void
HybridMessageCrypto::expirePublicationsLocked(std::chrono::steady_clock::time_point now)
{
  for (auto it = m_wrappedSendPackets.begin(); it != m_wrappedSendPackets.end();) {
    const auto entry = it++;
    auto& pin = entry->second.publication;
    if (pin && pin.use_count() == 1 && now >= *pin) {
      pin.reset();
      const auto id = entry->first;
      releaseWrappedKeyLocked(entry->second.service, id);
    }
  }
}

std::shared_ptr<const ndn::Data>
HybridMessageCrypto::findOriginal(const ndn::Interest& interest)
{
  std::lock_guard lock(m_mutex);
  const auto now = std::chrono::steady_clock::now();
  expirePublicationsLocked(now);
  for (const auto& [id, packets] : m_wrappedSendPackets) {
    if (!packets.publication)
      continue;
    for (const auto* group : {&packets.content, &packets.contentKeys}) {
      for (const auto& packet : *group) {
        if (interest.matchesData(*packet))
          return packet;
      }
    }
  }
  return nullptr;
}

std::vector<std::shared_ptr<const ndn::Data>>
HybridMessageCrypto::getWrappedOriginals(const std::string& keyId) const
{
  std::lock_guard lock(m_mutex);
  const auto it = m_wrappedSendPackets.find(keyId);
  if (it == m_wrappedSendPackets.end())
    return {};
  const auto& packets = it->second;
  std::vector<std::shared_ptr<const ndn::Data>> originals;
  originals.reserve(packets.content.size() + packets.contentKeys.size());
  originals.insert(originals.end(), packets.content.begin(), packets.content.end());
  originals.insert(originals.end(), packets.contentKeys.begin(), packets.contentKeys.end());
  return originals;
}

bool
HybridMessageCrypto::getWrappedSendPackets(const std::string& keyId,
  std::vector<std::shared_ptr<ndn::Data>>& content,
  std::vector<std::shared_ptr<ndn::Data>>& contentKeys) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto found = m_wrappedSendPackets.find(keyId);
    if (found == m_wrappedSendPackets.end()) return false;
    content.clear(); contentKeys.clear();
    for (const auto& original : found->second.content)
        content.push_back(std::make_shared<ndn::Data>(*original));
    for (const auto& original : found->second.contentKeys)
        contentKeys.push_back(std::make_shared<ndn::Data>(*original));
    return true;
}

void
HybridMessageCrypto::eraseWrappedPacketsLocked(const std::string& keyId)
{
    const auto found = m_wrappedSendPackets.find(keyId);
    if (found == m_wrappedSendPackets.end()) return;
    m_wrappedPacketBytes -= found->second.wireBytes;
    m_wrappedPacketCount -= found->second.content.size() + found->second.contentKeys.size();
    m_wrappedSendPackets.erase(found);
}

bool
HybridMessageCrypto::getWrappedSendKey(const std::string& keyId,
                                       ndn::Buffer& wrappedKey) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_wrappedSendKeysById.find(keyId);
    if (it == m_wrappedSendKeysById.end()) {
        return false;
    }
    wrappedKey = it->second;
    return true;
}

bool
HybridMessageCrypto::shouldAttachWrappedKey(const std::string& keyId) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_wrappedSendKeys.find(keyId) == m_wrappedSendKeys.end();
}

bool
HybridMessageCrypto::retainWrappedSendKey(const ndn::Name& serviceName,
                                           const std::string& keyId)
{
    if (serviceName.empty() || keyId.empty()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto scope = m_wrappedSendKeyServices.find(keyId);
    if (scope == m_wrappedSendKeyServices.end() || scope->second != serviceName ||
        m_wrappedSendKeysById.find(keyId) == m_wrappedSendKeysById.end()) {
        return false;
    }
    ++m_wrappedSendKeyReferences[keyId];
    return true;
}

bool
HybridMessageCrypto::eraseWrappedSendKey(const ndn::Name& serviceName,
                                          const std::string& keyId)
{
    if (serviceName.empty() || keyId.empty()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    return releaseWrappedKeyLocked(serviceName, keyId);
}

bool
HybridMessageCrypto::releaseWrappedKeyLocked(const ndn::Name& serviceName,
                                             const std::string& keyId)
{
    const auto scope = m_wrappedSendKeyServices.find(keyId);
    if (scope == m_wrappedSendKeyServices.end() || scope->second != serviceName) {
        return false;
    }
    auto references = m_wrappedSendKeyReferences.find(keyId);
    if (references != m_wrappedSendKeyReferences.end() && references->second > 1) {
        --references->second;
        return false;
    }
    if (references != m_wrappedSendKeyReferences.end()) {
        m_wrappedSendKeyReferences.erase(references);
    }
    eraseWrappedPacketsLocked(keyId);
    m_wrappedSendKeys.erase(keyId);
    const auto wrapped = m_wrappedSendKeysById.find(keyId);
    if (wrapped != m_wrappedSendKeysById.end()) {
        std::fill(wrapped->second.begin(), wrapped->second.end(), 0);
        m_wrappedSendKeysById.erase(wrapped);
    }
    m_wrappedSendKeyServices.erase(scope);
    return true;
}

size_t
HybridMessageCrypto::invalidateService(const ndn::Name& serviceName)
{
    if (serviceName.empty()) {
        return 0;
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto it = m_wrappedSendPackets.begin(); it != m_wrappedSendPackets.end();) {
        if (it->second.service != serviceName) { ++it; continue; }
        const auto keyId = it->first;
        ++it;
        eraseWrappedPacketsLocked(keyId);
    }

    size_t removed = 0;
    for (auto it = m_sendKeys.begin(); it != m_sendKeys.end();) {
        const auto serviceIt = m_sendKeyServices.find(it->first);
        if (serviceIt == m_sendKeyServices.end() || serviceIt->second != serviceName) {
            ++it;
            continue;
        }
        const auto keyId = it->second.keyId;
        std::fill(it->second.key.begin(), it->second.key.end(), 0);
        it = m_sendKeys.erase(it);
        m_sendKeyServices.erase(serviceIt);
        m_wrappedSendKeys.erase(keyId);
        auto wrappedIt = m_wrappedSendKeysById.find(keyId);
        if (wrappedIt != m_wrappedSendKeysById.end()) {
            std::fill(wrappedIt->second.begin(), wrappedIt->second.end(), 0);
            m_wrappedSendKeysById.erase(wrappedIt);
        }
        m_wrappedSendKeyServices.erase(keyId);
        m_wrappedSendKeyReferences.erase(keyId);
        ++removed;
    }

    for (auto it = m_receiveKeys.begin(); it != m_receiveKeys.end();) {
        if (it->second.serviceName != serviceName) {
            ++it;
            continue;
        }
        std::fill(it->second.key.begin(), it->second.key.end(), 0);
        it = m_receiveKeys.erase(it);
        ++removed;
    }

    // Wrapped entries can outlive the corresponding rotating send-key scope.
    // Remove only entries carrying an explicit matching service scope; leave
    // legacy unscoped entries untouched to avoid collateral invalidation.
    for (auto it = m_wrappedSendKeyServices.begin();
         it != m_wrappedSendKeyServices.end();) {
        if (it->second != serviceName) {
            ++it;
            continue;
        }
        const auto keyId = it->first;
        m_wrappedSendKeys.erase(keyId);
        auto wrappedIt = m_wrappedSendKeysById.find(keyId);
        if (wrappedIt != m_wrappedSendKeysById.end()) {
            std::fill(wrappedIt->second.begin(), wrappedIt->second.end(), 0);
            m_wrappedSendKeysById.erase(wrappedIt);
        }
        it = m_wrappedSendKeyServices.erase(it);
        m_wrappedSendKeyReferences.erase(keyId);
        ++removed;
    }

    return removed;
}

ndn::Name
makeHybridMessageKeyName(const ndn::Name& serviceName,
                         const ndn::Name& senderPrefix,
                         const std::string& accessAttribute,
                         const std::string& epochId)
{
    // Existing private cryptographic key identifier; this is never published Data.
    ndn::Name name;
    name.append("NDNSF").append("HYBRID-KEY");
    name.append(serviceName).append("SENDER").append(senderPrefix)
        .append("ATTRIBUTE").append(ndn::Name(accessAttribute)).append(epochId);
    return name;
}

ndn::Name
makeHybridMessageKeyDataName(const ndn::Name& serviceName,
                             const ndn::Name& senderPrefix,
                             const std::string& accessAttribute,
                             const std::string& epochId)
{
    const auto bytes = [](const ndn::Name& value) {
        const auto& wire = value.wireEncode();
        return std::vector<uint8_t>(wire.data(), wire.data() + wire.size());
    };
    if (serviceName.empty() || senderPrefix.empty() || accessAttribute.empty() || epochId.empty())
        throw std::invalid_argument("incomplete hybrid key scope");
    const auto scope = computeNamingDigest("ndnsf-naming/hybrid-key-scope",
      {{1, 1, bytes(serviceName)}, {2, 1, bytes(senderPrefix)},
       {3, 2, std::vector<uint8_t>(accessAttribute.begin(), accessAttribute.end())}});
    const auto epoch = computeNamingDigest("ndnsf-naming/opaque/protection-epoch",
      {{1, 4, std::vector<uint8_t>(epochId.begin(), epochId.end())}});
    auto name = makeProducerDataPrefix(senderPrefix, "KEY");
    name.append("kind=HYBRID-MESSAGE").append("SCOPE").append("SERVICE")
        .append(makeNamingDigestComponent(scope)).append("EPOCH")
        .append(makeNamingDigestComponent(epoch)).append("OBJECT");
    checkNamingNameSize(name);
    return name;
}

std::vector<std::shared_ptr<ndn::Data>>
prepareHybridMessageKeyPackets(const ndn::Name& service, const ndn::Name& sender,
  const std::string& attribute, const std::string& epoch,
  ndn::span<const uint8_t> cipher, ndn::KeyChain& keyChain,
  const ndn::security::SigningInfo& signingInfo, ndn::time::milliseconds freshness,
  uint32_t contentType)
{
    if (cipher.empty() || cipher.size() > 65536)
        throw std::invalid_argument("hybrid wrapped key exceeds envelope limit");
    const auto digest = wrappedCipherDigest(cipher);
    auto name = makeHybridMessageKeyDataName(service, sender, attribute, epoch);
    name.append(makeNamingDigestComponent(digest));
    checkNamingNameSize(name);
    const auto payloadBudget = std::min<std::size_t>(8000,
      ndn::MAX_NDN_PACKET_SIZE - name.wireEncode().size() - 1024);
    ndn::Segmenter segmenter(keyChain, signingInfo);
    auto originals = segmenter.segment(cipher, name, payloadBudget, freshness, contentType);
    for (const auto& packet : originals) {
        checkNamingNameSize(packet->getName());
        if (packet->wireEncode().size() > ndn::MAX_NDN_PACKET_SIZE)
            throw std::invalid_argument("hybrid wrapped key signed packet exceeds wire limit");
    }
    return originals;
}

namespace {
struct HybridKeyWrapperAssembly
{
    ndn::Name object;
    ndn::name::Component commitment;
    std::optional<uint64_t> finalSegment;
    std::map<uint64_t, ndn::Block> wires;
    std::size_t bytes = 0;

    void append(const ndn::Name& locator, const ndn::Data& packet)
    {
        const auto& name = packet.getName();
        if (!locator.isPrefixOf(name) || name.size() != locator.size() + 2 ||
            name[-2].type() != ndn::tlv::GenericNameComponent ||
            name[-2].value_size() != 32 || !name[-1].isSegment() ||
            !packet.getFinalBlock() || !packet.getFinalBlock()->isSegment() ||
            packet.wireEncode().size() > ndn::MAX_NDN_PACKET_SIZE)
            throw std::runtime_error("hybrid key wrapper namespace or geometry mismatch");
        const auto segment = name[-1].toSegment();
        const auto final = packet.getFinalBlock()->toSegment();
        if (finalSegment && *finalSegment != final)
            throw std::runtime_error("hybrid key wrapper FinalBlock changed during fetch");
        if (final >= 128 || segment > final || name[-1] != ndn::name::Component::fromSegment(segment) ||
            *packet.getFinalBlock() != ndn::name::Component::fromSegment(final))
            throw std::runtime_error("hybrid key wrapper segment budget exceeded");
        if (object.empty()) {
            finalSegment = final;
            object = name.getPrefix(-1);
            commitment = name[-2];
        }
        if (object != name.getPrefix(-1))
            throw std::runtime_error("hybrid key wrapper object changed during fetch");
        const auto existing = wires.find(segment);
        if (existing != wires.end()) {
            if (existing->second != packet.wireEncode())
                throw std::runtime_error("hybrid key wrapper immutable segment conflict");
            return;
        }
        if (packet.getContent().value_size() > 65536 - bytes)
            throw std::runtime_error("hybrid key wrapper exceeds envelope limit");
        bytes += packet.getContent().value_size();
        wires.emplace(segment, packet.wireEncode());
    }

    ndn::Block decode(ndn::ConstBufferPtr cipher) const
    {
        if (!cipher || cipher->empty() || cipher->size() != bytes ||
            cipher->size() > 65536 || object.empty() || !finalSegment ||
            wires.size() != *finalSegment + 1 ||
            commitment != makeNamingDigestComponent(wrappedCipherDigest(
              ndn::span<const uint8_t>(cipher->data(), cipher->size()))))
            throw std::runtime_error("hybrid key wrapper cipher commitment mismatch");
        ndn::Block block(cipher);
        if (block.size() != cipher->size())
            throw std::runtime_error("hybrid key wrapper is not a valid NAC Block");
        block.parse();
        return block;
    }
};
} // namespace

std::pair<ndn::Name, ndn::Block>
decodeVerifiedHybridMessageKeyPackets(const ndn::Name& locator,
  const std::vector<std::shared_ptr<const ndn::Data>>& packets)
{
    checkNamingNameSize(locator);
    if (packets.empty() || packets.size() > 128)
        throw std::invalid_argument("hybrid key wrapper packet count rejected");
    HybridKeyWrapperAssembly assembly;
    for (const auto& packet : packets) {
        if (!packet) throw std::invalid_argument("hybrid key wrapper original missing");
        assembly.append(locator, *packet);
    }
    auto cipher = std::make_shared<ndn::Buffer>();
    cipher->reserve(assembly.bytes);
    for (const auto& entry : assembly.wires) {
        const ndn::Data packet(entry.second);
        const auto& content = packet.getContent();
        cipher->insert(cipher->end(), content.value_begin(), content.value_end());
    }
    return {assembly.object, assembly.decode(std::move(cipher))};
}

void
fetchHybridMessageKeyWrapper(ndn::Face& face, ndn::security::Validator& validator,
  const ndn::Name& locator,
  std::function<bool(const ndn::Data&)> authorizeProducer,
  std::function<void(const ndn::Name&, const ndn::Block&)> success,
  std::function<void(const std::string&)> failure)
{
    fetchHybridMessageKeyWrapper(face, validator, locator, std::move(authorizeProducer),
      std::move(success), std::move(failure), {});
}

void
fetchHybridMessageKeyWrapper(ndn::Face& face, ndn::security::Validator& validator,
  const ndn::Name& locator,
  std::function<bool(const ndn::Data&)> authorizeProducer,
  std::function<void(const ndn::Name&, const ndn::Block&)> success,
  std::function<void(const std::string&)> failure,
  std::function<bool()> current)
{
    struct State : HybridKeyWrapperAssembly, std::enable_shared_from_this<State> {
        boost::asio::io_context* io = nullptr;
        std::unique_ptr<ndn::Scheduler> scheduler;
        ndn::scheduler::EventId guard;
        std::function<bool()> current;
        std::function<void(const std::string&)> reject;
        void poll() {
            std::weak_ptr<State> weakSelf = shared_from_this();
            guard = scheduler->schedule(ndn::time::milliseconds(20), [weakSelf] {
                auto self = weakSelf.lock();
                if (!self) return;
                BOOST_SCOPE_EXIT_ALL(self) {
                    boost::asio::post(*self->io, [self] {});
                };
                if (self->done) return;
                bool valid = false;
                try { valid = self->current(); } catch (...) {}
                if (!valid) self->reject("hybrid key wrapper operation canceled");
                else self->poll();
            });
        }
        bool done = false;
        std::weak_ptr<ndn::SegmentFetcher> fetcher;
    };
    if (current) {
        bool valid = false;
        try { valid = current(); } catch (...) {}
        if (!valid) {
            boost::asio::post(face.getIoContext(), [failure] {
                if (failure) failure("hybrid key wrapper operation canceled");
            });
            return;
        }
    }
    checkNamingNameSize(locator);
    auto state = std::make_shared<State>();
    ndn::Interest interest(locator);
    interest.setCanBePrefix(true);
    interest.setMustBeFresh(false);
    ndn::SegmentFetcher::Options options;
    options.probeLatestVersion = false;
    options.flowControlWindow = 16;
    auto fetcher = ndn::SegmentFetcher::start(face, interest, validator, options);
    state->fetcher = fetcher;
    std::weak_ptr<State> weakState = state;
    state->reject = [weakState, failure, &face](const std::string& reason) {
        auto active = weakState.lock();
        if (!active || active->done) return;
        active->done = true;
        active->guard.cancel();
        auto weakFetcher = active->fetcher;
        // Leave the emitting signal before stopping it. Acknowledge after the
        // fetcher's posted self-release has canceled any remaining Interests.
        boost::asio::post(face.getIoContext(), [weakFetcher, failure, reason, &face] {
            if (auto f = weakFetcher.lock()) f->stop();
            boost::asio::post(face.getIoContext(), [failure, reason] {
                if (failure) failure(reason);
            });
        });
    };
    const auto reject = [state](const std::string& reason) { state->reject(reason); };
    if (current) {
        state->current = std::move(current);
        state->io = &face.getIoContext();
        state->scheduler = std::make_unique<ndn::Scheduler>(*state->io);
        bool valid = false;
        try { valid = state->current(); } catch (...) {}
        if (!valid) { state->reject("hybrid key wrapper operation canceled"); return; }
        state->poll();
    }
    fetcher->afterSegmentValidated.connect([state, locator, authorizeProducer, reject](const ndn::Data& packet) {
        if (state->done) return;
        if (state->current) {
            bool valid = false;
            try { valid = state->current(); } catch (...) {}
            if (!valid) { state->reject("hybrid key wrapper operation canceled"); return; }
        }
        bool authorized = false;
        try { authorized = authorizeProducer && authorizeProducer(packet); }
        catch (const std::exception&) { }
        if (!authorized) { reject("hybrid key wrapper signer is not authorized for Producer"); return; }
        try { state->append(locator, packet); }
        catch (const std::exception& error) { reject(error.what()); }
    });
    fetcher->onComplete.connect([state, success, reject](ndn::ConstBufferPtr cipher) {
        if (state->done) return;
        if (state->current) {
            bool valid = false;
            try { valid = state->current(); } catch (...) {}
            if (!valid) { state->reject("hybrid key wrapper operation canceled"); return; }
        }
        std::optional<ndn::Block> block;
        try {
            block.emplace(state->decode(std::move(cipher)));
        }
        catch (const std::exception&) { reject("hybrid key wrapper is not a valid NAC Block"); return; }
        state->done = true;
        state->guard.cancel();
        if (success) success(state->object, *block);
    });
    fetcher->onError.connect([reject](uint32_t, const std::string& reason) {
        reject("hybrid key wrapper fetch failed: " + reason);
    });
}

void
consumeHybridMessageKeyWrapper(ndn::Face& face, ndn::security::Validator& validator,
  ndn::nacabe::Consumer& consumer, const ndn::Name& locator,
  std::function<bool(const ndn::Data&)> authorizeProducer,
  std::function<void(const ndn::Buffer&)> success,
  std::function<void(const std::string&)> failure)
{
    fetchHybridMessageKeyWrapper(face, validator, locator, std::move(authorizeProducer),
      [&consumer, success = std::move(success), failure](const ndn::Name& object,
                                                       const ndn::Block& cipher) mutable {
        try { consumer.consume(object, cipher, std::move(success), failure); }
        catch (const std::exception& e) { if (failure) failure(e.what()); }
      }, failure);
}

bool
HybridMessageCrypto::decryptInvocation(const InvocationReceiver& owner,
  const ndn::Name& name, const ndn::Block& block, const ndn::Name& producer,
  const ndn::Name& service, const ndn::Name& requestId,
  std::function<void(const ndn::Buffer&)> success, std::function<void(const std::string&)> error)
{
  const auto start = timelineSteadyMicroseconds();
  HybridMessageEnvelope envelope;
  if (!envelope.wireDecodeV3(block))
    return false;

  auto& io = owner.face.getIoContext();
  const auto live = m_live;
  auto current = [live, valid = owner.current] { return *live && valid(); };
  auto reject = [live, &io, error = std::move(error)] (std::string reason) {
    boost::asio::post(io, [live, reason = std::move(reason), error] {
      if (*live && error)
        error(reason);
    });
  };
  try {
    const auto ctx = makeInvocationProtection(name, service, producer, owner.parameters, owner.digest);
    const bool reply = ctx.category == "ACK" || ctx.category == "RESPONSE";
    const auto role = reply ? "user" : "provider";
    if (reply != owner.user || ctx.requestId != requestId ||
        (!ctx.recipient.empty() && ctx.recipient != owner.identity) ||
        ctx.category != envelope.getMessageType() || !current()) {
      reject("invocation context or generation mismatch");
      return true;
    }
    const auto& epoch = envelope.getEpochId();
    const auto fullId = makeHybridMessageKeyName(service, producer, ctx.scope, epoch)
                          .toUri(ndn::name::UriFormat::CANONICAL);
    if (hybridCompactKeyId(fullId) != envelope.getKeyId()) {
      reject("invocation key scope mismatch");
      return true;
    }
    auto& counters = owner.counters;
    auto aad = hybridAssociatedData(name, ctx.category, requestId, service, producer,
                                    fullId, epoch, true);
    ndn::Buffer key;
    const bool hit = findReceiveKey(fullId, key, counters, ctx.scope);
    const bool timing = hybridCryptoTimingEnvEnabled();
    if (timing) {
      logHybridCryptoTiming(role, "hybrid_decrypt_key_cache", requestId,
        {{"messageType", ctx.category}, {"hit", hit ? "true" : "false"},
         {"wrappedKeyAttached", envelope.hasWrappedMessageKey() ? "true" : "false"},
         {"entryToCacheLookupUs", std::to_string(timelineSteadyMicroseconds() - start)}});
    }

    // Keep the Face completion ordered even when the key and small payload are ready.
    // Only a miss needs to carry the cache insertion context through the worker.
    auto complete = [live, current, type = ctx.category, requestId, role, timing,
                     &counters, tokens = owner.tokens, success = std::move(success), reject]
                    (bool ok, const ndn::Buffer& plaintext, uint64_t end, const auto& cacheKey) {
      if (!*live)
        return;
      if (timing) {
        logHybridCryptoTiming(role, "hybrid_decrypt_callback_dispatch", requestId,
          {{"messageType", type}, {"ok", ok ? "true" : "false"},
           {"aesDoneToCallbackUs", std::to_string(timelineSteadyMicroseconds() - end)}});
      }
      if (!ok || !current()) {
        ++counters.auth_decrypt_failure_count;
        reject(ok ? "invocation expired during decryption" : "hybrid AES-GCM authentication failed");
        return;
      }
      cacheKey();
      ++counters.symmetric_decrypt_count;
      if (tokens && type != "SELECTION")
        ++counters.user_token_symmetric_decrypt_count;
      if (tokens && (type == "ACK" || type == "SELECTION"))
        ++counters.provider_token_symmetric_decrypt_count;
      if (success)
        success(plaintext);
    };
    auto decrypt = [&io, timing, role, start, complete = std::move(complete)]
                   (const ndn::Buffer& key, const HybridMessageEnvelope& envelope,
                    const ndn::Buffer& aad, const ndn::Name& requestId, uint64_t ready,
                    auto cacheKey) mutable {
      const auto aes = timing ? timelineSteadyMicroseconds() : 0;
      ndn::Buffer plaintext;
      const bool ok = hybridAesGcmDecrypt(key, envelope, {aad.data(), aad.size()}, plaintext);
      const auto end = timing ? timelineSteadyMicroseconds() : 0;
      if (timing) {
        logHybridCryptoTiming(role, "hybrid_decrypt_aes_done", requestId,
          {{"messageType", envelope.getMessageType()}, {"aesUs", std::to_string(end - aes)},
           {"entryToKeyReadyUs", std::to_string(ready - start)},
           {"keyReadyToAesStartUs", std::to_string(aes - ready)},
           {"cipherBytes", std::to_string(envelope.getCipherText().size())},
           {"ok", ok ? "true" : "false"}});
      }
      boost::asio::post(io, [complete = std::move(complete), ok, end,
                             plaintext = std::move(plaintext), cacheKey = std::move(cacheKey)] {
        complete(ok, plaintext, end, cacheKey);
      });
    };
    auto& pool = owner.pool;
    const bool inlineAes = envelope.getCipherText().size() <= INLINE_CRYPTO_MAX_BYTES ||
                           pool.getThreadCount() == 0;
    if (hit && inlineAes) {
      if (!current())
        reject("stale invocation key");
      else
        decrypt(key, envelope, aad, requestId, timing ? timelineSteadyMicroseconds() : 0, [] {});
      return true;
    }

    auto finish = [this, current, scope = ctx.scope, fullId, envelope, requestId, service,
                   &pool, inlineAes, timing, aad = std::move(aad), decrypt = std::move(decrypt),
                   reject](const ndn::Buffer& key, bool cold) {
      const auto ready = timing ? timelineSteadyMicroseconds() : 0;
      if (!current()) {
        reject("stale invocation key");
        return;
      }
      auto work = [this, scope, fullId, envelope, requestId, service, aad, key, cold, ready,
                   decrypt = decrypt]() mutable {
        decrypt(key, envelope, aad, requestId, ready,
          [this, cold, service, fullId, epoch = envelope.getEpochId(), key, scope] {
            if (cold)
              cacheReceiveKey(service, fullId, epoch, key, scope);
          });
      };
      if (inlineAes)
        work();
      else if (!pool.post(std::move(work)))
        reject("invocation decrypt queue full");
    };
    if (hit) {
      finish(key, false);
      return true;
    }
    const auto locator = makeHybridMessageKeyDataName(service, producer, ctx.scope, epoch);
    ++counters.nac_abe_key_unwrap_count;
    const auto unwrap = timelineSteadyMicroseconds();
    const auto source = envelope.hasWrappedMessageKey() ? "inline" : "named-fetch";
    logHybridCryptoTiming(role, "hybrid_decrypt_key_unwrap_start", requestId,
      {{"messageType", ctx.category}, {"source", source}, {"keyName", locator.toUri()}});
    if (!owner.signer)
      throw std::runtime_error("missing invocation validator");
    unwrapInvocation(owner.face, owner.signer->getConfiguredValidatorForSegmentFetcher(),
      owner.consumer, producer, locator,
      ctx.policy, envelope, [validator = owner.signer, producer] (const ndn::Data& packet) {
        return validator && validator->isProducerSignerAuthorized(packet, producer);
      }, current, [role, requestId, type = ctx.category, source, locator, unwrap, finish]
                  (const ndn::Buffer& key) {
        logHybridCryptoTiming(role, "hybrid_decrypt_key_unwrap_done", requestId,
          {{"messageType", type}, {"source", source}, {"keyName", locator.toUri()},
           {"unwrapUs", std::to_string(timelineSteadyMicroseconds() - unwrap)},
           {"keyBytes", std::to_string(key.size())}});
        finish(key, true);
      }, reject);
  }
  catch (const std::exception& ex) {
    reject(ex.what());
  }
  return true;
}

bool
matchesInvocationCk(const ndn::Name& name, const ndn::Name& producer, const std::string& policy)
{
  if (producer.empty() || policy.empty() || name.size() != producer.size() + 5 ||
      !producer.isPrefixOf(name) || name[-5] != ndn::name::Component("CK") ||
      !name[-4].isGeneric() || name[-4].value_size() == 0 || name[-4].value_size() > 10 ||
      name[-3] != ndn::name::Component("ENC-BY") || name[-2] != ndn::name::Component(policy) ||
      !name[-1].isSegment())
    return false;
  const auto* begin = reinterpret_cast<const char*>(name[-4].value());
  const auto* end = begin + name[-4].value_size();
  uint32_t number = 0;
  const auto parsed = std::from_chars(begin, end, number);
  return parsed.ec == std::errc{} && parsed.ptr == end && (end - begin == 1 || *begin != '0');
}

void
HybridMessageCrypto::beforeWrap(ndn::nacabe::CacheProducer& producer)
{
  // The SDK caches a CK per policy. The caller serializes wraps on its Face.
  if (m_wrapCount == MAX_SCOPES) {
    producer.clearCache();
    m_wrapCount = 0;
  }
  ++m_wrapCount;
}

struct HybridMessageCrypto::UnwrapBatch
{
  std::mutex mutex;
  size_t attempts = 0;
  size_t outstanding = 0;
  bool draining = false;

  void drain()
  {
    draining = true;
    if (outstanding == 0) {
      ndn::nacabe::algo::ABESupport::getInstance().clearCachedContentKeys();
      attempts = 0;
      draining = false;
    }
  }
};

void
HybridMessageCrypto::resetUnwrapCache()
{
  std::lock_guard owner(m_mutex);
  if (m_batch) {
    std::lock_guard lock(m_batch->mutex);
    m_batch->drain();
  }
}

void
HybridMessageCrypto::stop()
{
  *m_live = false;
  resetUnwrapCache();
}

std::shared_ptr<void>
HybridMessageCrypto::beginUnwrap()
{
  std::unique_lock owner(m_mutex);
  if (!m_batch)
    m_batch = std::make_shared<UnwrapBatch>();
  const auto batch = m_batch;
  owner.unlock();
  std::unique_lock lock(batch->mutex);
  if (!*m_live || batch->draining)
    throw std::runtime_error("key generation unavailable");
  ++batch->outstanding;
  if (++batch->attempts == MAX_SCOPES)
    batch->draining = true;
  lock.unlock();
  return std::shared_ptr<void>(nullptr, [batch] (void*) {
    std::lock_guard lock(batch->mutex);
    if (--batch->outstanding == 0 && batch->draining)
      batch->drain();
  });
}

void
HybridMessageCrypto::unwrapInvocation(ndn::Face& face, ndn::security::Validator& validator,
  ndn::nacabe::Consumer& consumer, const ndn::Name& producer, const ndn::Name& locator,
  const std::string& policy, const HybridMessageEnvelope& envelope,
  std::function<bool(const ndn::Data&)> authorize, std::function<bool()> current,
  std::function<void(const ndn::Buffer&)> success, std::function<void(const std::string&)> failure)
{
  auto ticket = beginUnwrap();
  auto reject = [ticket, live = m_live, failure = std::move(failure)] (const std::string& reason) {
    if (*live && failure)
      failure(reason);
  };
  auto admit = [producer, policy, authorize] (const ndn::Data& packet) {
    return matchesInvocationCk(packet.getName(), producer, policy) && authorize(packet);
  };
  auto consume = [&consumer, producer, current, admit, success = std::move(success), reject]
                 (const ndn::Name& object, const ndn::Block& cipher) {
    if (!current()) {
      reject("stale invocation key retrieval");
      return;
    }
    try {
      consumer.consumeWithCkAuthorization(object, cipher, producer, admit, current,
        [success, reject, current] (const ndn::Buffer& key) {
          if (!current() || key.size() != MESSAGE_KEY_SIZE)
            reject("stale or invalid invocation key");
          else
            success(key);
        }, reject);
    }
    catch (const std::exception& error) {
      reject(error.what());
    }
  };
  if (envelope.hasWrappedMessageKey()) {
    const auto& bytes = envelope.getWrappedMessageKey();
    ndn::Block content(bytes);
    if (content.type() != ndn::tlv::Content || content.size() != bytes.size()) {
      reject("malformed inline key wrapper");
      return;
    }
    consume(locator, content);
  }
  else {
    fetchHybridMessageKeyWrapper(face, validator, locator, std::move(authorize),
                                 std::move(consume), reject, current);
  }
}

HybridAeadResult
hybridAesGcmEncrypt(const ndn::Buffer& key,
                    ndn::span<const uint8_t> plaintext,
                    ndn::span<const uint8_t> associatedData)
{
    const auto nonce = randomBuffer(HybridMessageCrypto::NONCE_SIZE);
    return hybridAesGcmEncryptWithNonce(
        key, ndn::span<const uint8_t>(nonce.data(), nonce.size()),
        plaintext, associatedData);
}

HybridAeadResult
hybridAesGcmEncryptWithNonce(const ndn::Buffer& key,
                            ndn::span<const uint8_t> nonce,
                            ndn::span<const uint8_t> plaintext,
                            ndn::span<const uint8_t> associatedData)
{
    if (key.size() != HybridMessageCrypto::MESSAGE_KEY_SIZE) {
        throw std::runtime_error("invalid AES-GCM key size");
    }
    if (nonce.size() != HybridMessageCrypto::NONCE_SIZE) {
        throw std::invalid_argument("invalid AES-GCM nonce size");
    }

    HybridAeadResult result;
    result.nonce = ndn::Buffer(nonce.data(), nonce.size());
    result.ciphertext = ndn::Buffer(plaintext.size());
    result.tag = ndn::Buffer(HybridMessageCrypto::TAG_SIZE);

    EVP_CIPHER_CTX* ctx = aesGcmContext();
    if (ctx == nullptr) {
        throw std::runtime_error("EVP_CIPHER_CTX_new failed");
    }
    int len = 0;
    int ciphertextLen = 0;
    bool ok = EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
              EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN,
                                  static_cast<int>(result.nonce.size()), nullptr) == 1 &&
              EVP_EncryptInit_ex(ctx, nullptr, nullptr, key.data(), result.nonce.data()) == 1;
    if (ok && !associatedData.empty()) {
        ok = EVP_EncryptUpdate(ctx, nullptr, &len,
                               associatedData.data(),
                               static_cast<int>(associatedData.size())) == 1;
    }
    if (ok && !plaintext.empty()) {
        ok = EVP_EncryptUpdate(ctx, result.ciphertext.data(), &len,
                               plaintext.data(),
                               static_cast<int>(plaintext.size())) == 1;
        ciphertextLen = len;
    }
    if (ok) {
        ok = EVP_EncryptFinal_ex(ctx, result.ciphertext.data() + ciphertextLen, &len) == 1;
        ciphertextLen += len;
    }
    if (ok) {
        ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG,
                                 static_cast<int>(result.tag.size()),
                                 result.tag.data()) == 1;
    }
    if (!ok) {
        throw std::runtime_error("AES-GCM encrypt failed");
    }
    result.ciphertext.resize(ciphertextLen);
    return result;
}

bool
hybridAesGcmDecrypt(const ndn::Buffer& key,
                    ndn::span<const uint8_t> nonce,
                    ndn::span<const uint8_t> ciphertext,
                    ndn::span<const uint8_t> authTag,
                    ndn::span<const uint8_t> associatedData,
                    ndn::Buffer& plaintext)
{
    if (key.size() != HybridMessageCrypto::MESSAGE_KEY_SIZE) {
        return false;
    }

    plaintext = ndn::Buffer(ciphertext.size());
    EVP_CIPHER_CTX* ctx = aesGcmContext();
    if (ctx == nullptr) {
        return false;
    }
    int len = 0;
    int plaintextLen = 0;
    bool ok = EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
              EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN,
                                  static_cast<int>(nonce.size()), nullptr) == 1 &&
              EVP_DecryptInit_ex(ctx, nullptr, nullptr, key.data(), nonce.data()) == 1;
    if (ok && !associatedData.empty()) {
        ok = EVP_DecryptUpdate(ctx, nullptr, &len,
                               associatedData.data(),
                               static_cast<int>(associatedData.size())) == 1;
    }
    if (ok && !ciphertext.empty()) {
        ok = EVP_DecryptUpdate(ctx, plaintext.data(), &len,
                               ciphertext.data(),
                               static_cast<int>(ciphertext.size())) == 1;
        plaintextLen = len;
    }
    if (ok) {
        ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG,
                                 static_cast<int>(authTag.size()),
                                 const_cast<uint8_t*>(authTag.data())) == 1 &&
             EVP_DecryptFinal_ex(ctx, plaintext.data() + plaintextLen, &len) == 1;
        plaintextLen += len;
    }
    if (!ok) {
        if (!plaintext.empty()) OPENSSL_cleanse(plaintext.data(), plaintext.size());
        plaintext.clear();
        return false;
    }
    plaintext.resize(plaintextLen);
    return true;
}

bool
hybridAesGcmDecrypt(const ndn::Buffer& key,
                    const HybridMessageEnvelope& envelope,
                    ndn::span<const uint8_t> associatedData,
                    ndn::Buffer& plaintext)
{
    return hybridAesGcmDecrypt(
        key,
        ndn::span<const uint8_t>(envelope.getNonce().data(), envelope.getNonce().size()),
        ndn::span<const uint8_t>(envelope.getCipherText().data(),
                                envelope.getCipherText().size()),
        ndn::span<const uint8_t>(envelope.getAuthTag().data(),
                                envelope.getAuthTag().size()),
        associatedData, plaintext);
}

std::string
hybridMessageTypeForName(const ndn::Name& name)
{
    for (const auto& component : name) {
        for (const auto* type : {"REQUEST", "ACK", "SELECTION", "RESPONSE", "EVENT"}) {
            if (component == ndn::name::Component(type)) return type;
        }
    }
    return "UNKNOWN";
}

std::string
hybridMessageTypeForName(const ndn::Name& name, const ndn::Name& actor)
{
    if (actor.empty() || !actor.isPrefixOf(name) || name.size() <= actor.size() + 1)
        return "UNKNOWN";
    const auto text = [] (const ndn::name::Component& component) -> std::string_view {
        if (!component.isGeneric() || component.value_size() == 0)
            return {};
        return {reinterpret_cast<const char*>(component.value()), component.value_size()};
    };
    if (text(name[actor.size()]) != "NDNSF")
        return "UNKNOWN";
    const auto category = text(name[actor.size() + 1]);
    if (category == "event") return "EVENT";
    for (const auto* value : {"REQUEST", "ACK", "SELECTION", "RESPONSE", "EVENT"}) {
        if (category == value) return value;
    }
    return "UNKNOWN";
}

std::string
makeAbeServiceAttribute(const ndn::Name& service, const std::string& kind)
{
    if (service.empty() || (kind != "SERVICE" && kind != "PERMISSION"))
        throw std::invalid_argument("invalid ABE service attribute context");
    const auto spelling = service.toUri(ndn::name::UriFormat::ALTERNATE);
    if (spelling.find("expint") != std::string::npos ||
        !std::all_of(spelling.begin(), spelling.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (c >= '0' && c <= '9') || c == '/' || c == '-' || c == '_' || c == '.';
    })) throw std::invalid_argument("service Name is not supported by the OpenABE attribute DSL");
    return "/" + kind + spelling;
}

namespace {

std::string
roleAttribute(const ndn::Name& identity, bool provider)
{
  const auto& wire = identity.wireEncode();
  if (identity.empty() || wire.size() > ndn::MAX_NDN_PACKET_SIZE / 2)
    throw std::invalid_argument("invalid invocation identity");
  return std::string(provider ? "/PROVIDER/" : "/USER/") +
         hexEncode({wire.data(), wire.size()});
}

} // namespace

void
addAbeRoleAttributes(std::set<std::string>& attributes, const ndn::Name& identity)
{
  const auto hasRole = [&] (const char* prefix) {
    auto it = attributes.lower_bound(prefix);
    return it != attributes.end() && it->find(prefix) == 0;
  };
  if (hasRole("/PERMISSION/"))
    attributes.insert(roleAttribute(identity, false));
  if (hasRole("/SERVICE/"))
    attributes.insert(roleAttribute(identity, true));
}

namespace {

InvocationProtection
invocationReaders(const ndn::Name& name, const ndn::Name& service, const ndn::Name& producer)
{
  InvocationProtection result;
  result.category = hybridMessageTypeForName(name, producer);
  if (result.category == "REQUEST") {
    const auto request = parseRequestNameV3(name, producer);
    if (!request || request->serviceName != service)
      throw std::invalid_argument("invalid Request policy context");
    result.requestId = request->requestId;
    if (const auto target = detail::targetedRequestProvider(request->requestId))
      result.recipient = *target;
  }
  else if (result.category == "SELECTION") {
    const auto selection = parseServiceSelectionNameV3(name, producer);
    if (!selection || selection->serviceName != service)
      throw std::invalid_argument("invalid Selection policy context");
    result.requestId = selection->requestId;
    result.recipient = selection->providerName;
  }
  else if (result.category == "ACK") {
    const auto ack = parseAckPublicationName(name, producer);
    if (!ack || ack->serviceName != service)
      throw std::invalid_argument("invalid ACK policy context");
    result.requestId = ack->requestId;
    result.recipient = ack->requesterName;
  }
  else if (result.category == "RESPONSE") {
    const auto response = parseResponseNameV3(name, producer);
    if (!response || response->serviceName != service)
      throw std::invalid_argument("invalid Response policy context");
    result.requestId = response->requestId;
    result.recipient = response->requesterName;
  }
  else {
    throw std::invalid_argument("unknown invocation policy context");
  }
  const bool provider = result.category == "REQUEST" || result.category == "SELECTION";
  result.policy = makeAbeServiceAttribute(service, provider ? "SERVICE" : "PERMISSION");
  if (!result.recipient.empty()) {
    result.policy = "(" + result.policy + " AND " +
                    roleAttribute(result.recipient, provider) + ")";
  }
  if (result.policy.size() + producer.wireEncode().size() >= ndn::MAX_NDN_PACKET_SIZE)
    throw std::length_error("invocation policy exceeds CK name budget");
  return result;
}

} // namespace

ndn::nacabe::Policy
makeInvocationPolicy(const ndn::Name& name, const ndn::Name& service, const ndn::Name& producer)
{
  return invocationReaders(name, service, producer).policy;
}

InvocationProtection
makeInvocationProtection(const ndn::Name& name, const ndn::Name& service,
                         const ndn::Name& producer, const ndn::Name& parameters,
                         const std::string& digest)
{
  if (parameters.size() < 4 || parameters[-3] != ndn::name::Component("PUBPARAMS") ||
      parameters[-2] != ndn::name::Component("CP-ABE") || !parameters[-1].isVersion() ||
      parameters[-1].toVersion() == 0 || digest.size() != 71 || digest.compare(0, 7, "sha256:"))
    throw std::invalid_argument("missing CP public parameter binding");
  auto readers = invocationReaders(name, service, producer);
  const auto wire = [] (const ndn::Name& field) {
    const auto& block = field.wireEncode();
    return std::vector<uint8_t>(block.data(), block.data() + block.size());
  };
  const auto bytes = ndn::fromHex(std::string_view(digest).substr(7));
  readers.scope = "/NDNSF/InvocationKey/v3/" + computeNamingDigest("NDNSF.InvocationKey.v3", {
    {1, 3, {0, 0, 0, 0, 0, 0, 0, 3}},
    {2, 2, {readers.category.begin(), readers.category.end()}},
    {3, 1, wire(service)}, {4, 1, wire(producer)}, {5, 1, wire(readers.recipient)},
    {6, 2, {readers.policy.begin(), readers.policy.end()}},
    {7, 1, wire(parameters)}, {8, 4, {bytes->begin(), bytes->end()}}
  });
  return readers;
}

InvocationProtection
makeAssignmentProtection(const ndn::Name& user, const ndn::Name& provider,
    const ndn::Name& service, const ndn::Name& id, const std::string& role,
    uint64_t attempt, const std::string& contentDigest,
    const ndn::Name& parameters, const std::string& parameterDigest)
{
  if (role.empty() || role.size() > 1024 || !attempt || contentDigest.size() != 71 ||
      contentDigest.compare(0, 7, "sha256:") != 0)
    throw std::invalid_argument("invalid assignment identity");
  const auto selection = makeServiceSelectionNameV2(user, provider, service, id);
  auto readers = makeInvocationProtection(selection, service, user, parameters, parameterDigest);
  const auto& wire = selection.wireEncode();
  const auto digest = ndn::fromHex(std::string_view(contentDigest).substr(7));
  std::vector<uint8_t> ordinal(8);
  for (auto i = ordinal.rbegin(); i != ordinal.rend(); ++i, attempt >>= 8)
    *i = static_cast<uint8_t>(attempt);
  readers.scope = "/NDNSF/Assignment/v3/" + computeNamingDigest("NDNSF.Assignment.v3", {
    {1, 1, {wire.begin(), wire.end()}}, {2, 2, {readers.scope.begin(), readers.scope.end()}},
    {3, 2, {role.begin(), role.end()}}, {4, 3, ordinal}, {5, 4, {digest->begin(), digest->end()}}
  });
  return readers;
}

std::string
hybridAccessAttributeForName(const ndn::Name& name, const ndn::Name& service,
                            const ndn::Name& actor)
{
    const auto type = hybridMessageTypeForName(name, actor);
    if (type == "UNKNOWN") throw std::invalid_argument("unknown contextual hybrid message category");
    // OpenABE attributes retain their existing readable syntax independently
    // of the process-wide Name URI preference.
    return makeAbeServiceAttribute(service,
      type == "REQUEST" || type == "SELECTION" ? "SERVICE" : "PERMISSION");
}

std::string
hybridAccessAttributeForName(const ndn::Name& name, const ndn::Name& serviceName)
{
    const auto type = hybridMessageTypeForName(name);
    if (type == "REQUEST" || type == "SELECTION") {
        return makeAbeServiceAttribute(serviceName, "SERVICE");
    }
    return makeAbeServiceAttribute(serviceName, "PERMISSION");
}

ndn::Buffer
hybridAssociatedData(const ndn::Name& messageName,
                     const std::string& messageType,
                     const ndn::Name& requestId,
                     const ndn::Name& serviceName,
                     const ndn::Name& senderPrefix,
                     const std::string& keyId,
                     const std::string& epochId, bool invocationV3)
{
    const auto prefix = invocationV3 ? "NDNSF.Invocation.v3|" : "";
    const std::string text = prefix + messageName.toUri(ndn::name::UriFormat::CANONICAL) + "|" + messageType + "|" +
                             requestId.toUri(ndn::name::UriFormat::CANONICAL) + "|" + serviceName.toUri(ndn::name::UriFormat::CANONICAL) + "|" +
                             senderPrefix.toUri(ndn::name::UriFormat::CANONICAL) + "|" +
                             (invocationV3 ? keyId : hybridCompactKeyId(keyId)) + "|" + epochId;
    return ndn::Buffer(reinterpret_cast<const uint8_t*>(text.data()), text.size());
}

ndn::Buffer
secureStatusAssociatedData(const ndn::Name& dataName,
                           uint64_t version,
                           const std::string& statusHandle,
                           const ndn::Name& requesterIdentity,
                           const ndn::Name& providerIdentity,
                           uint64_t attempt,
                           const std::string& keyId,
                           const std::string& epochId)
{
    if (version != DeploymentControlMessage::VERSION ||
        !isValidOpaqueControlHandle(statusHandle)) {
        throw std::invalid_argument("invalid secure status associated-data binding");
    }
    const std::string text = dataName.toUri(ndn::name::UriFormat::CANONICAL) + "|SECURE-SELECTION-STATUS|" +
      std::to_string(version) + "|" + statusHandle + "|" +
      requesterIdentity.toUri(ndn::name::UriFormat::CANONICAL) + "|" + providerIdentity.toUri(ndn::name::UriFormat::CANONICAL) + "|" +
      std::to_string(attempt) + "|" + hybridCompactKeyId(keyId) + "|" + epochId;
    return ndn::Buffer(reinterpret_cast<const uint8_t*>(text.data()), text.size());
}

std::string
protectedBlobEnvelopeBindingError(const ProtectedBlobManifest& manifest,
                                  const ndn::Name& service,
                                  const HybridMessageEnvelope& envelope)
{
  if (!manifest.publicationNonce.empty() &&
      !std::equal(manifest.publicationNonce.begin(), manifest.publicationNonce.end(),
                  envelope.getNonce().begin(), envelope.getNonce().end()))
    return "manifest publication nonce mismatch";
  if (envelope.getEpochId() != manifest.protectionEpoch)
    return "manifest protection epoch mismatch";
  try {
    if (hybridCompactKeyId(manifest.keyIdentifier) != hybridCompactKeyId(envelope.getKeyId()))
      return "manifest key identifier mismatch";
    const auto matches = [&](ndn::name::UriFormat format) {
      const auto text = manifest.keyIdentifier + "|" + envelope.getEpochId() + "|" +
        service.toUri(format) + "|" + manifest.authorizationScope;
      return "sha256:" + wrappedCipherDigest(ndn::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(text.data()), text.size())) == manifest.keyReferenceId;
    };
    if (!matches(ndn::name::UriFormat::CANONICAL) && !matches(ndn::name::UriFormat::ALTERNATE))
      return "manifest key reference mismatch";
  }
  catch (const std::exception&) {
    return "manifest key identifier mismatch";
  }
  return {};
}

static bool
decryptProtectedBlob(const ndn::Name& dataPrefix, const ndn::Name& service,
                     const HybridMessageEnvelope& envelope, const ndn::Buffer& key,
                     ndn::Buffer& plaintext, bool& contentMismatch,
                     std::optional<std::uint64_t> expectedBytes,
                     const ProtectedBlobManifest* manifest)
{
  contentMismatch = false;
  const auto aadText = dataPrefix.toUri(ndn::name::UriFormat::CANONICAL) + "|" +
    envelope.getMessageType() + "|" + service.toUri(ndn::name::UriFormat::CANONICAL);
  const ndn::Buffer aad(aadText.begin(), aadText.end());
  if (!hybridAesGcmDecrypt(key, envelope, aad, plaintext)) {
    if (!plaintext.empty()) OPENSSL_cleanse(plaintext.data(), plaintext.size());
    plaintext.clear();
    return false;
  }
  ndn::util::Sha256 hash;
  hash.update(ndn::span<const std::uint8_t>(plaintext.data(), plaintext.size()));
  const auto digest = hash.computeDigest();
  const bool semantic = dataPrefix.size() >= 3 && dataPrefix[-3] == ndn::name::Component("rep");
  if (semantic) {
    contentMismatch = !manifest || manifest->dataPrefix != dataPrefix ||
      manifest->plaintextDigest.size() != digest->size() ||
      !std::equal(digest->begin(), digest->end(), manifest->plaintextDigest.begin());
  }
  else {
    contentMismatch = dataPrefix.size() < 4 ||
      dataPrefix[-4] != ndn::name::Component(ndn::span<const std::uint8_t>(
        digest->data(), digest->size()));
  }
  contentMismatch = contentMismatch || (expectedBytes && plaintext.size() != *expectedBytes);
  if (!contentMismatch) return true;
  if (!plaintext.empty()) OPENSSL_cleanse(plaintext.data(), plaintext.size());
  plaintext.clear();
  return false;
}

bool
decryptProtectedBlobPayload(const ndn::Name& dataPrefix, const ndn::Name& service,
                            const HybridMessageEnvelope& envelope, const ndn::Buffer& key,
                            ndn::Buffer& plaintext, bool& contentMismatch,
                            std::optional<std::uint64_t> expectedBytes)
{
  return decryptProtectedBlob(dataPrefix, service, envelope, key, plaintext, contentMismatch,
                              expectedBytes, nullptr);
}

bool
decryptProtectedBlobPayload(const ndn::Name& dataPrefix, const ndn::Name& service,
                            const HybridMessageEnvelope& envelope, const ndn::Buffer& key,
                            ndn::Buffer& plaintext, bool& contentMismatch,
                            const ProtectedBlobManifest& manifest)
{
  return decryptProtectedBlob(dataPrefix, service, envelope, key, plaintext, contentMismatch,
                              manifest.plaintextBytes, &manifest);
}

std::string
generateSecureStatusKeyHex()
{
    const auto key = randomBuffer(HybridMessageCrypto::MESSAGE_KEY_SIZE);
    return hexEncode(ndn::span<const uint8_t>(key.data(), key.size()));
}

ndn::Buffer
decodeSecureStatusKeyHex(const std::string& value)
{
    if (value.size() != HybridMessageCrypto::MESSAGE_KEY_SIZE * 2) {
        return {};
    }
    ndn::Buffer key(HybridMessageCrypto::MESSAGE_KEY_SIZE);
    for (size_t i = 0; i < key.size(); ++i) {
        const auto part = value.substr(i * 2, 2);
        char* end = nullptr;
        const auto byte = std::strtoul(part.c_str(), &end, 16);
        if (end == nullptr || *end != '\0' || byte > 255) return {};
        key[i] = static_cast<uint8_t>(byte);
    }
    return key;
}

std::string selectionGatedHex(ndn::span<const uint8_t> value) { return hexEncode(value); }

ndn::Buffer selectionGatedUnhex(const std::string& value)
{
    if (value.size() % 2 != 0) return {};
    ndn::Buffer result(value.size() / 2);
    for (size_t i = 0; i < result.size(); ++i) {
        const auto part = value.substr(i * 2, 2);
        char* end = nullptr;
        const auto byte = std::strtoul(part.c_str(), &end, 16);
        if (end == nullptr || *end != '\0' || byte > 255) return {};
        result[i] = static_cast<uint8_t>(byte);
    }
    return result;
}

ndn::Buffer selectionGatedInputAssociatedData(const ndn::Name& requester,
                                               const ndn::Name& serviceName,
                                               const ndn::Name& requestId)
{
    const std::string text = "NDNSF-SELECTION-GATED-INPUT-V1|" +
      requester.toUri(ndn::name::UriFormat::CANONICAL) + "|" + serviceName.toUri(ndn::name::UriFormat::CANONICAL) + "|" + requestId.toUri(ndn::name::UriFormat::CANONICAL);
    return ndn::Buffer(reinterpret_cast<const uint8_t*>(text.data()), text.size());
}

std::pair<EncryptedRequestInput, ndn::Buffer>
encryptSelectionGatedInput(const ndn::Name& requester, const ndn::Name& serviceName,
                           const ndn::Name& requestId,
                           ndn::span<const uint8_t> plaintext)
{
    if (plaintext.size() * 2 > DeploymentControlMessage::MAX_FIELD_VALUE)
        throw std::invalid_argument("SelectionGatedInputV1 inline input exceeds bound");
    const auto key = randomBuffer(HybridMessageCrypto::MESSAGE_KEY_SIZE);
    const auto aad = selectionGatedInputAssociatedData(requester, serviceName, requestId);
    const auto encrypted = hybridAesGcmEncrypt(key, plaintext, aad);
    uint8_t digest[SHA256_DIGEST_LENGTH];
    SHA256(aad.data(), aad.size(), digest);
    EncryptedRequestInput result;
    result.setField("schemaVersion", "1");
    result.setField("algorithm", "AES-256-GCM");
    result.setField("nonce", hexEncode(encrypted.nonce));
    result.setField("ciphertext", hexEncode(encrypted.ciphertext));
    result.setField("authTag", hexEncode(encrypted.tag));
    result.setField("aadDigest", hexEncode(ndn::span<const uint8_t>(digest, sizeof(digest))));
    return {result, key};
}

ndn::Buffer wrapSelectionGatedInputKey(const ndn::Buffer& key,
                                        ndn::span<const uint8_t> publicKeyBytes)
{
    ndn::security::transform::PublicKey publicKey;
    publicKey.loadPkcs8(publicKeyBytes);
    if (publicKey.getKeyType() != ndn::KeyType::RSA)
        throw std::invalid_argument("Selection input key recipient must be RSA");
    auto wrapped = publicKey.encrypt(key);
    return ndn::Buffer(wrapped->begin(), wrapped->end());
}

ndn::Buffer unwrapSelectionGatedInputKey(const ndn::Buffer& wrappedKey,
                                          const ndn::Name& recipientCertName,
                                          const ndn::security::KeyChain& keyChain)
{
    const auto keyName = ndn::security::extractKeyNameFromCertName(recipientCertName);
    auto plaintext = keyChain.getTpm().decrypt(wrappedKey, keyName);
    return plaintext ? ndn::Buffer(plaintext->begin(), plaintext->end()) : ndn::Buffer();
}

bool decryptSelectionGatedInput(const EncryptedRequestInput& encrypted,
                                const ndn::Buffer& key,
                                const ndn::Name& requester,
                                const ndn::Name& serviceName,
                                const ndn::Name& requestId,
                                ndn::Buffer& plaintext)
{
    if (!encrypted.hasField("algorithm") || encrypted.getField("algorithm") != "AES-256-GCM" ||
        !encrypted.hasField("nonce") || !encrypted.hasField("ciphertext") ||
        !encrypted.hasField("authTag") || !encrypted.hasField("aadDigest")) return false;
    const auto aad = selectionGatedInputAssociatedData(requester, serviceName, requestId);
    uint8_t digest[SHA256_DIGEST_LENGTH];
    SHA256(aad.data(), aad.size(), digest);
    if (encrypted.getField("aadDigest") !=
        hexEncode(ndn::span<const uint8_t>(digest, sizeof(digest)))) return false;
    HybridMessageEnvelope envelope;
    envelope.setNonce(selectionGatedUnhex(encrypted.getField("nonce")));
    envelope.setCipherText(selectionGatedUnhex(encrypted.getField("ciphertext")));
    envelope.setAuthTag(selectionGatedUnhex(encrypted.getField("authTag")));
    return hybridAesGcmDecrypt(key, envelope, aad, plaintext);
}

RecipientEncryptedAssignment
encryptRecipientAssignment(ndn::span<const uint8_t> plaintext,
                            ndn::span<const uint8_t> recipientPublicKey,
                            const ndn::Name& recipient,
                            const ndn::Name& recipientCertName,
                            ndn::span<const uint8_t> associatedData)
{
    if (plaintext.size() * 2 > DeploymentControlMessage::MAX_FIELD_VALUE)
        throw std::invalid_argument("recipient assignment exceeds inline bound");
    auto key = randomBuffer(HybridMessageCrypto::MESSAGE_KEY_SIZE);
    auto eraseKey = ndn::make_scope_exit([&] { OPENSSL_cleanse(key.data(), key.size()); });
    const auto encrypted = hybridAesGcmEncrypt(key, plaintext, associatedData);
    const auto wrapped = wrapSelectionGatedInputKey(key, recipientPublicKey);
    uint8_t aadDigest[SHA256_DIGEST_LENGTH];
    uint8_t payloadDigest[SHA256_DIGEST_LENGTH];
    SHA256(associatedData.data(), associatedData.size(), aadDigest);
    SHA256(plaintext.data(), plaintext.size(), payloadDigest);
    RecipientEncryptedAssignment result;
    result.setField("schemaVersion", "1");
    result.setField("algorithm", "RSA-WRAPPED-AES-256-GCM");
    result.setField("recipient", recipient.toUri(ndn::name::UriFormat::CANONICAL));
    result.setField("recipientCertName", recipientCertName.toUri(ndn::name::UriFormat::CANONICAL));
    result.setField("wrappedAssignmentKey", hexEncode(wrapped));
    result.setField("nonce", hexEncode(encrypted.nonce));
    result.setField("ciphertext", hexEncode(encrypted.ciphertext));
    result.setField("authTag", hexEncode(encrypted.tag));
    result.setField("aadDigest", hexEncode(
      ndn::span<const uint8_t>(aadDigest, sizeof(aadDigest))));
    result.setField("assignmentDigest", hexEncode(
      ndn::span<const uint8_t>(payloadDigest, sizeof(payloadDigest))));
    return result;
}

ndn::Buffer
recipientAssignmentAssociatedData(const ndn::Name& requester,
                                  const ndn::Name& provider,
                                  const ndn::Name& serviceName,
                                  const ndn::Name& requestId,
                                  const std::string& reservationId,
                                  const std::string& planDigest)
{
    const std::string text = "NDNSF-RECIPIENT-ASSIGNMENT-V1|" +
      requester.toUri(ndn::name::UriFormat::CANONICAL) + "|" + provider.toUri(ndn::name::UriFormat::CANONICAL) + "|" + serviceName.toUri(ndn::name::UriFormat::CANONICAL) +
      "|" + requestId.toUri(ndn::name::UriFormat::CANONICAL) + "|" + reservationId + "|" + planDigest;
    return ndn::Buffer(reinterpret_cast<const uint8_t*>(text.data()), text.size());
}

bool
decryptRecipientAssignment(const RecipientEncryptedAssignment& encrypted,
                           const ndn::Name& expectedRecipient,
                           const ndn::Name& expectedRecipientCertName,
                           const ndn::security::KeyChain& keyChain,
                           ndn::span<const uint8_t> associatedData,
                           ndn::Buffer& plaintext)
{
    if (!encrypted.hasField("algorithm") ||
        encrypted.getField("algorithm") != "RSA-WRAPPED-AES-256-GCM" ||
        !encrypted.hasField("recipient") ||
        encrypted.getField("recipient") != expectedRecipient.toUri(ndn::name::UriFormat::CANONICAL) ||
        !encrypted.hasField("recipientCertName") ||
        encrypted.getField("recipientCertName") != expectedRecipientCertName.toUri(ndn::name::UriFormat::CANONICAL) ||
        !encrypted.hasField("wrappedAssignmentKey") ||
        !encrypted.hasField("nonce") || !encrypted.hasField("ciphertext") ||
        !encrypted.hasField("authTag") || !encrypted.hasField("aadDigest") ||
        !encrypted.hasField("assignmentDigest")) return false;
    uint8_t aadDigest[SHA256_DIGEST_LENGTH];
    SHA256(associatedData.data(), associatedData.size(), aadDigest);
    if (encrypted.getField("aadDigest") != hexEncode(
          ndn::span<const uint8_t>(aadDigest, sizeof(aadDigest)))) return false;
    auto key = unwrapSelectionGatedInputKey(
      selectionGatedUnhex(encrypted.getField("wrappedAssignmentKey")),
      expectedRecipientCertName, keyChain);
    auto eraseKey = ndn::make_scope_exit([&] {
      if (!key.empty()) OPENSSL_cleanse(key.data(), key.size());
    });
    HybridMessageEnvelope envelope;
    envelope.setNonce(selectionGatedUnhex(encrypted.getField("nonce")));
    envelope.setCipherText(selectionGatedUnhex(encrypted.getField("ciphertext")));
    envelope.setAuthTag(selectionGatedUnhex(encrypted.getField("authTag")));
    if (!hybridAesGcmDecrypt(key, envelope, associatedData, plaintext)) return false;
    uint8_t payloadDigest[SHA256_DIGEST_LENGTH];
    SHA256(plaintext.data(), plaintext.size(), payloadDigest);
    if (encrypted.getField("assignmentDigest") == hexEncode(
          ndn::span<const uint8_t>(payloadDigest, sizeof(payloadDigest)))) return true;
    if (!plaintext.empty()) OPENSSL_cleanse(plaintext.data(), plaintext.size());
    plaintext.clear();
    return false;
}

} // namespace ndn_service_framework
