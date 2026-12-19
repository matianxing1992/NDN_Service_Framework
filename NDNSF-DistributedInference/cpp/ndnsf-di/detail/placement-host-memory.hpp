#ifndef NDNSF_DI_DETAIL_PLACEMENT_HOST_MEMORY_HPP
#define NDNSF_DI_DETAIL_PLACEMENT_HOST_MEMORY_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string_view>

namespace ndnsf::di::detail {

inline constexpr int ONNX_RUNTIME_ROLE_THREADS = 1;

/** CPU sessions run sequentially within a role. Charge concurrent roles separately. */
inline std::uint64_t
roleCpuMillicores(std::string_view backend, std::uint32_t threads = ONNX_RUNTIME_ROLE_THREADS)
{
  if (backend == "llama-server-cpu" || backend == "onnxruntime-cuda") return 1000U;
  if (backend != "onnxruntime" && backend != "onnxruntime-cpu") return 0U;
  if (!threads || threads > 4096)
    throw std::invalid_argument("invalid ONNX CPU thread budget");
  return 1000ULL * threads;
}

/** Effective CPU allocation reported in a signed V4 offer. */
inline std::optional<std::uint64_t>
advertisedCpuMillicores(const NativeJson& v4OfferRow)
{
  const NativeJson::json_pointer path("/values/resources/limits/cpu_millicores");
  if (!v4OfferRow.contains(path))
    return std::nullopt;
  const auto& value = v4OfferRow.at(path);
  if (!value.is_number_unsigned() || value.get<std::uint64_t>() == 0)
    return std::nullopt;
  return value.get<std::uint64_t>();
}

/** Host memory a Provider advertises for one admitted V4 offer row.
 *
 * The value is the conservative intersection of the kernel-reported available
 * bytes and the operator-declared cap, matching the probe contract: a declared
 * cap can only lower what placement may admit, never raise it. Missing or
 * malformed rows return nullopt so the caller keeps its own policy for unknown
 * quantities instead of treating them as zero.
 */
inline std::optional<std::uint64_t>
advertisedHostMemoryBytes(const NativeJson& v4OfferRow, std::uint64_t residentBytes = 0)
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
  // A validated resource row has a positive total. A measured zero
  // means the Provider has no memory headroom.
  if (bytes == 0 && resources.value("host_total_memory_bytes", std::uint64_t{0}) == 0)
    return std::nullopt;
  // For one exact loaded role, account for its private pages already absent
  // from MemAvailable. The operator's limit still covers the entire role.
  if (residentBytes != 0 && bytes != 0) {
    const auto total = resources.find("host_total_memory_bytes");
    if (total != resources.end() && total->is_number_unsigned()) {
      const auto physical = total->get<std::uint64_t>();
      if (bytes <= physical && residentBytes <= physical - bytes)
        bytes += residentBytes;
    }
  }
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


/** Staging capacity is the intersection of filesystem headroom and operator budget. */
inline std::optional<std::uint64_t>
advertisedDiskBytes(const NativeJson& v4OfferRow)
{
  if (!v4OfferRow.is_object() || !v4OfferRow.contains("values"))
    return std::nullopt;
  const auto& values = v4OfferRow.at("values");
  if (!values.is_object() || !values.contains("resources"))
    return std::nullopt;
  const auto& resources = values.at("resources");
  if (!resources.is_object())
    return std::nullopt;
  std::optional<std::uint64_t> available;
  const auto measured = resources.find("staging_available_bytes");
  if (measured != resources.end() && measured->is_number_unsigned())
    available = measured->get<std::uint64_t>();
  const auto limits = resources.find("limits");
  if (limits != resources.end() && limits->is_object()) {
    const auto cap = limits->find("disk_bytes");
    if (cap != limits->end() && cap->is_number_unsigned()) {
      const auto bytes = cap->get<std::uint64_t>();
      if (bytes != 0 && (!available || bytes < *available))
        available = bytes;
    }
  }
  return available;
}

/** One role's larger host peak across material assembly and backend execution.
 * Material assembly finishes before the runner is created. The same execution
 * budget belongs to host RAM for CPU and device memory for CUDA. */
inline std::optional<std::uint64_t>
roleHostMemoryBytes(std::uint64_t maxSourceBytes, std::uint64_t maxAssembledBytes,
                    std::string_view backend, std::uint64_t runtimeMemoryMiB)
{
  constexpr auto max = std::numeric_limits<std::uint64_t>::max();
  constexpr std::uint64_t mib = 1024 * 1024;
  if (maxSourceBytes > max - maxAssembledBytes)
    return std::nullopt;
  const auto assembly = maxSourceBytes + maxAssembledBytes;
  const bool cpu = backend == "cpu" ||
    (backend.size() > 4 && backend.substr(backend.size() - 4) == "-cpu");
  if (!cpu)
    return assembly;
  if (runtimeMemoryMiB > max / mib)
    return std::nullopt;
  return std::max(assembly, runtimeMemoryMiB * mib);
}

} // namespace ndnsf::di::detail

#endif // NDNSF_DI_DETAIL_PLACEMENT_HOST_MEMORY_HPP
