#ifndef NDNSF_DI_DETAIL_PLACEMENT_HOST_MEMORY_HPP
#define NDNSF_DI_DETAIL_PLACEMENT_HOST_MEMORY_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"

#include <cstdint>
#include <limits>
#include <optional>

namespace ndnsf::di::detail {

/** Host memory a Provider advertises for one admitted V4 offer row.
 *
 * The value is the conservative intersection of the kernel-reported available
 * bytes and the operator-declared cap, matching the probe contract: a declared
 * cap can only lower what placement may admit, never raise it. Missing or
 * malformed rows return nullopt so the caller keeps its own policy for unknown
 * quantities instead of treating them as zero.
 */
inline std::optional<std::uint64_t>
advertisedHostMemoryBytes(const NativeJson& v4OfferRow)
{
  if (!v4OfferRow.is_object() || !v4OfferRow.contains("values"))
    return std::nullopt;
  const auto& values = v4OfferRow.at("values");
  if (!values.is_object() || !values.contains("resources"))
    return std::nullopt;
  const auto& resources = values.at("resources");
  if (!resources.is_object() || !resources.contains("host_available_memory_bytes"))
    return std::nullopt;
  const auto& available = resources.at("host_available_memory_bytes");
  if (!available.is_number_unsigned())
    return std::nullopt;
  auto bytes = available.get<std::uint64_t>();
  if (bytes == 0)
    return std::nullopt;
  if (resources.contains("limits")) {
    const auto& limits = resources.at("limits");
    if (limits.is_object() && limits.contains("host_memory_bytes")) {
      const auto& cap = limits.at("host_memory_bytes");
      if (cap.is_number_unsigned()) {
        const auto declared = cap.get<std::uint64_t>();
        if (declared != 0 && declared < bytes)
          bytes = declared;
      }
    }
  }
  return bytes;
}


/** Disk bytes a Provider advertises for staging one role's assembled artifact.
 *
 * Only the declared cap is provable: the probe cannot measure a directory's
 * free space on every node, so an undeclared cap leaves the quantity unknown
 * instead of assuming the host filesystem size. */
inline std::optional<std::uint64_t>
advertisedDiskBytes(const NativeJson& v4OfferRow)
{
  if (!v4OfferRow.is_object() || !v4OfferRow.contains("values"))
    return std::nullopt;
  const auto& values = v4OfferRow.at("values");
  if (!values.is_object() || !values.contains("resources"))
    return std::nullopt;
  const auto& resources = values.at("resources");
  if (!resources.is_object() || !resources.contains("limits"))
    return std::nullopt;
  const auto& limits = resources.at("limits");
  if (!limits.is_object() || !limits.contains("disk_bytes"))
    return std::nullopt;
  const auto& cap = limits.at("disk_bytes");
  if (!cap.is_number_unsigned())
    return std::nullopt;
  const auto bytes = cap.get<std::uint64_t>();
  return bytes == 0 ? std::nullopt : std::optional<std::uint64_t>(bytes);
}

/** Host bytes one role keeps resident while it assembles and runs. */
inline std::optional<std::uint64_t>
roleHostMemoryBytes(std::uint64_t maxSourceBytes, std::uint64_t maxAssembledBytes)
{
  if (maxSourceBytes == 0 && maxAssembledBytes == 0)
    return std::nullopt;
  if (maxSourceBytes > std::numeric_limits<std::uint64_t>::max() - maxAssembledBytes)
    return std::nullopt;
  return maxSourceBytes + maxAssembledBytes;
}

/** True when the advertised budget provably covers the role's host need.
 *
 * An unknown advertised budget is not a rejection: legacy offers predate the
 * resource row, and the design keeps their compatibility. A known budget below
 * the declared need is a hard rejection. */
inline bool
hostMemoryFits(const std::optional<std::uint64_t>& advertisedBytes,
               const std::optional<std::uint64_t>& neededBytes)
{
  if (!advertisedBytes || !neededBytes)
    return true;
  return *neededBytes <= *advertisedBytes;
}

} // namespace ndnsf::di::detail

#endif // NDNSF_DI_DETAIL_PLACEMENT_HOST_MEMORY_HPP
