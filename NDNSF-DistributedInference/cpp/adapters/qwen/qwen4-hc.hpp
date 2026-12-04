#ifndef NDNSF_DI_ADAPTERS_QWEN_QWEN4_HC_HPP
#define NDNSF_DI_ADAPTERS_QWEN_QWEN4_HC_HPP

#include <cstdint>
#include <vector>

namespace ndnsf::di::qwen4 {

struct HcWeights
{
  std::vector<float> norm;
  std::vector<float> down;
  std::vector<float> up;
  std::vector<float> block;
};

struct HcResult
{
  std::vector<float> mixed;
  std::vector<float> injection;
};

/** Qwen4 four-stream hyper-connection mixer. */
HcResult
qwen4HcMix(const std::vector<float>& hidden, std::int64_t tokens,
           std::int64_t streams, std::int64_t hiddenSize, std::int64_t lowrank,
           const HcWeights& weights, float epsilon, bool withInjection);

} // namespace ndnsf::di::qwen4

#endif
