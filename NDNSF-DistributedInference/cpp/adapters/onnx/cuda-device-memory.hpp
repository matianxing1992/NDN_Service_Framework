#ifndef NDNSF_DI_CUDA_DEVICE_MEMORY_HPP
#define NDNSF_DI_CUDA_DEVICE_MEMORY_HPP

#include "NDNSF-DistributedInference/cpp/adapters/onnx/CudaDeviceIdentity.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeObservedOfferV3.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/request-work-statistics.hpp"

#include <charconv>
#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <dlfcn.h>

namespace ndnsf::di {

/** Convert a positive CUDA allocator limit from MiB to ORT's size_t byte count. */
inline std::size_t
parseCudaMemoryLimitBytes(std::string_view text)
{
  constexpr std::size_t MIB = 1024 * 1024;
  std::size_t megabytes = 0;
  if (text.empty())
    throw std::invalid_argument("invalid CUDA GPU memory limit");
  const auto end = text.data() + text.size();
  const auto result = std::from_chars(text.data(), end, megabytes);
  if (result.ec != std::errc{} || result.ptr != end || megabytes == 0 ||
      megabytes > std::numeric_limits<std::size_t>::max() / MIB)
    throw std::invalid_argument("invalid CUDA GPU memory limit");
  return megabytes * MIB;
}

/** Provider-owned device binding; memory values are queried afresh on every call. */
class CudaDeviceMemoryQuery
{
private:
  using Initialize = int (*)();
  using GetDevice = int (*)(const char*, void**);
  struct Memory { unsigned long long total; unsigned long long free; unsigned long long used; };
  using GetMemory = int (*)(void*, Memory*);

  struct LibraryCloser
  {
    void operator()(void* handle) const
    {
      if (handle) dlclose(handle);
    }
  };

public:
  explicit CudaDeviceMemoryQuery(int ordinal)
    : m_ordinal(ordinal)
  {
    if (ordinal < 0) throw std::invalid_argument("CUDA_IDENTITY_INVALID_ORDINAL");
  }

  CudaDeviceMemoryQuery(const CudaDeviceMemoryQuery&) = delete;
  CudaDeviceMemoryQuery& operator=(const CudaDeviceMemoryQuery&) = delete;

  ~CudaDeviceMemoryQuery()
  {
    if (m_device) m_shutdown();
  }

  /** Bind the owned driver/NVML session before accepting requests. Memory
   * observations remain fresh and are collected only by query(). */
  void
  prepare()
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_device) initialize();
  }

  NativeDeviceResourceObservationV3
  query(std::uint64_t capturedAtMs, std::uint64_t sequence, std::uint64_t activeRequests,
        const std::shared_ptr<NativeWorkStatistics>& statistics = {},
        bool waitForRecovery = true)
  {
    NativeWorkScope wrapper(statistics, "gpu-resource-wrapper", NativeWorkKind::LOCAL);
    NativeWorkScope lockWait(statistics, "gpu-resource-lock", NativeWorkKind::WAIT);
    std::lock_guard<std::mutex> lock(m_mutex);
    lockWait.finish();
    if (!m_device) {
      NativeWorkScope initializeWork(statistics, "gpu-resource-initialize",
                                     NativeWorkKind::UNCLASSIFIED);
      initialize();
    }
    Memory memory{};
    auto status = [&] {
      NativeWorkScope queryWork(statistics, "gpu-resource-query", NativeWorkKind::UNCLASSIFIED);
      return m_getMemory(m_device, &memory);
    }();
    // A just-finished execution may still be returning its device memory when
    // the next offer is built. An idle provider waits a short bounded window
    // for the recovered capacity instead of advertising a stale low value that
    // makes the next role unplaceable.
    if (waitForRecovery && status == 0 && memory.total != 0) {
      constexpr std::uint64_t MIB_WAIT = 1024 * 1024;
      constexpr std::uint64_t RECOVERED_MB = 8192;
      std::uint64_t lastFreeMb = memory.free / MIB_WAIT;
      int idlePolls = 0;
      for (int poll = 0; poll < 20 && lastFreeMb < RECOVERED_MB && idlePolls < 3; ++poll) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        Memory next{};
        if (m_getMemory(m_device, &next) != 0 || next.total == 0)
          break;
        const auto nextFreeMb = next.free / MIB_WAIT;
        idlePolls = nextFreeMb > lastFreeMb ? 0 : idlePolls + 1;
        lastFreeMb = nextFreeMb;
        memory = next;
      }
    }
    NativeWorkScope fieldsWork(statistics, "gpu-resource-fields", NativeWorkKind::LOCAL);
    if (status != 0 ||
        memory.total == 0 || memory.free > memory.total || memory.used > memory.total)
      throw std::runtime_error("CUDA_MEMORY_QUERY_FAILED");
    constexpr std::uint64_t MIB = 1024 * 1024;
    NativeDeviceResourceObservationV3 result;
    result.device = "cuda:" + std::to_string(m_ordinal);
    result.totalMemoryMb = memory.total / MIB;
    result.freeMemoryMb = memory.free / MIB;
    result.activeRequests = activeRequests;
    result.resourceSequence = sequence;
    result.capturedAtMs = capturedAtMs;
    return result;
  }

private:
  void
  initialize()
  {
    const auto uuid = queryCudaDeviceUuid(m_ordinal);
    std::unique_ptr<void, LibraryCloser> library(dlopen("libnvidia-ml.so.1", RTLD_NOW | RTLD_LOCAL));
    if (!library) throw std::runtime_error("CUDA_MEMORY_NVML_UNAVAILABLE");
    const auto initialize = reinterpret_cast<Initialize>(dlsym(library.get(), "nvmlInit_v2"));
    const auto shutdown = reinterpret_cast<Initialize>(dlsym(library.get(), "nvmlShutdown"));
    const auto getDevice = reinterpret_cast<GetDevice>(
      dlsym(library.get(), "nvmlDeviceGetHandleByUUID"));
    const auto getMemory = reinterpret_cast<GetMemory>(dlsym(library.get(), "nvmlDeviceGetMemoryInfo"));
    if (!initialize || !shutdown || !getDevice || !getMemory || initialize() != 0)
      throw std::runtime_error("CUDA_MEMORY_NVML_INIT_FAILED");
    void* device = nullptr;
    if (getDevice(uuid.c_str(), &device) != 0 || !device) {
      shutdown();
      throw std::runtime_error("CUDA_MEMORY_QUERY_FAILED");
    }
    m_library = std::move(library);
    m_shutdown = shutdown;
    m_getMemory = getMemory;
    m_device = device;
  }

private:
  int m_ordinal;
  std::unique_ptr<void, LibraryCloser> m_library;
  Initialize m_shutdown = nullptr;
  GetMemory m_getMemory = nullptr;
  void* m_device = nullptr;
  std::mutex m_mutex;
};

/** Compatibility helper for a single independent observation. */
inline NativeDeviceResourceObservationV3
queryCudaDeviceMemory(int ordinal, std::uint64_t capturedAtMs,
                      std::uint64_t sequence, std::uint64_t activeRequests,
                      const std::shared_ptr<NativeWorkStatistics>& statistics = {})
{
  NativeWorkScope ownerWork(statistics, "gpu-resource-query-owner", NativeWorkKind::UNCLASSIFIED);
  CudaDeviceMemoryQuery query(ordinal);
  return query.query(capturedAtMs, sequence, activeRequests, statistics);
}

} // namespace ndnsf::di

#endif // NDNSF_DI_CUDA_DEVICE_MEMORY_HPP
