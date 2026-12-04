#ifndef NDNSF_DI_ADAPTERS_QWEN_QWEN4_MOE_HPP
#define NDNSF_DI_ADAPTERS_QWEN_QWEN4_MOE_HPP

#include <cstdint>
#include <vector>

namespace ndnsf::di::qwen4 {

struct MoeRouting
{
  std::vector<std::int64_t> indices;
  std::vector<float> weights;
};

/** Qwen4 softmax router with top-k normalization. */
MoeRouting
qwen4MoeRoute(const std::vector<float>& hidden, std::int64_t tokens,
              std::int64_t hiddenSize, std::int64_t experts, std::int64_t topK,
              const std::vector<float>& weight);

/** Compute the [lo, hi) intermediate-channel expert contribution for one token batch. */
std::vector<float>
qwen4MoePartial(const std::vector<float>& hidden, const MoeRouting& routing,
                std::int64_t tokens, std::int64_t hiddenSize, std::int64_t intermediate,
                std::int64_t topK, const std::vector<float>& gateUp,
                const std::vector<float>& down, std::int64_t lo, std::int64_t hi);

} // namespace ndnsf::di::qwen4

#endif
