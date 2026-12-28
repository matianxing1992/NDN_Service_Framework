#include "NDNSF-DistributedInference/cpp/ndnsf-di/ProviderResourceProbe.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>
#include <cstdlib>
#include <openssl/sha.h>

#ifdef __linux__
#include <linux/ethtool.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace ndnsf::di {
namespace {

bool
limitsAreContradictory(const ProviderResourceLimits& limits)
{
  return limits.diskBytes == 0 && limits.diskMedia != ProviderDiskMedia::Unknown;
}

} // namespace

void
ProviderResourceLimits::validate() const
{
  // One core is 1000 millicores; a multi-core quota is any positive multiple.
  // Values above 1000 * 4096 cannot come from a cgroup v2 cpu.max quota and are
  // treated as a unit mistake rather than a deliberate cap.
  if (cpuMillicores > 1000ULL * 4096ULL) {
    throw std::invalid_argument("provider cpu limit exceeds the cgroup milicore ceiling");
  }
  if (limitsAreContradictory(*this)) {
    throw std::invalid_argument("provider disk media is declared without a byte cap");
  }
}

bool
isProviderNetworkInterfaceName(std::string_view name)
{
  return !name.empty() && name.size() <= 15 && name != "." && name != ".." &&
    name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-") ==
      std::string_view::npos;
}

namespace {

constexpr std::size_t MAX_PROC_TEXT_BYTES = 1024 * 1024;

std::optional<ProviderResourceSnapshot::NetworkInterface>
sampleNetworkInterface(const std::string& name)
{
#ifdef __linux__
  // A socket queries this process's network namespace, including when the
  // mounted sysfs was opened in a different namespace.
  const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (fd < 0)
    return std::nullopt;
  struct ifreq request {};
  std::copy(name.begin(), name.end(), request.ifr_name);
  const bool present = ::ioctl(fd, SIOCGIFINDEX, &request) == 0 && request.ifr_ifindex > 0;
  const auto index = present ? static_cast<std::uint32_t>(request.ifr_ifindex) : 0U;
  const bool up = present && ::ioctl(fd, SIOCGIFFLAGS, &request) == 0 &&
                  (request.ifr_flags & (IFF_UP | IFF_RUNNING)) == (IFF_UP | IFF_RUNNING);
  std::optional<std::uint64_t> rate;
  struct ethtool_cmd query {};
  query.cmd = ETHTOOL_GSET;
  request.ifr_data = reinterpret_cast<char*>(&query);
  if (up && ::ioctl(fd, SIOCETHTOOL, &request) == 0) {
    const auto speed = ethtool_cmd_speed(&query);
    if (speed > 0 && speed <= static_cast<unsigned>(std::numeric_limits<int>::max()))
      rate = static_cast<std::uint64_t>(speed) * 125000;
  }
  const bool sameInterface = up && ::ioctl(fd, SIOCGIFINDEX, &request) == 0 &&
                             static_cast<std::uint32_t>(request.ifr_ifindex) == index;
  ::close(fd);
  if (sameInterface)
    return ProviderResourceSnapshot::NetworkInterface{name, index, rate};
#else
  static_cast<void>(name);
#endif
  return std::nullopt;
}

std::int64_t
nowMs()
{
  return std::chrono::duration_cast<std::chrono::milliseconds>(
           std::chrono::system_clock::now().time_since_epoch()).count();
}

std::vector<std::string>
configuredDevices(const ProviderResourceProbeConfig& config)
{
  if (!config.visibleDevices.empty()) {
    return config.visibleDevices;
  }
  const char* raw = std::getenv("CUDA_VISIBLE_DEVICES");
  if (raw == nullptr || *raw == '\0') {
    // ``visibleDevices`` enumerates accelerators only. CPU capability is
    // represented by the host resource fields and an empty accelerator set.
    return {};
  }
  std::vector<std::string> result;
  std::string token;
  for (const char ch : std::string(raw)) {
    if (ch == ',') {
      if (!token.empty()) {
        result.push_back("cuda:" + token);
        token.clear();
      }
    }
    else if (!std::isspace(static_cast<unsigned char>(ch))) {
      token.push_back(ch);
    }
  }
  if (!token.empty()) {
    result.push_back("cuda:" + token);
  }
  if (result.size() == 1 &&
      (result.front() == "cuda:-1" || result.front() == "cuda:void" ||
       result.front() == "cuda:NoDevFiles")) {
    return {};
  }
  return result;
}

std::string
topologyDigest(const std::vector<std::string>& devices)
{
  // This is an identity token for the signed telemetry envelope.  Native
  // offer signing binds the canonical device list; no placement decision is
  // made from this helper alone.
  std::ostringstream text;
  for (const auto& device : devices) {
    text << device << '\n';
  }
  const std::string canonical = text.str();
  unsigned char digest[SHA256_DIGEST_LENGTH]{};
  SHA256(reinterpret_cast<const unsigned char*>(canonical.data()),
         canonical.size(), digest);
  std::ostringstream encoded;
  encoded << "sha256:";
  constexpr char hex[] = "0123456789abcdef";
  for (const auto byte : digest) {
    encoded << hex[(byte >> 4) & 0x0f] << hex[byte & 0x0f];
  }
  return encoded.str();
}

std::string
safeErrorCode(const std::string& value, const std::string& fallback)
{
  if (value.empty() || value.size() > 64) {
    return fallback;
  }
  for (const unsigned char ch : value) {
    if (!(std::isalnum(ch) || ch == '-' || ch == '_' || ch == '.')) {
      return fallback;
    }
  }
  return value;
}

ResourceTextRead
readProcText(const std::string& path, std::chrono::milliseconds timeout)
{
#ifndef __linux__
  static_cast<void>(path);
  static_cast<void>(timeout);
  return {ResourceProbeStatus::Unsupported, "", "linux-proc-unsupported"};
#else
  if (timeout <= std::chrono::milliseconds::zero()) {
    return {ResourceProbeStatus::TimedOut, "", "probe-timeout"};
  }
  const auto started = std::chrono::steady_clock::now();
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return {ResourceProbeStatus::ReadError, "", "proc-open-failed"};
  }
  std::ostringstream content;
  char buffer[4096];
  std::size_t total = 0;
  while (input.read(buffer, sizeof(buffer)) || input.gcount() > 0) {
    const auto count = static_cast<std::size_t>(input.gcount());
    total += count;
    if (total > MAX_PROC_TEXT_BYTES) {
      return {ResourceProbeStatus::MalformedInput, "", "proc-input-too-large"};
    }
    content.write(buffer, static_cast<std::streamsize>(count));
  }
  if (!input.eof()) {
    return {ResourceProbeStatus::ReadError, "", "proc-read-failed"};
  }
  if (std::chrono::steady_clock::now() - started > timeout) {
    return {ResourceProbeStatus::TimedOut, "", "probe-timeout"};
  }
  return {ResourceProbeStatus::Measured, content.str(), ""};
#endif
}

std::optional<std::uint64_t>
parseUnsigned(std::string_view text)
{
  std::uint64_t value;
  const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
  if (result.ec != std::errc{} || result.ptr != text.data() + text.size())
    return std::nullopt;
  return value;
}

void
narrowLimit(std::uint64_t& cap, std::uint64_t limit)
{
  if (cap == 0 || limit < cap)
    cap = limit;
}

void
sampleCpuAffinity(const std::string& status, ProviderResourceSnapshot& snapshot)
{
  std::istringstream lines(status);
  std::string line;
  while (std::getline(lines, line)) {
    constexpr std::string_view field = "Cpus_allowed_list:";
    if (line.compare(0, field.size(), field) != 0)
      continue;
    std::istringstream fields(line.substr(field.size()));
    std::string list;
    if (!(fields >> list)) return;
    std::istringstream ranges(list);
    std::string range;
    std::uint64_t count = 0;
    while (std::getline(ranges, range, ',')) {
      const auto delimiter = range.find('-');
      const auto first = parseUnsigned(std::string_view(range).substr(0, delimiter));
      const auto last = delimiter == std::string::npos
        ? first : parseUnsigned(std::string_view(range).substr(delimiter + 1));
      if (!first || !last || *last < *first || *last - *first >= 4096)
        return;
      count += *last - *first + 1;
      if (count > 4096) return;
    }
    if (count)
      narrowLimit(snapshot.limits.cpuMillicores, count * 1000);
    return;
  }
}

std::string
readControl(const std::filesystem::path& path,
            const LinuxProviderResourceProbe::TextReader& reader,
            const std::function<std::chrono::milliseconds()>& remaining)
{
  const auto value = reader(path.string(), remaining());
  if (value.status != ResourceProbeStatus::Measured)
    return {};
  const auto end = value.content.find_last_not_of(" \t\n\r");
  return end == std::string::npos ? std::string{} : value.content.substr(0, end + 1);
}

bool
hasController(const std::string& controllers, std::string_view name)
{
  std::istringstream input(controllers);
  std::string controller;
  while (std::getline(input, controller, ',')) {
    if (controller == name)
      return true;
  }
  return false;
}

bool
sampleCgroup(ProviderResourceSnapshot& snapshot,
             const LinuxProviderResourceProbe::TextReader& reader,
             const std::function<std::chrono::milliseconds()>& remaining)
{
  namespace fs = std::filesystem;
  std::istringstream groups(readControl("/proc/self/cgroup", reader, remaining));
  std::string group;
  std::string mountInfo;
  while (std::getline(groups, group)) {
    const auto first = group.find(':');
    const auto second = first == std::string::npos
      ? std::string::npos : group.find(':', first + 1);
    if (second == std::string::npos)
      continue;
    const auto controllers = group.substr(first + 1, second - first - 1);
    const bool unified = controllers.empty();
    const bool memory = unified || hasController(controllers, "memory");
    const bool cpu = unified || hasController(controllers, "cpu");
    const fs::path membership(group.substr(second + 1));
    if ((!memory && !cpu) || !membership.is_absolute() ||
        membership.lexically_normal() != membership)
      continue;
    if (mountInfo.empty())
      mountInfo = readControl("/proc/self/mountinfo", reader, remaining);
    std::istringstream mounts(mountInfo);
    std::string mount;
    while (std::getline(mounts, mount)) {
      const auto separator = mount.find(" - ");
      if (separator == std::string::npos)
        continue;
      std::istringstream location(mount.substr(0, separator));
      std::istringstream filesystem(mount.substr(separator + 3));
      std::string id, parent, device, root, mountPoint, type, source, superOptions;
      if (!(location >> id >> parent >> device >> root >> mountPoint) ||
          !(filesystem >> type >> source >> superOptions) ||
          !fs::path(root).is_absolute() || !fs::path(mountPoint).is_absolute() ||
          root.find('\\') != std::string::npos || mountPoint.find('\\') != std::string::npos ||
          type != (unified ? "cgroup2" : "cgroup"))
        continue;
      const bool sampleMemory = memory && (unified || hasController(superOptions, "memory"));
      const bool sampleCpu = cpu && (unified || hasController(superOptions, "cpu"));
      if (!sampleMemory && !sampleCpu)
        continue;
      const auto relative = membership.lexically_relative(root);
      if (relative.empty() || *relative.begin() == "..")
        continue;
      const fs::path base(mountPoint);
      auto path = relative == "." ? base : base / relative;
      while (true) {
        if (sampleMemory) {
          const auto limit = parseUnsigned(readControl(
            path / (unified ? "memory.max" : "memory.limit_in_bytes"), reader, remaining));
          // Linux v1 uses a page-aligned LONG_MAX sentinel for an unlimited controller.
          if (limit && (unified || *limit < (std::uint64_t{1} << 62))) {
            if (!snapshot.cgroupMemoryLimitBytes || *limit < *snapshot.cgroupMemoryLimitBytes)
              snapshot.cgroupMemoryLimitBytes = limit;
            const auto used = parseUnsigned(readControl(
              path / (unified ? "memory.current" : "memory.usage_in_bytes"), reader, remaining));
            if (!used)
              return false;
            const auto remainingBytes = *limit > *used ? *limit - *used : 0;
            snapshot.hostAvailableMemoryBytes = std::min(
              snapshot.hostAvailableMemoryBytes, remainingBytes);
          }
        }
        if (sampleCpu) {
          std::string quota, period;
          if (unified) {
            std::istringstream values(readControl(path / "cpu.max", reader, remaining));
            values >> quota >> period;
          }
          else {
            quota = readControl(path / "cpu.cfs_quota_us", reader, remaining);
            period = readControl(path / "cpu.cfs_period_us", reader, remaining);
          }
          const auto max = parseUnsigned(quota);
          const auto window = parseUnsigned(period);
          if (max && window && *window != 0 &&
              *max <= std::numeric_limits<std::uint64_t>::max() / 1000) {
            const auto millicores = *max * 1000 / *window;
            if (millicores > 0 && millicores <= 4096ULL * 1000)
              narrowLimit(snapshot.limits.cpuMillicores, millicores);
          }
          if (unified) {
            std::istringstream stat(readControl(path / "cpu.stat", reader, remaining));
            std::string line;
            std::optional<std::uint64_t> usageUsec;
            std::optional<std::uint64_t> throttledUsec;
            while (std::getline(stat, line)) {
              std::istringstream fields(line);
              std::string key, value, trailing;
              if (!(fields >> key >> value) || (fields >> trailing))
                continue;
              const auto parsed = parseUnsigned(value);
              if (!parsed)
                continue;
              if (key == "usage_usec")
                usageUsec = parsed;
              else if (key == "throttled_usec")
                throttledUsec = parsed;
            }
            if (usageUsec && throttledUsec && *usageUsec > 0) {
              const auto ratio = std::min(1.0,
                static_cast<double>(*throttledUsec) / static_cast<double>(*usageUsec));
              if (!snapshot.cpuThrottledRatio || ratio > *snapshot.cpuThrottledRatio)
                snapshot.cpuThrottledRatio = ratio;
            }
          }
        }
        if (path == base || remaining() == std::chrono::milliseconds::zero())
          break;
        path = path.parent_path();
      }
    }
  }
  return true;
}

bool
parseKbField(const std::string& text, const std::string& field,
             std::uint64_t& bytes)
{
  std::istringstream lines(text);
  std::string line;
  bool found = false;
  while (std::getline(lines, line)) {
    const auto colon = line.find(':');
    if (colon == std::string::npos || line.substr(0, colon) != field) {
      continue;
    }
    if (found) {
      return false;
    }
    found = true;
    std::istringstream valueStream(line.substr(colon + 1));
    std::string numberText;
    std::string unit;
    std::string trailing;
    if (!(valueStream >> numberText >> unit) || unit != "kB" ||
        (valueStream >> trailing)) {
      return false;
    }
    std::uint64_t kib = 0;
    const auto result = std::from_chars(
      numberText.data(), numberText.data() + numberText.size(), kib);
    if (result.ec != std::errc() ||
        result.ptr != numberText.data() + numberText.size() ||
        kib > std::numeric_limits<std::uint64_t>::max() / 1024) {
      return false;
    }
    bytes = kib * 1024;
  }
  return found;
}

} // namespace

std::uint64_t
LinuxProviderResourceProbe::privateAnonymousBytes(int pid)
{
  if (pid <= 0)
    return 0;
  const auto row = readProcText("/proc/" + std::to_string(pid) + "/smaps_rollup",
                                std::chrono::milliseconds(250));
  std::uint64_t rss = 0, dirty = 0, anon = 0;
  if (row.status != ResourceProbeStatus::Measured ||
      !parseKbField(row.content, "Rss", rss) ||
      !parseKbField(row.content, "Private_Dirty", dirty) ||
      !parseKbField(row.content, "Anonymous", anon) || dirty > rss || anon > rss)
    return 0;
  // Count only the guaranteed intersection, excluding file cache and shared pages.
  const auto fileOrOther = rss - anon;
  return dirty > fileOrOther ? dirty - fileOrOther : 0;
}

class LinuxProviderResourceProbe::Impl
{
public:
  Impl(ProviderResourceProbeConfig config, TextReader reader)
    : config(std::move(config))
    , reader(reader ? std::move(reader) : TextReader(readProcText))
  {
    this->config.limits.validate();
    if (!this->config.networkInterface.empty() &&
        (!isProviderNetworkInterfaceName(this->config.networkInterface) ||
         this->config.limits.nicBytesPerSecond == 0))
      throw std::invalid_argument("provider NIC interface requires a valid name and bandwidth cap");
    latestSnapshot.source = "linux-proc";
    latestSnapshot.providerName = this->config.providerName;
    latestSnapshot.providerBootId = this->config.providerBootId;
    latestSnapshot.limits = this->config.limits;
    latestSnapshot.errorCode = "not-sampled";
  }

  ~Impl()
  {
    stop();
  }

  ProviderResourceSnapshot
  sample(std::chrono::milliseconds timeout)
  {
    ProviderResourceSnapshot snapshot;
    snapshot.source = "linux-proc";
    snapshot.providerName = config.providerName;
    snapshot.providerBootId = config.providerBootId;
    {
      std::lock_guard<std::mutex> lock(mutex);
      snapshot.sequence = ++sequence;
    }
    snapshot.measuredAtMs = nowMs();
    snapshot.visibleDevices = configuredDevices(config);
    snapshot.topologyDigest = topologyDigest(snapshot.visibleDevices);
    snapshot.limits = config.limits;
    if (snapshot.providerName.empty() || snapshot.providerBootId.empty()) {
      snapshot.status = ResourceProbeStatus::IdentityMismatch;
      snapshot.errorCode = "probe-identity-missing";
      store(snapshot);
      return snapshot;
    }
    if (timeout <= std::chrono::milliseconds::zero()) {
      snapshot.status = ResourceProbeStatus::TimedOut;
      snapshot.errorCode = "probe-timeout";
      store(snapshot);
      return snapshot;
    }

    const auto deadline = std::chrono::steady_clock::now() + timeout;
    auto remaining = [&] {
      const auto value = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now());
      return value > std::chrono::milliseconds::zero() ? value :
             std::chrono::milliseconds::zero();
    };
    const auto memory = reader("/proc/meminfo", remaining());
    if (memory.status != ResourceProbeStatus::Measured) {
      snapshot.status = memory.status;
      snapshot.errorCode = safeErrorCode(memory.errorCode, "meminfo-read-failed");
      store(snapshot);
      return snapshot;
    }
    const auto process = reader("/proc/self/status", remaining());
    if (process.status != ResourceProbeStatus::Measured) {
      snapshot.status = process.status;
      snapshot.errorCode = safeErrorCode(process.errorCode, "status-read-failed");
      store(snapshot);
      return snapshot;
    }
    if (std::chrono::steady_clock::now() > deadline) {
      snapshot.status = ResourceProbeStatus::TimedOut;
      snapshot.errorCode = "probe-timeout";
      store(snapshot);
      return snapshot;
    }
    if (!parseKbField(memory.content, "MemTotal", snapshot.hostTotalMemoryBytes) ||
        !parseKbField(memory.content, "MemAvailable",
                      snapshot.hostAvailableMemoryBytes) ||
        !parseKbField(process.content, "VmRSS", snapshot.processRssBytes) ||
        snapshot.hostAvailableMemoryBytes > snapshot.hostTotalMemoryBytes) {
      snapshot.status = ResourceProbeStatus::MalformedInput;
      snapshot.hostTotalMemoryBytes = 0;
      snapshot.hostAvailableMemoryBytes = 0;
      snapshot.processRssBytes = 0;
      snapshot.errorCode = "proc-memory-malformed";
      store(snapshot);
      return snapshot;
    }
    sampleCpuAffinity(process.content, snapshot);
    const bool cgroupComplete = sampleCgroup(snapshot, reader, remaining);
    if (!config.networkInterface.empty() && remaining().count() > 0)
      snapshot.networkInterface = sampleNetworkInterface(config.networkInterface);
    if (!config.stagingDirectory.empty() && remaining().count() > 0) {
      std::error_code error;
      const auto space = std::filesystem::space(config.stagingDirectory, error);
      if (!error && space.available != static_cast<std::uintmax_t>(-1))
        snapshot.stagingAvailableBytes = space.available;
    }
    if (std::chrono::steady_clock::now() > deadline) {
      snapshot.status = ResourceProbeStatus::TimedOut;
      snapshot.errorCode = "probe-timeout";
      store(snapshot);
      return snapshot;
    }
    if (!cgroupComplete) {
      snapshot.status = ResourceProbeStatus::ReadError;
      snapshot.errorCode = "cgroup-memory-usage-unavailable";
      store(snapshot);
      return snapshot;
    }
    if (!config.networkInterface.empty() && !snapshot.networkInterface) {
      snapshot.status = ResourceProbeStatus::ReadError;
      snapshot.errorCode = "configured-nic-unavailable";
      store(snapshot);
      return snapshot;
    }
    if (snapshot.cgroupMemoryLimitBytes) {
      snapshot.source = "linux-proc-cgroup";
      snapshot.hostAvailableMemoryBytes = std::min(snapshot.hostAvailableMemoryBytes,
                                                   *snapshot.cgroupMemoryLimitBytes);
    }
    if (!config.stagingDirectory.empty() && !snapshot.stagingAvailableBytes) {
      snapshot.status = ResourceProbeStatus::ReadError;
      snapshot.errorCode = "staging-space-unavailable";
      store(snapshot);
      return snapshot;
    }
    snapshot.status = ResourceProbeStatus::Measured;
    store(snapshot);
    return snapshot;
  }

  void
  start()
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (worker.joinable()) {
      return;
    }
    stopping = false;
    worker = std::thread([this] {
      while (true) {
        sample(config.readTimeout);
        std::unique_lock<std::mutex> lock(mutex);
        if (condition.wait_for(lock, config.sampleInterval,
                               [this] { return stopping; })) {
          break;
        }
      }
    });
  }

  void
  stop() noexcept
  {
    {
      std::lock_guard<std::mutex> lock(mutex);
      stopping = true;
    }
    condition.notify_all();
    if (worker.joinable()) {
      worker.join();
    }
  }

  ProviderResourceSnapshot
  latest() const
  {
    std::lock_guard<std::mutex> lock(mutex);
    auto snapshot = latestSnapshot;
    if (snapshot.isMeasured() &&
        !snapshot.isFresh(nowMs(), config.maximumAge.count())) {
      snapshot.status = ResourceProbeStatus::Stale;
      snapshot.errorCode = "sample-stale";
    }
    return snapshot;
  }

private:
  void
  store(const ProviderResourceSnapshot& snapshot)
  {
    std::lock_guard<std::mutex> lock(mutex);
    latestSnapshot = snapshot;
  }

public:
  ProviderResourceProbeConfig config;
  TextReader reader;
  mutable std::mutex mutex;
  std::condition_variable condition;
  ProviderResourceSnapshot latestSnapshot;
  std::uint64_t sequence = 0;
  bool stopping = false;
  std::thread worker;
};

LinuxProviderResourceProbe::LinuxProviderResourceProbe(
  ProviderResourceProbeConfig config, TextReader reader)
  : m_impl(std::make_unique<Impl>(std::move(config), std::move(reader)))
{
}

LinuxProviderResourceProbe::~LinuxProviderResourceProbe() = default;

void
LinuxProviderResourceProbe::start()
{
  m_impl->start();
}

void
LinuxProviderResourceProbe::stop() noexcept
{
  m_impl->stop();
}

ProviderResourceSnapshot
LinuxProviderResourceProbe::sample(std::chrono::milliseconds timeout)
{
  return m_impl->sample(timeout);
}

ProviderResourceSnapshot
LinuxProviderResourceProbe::latest() const
{
  return m_impl->latest();
}

} // namespace ndnsf::di
