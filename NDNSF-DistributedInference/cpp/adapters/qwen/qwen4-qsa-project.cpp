#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-qsa-project.hpp"

#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-mrope.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-ple.hpp"

#include <cmath>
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
                const std::vector<float>& cos, const std::vector<float>& sin)
{
  const auto width = static_cast<std::int64_t>(hidden.size());
  if (hiddenSize <= 0 || width != hiddenSize || queryHeads <= 0 || kvHeads <= 0 ||
      headDim <= 0 || qNorm.size() != static_cast<std::size_t>(headDim) ||
      kNorm.size() != static_cast<std::size_t>(headDim) ||
      cos.size() != static_cast<std::size_t>(headDim) ||
      sin.size() != static_cast<std::size_t>(headDim) ||
      qkWeight.size() != static_cast<std::size_t>((queryHeads + kvHeads) * headDim *
                                                  hiddenSize))
    throw std::invalid_argument("QWEN4_QSA_PROJECT");
  const auto projected = qwen4PleLinear(hidden, 1, hiddenSize,
                                        (queryHeads + kvHeads) * headDim, qkWeight);
  QsaProjected result;
  result.query.assign(projected.begin(),
                      projected.begin() + queryHeads * headDim);
  result.key.assign(projected.begin() + queryHeads * headDim, projected.end());
  for (std::int64_t head = 0; head < queryHeads; ++head)
    normHead(result.query, head * headDim, headDim, qNorm);
  for (std::int64_t head = 0; head < kvHeads; ++head)
    normHead(result.key, head * headDim, headDim, kNorm);
  MropeFrequencies frequencies{cos, sin};
  result.query = qwen4ApplyMrope(result.query, queryHeads, headDim, frequencies);
  result.key = qwen4ApplyMrope(result.key, kvHeads, headDim, frequencies);
  return result;
}

} // namespace ndnsf::di::qwen4
