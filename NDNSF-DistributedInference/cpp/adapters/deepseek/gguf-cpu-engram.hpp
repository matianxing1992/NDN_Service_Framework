#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_ENGRAM_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_ENGRAM_HPP

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-gguf.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/dataflow-types.hpp"

namespace ndnsf::di::deepseek {

/** Text tokens and the exact authenticated prefix tail at the start of the batch. */
struct GgufTextTokenChunk
{
  std::uint64_t beginPosition;
  const std::vector<std::uint32_t>& tokens;
  const std::vector<std::uint32_t>& history; // oldest first
};

/** Apply the model's IQ4_NL lookup and local Engram gate before mHC. */
class GgufCpuEngram
{
public:
  GgufCpuEngram(std::shared_ptr<const GgufPipelineMaterials> materials,
                std::uint64_t maxWorkspaceBytes, int threads);
  ~GgufCpuEngram();

  /** Produce augmented hidden [tokens,streams,hidden] and leave the inputs intact. */
  std::vector<float>
  run(std::uint64_t layer, const std::vector<float>& hidden, const GgufTextTokenChunk& chunk,
      const std::function<void()>& requireActive = {},
      const NativeTensorObserver& observeTensor = {}) const;

private:
  class Impl;
  std::unique_ptr<Impl> m_impl;
};

} // namespace ndnsf::di::deepseek

#endif // NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_ENGRAM_HPP
