#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-hc.hpp"

#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-ple.hpp"

#include <cmath>
#include <limits>
#include <stdexcept>

namespace ndnsf::di::qwen4 {

HcResult
qwen4HcMix(const std::vector<float>& hidden, std::int64_t tokens,
           std::int64_t streams, std::int64_t hiddenSize, std::int64_t lowrank,
           const HcWeights& weights, float epsilon, bool withInjection)
{
  if (tokens <= 0 || streams <= 0 || hiddenSize <= 0 || lowrank <= 0 || epsilon < 0 ||
      streams > std::numeric_limits<std::int64_t>::max() / hiddenSize ||
      hidden.size() != static_cast<std::size_t>(tokens * streams * hiddenSize))
    throw std::invalid_argument("QWEN4_HC_INPUT");
  const auto channels = streams * hiddenSize;
  if (weights.norm.size() != static_cast<std::size_t>(channels) ||
      weights.down.size() != static_cast<std::size_t>(lowrank * channels) ||
      weights.up.size() != static_cast<std::size_t>(channels * lowrank) ||
      (withInjection && weights.block.size() != static_cast<std::size_t>(streams * channels)))
    throw std::invalid_argument("QWEN4_HC_WEIGHTS");
  const auto normed = qwen4PleRmsNorm(hidden, tokens, streams, hiddenSize, epsilon,
                                      weights.norm);
  auto down = qwen4PleLinear(normed, tokens, channels, lowrank, weights.down);
  for (auto& value : down) {
    const auto scaled = value / static_cast<float>(streams);
    value = scaled / (1.0F + std::exp(-scaled));
  }
  const auto up = qwen4PleLinear(down, tokens, lowrank, channels, weights.up);
  std::vector<float> mixWeight(up.size());
  for (std::size_t index = 0; index < up.size(); ++index)
    mixWeight[index] = 1.0F / (1.0F + std::exp(-up[index]));
  HcResult result;
  result.mixed.assign(static_cast<std::size_t>(tokens * hiddenSize), 0.0F);
  for (std::int64_t token = 0; token < tokens; ++token)
    for (std::int64_t stream = 0; stream < streams; ++stream)
      for (std::int64_t column = 0; column < hiddenSize; ++column) {
        const auto index = static_cast<std::size_t>((token * streams + stream) * hiddenSize + column);
        const auto normalized = static_cast<std::size_t>(token * channels + stream * hiddenSize + column);
        result.mixed[static_cast<std::size_t>(token * hiddenSize + column)] +=
          mixWeight[index] * normed[normalized] / static_cast<float>(streams);
      }
  if (!withInjection) return result;
  const auto block = qwen4PleLinear(normed, tokens, channels, streams, weights.block);
  result.injection.resize(static_cast<std::size_t>(tokens * streams));
  for (std::size_t index = 0; index < block.size(); ++index)
    result.injection[index] =
      2.0F / (1.0F + std::exp(-block[index] / static_cast<float>(streams)));
  return result;
}

std::vector<float>
qwen4HcExpand(const std::vector<float>& hyper, const std::vector<float>& sublayer,
              const std::vector<float>& injection, std::int64_t tokens,
              std::int64_t streams, std::int64_t hiddenSize)
{
  if (tokens <= 0 || streams <= 0 || hiddenSize <= 0 ||
      hyper.size() != static_cast<std::size_t>(tokens * streams * hiddenSize) ||
      sublayer.size() != static_cast<std::size_t>(tokens * hiddenSize) ||
      injection.size() != static_cast<std::size_t>(tokens * streams))
    throw std::invalid_argument("QWEN4_HC_EXPAND");
  std::vector<float> output(hyper.size());
  for (std::int64_t token = 0; token < tokens; ++token)
    for (std::int64_t stream = 0; stream < streams; ++stream)
      for (std::int64_t column = 0; column < hiddenSize; ++column) {
        const auto index = static_cast<std::size_t>((token * streams + stream) * hiddenSize + column);
        output[index] = hyper[index] +
          sublayer[static_cast<std::size_t>(token * hiddenSize + column)] *
          injection[static_cast<std::size_t>(token * streams + stream)];
      }
  return output;
}

} // namespace ndnsf::di::qwen4
