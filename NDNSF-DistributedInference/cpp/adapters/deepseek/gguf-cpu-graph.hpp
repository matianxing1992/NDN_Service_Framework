#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_GRAPH_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_GRAPH_HPP

#include <ggml-cpu.h>

#include <cstdint>
#include <exception>
#include <functional>
#include <vector>

namespace ndnsf::di::deepseek {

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

} // namespace ndnsf::di::deepseek

#endif // NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_GRAPH_HPP
