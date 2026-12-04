#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-gated-norm.hpp"

#include <cmath>
#include <stdexcept>

namespace ndnsf::di::qwen4 {

std::vector<float>
qwen4RmsNormGated(const std::vector<float>& input, const std::vector<float>& gate,
                  std::int64_t heads, std::int64_t headDim, float epsilon,
                  const std::vector<float>& weight)
{
  if (heads <= 0 || headDim <= 0 || epsilon < 0 ||
      input.size() != static_cast<std::size_t>(heads * headDim) ||
      gate.size() != input.size() ||
      weight.size() != static_cast<std::size_t>(headDim))
    throw std::invalid_argument("QWEN4_GATED_NORM");
  std::vector<float> output(input.size());
  for (std::int64_t head = 0; head < heads; ++head) {
    const auto base = static_cast<std::size_t>(head * headDim);
    double variance = 0;
    for (std::int64_t index = 0; index < headDim; ++index)
      variance += static_cast<double>(input[base + index]) * input[base + index];
    const auto scale = static_cast<float>(1.0 / std::sqrt(variance / headDim + epsilon));
    for (std::int64_t index = 0; index < headDim; ++index) {
      const auto normalized = input[base + index] * scale * weight[static_cast<std::size_t>(index)];
      const auto gated = gate[base + index];
      output[base + index] = normalized * (gated / (1.0F + std::exp(-gated)));
    }
  }
  return output;
}

} // namespace ndnsf::di::qwen4
