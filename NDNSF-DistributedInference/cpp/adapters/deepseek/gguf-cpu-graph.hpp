#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_GRAPH_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_GRAPH_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"

#include <ggml-alloc.h>
#include <ggml-backend.h>
#include <ggml-cpu.h>

#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

namespace ndnsf::di::deepseek {

template<typename T>
void
observeGgufTensor(const NativeTensorObserver& observer, std::string name,
                  std::vector<std::int64_t> shape, const std::vector<T>& values)
{
  static_assert(std::is_same_v<T, float> || std::is_same_v<T, std::int32_t>);
  const auto type = std::is_same_v<T, float> ? TensorElementType::Float32 : TensorElementType::Int32;
  observer({std::move(name), type, std::move(shape),
            {reinterpret_cast<const std::uint8_t*>(values.data()), values.size() * sizeof(T)}});
}

/** Run an already budgeted plan and propagate cancellation outside GGML's C callback. */
inline ggml_status
computeGgufCpuGraph(ggml_cgraph* graph, ggml_cplan plan,
                    const std::function<void()>& requireActive)
{
  struct Guard
  {
    const std::function<void()>& requireActive;
    std::exception_ptr stopped;
  };
  Guard guard{requireActive, {}};
  std::vector<std::uint8_t> scratch(plan.work_size);
  plan.work_data = scratch.data();
  if (requireActive) {
    plan.abort_callback = [](void* context) noexcept {
      auto& cancellation = *static_cast<Guard*>(context);
      try {
        cancellation.requireActive();
        return false;
      }
      catch (...) {
        cancellation.stopped = std::current_exception();
        return true;
      }
    };
    plan.abort_callback_data = &guard;
  }
  const auto status = ggml_graph_compute(graph, &plan);
  if (guard.stopped)
    std::rethrow_exception(guard.stopped);
  return status;
}

using GgufCpuGraphStorage = std::unique_ptr<ggml_gallocr, decltype(&ggml_gallocr_free)>;

/** Keep the returned storage alive until all graph outputs have been consumed. */
inline GgufCpuGraphStorage
computeGgufCpuAllocatedGraph(ggml_cgraph* graph, int threads, std::uint64_t available,
                             const std::function<void()>& requireActive, const char* scope)
{
  const auto plan = ggml_graph_plan(graph, threads, nullptr);
  if (plan.work_size > available)
    throw std::runtime_error(std::string(scope) + "_WORKSPACE");
  GgufCpuGraphStorage storage(ggml_gallocr_new(ggml_backend_cpu_buffer_type()), ggml_gallocr_free);
  if (!storage)
    throw std::runtime_error(std::string(scope) + "_GRAPH_ALLOC");
  std::size_t graphBytes = 0;
  ggml_gallocr_reserve_n_size(storage.get(), graph, nullptr, nullptr, &graphBytes);
  if (graphBytes > available - plan.work_size)
    throw std::runtime_error(std::string(scope) + "_WORKSPACE");
  if (!ggml_gallocr_reserve(storage.get(), graph) ||
      !ggml_gallocr_alloc_graph(storage.get(), graph)) {
    throw std::runtime_error(std::string(scope) + "_GRAPH_ALLOC");
  }
  if (requireActive)
    requireActive();
  if (computeGgufCpuGraph(graph, plan, requireActive) != GGML_STATUS_SUCCESS)
    throw std::runtime_error(std::string(scope) + "_COMPUTE");
  return storage;
}

} // namespace ndnsf::di::deepseek

#endif // NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_GRAPH_HPP
