#ifndef NDNSF_DI_ADAPTERS_QWEN_QWEN4_MROPE_HPP
#define NDNSF_DI_ADAPTERS_QWEN_QWEN4_MROPE_HPP

#include <cstdint>
#include <vector>

namespace ndnsf::di::qwen4 {

struct MropeFrequencies
{
  std::vector<float> cos;
  std::vector<float> sin;
};

/** Qwen4 text M-RoPE frequencies for one position tuple. */
MropeFrequencies
qwen4MropeFrequencies(std::int64_t text, std::int64_t height, std::int64_t width,
                      std::int64_t headDim, std::int64_t rotaryDim,
                      double theta, std::int64_t sectionT, std::int64_t sectionH,
                      std::int64_t sectionW);

/** Apply partial RoPE to [heads, headDim] and leave the non-rotary suffix unchanged. */
std::vector<float>
qwen4ApplyMrope(const std::vector<float>& input, std::int64_t heads,
                std::int64_t headDim, const MropeFrequencies& frequencies);

} // namespace ndnsf::di::qwen4

#endif
