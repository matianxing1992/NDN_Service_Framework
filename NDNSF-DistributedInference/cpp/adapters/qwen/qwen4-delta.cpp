#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-delta.hpp"

#include <cmath>
#include <limits>
#include <stdexcept>

namespace ndnsf::di::qwen4 {
namespace {

float
l2norm(const float* values, std::int64_t size)
{
  double sum = 0;
  for (std::int64_t index = 0; index < size; ++index)
    sum += static_cast<double>(values[index]) * values[index];
  return static_cast<float>(1.0 / std::sqrt(sum + 1e-12));
}

} // namespace

GatedDeltaStepResult
qwen4GatedDeltaStep(const std::vector<float>& query, const std::vector<float>& key,
                    const std::vector<float>& value, const std::vector<float>& beta,
                    const std::vector<float>& g, const std::vector<float>& state,
                    std::int64_t keyHeads, std::int64_t valueHeads,
                    std::int64_t keyDim, std::int64_t valueDim)
{
  if (keyHeads <= 0 || valueHeads <= 0 || keyHeads > valueHeads ||
      valueHeads % keyHeads != 0 || keyDim <= 0 || valueDim <= 0 ||
      static_cast<std::int64_t>(query.size()) != keyHeads * keyDim ||
      static_cast<std::int64_t>(key.size()) != keyHeads * keyDim ||
      static_cast<std::int64_t>(value.size()) != valueHeads * valueDim ||
      static_cast<std::int64_t>(beta.size()) != valueHeads ||
      static_cast<std::int64_t>(g.size()) != valueHeads ||
      static_cast<std::int64_t>(state.size()) != valueHeads * keyDim * valueDim)
    throw std::invalid_argument("QWEN4_DELTA_STEP");
  const auto group = valueHeads / keyHeads;
  GatedDeltaStepResult result;
  result.output.assign(static_cast<std::size_t>(valueHeads * valueDim), 0.0F);
  result.state = state;
  std::vector<float> normalizedQ(static_cast<std::size_t>(keyHeads * keyDim));
  std::vector<float> normalizedK(normalizedQ.size());
  for (std::int64_t head = 0; head < keyHeads; ++head) {
    const auto* q = query.data() + head * keyDim;
    const auto* k = key.data() + head * keyDim;
    const auto qScale = l2norm(q, keyDim) / static_cast<float>(std::sqrt(static_cast<double>(keyDim)));
    const auto kScale = l2norm(k, keyDim);
    for (std::int64_t index = 0; index < keyDim; ++index) {
      normalizedQ[static_cast<std::size_t>(head * keyDim + index)] = q[index] * qScale;
      normalizedK[static_cast<std::size_t>(head * keyDim + index)] = k[index] * kScale;
    }
  }
  for (std::int64_t head = 0; head < valueHeads; ++head) {
    const auto keyHead = head / group;
    auto* headState = result.state.data() + head * keyDim * valueDim;
    const auto* q = normalizedQ.data() + keyHead * keyDim;
    const auto* k = normalizedK.data() + keyHead * keyDim;
    const auto* v = value.data() + head * valueDim;
    const auto decay = std::exp(g[static_cast<std::size_t>(head)]);
    for (std::int64_t i = 0; i < keyDim; ++i)
      for (std::int64_t j = 0; j < valueDim; ++j)
        headState[i * valueDim + j] *= decay;
    std::vector<float> memory(static_cast<std::size_t>(valueDim), 0.0F);
    for (std::int64_t i = 0; i < keyDim; ++i)
      for (std::int64_t j = 0; j < valueDim; ++j)
        memory[static_cast<std::size_t>(j)] += headState[i * valueDim + j] * k[i];
    const auto rate = beta[static_cast<std::size_t>(head)];
    for (std::int64_t i = 0; i < keyDim; ++i)
      for (std::int64_t j = 0; j < valueDim; ++j)
        headState[i * valueDim + j] += k[i] * (v[j] - memory[static_cast<std::size_t>(j)]) * rate;
    for (std::int64_t i = 0; i < keyDim; ++i)
      for (std::int64_t j = 0; j < valueDim; ++j)
        result.output[static_cast<std::size_t>(head * valueDim + j)] +=
          headState[i * valueDim + j] * q[i];
  }
  return result;
}

} // namespace ndnsf::di::qwen4
