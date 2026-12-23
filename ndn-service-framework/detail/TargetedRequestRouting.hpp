#ifndef NDN_SERVICE_FRAMEWORK_DETAIL_TARGETED_REQUEST_ROUTING_HPP
#define NDN_SERVICE_FRAMEWORK_DETAIL_TARGETED_REQUEST_ROUTING_HPP

#include "canonical-name-uri.hpp"

#include <ndn-cxx/name.hpp>
#include <optional>
#include <string>
#include <string_view>

namespace ndn_service_framework::detail {

inline constexpr std::string_view TARGETED_REQUEST_ID_PREFIX = "NDNSF-TARGETED-V1:";
inline constexpr size_t MAX_TARGETED_REQUEST_ID_BYTES = 4096;

// Core-generated targeted IDs reserve this prefix. The one-component ID stays
// opaque to legacy V2 parsers and is bound by Data signatures and existing AAD.
inline ndn::Name makeTargetedRequestId(const ndn::Name& provider,
                                     const ndn::Name& freshId)
{
  if (provider.empty() || freshId.size() != 1)
    return freshId;
  const auto value = std::string(TARGETED_REQUEST_ID_PREFIX) +
                     provider.toUri(ndn::name::UriFormat::CANONICAL) + "|" +
                     freshId.toUri(ndn::name::UriFormat::CANONICAL);
  // Large or unusual legacy IDs keep their original processing path.
  if (value.size() > MAX_TARGETED_REQUEST_ID_BYTES)
    return freshId;
  return ndn::Name().append(value.begin(), value.end());
}

inline bool
hasTargetedPrefix(const ndn::Name& requestId)
{
  if (requestId.empty() || !requestId[0].isGeneric() ||
      requestId[0].value_size() < TARGETED_REQUEST_ID_PREFIX.size()) {
    return false;
  }
  return std::string_view(reinterpret_cast<const char*>(requestId[0].value()),
                          TARGETED_REQUEST_ID_PREFIX.size()) == TARGETED_REQUEST_ID_PREFIX;
}

inline std::optional<ndn::Name> targetedRequestProvider(const ndn::Name& requestId)
{
  if (requestId.size() != 1 || !hasTargetedPrefix(requestId) ||
      requestId[0].value_size() > MAX_TARGETED_REQUEST_ID_BYTES)
    return std::nullopt;
  const auto& component = requestId[0];
  const std::string_view value(reinterpret_cast<const char*>(component.value()),
                               component.value_size());
  const auto separator = value.find('|', TARGETED_REQUEST_ID_PREFIX.size());
  if (separator == std::string_view::npos)
    return std::nullopt;
  const auto start = TARGETED_REQUEST_ID_PREFIX.size();
  auto provider = parseCanonicalNameUri(value.substr(start, separator - start));
  if (!provider || provider->empty())
    return std::nullopt;
  const auto originalId = parseCanonicalNameUri(value.substr(separator + 1));
  if (!originalId || originalId->size() != 1)
    return std::nullopt;
  return provider;
}

} // namespace ndn_service_framework::detail

#endif
