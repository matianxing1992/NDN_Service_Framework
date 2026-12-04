#ifndef NDNSF_DI_ADAPTERS_QWEN_QWEN4_GATED_NORM_HPP
#define NDNSF_DI_ADAPTERS_QWEN_QWEN4_GATED_NORM_HPP

#include <cstdint>
#include <vector>

namespace ndnsf::di::qwen4 {

/** Qwen4 RMSNormGated over the last dimension. */
std::vector<float>
qwen4RmsNormGated(const std::vector<float>& input, const std::vector<float>& gate,
                  std::int64_t heads, std::int64_t headDim, float epsilon,
                  const std::vector<float>& weight);

} // namespace ndnsf::di::qwen4

#endif
