#ifndef NDN_SERVICE_FRAMEWORK_HYBRID_MESSAGE_CRYPTO_HPP
#define NDN_SERVICE_FRAMEWORK_HYBRID_MESSAGE_CRYPTO_HPP

#include "NDNSFMessages.hpp"
#include "common.hpp"

#include <nac-abe/common.hpp>
#include <nac-abe/cache-producer.hpp>

#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>

namespace ndn_service_framework {

struct ProtectedBlobManifest;

struct HybridAeadResult
{
    ndn::Buffer nonce;
    ndn::Buffer ciphertext;
    ndn::Buffer tag;
};

struct HybridMessageKey
{
    std::string keyId;
    std::string epochId;
    ndn::Name keyName;
    ndn::Buffer key;
    std::chrono::steady_clock::time_point createdAt;
    size_t uses = 0;
};

/** Face-owned dependencies for one inbound invocation. */
/** A fresh, uniformly random 128-bit token in canonical wire spelling. */
std::string makeOneTimeToken();

struct InvocationReceiver
{
  ndn::Face& face;
  ndn::nacabe::Consumer& consumer;
  std::shared_ptr<MessageValidator> signer;
  BoundedWorkerPool& pool;
  HybridCryptoCounters& counters;
  bool user;
  bool tokens;
  ndn::Name identity;
  ndn::Name parameters;
  std::string digest;
  std::function<bool()> current;
};

class HybridMessageCrypto
{
public:
    static constexpr size_t MESSAGE_KEY_SIZE = 32;
    static constexpr size_t NONCE_SIZE = 12;
    static constexpr size_t TAG_SIZE = 16;
    // Bound event-loop AES/TLV work; larger messages retain worker backpressure.
    static constexpr size_t INLINE_CRYPTO_MAX_BYTES = 4096;
    static constexpr size_t MAX_EPOCH_USES = 10000;
    static constexpr auto MAX_EPOCH_AGE = std::chrono::seconds(60);

    HybridMessageKey getOrCreateSendKey(const ndn::Name& serviceName,
                                        const ndn::Name& senderPrefix,
                                        const std::string& accessAttribute,
                                        const std::string& direction,
                                        HybridCryptoCounters& counters);

    HybridMessageKey getOrCreateStatusSendKey(const ndn::Name& requesterIdentity,
                                              const std::string& statusHandle,
                                              const std::string& recipientKeyId,
                                              HybridCryptoCounters& counters);

  /** Create one object key without retaining it in the shared send-key cache.
   * The caller owns its lifetime, wrapping and eventual secret erasure.
   */
  HybridMessageKey
  createIsolatedSendKey(const ndn::Name& serviceName, const ndn::Name& senderPrefix,
                        const std::string& accessAttribute, HybridCryptoCounters& counters);

    void cacheReceiveKey(const std::string& keyId,
                         const std::string& epochId,
                         const ndn::Buffer& key);

    // A nonempty invocation scope uses the full key identity. Other object
    // classes retain the compact identifier used by their existing wire format.
    void cacheReceiveKey(const ndn::Name& serviceName, const std::string& keyId,
                         const std::string& epochId, const ndn::Buffer& key,
                         const std::string& invocationScope = {});

    bool findReceiveKey(const std::string& keyId, ndn::Buffer& key,
                        HybridCryptoCounters& counters, const std::string& invocationScope = {});

    void beforeWrap(ndn::nacabe::CacheProducer& producer);
    /** Count one SDK attempt. Keep the ticket through both completion paths. */
    std::shared_ptr<void> beginUnwrap();
    void resetUnwrapCache();

    /** Pin a publication through encryption and the subsequent retrieval window. */
    std::shared_ptr<void> pinPublication(const std::string& keyId);
    std::shared_ptr<const ndn::Data> findOriginal(const ndn::Interest& interest);
    void stop();

    bool decryptInvocation(const InvocationReceiver& owner,
      const ndn::Name& name, const ndn::Block& block, const ndn::Name& producer,
      const ndn::Name& service, const ndn::Name& requestId,
      std::function<void(const ndn::Buffer&)> success, std::function<void(const std::string&)> error);


    void markSendKeyWrapped(const std::string& keyId);
    void cacheWrappedSendKey(const std::string& keyId,
                             const ndn::Buffer& wrappedKey);
    /** Cache wrapped key material with its service scope for revocation. */
    void cacheWrappedSendKey(const ndn::Name& serviceName,
                             const std::string& keyId,
                             const ndn::Buffer& wrappedKey);
    /** Retain original signed wrapper/CK packets before any publication. */
    void cacheWrappedSendPackets(const ndn::Name& service, const std::string& keyId, const ndn::Buffer& wrappedKey,
      const std::vector<std::shared_ptr<ndn::Data>>& content,
      const std::vector<std::shared_ptr<ndn::Data>>& contentKeys);
    /** Snapshot immutable originals without copying ciphertext or packet bodies. */
    std::vector<std::shared_ptr<const ndn::Data>>
    getWrappedOriginals(const std::string& keyId) const;

    bool getWrappedSendPackets(const std::string& keyId,
      std::vector<std::shared_ptr<ndn::Data>>& content,
      std::vector<std::shared_ptr<ndn::Data>>& contentKeys) const;

    bool getWrappedSendKey(const std::string& keyId,
                           ndn::Buffer& wrappedKey) const;
    bool shouldAttachWrappedKey(const std::string& keyId) const;

    /** Remove one scoped wrapped send-key entry after a failed publication. */
    bool eraseWrappedSendKey(const ndn::Name& serviceName, const std::string& keyId);
    bool retainWrappedSendKey(const ndn::Name& serviceName, const std::string& keyId);

    /**
     * Evict all service-scoped send/receive/wrapped key material.  Unknown
     * unscoped legacy entries are retained rather than over-invalidated.
     * Returns the number of scoped entries removed.
     */
    size_t invalidateService(const ndn::Name& serviceName);

private:
    /** Fetch or reuse the authenticated wrapper and check every original CK segment. */
    void unwrapInvocation(ndn::Face& face, ndn::security::Validator& validator,
                          ndn::nacabe::Consumer& consumer, const ndn::Name& producer,
                          const ndn::Name& locator, const std::string& policy,
                          const HybridMessageEnvelope& envelope,
                          std::function<bool(const ndn::Data&)> authorize,
                          std::function<bool()> current,
                          std::function<void(const ndn::Buffer&)> success,
                          std::function<void(const std::string&)> failure);

    struct CachedKey
    {
        ndn::Name serviceName;
        std::string epochId;
        ndn::Buffer key;
        std::chrono::steady_clock::time_point createdAt;
        size_t uses = 0;
    };

    static std::string makeScope(const ndn::Name& serviceName,
                                 const ndn::Name& senderPrefix,
                                 const std::string& accessAttribute,
                                 const std::string& direction);

    mutable std::mutex m_mutex;
    std::map<std::string, HybridMessageKey> m_sendKeys;
    std::map<std::string, ndn::Name> m_sendKeyServices;
    using ReceiveId = std::pair<std::string, std::string>;
    std::map<ReceiveId, CachedKey> m_receiveKeys;
    bool releaseWrappedKeyLocked(const ndn::Name& service, const std::string& id);
    static constexpr size_t MAX_SCOPES = 4096;
    size_t m_wrapCount = 0;
    struct UnwrapBatch;
    std::shared_ptr<UnwrapBatch> m_batch;
    std::shared_ptr<std::atomic_bool> m_live = std::make_shared<std::atomic_bool>(true);
    std::map<std::string, ndn::Buffer> m_wrappedSendKeysById;
    std::map<std::string, ndn::Name> m_wrappedSendKeyServices;
    std::map<std::string, std::size_t> m_wrappedSendKeyReferences;
    struct OriginalWrappedPackets {
        ndn::Name service;
        std::vector<std::shared_ptr<const ndn::Data>> content;
        std::vector<std::shared_ptr<const ndn::Data>> contentKeys;
        std::size_t wireBytes = 0;
        std::shared_ptr<std::chrono::steady_clock::time_point> publication;
    };
    std::map<std::string, OriginalWrappedPackets> m_wrappedSendPackets;
    std::size_t m_wrappedPacketBytes = 0;
    std::size_t m_wrappedPacketCount = 0;
    void expirePublicationsLocked(std::chrono::steady_clock::time_point now);
    std::chrono::steady_clock::time_point m_nextExpiry{};
    void eraseWrappedPacketsLocked(const std::string& keyId);
    std::set<std::string> m_wrappedSendKeys;
};

ndn::Name makeHybridMessageKeyName(const ndn::Name& serviceName,
                                   const ndn::Name& senderPrefix,
                                   const std::string& accessAttribute,
                                   const std::string& epochId);

/** Full producer-owned logical locator; final original objects append cipher digest and segment. */
ndn::Name makeHybridMessageKeyDataName(const ndn::Name& serviceName,
                                       const ndn::Name& senderPrefix,
                                       const std::string& accessAttribute,
                                       const std::string& epochId);

/** Return the 8-byte, hex-encoded key identifier carried by envelope v2. */
std::string hybridCompactKeyId(const std::string& keyId);

/** Prepare final original packets from an unpublished encrypted NAC wrapper.
 * The logical key identifier stays private; published object names bind cipher bytes. */
std::vector<std::shared_ptr<ndn::Data>> prepareHybridMessageKeyPackets(
  const ndn::Name& service, const ndn::Name& sender, const std::string& attribute,
  const std::string& epoch, ndn::span<const uint8_t> cipher,
  ndn::KeyChain& keyChain, const ndn::security::SigningInfo& signingInfo,
  ndn::time::milliseconds freshness, uint32_t contentType);

/** Original key material acquired and validated by the Core dependency owner.
 * These bytes alone confer no trust, permission or input admission. */
struct HybridMessageKeyOriginals
{
  std::vector<std::shared_ptr<const ndn::Data>> wrappedPackets;
  std::vector<std::shared_ptr<const ndn::Data>> ckPackets;
  std::shared_ptr<void> retention;
};

/** Apply the maintained wrapper geometry/commitment decoder to originals
 * already validated under the caller's trust, Producer and current fence. */
std::pair<ndn::Name, ndn::Block> decodeVerifiedHybridMessageKeyPackets(
  const ndn::Name& locator, const std::vector<std::shared_ptr<const ndn::Data>>& packets);
/** One asynchronous wrapper retrieval; admit the complete signed object and
 * cipher commitment before handing bytes to the existing NAC decryptor. */
void fetchHybridMessageKeyWrapper(
  ndn::Face& face, ndn::security::Validator& validator, const ndn::Name& expectedLocator,
  std::function<bool(const ndn::Data&)> authorizeProducer,
  std::function<void(const ndn::Name&, const ndn::Block&)> success,
  std::function<void(const std::string&)> failure);

/** Producer-bound retrieval with an operation lifetime fence. Cancellation
 * stops pending wrapper Interests and reports failure exactly once. */
void fetchHybridMessageKeyWrapper(
  ndn::Face& face, ndn::security::Validator& validator, const ndn::Name& expectedLocator,
  std::function<bool(const ndn::Data&)> authorizeProducer,
  std::function<void(const ndn::Name&, const ndn::Block&)> success,
  std::function<void(const std::string&)> failure,
  std::function<bool()> current);

/** Apply the wrapper admission above, then existing NAC decryption on the Face. */
void consumeHybridMessageKeyWrapper(
  ndn::Face& face, ndn::security::Validator& validator, ndn::nacabe::Consumer& consumer,
  const ndn::Name& locator, std::function<bool(const ndn::Data&)> authorizeProducer,
  std::function<void(const ndn::Buffer&)> success,
  std::function<void(const std::string&)> failure);

HybridAeadResult hybridAesGcmEncrypt(const ndn::Buffer& key,
                                     ndn::span<const uint8_t> plaintext,
                                     ndn::span<const uint8_t> associatedData);

HybridAeadResult hybridAesGcmEncryptWithNonce(
                                     const ndn::Buffer& key,
                                     ndn::span<const uint8_t> nonce,
                                     ndn::span<const uint8_t> plaintext,
                                     ndn::span<const uint8_t> associatedData);

/** Decrypt one AES-256-GCM ciphertext from explicit spans. */
bool hybridAesGcmDecrypt(const ndn::Buffer& key,
                         ndn::span<const uint8_t> nonce,
                         ndn::span<const uint8_t> ciphertext,
                         ndn::span<const uint8_t> authTag,
                         ndn::span<const uint8_t> associatedData,
                         ndn::Buffer& plaintext);

/** Envelope overload; delegates to the span primitive above. */
bool hybridAesGcmDecrypt(const ndn::Buffer& key,
                         const HybridMessageEnvelope& envelope,
                         ndn::span<const uint8_t> associatedData,
                         ndn::Buffer& plaintext);

/** Check the signed descriptor's epoch/key binding before obtaining a key.
 * Empty means admitted. Packet signature/Producer admission remains with the caller.
 */
std::string
protectedBlobEnvelopeBindingError(const ProtectedBlobManifest& manifest,
                                  const ndn::Name& service,
                                  const HybridMessageEnvelope& envelope);

/** Authenticate a producer-bound BLOB and its plaintext identity.
 * Use after envelope binding admission. Failure erases plaintext; contentMismatch
 * distinguishes a digest/size mismatch from failed AES authentication.
 */
bool
decryptProtectedBlobPayload(const ndn::Name& dataPrefix, const ndn::Name& service,
                            const HybridMessageEnvelope& envelope, const ndn::Buffer& key,
                            ndn::Buffer& plaintext, bool& contentMismatch,
                            std::optional<std::uint64_t> expectedBytes = std::nullopt);

/** Authenticate a BLOB whose exact signed manifest has already been admitted. */
bool
decryptProtectedBlobPayload(const ndn::Name& dataPrefix, const ndn::Name& service,
                            const HybridMessageEnvelope& envelope, const ndn::Buffer& key,
                            ndn::Buffer& plaintext, bool& contentMismatch,
                            const ProtectedBlobManifest& manifest);

std::string hybridMessageTypeForName(const ndn::Name& name);
std::string hybridMessageTypeForName(const ndn::Name& name,
                                    const ndn::Name& expectedActor);
/** OpenABE attribute spelling is independent of process URI display mode.
 * Only installed DSL-safe service spellings are admitted. */
/** Only the Authority derives role attributes from effective service grants. */
void addAbeRoleAttributes(std::set<std::string>& attributes, const ndn::Name& identity);

struct InvocationProtection
{
  std::string category;
  ndn::Name recipient;
  ndn::Name requestId;
  ndn::nacabe::Policy policy;
  std::string scope;
};

ndn::nacabe::Policy makeInvocationPolicy(const ndn::Name& name, const ndn::Name& service,
                                         const ndn::Name& producer);
InvocationProtection makeInvocationProtection(const ndn::Name& name, const ndn::Name& service,
                                               const ndn::Name& producer, const ndn::Name& parameters,
                                               const std::string& digest);

/** Role-specific BLOB scope, using the Selection recipient policy. */
InvocationProtection makeAssignmentProtection(const ndn::Name& user, const ndn::Name& provider,
    const ndn::Name& service, const ndn::Name& id, const std::string& role,
    uint64_t attempt, const std::string& contentDigest,
    const ndn::Name& parameters, const std::string& parameterDigest);

std::string makeAbeServiceAttribute(const ndn::Name& service,
                                    const std::string& kind);

std::string hybridAccessAttributeForName(const ndn::Name& name,
                                         const ndn::Name& serviceName);
std::string hybridAccessAttributeForName(const ndn::Name& name,
                                         const ndn::Name& serviceName,
                                         const ndn::Name& expectedActor);
bool matchesInvocationCk(const ndn::Name& name, const ndn::Name& producer,
                         const std::string& policy);
ndn::Buffer hybridAssociatedData(const ndn::Name& messageName,
                                 const std::string& messageType,
                                 const ndn::Name& requestId,
                                 const ndn::Name& serviceName,
                                 const ndn::Name& senderPrefix,
                                 const std::string& keyId,
                                 const std::string& epochId, bool invocationV3 = false);

ndn::Buffer secureStatusAssociatedData(const ndn::Name& dataName,
                                       uint64_t version,
                                       const std::string& statusHandle,
                                       const ndn::Name& requesterIdentity,
                                       const ndn::Name& providerIdentity,
                                       uint64_t attempt,
                                       const std::string& keyId,
                                       const std::string& epochId);

std::string generateSecureStatusKeyHex();
ndn::Buffer decodeSecureStatusKeyHex(const std::string& value);

std::string selectionGatedHex(ndn::span<const uint8_t> value);
ndn::Buffer selectionGatedUnhex(const std::string& value);
ndn::Buffer selectionGatedInputAssociatedData(
    const ndn::Name& requester, const ndn::Name& serviceName,
    const ndn::Name& requestId);
std::pair<EncryptedRequestInput, ndn::Buffer> encryptSelectionGatedInput(
    const ndn::Name& requester, const ndn::Name& serviceName,
    const ndn::Name& requestId, ndn::span<const uint8_t> plaintext);
ndn::Buffer wrapSelectionGatedInputKey(
    const ndn::Buffer& key, ndn::span<const uint8_t> recipientPublicKey);
ndn::Buffer unwrapSelectionGatedInputKey(
    const ndn::Buffer& wrappedKey, const ndn::Name& recipientCertName,
    const ndn::security::KeyChain& keyChain);
bool decryptSelectionGatedInput(
    const EncryptedRequestInput& encrypted, const ndn::Buffer& key,
    const ndn::Name& requester, const ndn::Name& serviceName,
    const ndn::Name& requestId, ndn::Buffer& plaintext);
RecipientEncryptedAssignment encryptRecipientAssignment(
    ndn::span<const uint8_t> plaintext,
    ndn::span<const uint8_t> recipientPublicKey,
    const ndn::Name& recipient, const ndn::Name& recipientCertName,
    ndn::span<const uint8_t> associatedData);
ndn::Buffer recipientAssignmentAssociatedData(
    const ndn::Name& requester, const ndn::Name& provider,
    const ndn::Name& serviceName, const ndn::Name& requestId,
    const std::string& reservationId, const std::string& planDigest);
bool decryptRecipientAssignment(
    const RecipientEncryptedAssignment& encrypted,
    const ndn::Name& expectedRecipient,
    const ndn::Name& expectedRecipientCertName,
    const ndn::security::KeyChain& keyChain,
    ndn::span<const uint8_t> associatedData,
    ndn::Buffer& plaintext);

} // namespace ndn_service_framework

#endif
