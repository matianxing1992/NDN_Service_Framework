#ifndef NDNSF_DISTRIBUTED_INFERENCE_PROVIDER_RESOURCE_PROBE_HPP
#define NDNSF_DISTRIBUTED_INFERENCE_PROVIDER_RESOURCE_PROBE_HPP

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ndnsf::di {

enum class ResourceProbeStatus
{
  Measured,
  ReadError,
  Unsupported,
  MalformedInput,
  IdentityMismatch,
  Stale,
  TimedOut
};

inline const char*
toString(ResourceProbeStatus status) noexcept
{
  switch (status) {
  case ResourceProbeStatus::Measured:
    return "measured";
  case ResourceProbeStatus::ReadError:
    return "read-error";
  case ResourceProbeStatus::Unsupported:
    return "unsupported";
  case ResourceProbeStatus::MalformedInput:
    return "malformed-input";
  case ResourceProbeStatus::IdentityMismatch:
    return "identity-mismatch";
  case ResourceProbeStatus::Stale:
    return "stale";
  case ResourceProbeStatus::TimedOut:
    return "timed-out";
  }
  return "unsupported";
}

/** Storage medium the Provider declares for its artifact/state directory. The
 * category is an operator fact: it changes cost grouping but is never measured. */
enum class ProviderDiskMedia
{
  Unknown,
  Ssd,
  Nvme,
  Hdd,
  Network,
  Memory
};

inline const char*
toString(ProviderDiskMedia media) noexcept
{
  switch (media) {
  case ProviderDiskMedia::Unknown:
    return "unknown";
  case ProviderDiskMedia::Ssd:
    return "ssd";
  case ProviderDiskMedia::Nvme:
    return "nvme";
  case ProviderDiskMedia::Hdd:
    return "hdd";
  case ProviderDiskMedia::Network:
    return "network";
  case ProviderDiskMedia::Memory:
    return "memory";
  }
  return "unknown";
}

/** Per-Provider resource caps declared by the operator at startup.
 *
 * Units are explicit and fixed by the contract: CPU is thousandths of a core
 * (the cgroup quota unit), memory/disk/NIC are the stated byte or byte-per-second
 * quantities. A zero field means "not declared", which keeps the observed value
 * authoritative instead of inventing a limit.
 */
struct ProviderResourceLimits
{
  std::uint64_t cpuMillicores = 0;
  std::uint64_t hostMemoryBytes = 0;
  std::uint64_t diskBytes = 0;
  std::uint64_t nicBytesPerSecond = 0;
  ProviderDiskMedia diskMedia = ProviderDiskMedia::Unknown;

  bool
  isDeclared() const noexcept
  {
    return cpuMillicores != 0 || hostMemoryBytes != 0 || diskBytes != 0 ||
           nicBytesPerSecond != 0 || diskMedia != ProviderDiskMedia::Unknown;
  }

  /** Reject values the offer contract cannot carry in its declared units. */
  void validate() const;
};

struct ProviderResourceSnapshot
{
  ResourceProbeStatus status = ResourceProbeStatus::Unsupported;
  std::string source;
  std::string providerName;
  std::string providerBootId;
  std::uint64_t sequence = 0;
  std::int64_t measuredAtMs = 0;
  std::uint64_t hostTotalMemoryBytes = 0;
  std::uint64_t hostAvailableMemoryBytes = 0;
  std::uint64_t processRssBytes = 0;
  std::string errorCode;
  // Container-visible accelerator identities. An empty vector is the
  // authoritative CPU-only/zero-accelerator result; host CPU/RAM capability
  // is represented by the other measured fields.
  std::vector<std::string> visibleDevices;
  std::string topologyDigest;
  /** Tightest observed finite cgroup memory ceiling, independent of usage. */
  std::optional<std::uint64_t> cgroupMemoryLimitBytes;
  /** Bytes available to this process on the configured artifact cache filesystem. */
  std::optional<std::uint64_t> stagingAvailableBytes;
  /** Optional cgroup v2 CPU throttling ratio in [0,1]; absent when unavailable. */
  std::optional<double> cpuThrottledRatio;
  /** Configured caps; CPU also intersects observed affinity and quota. */
  ProviderResourceLimits limits;
  struct NetworkInterface
  {
    std::string name;
    std::uint32_t index = 0;
    std::optional<std::uint64_t> linkBytesPerSecond;
  };
  /** Identity observed in this Provider's network namespace. */
  std::optional<NetworkInterface> networkInterface;

  /** Memory a placement may admit: the declared cap intersected with the value
   * the kernel currently reports. Zero means the quantity is unknown. */
  std::uint64_t
  effectiveAvailableMemoryBytes() const noexcept
  {
    if (hostAvailableMemoryBytes == 0) {
      return 0;
    }
    if (limits.hostMemoryBytes == 0) {
      return hostAvailableMemoryBytes;
    }
    return hostAvailableMemoryBytes < limits.hostMemoryBytes
             ? hostAvailableMemoryBytes
             : limits.hostMemoryBytes;
  }

  /** CPU capacity in millicores after intersecting configured and observed caps. */
  std::uint64_t
  effectiveCpuMillicores() const noexcept
  {
    return limits.cpuMillicores;
  }

  bool
  hasValidTopology() const noexcept
  {
    if (topologyDigest.empty()) {
      return false;
    }
    for (std::size_t i = 0; i < visibleDevices.size(); ++i) {
      if (visibleDevices[i].empty() || visibleDevices[i] == "cpu") {
        return false;
      }
      for (std::size_t j = i + 1; j < visibleDevices.size(); ++j) {
        if (visibleDevices[i] == visibleDevices[j]) {
          return false;
        }
      }
    }
    return true;
  }

  bool
  isMeasured() const noexcept
  {
    return status == ResourceProbeStatus::Measured && !source.empty() &&
           !providerName.empty() && !providerBootId.empty() && sequence > 0 &&
           measuredAtMs > 0 && hostTotalMemoryBytes > 0 &&
           hostAvailableMemoryBytes <= hostTotalMemoryBytes;
  }

  bool
  isFresh(std::int64_t atMs, std::int64_t maximumAgeMs) const noexcept
  {
    return isMeasured() && maximumAgeMs >= 0 && atMs >= measuredAtMs &&
           atMs - measuredAtMs <= maximumAgeMs;
  }

  bool
  matchesIdentity(const std::string& expectedProviderName,
                  const std::string& expectedProviderBootId) const noexcept
  {
    return providerName == expectedProviderName &&
           providerBootId == expectedProviderBootId;
  }
};

struct ProviderResourceProbeConfig
{
  std::string providerName;
  std::string providerBootId;
  std::chrono::milliseconds sampleInterval{1000};
  std::chrono::milliseconds readTimeout{250};
  std::chrono::milliseconds maximumAge{2000};
  std::vector<std::string> visibleDevices;
  ProviderResourceLimits limits;
  std::string stagingDirectory;
  std::string networkInterface;
};

bool
isProviderNetworkInterfaceName(std::string_view name);

class ProviderResourceProbe
{
public:
  virtual ~ProviderResourceProbe() = default;

  virtual void start() = 0;
  virtual void stop() noexcept = 0;
  virtual ProviderResourceSnapshot
  sample(std::chrono::milliseconds timeout) = 0;
  virtual ProviderResourceSnapshot latest() const = 0;
};

struct ResourceTextRead
{
  ResourceProbeStatus status = ResourceProbeStatus::ReadError;
  std::string content;
  std::string errorCode;
};

class LinuxProviderResourceProbe final : public ProviderResourceProbe
{
public:
  using TextReader = std::function<ResourceTextRead(
    const std::string&, std::chrono::milliseconds)>;

  /** Conservative private anonymous residency of a live owned process, or zero. */
  static std::uint64_t
  privateAnonymousBytes(int pid);

  explicit LinuxProviderResourceProbe(ProviderResourceProbeConfig config,
                                      TextReader reader = {});
  ~LinuxProviderResourceProbe() override;

  LinuxProviderResourceProbe(const LinuxProviderResourceProbe&) = delete;
  LinuxProviderResourceProbe& operator=(const LinuxProviderResourceProbe&) = delete;

  void start() override;
  void stop() noexcept override;
  ProviderResourceSnapshot sample(std::chrono::milliseconds timeout) override;
  ProviderResourceSnapshot latest() const override;

private:
  class Impl;
  std::unique_ptr<Impl> m_impl;
};

} // namespace ndnsf::di

#endif // NDNSF_DISTRIBUTED_INFERENCE_PROVIDER_RESOURCE_PROBE_HPP
