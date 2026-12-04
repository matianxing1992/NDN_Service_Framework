#ifndef NDNSF_DI_ADAPTERS_QWEN_QWEN4_DELTA_HPP
#define NDNSF_DI_ADAPTERS_QWEN_QWEN4_DELTA_HPP

#include <cstdint>
#include <vector>

namespace ndnsf::di::qwen4 {

struct GatedDeltaStepResult
{
  std::vector<float> output;
  std::vector<float> state;
};

/** One-token recurrent gated delta rule for a decode step. */
GatedDeltaStepResult
qwen4GatedDeltaStep(const std::vector<float>& query, const std::vector<float>& key,
                    const std::vector<float>& value, const std::vector<float>& beta,
                    const std::vector<float>& g, const std::vector<float>& state,
                    std::int64_t keyHeads, std::int64_t valueHeads,
                    std::int64_t keyDim, std::int64_t valueDim);

} // namespace ndnsf::di::qwen4

#endif
