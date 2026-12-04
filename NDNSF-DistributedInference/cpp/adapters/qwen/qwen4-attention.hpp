#ifndef NDNSF_DI_ADAPTERS_QWEN_QWEN4_ATTENTION_HPP
#define NDNSF_DI_ADAPTERS_QWEN_QWEN4_ATTENTION_HPP

#include <cstdint>
#include <vector>

namespace ndnsf::di::qwen4 {

struct AttentionWeights
{
  std::vector<float> qProj;
  std::vector<float> kProj;
  std::vector<float> vProj;
  std::vector<float> oProj;
  std::vector<float> qNorm;
  std::vector<float> kNorm;
};

struct AttentionState
{
  std::vector<float> keys;
  std::vector<float> values;
};

struct AttentionResult
{
  std::vector<float> output;
  AttentionState state;
};

/** One-token decode step of Qwen4 full attention with optional selected-token mask. */
AttentionResult
qwen4AttentionStep(const std::vector<float>& hidden, const AttentionWeights& weights,
                   const AttentionState& state, std::int64_t hiddenSize,
                   std::int64_t heads, std::int64_t kvHeads, std::int64_t headDim,
                   const std::vector<float>& cos, const std::vector<float>& sin,
                   const std::vector<std::int64_t>& selected);

} // namespace ndnsf::di::qwen4

#endif
