#ifndef NDN_SERVICE_FRAMEWORK_DETAIL_CANONICAL_NAME_URI_HPP
#define NDN_SERVICE_FRAMEWORK_DETAIL_CANONICAL_NAME_URI_HPP

#include <ndn-cxx/name.hpp>

#include <optional>
#include <string_view>

namespace ndn_service_framework::detail {

/** Read canonical generic components directly. Delegate escaping, dot-only
 *  components and typed names to ndn-cxx with an exact round-trip check.
 */
inline std::optional<ndn::Name>
parseCanonicalNameUri(std::string_view uri)
{
  if (uri.empty() || uri.front() != '/')
    return std::nullopt;

  ndn::Name name;
  auto rest = uri;
  while (rest.substr(0, 3) == "/8=") {
    const auto end = rest.find('/', 3);
    const auto value = rest.substr(3, end - 3);
    bool literal = true;
    bool allDots = true;
    for (char c : value) {
      if (c == '.')
        continue;
      allDots = false;
      if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '~')) {
        literal = false;
        break;
      }
    }
    if (!literal || allDots)
      break;
    name.append(ndn::name::Component(value));
    if (end == std::string_view::npos)
      return name;
    rest.remove_prefix(end);
  }
  try {
    ndn::Name parsed(uri);
    if (parsed.toUri(ndn::name::UriFormat::CANONICAL) == uri)
      return parsed;
  }
  catch (const ndn::Name::Error&) {
  }
  return std::nullopt;
}

} // namespace ndn_service_framework::detail

#endif
