#ifndef NDN_SERVICE_FRAMEWORK_PRODUCER_DATA_NAMING_HPP
#define NDN_SERVICE_FRAMEWORK_PRODUCER_DATA_NAMING_HPP

#include <ndn-cxx/name.hpp>
#include <ndn-cxx/util/span.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace ndn_service_framework {

struct ParsedProducerDataName {
  ndn::Name producer;
  std::string category;
  ndn::Name suffix;
  std::string nameSpace = "NDNSF";
};

enum class DataNameReadMode { StrictCanonical, AllowLegacyRead };

/** Tagged digest transcript. Kinds: NameWire=1, UTF8=2, UInt64=3,
 * Bytes=4, CanonicalJSON=5. JSON canonicalization belongs to its owner. */
struct NamingDigestField {
  std::uint16_t tag;
  std::uint8_t kind;
  std::vector<std::uint8_t> value;
};

/** Borrowed form of NamingDigestField. The value must stay valid only until the
 * digest call returns; the callee never retains the view. */
struct NamingDigestFieldView {
  std::uint16_t tag;
  std::uint8_t kind;
  ndn::span<const std::uint8_t> value;
};

using NamingDigestBytes = std::array<std::uint8_t, 32>;

ndn::Name makeProducerDataPrefix(const ndn::Name& producer,
                                const std::string& category);
/** Explicit business namespace; categories are validated independently of labels. */
ndn::Name makeProducerDataPrefix(const ndn::Name& producer,
                                const std::string& nameSpace,
                                const std::string& category);
/** One Generic component. Preserve UTF-8 characters when shortening to 64 bytes.
 * The owner MUST also bind the complete original label in its semantic identity. */
ndn::name::Component makeNamingLabelComponent(const std::string& fullLabel);
ndn::name::Component makePublicNamingLabelComponent(const std::string& label);
/** Recognize the component shape before the full label is available. */
bool isNamingLabelComponent(const ndn::name::Component& component);
bool matchesNamingLabelComponent(const ndn::name::Component& component,
                                 const std::string& fullLabel);
ndn::name::Component makeNamingDigestComponent(const std::string& sha256Hex);
ndn::name::Component makeNamingDecimalComponent(std::uint64_t value);
std::string computeNamingDigest(const std::string& domain,
                               const std::vector<NamingDigestField>& orderedFields);
/** Raw SHA-256 result for already-borrowed fields. Validation, transcript order and
 * digesting are the same implementation used by computeNamingDigest(). */
NamingDigestBytes computeNamingDigestBytes(
  const std::string& domain,
  ndn::span<const NamingDigestFieldView> orderedFields);
ndn::name::Component makeReversibleNameComponent(const ndn::Name& name);
std::optional<ndn::Name> parseReversibleNameComponent(const ndn::name::Component& component);
/** expectedProducer must come from trusted context. This parses the envelope;
 * the owner must validate the category's suffix and signer authorization. */
std::optional<ParsedProducerDataName> parseProducerDataName(
  const ndn::Name& name, const ndn::Name& expectedProducer);
inline constexpr std::size_t MAX_NAMING_WIRE_BYTES = 1024;

/** Apply the same budget to a complete Name TLV sized before construction. */
void checkNamingWireSize(std::size_t wireBytes, std::size_t maximum = MAX_NAMING_WIRE_BYTES);
void checkNamingNameSize(const ndn::Name& name,
                         std::size_t maxNameWireBytes = MAX_NAMING_WIRE_BYTES);

/** For independent RPC replies only; paper invocation messages retain utils.hpp builders. */
ndn::Name makeProducerRpcName(const ndn::Name& replyProducer,
                              const std::string& operation,
                              const std::string& callIdentityDigest,
                              const std::string& queryNonce);

} // namespace ndn_service_framework
#endif
