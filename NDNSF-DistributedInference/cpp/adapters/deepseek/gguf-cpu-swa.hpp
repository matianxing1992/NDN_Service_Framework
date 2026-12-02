#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_SWA_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_SWA_HPP

#include "deepseek-v41-gguf.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace ndnsf::di::deepseek {

class GgufSwaState
{
public:
  std::uint64_t nextPosition() const noexcept { return m_nextPosition; }
  std::size_t retainedRows() const noexcept { return m_rowCount; }

private:
  friend class GgufCpuSwa;

  std::uint64_t m_layer = 0;
  std::uint64_t m_nextPosition = 0;
  std::size_t m_rowCount = 0;
  std::vector<std::uint16_t> m_rows;
  std::weak_ptr<const GgufPipelineMaterials> m_materials;
};

struct GgufSwaResult
{
  std::vector<float> output;
  GgufSwaState nextState;
};

/** Causal text sliding-window attention for layers with no compressed KV stream. */
class GgufCpuSwa
{
public:
  GgufCpuSwa(std::shared_ptr<const GgufPipelineMaterials> materials,
             std::uint64_t maxWorkspaceBytes, int threads);
  ~GgufCpuSwa();

  /** Compute a candidate state. The layer or stage owner commits it after success. */
  GgufSwaResult
  run(std::uint64_t layer, std::uint64_t beginPosition, const std::vector<float>& input,
      const GgufSwaState& state, const std::function<void()>& requireActive = {});

private:
  class Impl;
  std::unique_ptr<Impl> m_impl;
};

} // namespace ndnsf::di::deepseek

#endif // NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_SWA_HPP
