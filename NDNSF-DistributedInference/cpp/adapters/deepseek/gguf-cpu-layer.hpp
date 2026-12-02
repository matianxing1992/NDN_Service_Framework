#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_LAYER_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_LAYER_HPP

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/gguf-cpu-expert.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/gguf-cpu-engram.hpp"

namespace ndnsf::di::deepseek {

/** The two FP32 tensors carried across a 1017 text decoder layer boundary. */
struct GgufDecoderLayerState
{
  std::vector<float> hidden; // [tokens,streams,hidden]
  std::vector<float> preMix; // [tokens,streams]; empty on entry to layer zero
};

/** CPU mHC, normalization and MoE for a GGUF decoder layer.
 *
 * The owning stage supplies attention on normalized [tokens,hidden] rows and
 * can select a device backend for the expert graphs.
 * It supplies the token chunk for an Engram layer and owns KV mutation/commit.
 * An exception leaves the caller's input state untouched.
 */
class GgufCpuDecoderLayer
{
public:
  using Attention = std::function<std::vector<float>(const std::vector<float>&)>;

  GgufCpuDecoderLayer(std::shared_ptr<const GgufPipelineMaterials> materials,
                      std::uint64_t maxHostCacheBytes, std::uint64_t maxExpertWorkspaceBytes,
                      std::uint64_t maxBoundaryWorkspaceBytes, int threads,
                      GgufExpertBackend expertBackend = {});
  ~GgufCpuDecoderLayer();

  GgufDecoderLayerState
  run(std::uint64_t layer, const GgufDecoderLayerState& input, GgufExpertTier tier,
      const Attention& attention, const std::function<void()>& requireActive = {},
      const GgufTextTokenChunk* chunk = nullptr, const NativeTensorObserver& observeTensor = {},
      NativeWorkStatistics* statistics = nullptr);

private:
  class Impl;
  std::unique_ptr<Impl> m_impl;
};

} // namespace ndnsf::di::deepseek

#endif // NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_LAYER_HPP
