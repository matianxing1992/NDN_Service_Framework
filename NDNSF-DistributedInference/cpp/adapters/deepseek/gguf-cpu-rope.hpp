#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_ROPE_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_ROPE_HPP

#include "deepseek-v41-gguf.hpp"

#include <ggml.h>

#include <cmath>

namespace ndnsf::di::deepseek {

inline bool
supportsGgufCompressedRotary(const GgufPipelineGraph& graph)
{
  const auto& facts = graph.compressedAttention;
  const auto& window = graph.windowAttention;
  return window.rotaryWidth && window.rotaryWidth % 2 == 0 &&
         window.rotaryWidth <= window.keyWidth && window.rotaryWidth <= facts.indexWidth &&
         facts.rotaryScaling == "yarn" && facts.originalContextTokens > 0 &&
         facts.originalContextTokens <= graph.maxContextTokens && facts.rotaryBase > 1.0f &&
         facts.rotaryFactor >= 1.0f && facts.yarnBetaFast >= facts.yarnBetaSlow &&
         facts.yarnBetaSlow > 0.0f;
}

/** Apply the same compressed YaRN tail to queries, latents and index keys. */
inline ggml_tensor*
applyGgufCompressedRotary(ggml_context* ctx, ggml_tensor* value, ggml_tensor* positions,
                          std::uint32_t rotaryWidth, const GgufCompressedAttentionFacts& facts,
                          bool inverse = false)
{
  const auto scale = 1.0f / facts.rotaryFactor;
  const auto correction = 1.0f / (1.0f + 0.1f * std::log(facts.rotaryFactor));
  const auto op = inverse ? ggml_rope_ext_back : ggml_rope_ext;
  auto* rotated = op(ctx, value, positions, nullptr, rotaryWidth, GGML_ROPE_TYPE_NORMAL,
    facts.originalContextTokens, facts.rotaryBase, scale, 1.0f, correction,
    facts.yarnBetaFast, facts.yarnBetaSlow);
  return ggml_rope_set_offset(rotated, value->ne[0] - rotaryWidth);
}

} // namespace ndnsf::di::deepseek

#endif // NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_ROPE_HPP
