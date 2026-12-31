#ifndef NDNSF_DI_PROVIDER_COMPUTE_BENCHMARK_HPP
#define NDNSF_DI_PROVIDER_COMPUTE_BENCHMARK_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"

#include <csignal>
#include <memory>
#include <vector>

namespace ndnsf::di {

/** Local-only options. The private store is shared by users of one allocation. */
struct ProviderBenchmark
{
  std::string suite;
  std::string digest;
  std::string store;
  NativeJson result;
  std::shared_ptr<void> resourceLock;

  /** Called before starting any Provider threads or registering the service. */
  void run(const std::string& backend, const std::vector<std::string>& devices,
           unsigned threads, std::uint64_t cpuLimit, std::uint64_t memoryMiB,
           std::uint64_t deviceMiB, bool standalone, const volatile std::sig_atomic_t& stop);
};

} // namespace ndnsf::di

#endif // NDNSF_DI_PROVIDER_COMPUTE_BENCHMARK_HPP
