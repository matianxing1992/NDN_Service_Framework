#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_EXPERT_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_EXPERT_HPP

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-expert-supply.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-moe.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/dataflow-types.hpp"

struct ggml_backend;

namespace ndnsf::di::deepseek {

/** One explicitly selected GGML backend for the routed expert projections. */
struct GgufExpertBackend
{
  std::shared_ptr<ggml_backend> handle;
  std::uint64_t weightBytes = 0;
  std::uint64_t graphBytes = 0;
};

/** Resolve a CUDA-local slot from the linked GGML SDK. No CPU fallback. */
GgufExpertBackend
makeGgufCudaExpertBackend(std::uint32_t device, std::uint64_t weightBytes,
                         std::uint64_t graphBytes);

struct GgufCpuMoeResult
{
  std::vector<float> output;
  std::vector<DeepSeekV41MoeRoute> routes;
};

/** CPU routing and reduction with an optional device backend for expert graphs.
 *
 * The single-expert entry consumes rows already assigned to that expert.
 * The MoE entry also runs the router, shared expert and weighted reduction.
 * The output shape is [tokens,hidden] in both cases.
 * Instances admit one computation at a time under their shared workspace cap.
 * Available in the GGML-enabled DI build.
 */
class GgufCpuExpert
{
public:
  GgufCpuExpert(std::shared_ptr<const GgufPipelineMaterials> materials,
                std::uint64_t maxHostCacheBytes, std::uint64_t maxWorkspaceBytes, int threads,
                GgufExpertBackend backend = {});
  ~GgufCpuExpert();

  std::vector<float>
  run(std::uint64_t layer, std::uint64_t expert, const std::vector<float>& input,
      GgufExpertTier tier, const std::function<void()>& requireActive = {});

  /** Run the text MoE block on [tokens,hidden] rows after the layer's FFN norm. */
  GgufCpuMoeResult
  runMoe(std::uint64_t layer, const std::vector<float>& input, GgufExpertTier tier,
         const std::function<void()>& requireActive = {},
         const NativeTensorObserver& observeTensor = {},
         NativeWorkStatistics* statistics = nullptr);

private:
  class Impl;
  std::unique_ptr<Impl> m_impl;
};

} // namespace ndnsf::di::deepseek

#endif // NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_EXPERT_HPP
