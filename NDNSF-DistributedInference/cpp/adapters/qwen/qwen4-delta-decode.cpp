#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-delta-decode.hpp"

#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-delta.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-delta-conv.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-gated-norm.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-ple.hpp"

#include <cmath>
#include <stdexcept>

namespace ndnsf::di::qwen4 {

GatedDeltaResult
qwen4GatedDeltaDecode(const std::vector<float>& hidden, const GatedDeltaWeights& weights,
                      const GatedDeltaState& state, std::int64_t hiddenSize,
                      std::int64_t keyHeads, std::int64_t valueHeads,
                      std::int64_t keyDim, std::int64_t valueDim, float epsilon)
{
  const auto convDim = 2 * keyHeads * keyDim + valueHeads * valueDim;
  const auto valueWidth = valueHeads * valueDim;
  if (hiddenSize <= 0 || keyHeads <= 0 || valueHeads <= 0 || keyDim <= 0 || valueDim <= 0 ||
      static_cast<std::int64_t>(hidden.size()) != hiddenSize ||
      weights.inQkv.size() != static_cast<std::size_t>(convDim * hiddenSize) ||
      weights.inZ.size() != static_cast<std::size_t>(valueWidth * hiddenSize) ||
      weights.inB.size() != static_cast<std::size_t>(valueHeads * hiddenSize) ||
      weights.inA.size() != static_cast<std::size_t>(valueHeads * hiddenSize) ||
      weights.conv.size() != static_cast<std::size_t>(convDim * 4) ||
      weights.out.size() != static_cast<std::size_t>(hiddenSize * valueWidth) ||
      weights.normGated.size() != static_cast<std::size_t>(valueDim) ||
      weights.aLog.size() != static_cast<std::size_t>(valueHeads) ||
      weights.dtBias.size() != static_cast<std::size_t>(valueHeads) ||
      state.conv.size() != static_cast<std::size_t>(convDim * 3) ||
      state.recurrent.size() != static_cast<std::size_t>(valueHeads * keyDim * valueDim))
    throw std::invalid_argument("QWEN4_DELTA_DECODE");
  const auto qkv = qwen4PleLinear(hidden, 1, hiddenSize, convDim, weights.inQkv);
  const auto z = qwen4PleLinear(hidden, 1, hiddenSize, valueWidth, weights.inZ);
  const auto b = qwen4PleLinear(hidden, 1, hiddenSize, valueHeads, weights.inB);
  const auto a = qwen4PleLinear(hidden, 1, hiddenSize, valueHeads, weights.inA);
  const auto conv = qwen4GatedDeltaConv(qkv, 1, convDim, weights.conv, state.conv);
  const auto keyWidth = keyHeads * keyDim;
  const auto valueOffset = 2 * keyWidth;
  std::vector<float> query(qkv.begin(), qkv.begin() + keyWidth);
  std::vector<float> key(qkv.begin() + keyWidth, qkv.begin() + valueOffset);
  std::vector<float> value(qkv.begin() + valueOffset, qkv.end());
  std::copy(conv.output.begin(), conv.output.begin() + keyWidth, query.begin());
  std::copy(conv.output.begin() + keyWidth, conv.output.begin() + valueOffset, key.begin());
  std::copy(conv.output.begin() + valueOffset, conv.output.end(), value.begin());
  std::vector<float> beta(static_cast<std::size_t>(valueHeads));
  std::vector<float> g(static_cast<std::size_t>(valueHeads));
  for (std::int64_t head = 0; head < valueHeads; ++head) {
    beta[static_cast<std::size_t>(head)] = 1.0F / (1.0F + std::exp(-b[static_cast<std::size_t>(head)]));
    const auto x = a[static_cast<std::size_t>(head)] + weights.dtBias[static_cast<std::size_t>(head)];
    const auto softplus = x > 20 ? x : std::log1p(std::exp(x));
    g[static_cast<std::size_t>(head)] =
      -std::exp(weights.aLog[static_cast<std::size_t>(head)]) * softplus;
  }
  const auto delta = qwen4GatedDeltaStep(query, key, value, beta, g, state.recurrent,
                                         keyHeads, valueHeads, keyDim, valueDim);
  const auto gated = qwen4RmsNormGated(delta.output, z, valueHeads, valueDim, epsilon,
                                       weights.normGated);
  GatedDeltaResult result;
  result.output = qwen4PleLinear(gated, 1, valueWidth, hiddenSize, weights.out);
  result.state.conv = conv.state;
  result.state.recurrent = delta.state;
  return result;
}

} // namespace ndnsf::di::qwen4
