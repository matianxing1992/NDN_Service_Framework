#ifndef NDNSF_DI_ADAPTERS_QWEN_QWEN4_DELTA_DECODE_HPP
#define NDNSF_DI_ADAPTERS_QWEN_QWEN4_DELTA_DECODE_HPP

#include <cstdint>
#include <vector>

namespace ndnsf::di::qwen4 {

struct GatedDeltaWeights
{
  std::vector<float> inQkv;
  std::vector<float> inZ;
  std::vector<float> inB;
  std::vector<float> inA;
  std::vector<float> conv;
  std::vector<float> out;
  std::vector<float> normGated;
  std::vector<float> aLog;
  std::vector<float> dtBias;
};

struct GatedDeltaState
{
  std::vector<float> conv;
  std::vector<float> recurrent;
};

struct GatedDeltaResult
{
  std::vector<float> output;
  GatedDeltaState state;
};

/** One-token Gated DeltaNet decode block, excluding the external projections' input state. */
GatedDeltaResult
qwen4GatedDeltaDecode(const std::vector<float>& hidden, const GatedDeltaWeights& weights,
                      const GatedDeltaState& state, std::int64_t hiddenSize,
                      std::int64_t keyHeads, std::int64_t valueHeads,
                      std::int64_t keyDim, std::int64_t valueDim, float epsilon);

} // namespace ndnsf::di::qwen4

#endif
