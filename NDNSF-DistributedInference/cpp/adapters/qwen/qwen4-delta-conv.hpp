#ifndef NDNSF_DI_ADAPTERS_QWEN_QWEN4_DELTA_CONV_HPP
#define NDNSF_DI_ADAPTERS_QWEN_QWEN4_DELTA_CONV_HPP

#include <cstdint>
#include <vector>

namespace ndnsf::di::qwen4 {

struct GatedDeltaConvResult
{
  std::vector<float> output;
  std::vector<float> state;
};

/** Causal depthwise conv1d for the Gated DeltaNet QKV stream. */
GatedDeltaConvResult
qwen4GatedDeltaConv(const std::vector<float>& input, std::int64_t tokens,
                    std::int64_t channels, const std::vector<float>& weight,
                    const std::vector<float>& state);

} // namespace ndnsf::di::qwen4

#endif
