#ifndef NDN_SERVICE_FRAMEWORK_REQUEST_CONFIDENTIALITY_HPP
#define NDN_SERVICE_FRAMEWORK_REQUEST_CONFIDENTIALITY_HPP

#include "ControllerVersion.hpp"
#include "HybridMessageCrypto.hpp"
#include "segment-manifest.hpp"

#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace ndn_service_framework {

inline constexpr std::uint64_t MAX_REQUEST_RESPONSE_BYTES = 512ULL << 20;
inline constexpr std::uint64_t MAX_REQUEST_RESPONSE_PACKET_FILE_BYTES = 1ULL << 30;
inline constexpr std::uint64_t REQUEST_RESPONSE_PACKET_FILE_CHARGE =
    ndn::MAX_NDN_PACKET_SIZE + 2 * sizeof(std::uint64_t);
inline constexpr std::uint64_t MAX_REQUEST_RESPONSE_SEGMENTS =
    MAX_REQUEST_RESPONSE_PACKET_FILE_BYTES / REQUEST_RESPONSE_PACKET_FILE_CHARGE;
inline constexpr auto REQUEST_SCOPED_RESPONSE_FETCH_TIMEOUT = std::chrono::seconds(30);
/** A progressing signed response extends its fetch deadline by one window.
 *
 * The fetch may keep renewing while segments keep arriving, but never past the
 * absolute hard limit below. The Provider must retain the response originals
 * for the same total budget so a renewing Requester cannot outlive them. */
inline constexpr auto REQUEST_RESPONSE_FETCH_RENEW_WINDOW = std::chrono::seconds(10);
inline constexpr auto REQUEST_RESPONSE_FETCH_RENEW_TOTAL = std::chrono::seconds(600);

/** Decide the fetch deadline after one progress observation.
 *
 * The deadline is extended to one renewal window in the future whenever the
 * remaining time is shorter than that window, so a slow but progressing fetch
 * cannot be failed between two renewal checkpoints. It is never moved
 * backwards, never beyond the absolute hard limit and never beyond the
 * invocation key expiry (when known).
 */
std::int64_t
renewRequestResponseFetchDeadline(std::int64_t nowMs, std::int64_t deadlineMs,
                                  std::int64_t hardDeadlineMs, std::int64_t keyExpiresAtMs,
                                  std::int64_t renewalWindowMs) noexcept;

/** Bound reception of a signed response whose manifest groups are fetched in order. */
std::chrono::seconds
getRequestResponseManifestFetchTimeout(uint32_t sourceSegments) noexcept;

/** Canonical, non-secret binding for one request attempt or stream event. */
struct RequestSecurityBinding
{
  static constexpr uint32_t TYPE = 0xF810;

  ndn::Name serviceName;
  ndn::Name requestId;
  uint64_t attempt = 0;
  ControllerVersion controllerVersion;
  ndn::Name userEncryptionCertName;
  std::string userEncryptionCertDigest;
  ndn::Name providerEncryptionCertName;
  std::string providerEncryptionCertDigest;
  std::string selectionDigest;
  ndn::Name inputDataName;
  std::string segmentOrEventId;

  // V3 derives these facts locally from the authenticated invocation. They
  // cannot be serialized in a V1 SelectionKeyEnvelope.
  struct InvocationObject
  {
    ndn::Name user;
    ndn::Name provider; // Empty for input shared by all selected recipients.
    std::string tokenDigest;
    std::string keyDigest;
  };
  std::optional<InvocationObject> object;

  bool isValid() const;
  bool isValidContentBinding() const;
  ndn::Block wireEncode() const;
  bool wireDecode(const ndn::Block& block);
  ndn::Buffer canonicalAad() const;
  std::string digestHex() const;
};

/** Fresh independent symmetric key for one immutable input or result. */
ndn::Buffer generateInvocationObjectKey();

RequestSecurityBinding
bindInvocationObject(const ndn::Name& user, const ndn::Name& provider,
                     const ndn::Name& service, const ndn::Name& requestId,
                     const ControllerVersion& version, const std::string& userToken,
                     uint64_t attempt, const ndn::Buffer& key);

ndn::Name
makeInvocationResultName(const RequestSecurityBinding& binding, bool manifest, uint64_t version);

struct LargeDataReference;

/** Canonical partition and root scope for a request-scoped response. */
struct RequestResponseManifestGroup
{
  SegmentManifestScope scope;
  uint32_t firstSegment;
  uint32_t sourceCount;
};

std::optional<RequestResponseManifestGroup>
getRequestResponseManifestGroup(const LargeDataReference& reference,
                                const RequestSecurityBinding& binding, uint32_t group);

/** Fresh request-scoped keys.  The Provider consumes the bundle once. */
struct RequestKeyBundle
{
  ndn::Buffer inputKey;
  ndn::Buffer responseKey;
  std::string keyId;
  uint64_t createdAtMs = 0;
  uint64_t expiresAtMs = 0;
  bool consumed = false;

  bool isValid(uint64_t nowMs) const;
  bool hasActiveInput(uint64_t nowMs) const;
  bool hasActiveResponse(uint64_t nowMs) const;
  void zeroize() noexcept;
};

/** RSA-OAEP encrypted key bundle bound to one selected Provider. */
/** N5 `<RepresentationId>` of one request-scoped input.
 *
 * Only facts both sides hold before publication take part: user identity, service, request, attempt, controller
 * version, the complete Provider name, both encryption certificate names/digests and the selection digest. The
 * plaintext digest is bound by the protected envelope instead, because the Provider rebuilds this name before it
 * fetches or decrypts, and `binding.inputDataName` is excluded because the name itself is being computed.
 */
std::string computeRequestInputRepresentationId(const RequestSecurityBinding& binding,
                                                const struct RequestInputOwner& owner,
                                                const std::string& publicRequestId = {});

/** Identity of the receiving Provider and the publishing User; the complete Provider prefix is part of the name. */
struct RequestInputOwner
{
  ndn::Name user;
  ndn::Name provider;
};

/** N5 request-scoped input prefix:
 *  `<User>/NDNSF-DI/input/request/<RequestId>/attempt/<A>/recipient/NameComponent(<Provider>)/rep/<R>/v=<V>`.
 *  V1 reserves the exact name for a single input or for the signed segment index. */
ndn::Name makeRequestScopedInputName(const RequestInputOwner& owner,
                                     const RequestSecurityBinding& binding,
                                     const std::string& publicRequestId = {},
                                     bool manifestRequired = false);

constexpr size_t REQUEST_INPUT_CHUNK_BYTES = 4096;
constexpr size_t MAX_REQUEST_INPUT_BYTES =
  REQUEST_INPUT_CHUNK_BYTES * SegmentManifestVerifier::MAX_SOURCE_PACKETS;
constexpr size_t MAX_REQUEST_INPUT_MANIFEST_WIRE_BYTES = 32 * 1024 * 1024;

SegmentManifestScope
getRequestInputManifestScope(const RequestSecurityBinding& binding, const ndn::Name& requester);

struct SelectionKeyEnvelope
{
  static constexpr uint32_t TYPE = 0xF830;

  RequestSecurityBinding binding;
  // Compact wire carries only this digest; unwrap derives the complete binding.
  ndn::Buffer bindingDigest;
  std::string envelopeAlgorithm = "RSA-OAEP-SHA256";
  ndn::Buffer wrappedKeys;
  uint64_t createdAtMs = 0;
  uint64_t expiresAtMs = 0;

  bool isValid(uint64_t nowMs) const;
  void useCompactBinding();
  bool isCompact() const { return !bindingDigest.empty(); }
  ndn::Block wireEncode() const;
  bool wireDecode(const ndn::Block& block);
};

/** AES-256-GCM ciphertext and its canonical binding digest. */
struct AeadEnvelope
{
  static constexpr uint32_t TYPE = 0xF820;

  std::string algorithm = "AES-256-GCM";
  std::string keyId;
  ndn::Buffer nonce;
  ndn::Buffer ciphertext;
  ndn::Buffer tag;
  ndn::Buffer aadDigest;
  std::string segmentOrEventId;

  bool isValid() const;
  ndn::Block wireEncode() const;
  bool wireDecode(const ndn::Block& block);
};

enum class RequestCryptoFailure
{
  NONE,
  INVALID_BINDING,
  INVALID_KEY_BUNDLE,
  EXPIRED_KEY,
  WRONG_KEY_ID,
  INVALID_ENVELOPE,
  AUTHENTICATION_FAILED,
  NONCE_REUSE,
  WRONG_RECIPIENT,
};

const char* requestCryptoFailureName(RequestCryptoFailure failure) noexcept;

RequestKeyBundle generateRequestKeyBundle(uint64_t nowMs, uint64_t expiresAtMs);

SelectionKeyEnvelope wrapSelectionKeyEnvelope(
  const RequestKeyBundle& keys,
  const RequestSecurityBinding& binding,
  ndn::span<const uint8_t> recipientPublicKey,
  uint64_t nowMs);

bool unwrapSelectionKeyEnvelope(
  const SelectionKeyEnvelope& envelope,
  const RequestSecurityBinding& expectedBinding,
  const ndn::Name& recipientCertificateName,
  const ndn::security::KeyChain& keyChain,
  uint64_t nowMs,
  RequestKeyBundle& keys,
  RequestCryptoFailure* failure = nullptr);

AeadEnvelope encryptRequestContent(
  const ndn::Buffer& key,
  const std::string& keyId,
  const RequestSecurityBinding& binding,
  ndn::span<const uint8_t> plaintext);

bool decryptRequestContent(
  const ndn::Buffer& key,
  const std::string& expectedKeyId,
  const RequestSecurityBinding& binding,
  const AeadEnvelope& envelope,
  ndn::Buffer& plaintext,
  RequestCryptoFailure* failure = nullptr);

/** Bounded per-invocation nonce replay registry. */
class NonceRegistry
{
public:
  static constexpr size_t NONCE_SIZE = HybridMessageCrypto::NONCE_SIZE;

  bool reserve(const std::string& keyId,
               ndn::span<const uint8_t> nonce,
               std::chrono::steady_clock::time_point expiresAt);
  bool reserve(const std::string& keyId,
               ndn::span<const uint8_t> nonce,
               std::chrono::milliseconds lifetime);
  /** Atomically reserve a group of authenticated nonces for one key. */
  bool reserveBatch(const std::string& keyId,
                    const std::vector<ndn::Buffer>& nonces,
                    std::chrono::milliseconds lifetime);
  void invalidate(const std::string& keyId);
  void clearExpired(std::chrono::steady_clock::time_point now =
                    std::chrono::steady_clock::now());
  size_t size() const;

private:
  struct Entry
  {
    std::set<std::string> nonces;
    std::chrono::steady_clock::time_point expiresAt;
  };

  static std::string nonceKey(ndn::span<const uint8_t> nonce);
  mutable std::mutex m_mutex;
  std::map<std::string, Entry> m_entries;
};

} // namespace ndn_service_framework

#endif // NDN_SERVICE_FRAMEWORK_REQUEST_CONFIDENTIALITY_HPP
