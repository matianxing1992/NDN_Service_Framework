#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_STAGE_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_STAGE_HPP

#include "gguf-cpu-layer.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace ndnsf::di::deepseek {

struct GgufCpuStageLimits
{
  std::uint32_t contextTokens = 0;
  std::uint64_t stateBytes = 0;
  std::uint64_t hostExpertCacheBytes = 0;
  std::uint64_t expertWorkspaceBytes = 0;
  std::uint64_t layerWorkspaceBytes = 0;
  std::uint64_t attentionWorkspaceBytes = 0;
  std::uint64_t indexWorkspaceBytes = 0;
  std::uint64_t compressorWorkspaceBytes = 0;
  std::uint64_t edgeWorkspaceBytes = 0;
  int threads = 1;
  GgufExpertTier expertTier = GgufExpertTier::HOST;
};

struct GgufCpuStageResult
{
  GgufDecoderLayerState boundary;
  std::vector<float> logits; // Row-major [tokens,vocabulary] at the final stage.
};

/** Execute a closed text layer range with optional device expert graphs. */
class GgufCpuStage
{
public:
  GgufCpuStage(std::shared_ptr<const GgufPipelineMaterials> materials, GgufCpuStageLimits limits,
               GgufExpertBackend expertBackend = {});
  ~GgufCpuStage();

  /** Run a consecutive chunk and prepare its output before committing local state. */
  GgufCpuStageResult
  run(std::uint64_t beginPosition, const std::vector<std::uint32_t>& tokens,
      GgufDecoderLayerState boundary, const std::function<void()>& requireActive = {},
      const std::function<void(const GgufCpuStageResult&)>& prepareOutput = {},
      const NativeTensorObserver& observeTensor = {},
      NativeWorkStatistics* statistics = nullptr);

private:
  class Impl;
  std::unique_ptr<Impl> m_impl;
};

} // namespace ndnsf::di::deepseek

#endif // NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_STAGE_HPP
