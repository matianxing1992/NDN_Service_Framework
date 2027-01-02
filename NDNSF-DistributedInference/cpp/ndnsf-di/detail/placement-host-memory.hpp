#ifndef NDNSF_DI_DETAIL_PLACEMENT_HOST_MEMORY_HPP
#define NDNSF_DI_DETAIL_PLACEMENT_HOST_MEMORY_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string_view>

namespace ndnsf::di::detail {

inline constexpr int ONNX_RUNTIME_ROLE_THREADS = 1;

/** Per-role assembly headroom applied to the exact consumed initializer bytes.
 * Native canonical material assembly retains selected payloads, the initializer
 * copy and two serialized role-graph buffers at once; measured peaks for
 * Qwen3-0.6B roles at k=1,10,14,27,28 stay below 1.33x consumed bytes. The
 * factor leaves room for manifest/receipt/node payload overhead and protobuf
 * framing. Locked by the k=1,10,14,27,28 assembler gate. */
inline constexpr double ASSEMBLY_HEADROOM_FACTOR = 1.45;
/** Fixed margin for the authenticated material manifest/receipt parse
 * reservation and graph template payloads. */
inline constexpr std::uint64_t PARSE_AND_GRAPH_MARGIN_BYTES = 32ULL << 20;
/** Smallest per-role assembled ceiling, so an empty or tiny role never
 * receives a zero or degenerate working-set budget. */
inline constexpr std::uint64_t MIN_STAGE_ASSEMBLED_BYTES = 64ULL << 20;
/** Weight of the measured cgroup CPU throttling ratio in the quota scale. */
inline constexpr double CPU_THROTTLE_SCALE = 0.5;

/** Preserve proposal order when summing the same stage costs rounds differently. */
inline bool
equivalentPlacementCost(double a, double b)
{
  const auto scale = std::max({1.0, std::abs(a), std::abs(b)});
  return std::isfinite(scale) &&
         std::abs(a - b) <= 8 * std::numeric_limits<double>::epsilon() * scale;
}

/** One prefill produces the first token. Only later tokens require decoding.
 * The caller supplies CPU-adjusted times for the proposed role. */
inline double
calibratedQueueWait(double prefillMs, double decodeMs, std::uint64_t generatedTokens,
                    std::uint64_t depth, std::uint64_t workers)
{
  return (prefillMs + decodeMs * static_cast<double>(generatedTokens - 1)) *
         static_cast<double>(depth) / static_cast<double>(std::max<std::uint64_t>(1, workers));
}

/** Deterministic host-residency state of one role on its Provider. Warm states
 * only lower the preparation-time cost; hard capacity and leases always use the
 * COLD charge. */
enum class RoleResidencyTier
{
  COLD,
  ASSEMBLED,
  EXACT_LOADED
};

/** Deterministic cold-capacity charge of one role, shared by placement,
 * validation, the lease proof and the Provider recheck. */
struct RoleHostMemoryBreakdown
{
  std::uint64_t assemblyBytes = 0;
  std::uint64_t runtimeBytes = 0;
  std::uint64_t hostBytes = 0;
  std::uint64_t stagingBytes = 0;
};

/** Effective CPU scale for a Provider: the admitted thread/quota intersection
 * reduced by the measured cgroup throttling ratio. */
inline double
effectiveCpuQuotaScale(std::uint64_t threads, std::uint64_t cpuMillicores,
                       double throttledRatio)
{
  if (!threads || threads > 4096 || cpuMillicores == 0 ||
      !std::isfinite(throttledRatio) || throttledRatio < 0.0 || throttledRatio > 1.0)
    throw std::invalid_argument("invalid effective CPU quota inputs");
  const double quota = std::min(static_cast<double>(threads),
                                static_cast<double>(cpuMillicores) / 1000.0);
  return quota * (1.0 - CPU_THROTTLE_SCALE * throttledRatio);
}

/** Per-role assembled ceiling with the C11 safety margin:
 * clamp(max(ceil(consumed * headroom) + margin, runtimePeak), minStage, profileMax).
 * The profile ceiling always wins, so a legacy catalog keeps its historical
 * bound and a training or native-merge role that does not compute consumed
 * bytes never calls this helper. */
inline std::uint64_t
roleMaxAssembledBytes(std::uint64_t consumedBytes, std::uint64_t runtimePeakBytes,
                      std::uint64_t profileMaxBytes)
{
  constexpr auto max = std::numeric_limits<std::uint64_t>::max();
  // ceil(consumed * 145 / 100) = ceil(consumed * 29 / 20), overflow checked.
  constexpr std::uint64_t numerator = 29;
  constexpr std::uint64_t denominator = 20;
  if (consumedBytes > max / numerator)
    throw std::overflow_error("role assembly headroom overflows uint64");
  const auto scaled = (consumedBytes * numerator + denominator - 1) / denominator;
  if (scaled > max - PARSE_AND_GRAPH_MARGIN_BYTES)
    throw std::overflow_error("role assembly margin overflows uint64");
  const auto assembly = std::max(scaled + PARSE_AND_GRAPH_MARGIN_BYTES, runtimePeakBytes);
  const auto bounded = std::min(profileMaxBytes, std::max(MIN_STAGE_ASSEMBLED_BYTES, assembly));
  if (bounded == 0)
    throw std::invalid_argument("role assembled profile ceiling is zero");
  return bounded;
}

inline bool
isCudaBackend(std::string_view backend)
{
  return backend.size() > 5 && backend.substr(backend.size() - 5) == "-cuda";
}

/** CPU sessions run sequentially within a role. Charge concurrent roles separately. */
inline std::uint64_t
roleCpuMillicores(std::string_view backend, std::uint32_t threads = ONNX_RUNTIME_ROLE_THREADS)
{
  if (backend == "llama-server-cpu" || backend == "onnxruntime-cuda" ||
      (backend.substr(0, 5) == "gguf-" && isCudaBackend(backend)))
    return 1000U;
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

/** One role's deterministic cold-capacity charge. Material assembly finishes
 * before the runner is created, so the larger of the assembly working set and
 * the runtime memory budget is charged to host RAM. Staging always carries the
 * assembled working set, because a Provider stages the materialized role
 * before it creates its session. Warm residency never lowers this charge; it
 * only affects preparation time. */
inline std::optional<RoleHostMemoryBreakdown>
roleHostMemoryCharge(std::uint64_t maxSourceBytes, std::uint64_t maxAssembledBytes,
                     std::string_view backend, std::uint64_t runtimeMemoryMiB)
{
  constexpr auto max = std::numeric_limits<std::uint64_t>::max();
  constexpr std::uint64_t mib = 1024 * 1024;
  if (maxSourceBytes > max - maxAssembledBytes)
    return std::nullopt;
  RoleHostMemoryBreakdown result;
  result.assemblyBytes = maxSourceBytes + maxAssembledBytes;
  result.stagingBytes = maxAssembledBytes;
  const bool cpu = backend == "cpu" ||
    (backend.size() > 4 && backend.substr(backend.size() - 4) == "-cpu");
  result.runtimeBytes = 0;
  if (cpu) {
    if (runtimeMemoryMiB > max / mib)
      return std::nullopt;
    result.runtimeBytes = runtimeMemoryMiB * mib;
  }
  result.hostBytes = std::max(result.assemblyBytes, result.runtimeBytes);
  return result;
}

/** One role's larger host peak across material assembly and backend execution.
 * Material assembly finishes before the runner is created. The same execution
 * budget belongs to host RAM for CPU and device memory for CUDA. */
inline std::optional<std::uint64_t>
roleHostMemoryBytes(std::uint64_t maxSourceBytes, std::uint64_t maxAssembledBytes,
                    std::string_view backend, std::uint64_t runtimeMemoryMiB)
{
  const auto charge = roleHostMemoryCharge(maxSourceBytes, maxAssembledBytes,
                                           backend, runtimeMemoryMiB);
  return charge ? std::optional<std::uint64_t>(charge->hostBytes) : std::nullopt;
}

} // namespace ndnsf::di::detail

#endif // NDNSF_DI_DETAIL_PLACEMENT_HOST_MEMORY_HPP
