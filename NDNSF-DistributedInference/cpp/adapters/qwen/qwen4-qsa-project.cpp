#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-qsa-project.hpp"

#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-mrope.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-ple.hpp"

#include <cmath>
#include <limits>
#include <stdexcept>

namespace ndnsf::di::qwen4 {
namespace {

void
normHead(std::vector<float>& values, std::int64_t offset, std::int64_t headDim,
         const std::vector<float>& weight)
{
  double sum = 0;
  for (std::int64_t index = 0; index < headDim; ++index) {
    const auto value = values[static_cast<std::size_t>(offset + index)];
    sum += static_cast<double>(value) * value;
  }
  const auto scale = static_cast<float>(1.0 / std::sqrt(sum / headDim + 1e-6));
  for (std::int64_t index = 0; index < headDim; ++index)
    values[static_cast<std::size_t>(offset + index)] *=
      scale * (1.0F + weight[static_cast<std::size_t>(index)]);
}

} // namespace

QsaProjected
qwen4QsaProject(const std::vector<float>& hidden, std::int64_t hiddenSize,
                const std::vector<float>& qkWeight, const std::vector<float>& qNorm,
                const std::vector<float>& kNorm, std::int64_t queryHeads,
                std::int64_t kvHeads, std::int64_t headDim,
                const std::vector<float>& cos, const std::vector<float>& sin,
                std::int64_t tokens)
{
  const auto limit = std::numeric_limits<std::int64_t>::max();
  if (hiddenSize <= 0 || tokens <= 0 || queryHeads <= 0 || kvHeads <= 0 || headDim <= 0 ||
      queryHeads > limit - kvHeads || queryHeads + kvHeads > limit / headDim ||
      tokens > limit / hiddenSize || tokens > limit / headDim)
    throw std::invalid_argument("QWEN4_QSA_PROJECT");
  const auto rotaryDim = cos.size() / tokens;
  const auto queryWidth = queryHeads * headDim;
  const auto rowWidth = (queryHeads + kvHeads) * headDim;
  if (rowWidth > limit / hiddenSize || tokens > limit / rowWidth ||
      hidden.size() != static_cast<std::size_t>(tokens * hiddenSize) ||
      qNorm.size() != static_cast<std::size_t>(headDim) ||
      kNorm.size() != static_cast<std::size_t>(headDim) ||
      rotaryDim == 0 || rotaryDim > static_cast<std::size_t>(headDim) || rotaryDim % 2 != 0 ||
      cos.size() != tokens * rotaryDim || sin.size() != cos.size() ||
      qkWeight.size() != static_cast<std::size_t>(rowWidth * hiddenSize))
    throw std::invalid_argument("QWEN4_QSA_PROJECT");
  const auto projected = qwen4PleLinear(hidden, tokens, hiddenSize, rowWidth, qkWeight);
  QsaProjected result;
  result.query.reserve(tokens * queryWidth);
  result.key.reserve(tokens * kvHeads * headDim);
  std::vector<float> query;
  MropeFrequencies frequencies;
  for (std::int64_t token = 0; token < tokens; ++token) {
    const auto row = projected.begin() + token * rowWidth;
    query.assign(row, row + queryWidth);
    for (std::int64_t head = 0; head < queryHeads; ++head)
      normHead(query, head * headDim, headDim, qNorm);
    const auto position = token * rotaryDim;
    frequencies.cos.assign(cos.begin() + position, cos.begin() + position + rotaryDim);
    frequencies.sin.assign(sin.begin() + position, sin.begin() + position + rotaryDim);
    const auto rotated = qwen4ApplyMrope(query, queryHeads, headDim, frequencies);
    result.query.insert(result.query.end(), rotated.begin(), rotated.end());
    result.key.insert(result.key.end(), row + queryWidth, row + rowWidth);
  }
  return result;
}

} // namespace ndnsf::di::qwen4
