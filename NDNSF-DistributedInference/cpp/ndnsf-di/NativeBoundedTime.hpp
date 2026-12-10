#ifndef NDNSF_DI_NATIVE_BOUNDED_TIME_HPP
#define NDNSF_DI_NATIVE_BOUNDED_TIME_HPP

#include <algorithm>
#include <cstdint>
#include <cstdlib>

namespace ndnsf::di {

/** Operator-configured ceiling for local experiment budgets.
 *
 * The default keeps the historical one-hour grant/assembly bound. A local
 * deployment may raise it explicitly with NDNSF_DI_MAX_GRANT_TTL_MS; the
 * value stays clamped to one day so a misconfiguration cannot create an
 * unbounded lease.
 */
inline std::uint64_t
nativeMaxGrantTtlMs()
{
  constexpr std::uint64_t DEFAULT_MS = 3600000;
  constexpr std::uint64_t HARD_MAX_MS = 86400000;
  const char* raw = std::getenv("NDNSF_DI_MAX_GRANT_TTL_MS");
  if (raw == nullptr || *raw == '\0')
    return DEFAULT_MS;
  char* end = nullptr;
  const auto value = std::strtoull(raw, &end, 10);
  if (end == raw || *end != '\0' || value == 0)
    return DEFAULT_MS;
  return std::min<std::uint64_t>(value, HARD_MAX_MS);
}

} // namespace ndnsf::di

#endif // NDNSF_DI_NATIVE_BOUNDED_TIME_HPP
