#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_EXPERT_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_EXPERT_HPP

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-expert-supply.hpp"

namespace ndnsf::di::deepseek {

/** CPU implementation of a selected routed expert for an admitted GGUF stage.
 *
 * The caller owns routing and the weighted reduction. Rows are consecutive
 * tokens already assigned to this expert. The return shape is [tokens,hidden].
 * Instances admit one computation at a time under their shared workspace cap.
 * Available in the GGML-enabled DI build.
 */
class GgufCpuExpert
{
public:
  GgufCpuExpert(std::shared_ptr<const GgufPipelineMaterials> materials,
                std::uint64_t maxHostCacheBytes, std::uint64_t maxWorkspaceBytes, int threads);
  ~GgufCpuExpert();

  std::vector<float>
  run(std::uint64_t layer, std::uint64_t expert, const std::vector<float>& input,
      GgufExpertTier tier, const std::function<void()>& requireActive = {});

private:
  class Impl;
  std::unique_ptr<Impl> m_impl;
};

} // namespace ndnsf::di::deepseek

#endif // NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_EXPERT_HPP
