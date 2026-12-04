#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-attention.hpp"

#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-mrope.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-ple.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace ndnsf::di::qwen4 {
namespace {

void
rmsNorm1d(std::vector<float>& values, const std::vector<float>& weight, float epsilon)
{
  double sum = 0;
  for (const auto value : values) sum += static_cast<double>(value) * value;
  const auto scale = static_cast<float>(1.0 / std::sqrt(sum / values.size() + epsilon));
  for (std::size_t index = 0; index < values.size(); ++index)
    values[index] *= scale * (1.0F + weight[index]);
}

} // namespace

AttentionResult
qwen4AttentionStep(const std::vector<float>& hidden, const AttentionWeights& weights,
                   const AttentionState& state, std::int64_t hiddenSize,
                   std::int64_t heads, std::int64_t kvHeads, std::int64_t headDim,
                   const std::vector<float>& cos, const std::vector<float>& sin,
                   const std::vector<std::int64_t>& selected)
{
  const auto queryWidth = heads * headDim;
  const auto kvWidth = kvHeads * headDim;
  const auto cachedTokens = kvWidth == 0 ? 0 :
    static_cast<std::int64_t>(state.keys.size() / static_cast<std::size_t>(kvWidth));
  if (hiddenSize <= 0 || heads <= 0 || kvHeads <= 0 || heads % kvHeads != 0 ||
      headDim <= 0 || static_cast<std::int64_t>(hidden.size()) != hiddenSize ||
      weights.qProj.size() != static_cast<std::size_t>(2 * queryWidth * hiddenSize) ||
      weights.kProj.size() != static_cast<std::size_t>(kvWidth * hiddenSize) ||
      weights.vProj.size() != weights.kProj.size() ||
      weights.oProj.size() != static_cast<std::size_t>(hiddenSize * queryWidth) ||
      weights.qNorm.size() != static_cast<std::size_t>(headDim) ||
      weights.kNorm.size() != static_cast<std::size_t>(headDim) ||
      state.keys.size() != state.values.size() ||
      state.keys.size() % static_cast<std::size_t>(kvWidth) != 0 ||
      cos.empty() || cos.size() > static_cast<std::size_t>(headDim) ||
      cos.size() % 2 != 0 || sin.size() != cos.size())
    throw std::invalid_argument("QWEN4_ATTENTION");
  const auto projected = qwen4PleLinear(hidden, 1, hiddenSize, 2 * queryWidth,
                                        weights.qProj);
  std::vector<float> query(static_cast<std::size_t>(queryWidth));
  std::vector<float> gate(static_cast<std::size_t>(queryWidth));
  for (std::int64_t head = 0; head < heads; ++head) {
    const auto source = static_cast<std::size_t>(head * 2 * headDim);
    std::copy_n(projected.begin() + source, headDim,
                query.begin() + head * headDim);
    std::copy_n(projected.begin() + source + headDim, headDim,
                gate.begin() + head * headDim);
  }
  auto key = qwen4PleLinear(hidden, 1, hiddenSize, kvWidth, weights.kProj);
  const auto value = qwen4PleLinear(hidden, 1, hiddenSize, kvWidth, weights.vProj);
  for (std::int64_t head = 0; head < heads; ++head) {
    std::vector<float> slice(query.begin() + head * headDim,
                             query.begin() + (head + 1) * headDim);
    rmsNorm1d(slice, weights.qNorm, 1e-6F);
    std::copy(slice.begin(), slice.end(), query.begin() + head * headDim);
  }
  for (std::int64_t head = 0; head < kvHeads; ++head) {
    std::vector<float> slice(key.begin() + head * headDim,
                             key.begin() + (head + 1) * headDim);
    rmsNorm1d(slice, weights.kNorm, 1e-6F);
    std::copy(slice.begin(), slice.end(), key.begin() + head * headDim);
  }
  MropeFrequencies frequencies{cos, sin};
  const auto queryRope = qwen4ApplyMrope(query, heads, headDim, frequencies);
  const auto keyRope = qwen4ApplyMrope(key, kvHeads, headDim, frequencies);
  AttentionResult result;
  result.state.keys = state.keys;
  result.state.values = state.values;
  result.state.keys.insert(result.state.keys.end(), keyRope.begin(), keyRope.end());
  result.state.values.insert(result.state.values.end(), value.begin(), value.end());
  const auto tokens = cachedTokens + 1;
  const auto group = heads / kvHeads;
  std::vector<float> attended(static_cast<std::size_t>(queryWidth), 0.0F);
  for (std::int64_t head = 0; head < heads; ++head) {
    const auto kvHead = head / group;
    std::vector<double> logits(static_cast<std::size_t>(tokens));
    double maximum = -std::numeric_limits<double>::infinity();
    for (std::int64_t token = 0; token < tokens; ++token) {
      const auto visible = selected.empty() ||
        std::find(selected.begin(), selected.end(), token) != selected.end();
      if (!visible) {
        logits[static_cast<std::size_t>(token)] = -std::numeric_limits<double>::infinity();
        continue;
      }
      double dot = 0;
      for (std::int64_t column = 0; column < headDim; ++column)
        dot += static_cast<double>(queryRope[static_cast<std::size_t>(head * headDim + column)]) *
               result.state.keys[static_cast<std::size_t>(token * kvWidth +
                                                          kvHead * headDim + column)];
      const auto score = dot / std::sqrt(static_cast<double>(headDim));
      logits[static_cast<std::size_t>(token)] = score;
      maximum = std::max(maximum, score);
    }
    double total = 0;
    for (auto& value : logits) {
      value = std::isfinite(value) ? std::exp(value - maximum) : 0.0;
      total += value;
    }
    for (std::int64_t token = 0; token < tokens; ++token) {
      const auto probability = logits[static_cast<std::size_t>(token)] / total;
      for (std::int64_t column = 0; column < headDim; ++column)
        attended[static_cast<std::size_t>(head * headDim + column)] +=
          static_cast<float>(probability) *
          result.state.values[static_cast<std::size_t>(token * kvWidth +
                                                     kvHead * headDim + column)];
    }
  }
  for (std::int64_t index = 0; index < queryWidth; ++index) {
    const auto gated = 1.0F / (1.0F + std::exp(-gate[static_cast<std::size_t>(index)]));
    attended[static_cast<std::size_t>(index)] *= gated;
  }
  result.output = qwen4PleLinear(attended, 1, queryWidth, hiddenSize, weights.oProj);
  return result;
}

} // namespace ndnsf::di::qwen4
