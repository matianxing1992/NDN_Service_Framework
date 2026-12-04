#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-moe.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <stdexcept>

namespace ndnsf::di::qwen4 {

MoeRouting
qwen4MoeRoute(const std::vector<float>& hidden, std::int64_t tokens,
              std::int64_t hiddenSize, std::int64_t experts, std::int64_t topK,
              const std::vector<float>& weight)
{
  if (tokens <= 0 || hiddenSize <= 0 || experts <= 0 || topK <= 0 || topK > experts ||
      hidden.size() != static_cast<std::size_t>(tokens * hiddenSize) ||
      weight.size() != static_cast<std::size_t>(experts * hiddenSize) ||
      experts > std::numeric_limits<std::int64_t>::max() / hiddenSize)
    throw std::invalid_argument("QWEN4_MOE_ROUTER");
  MoeRouting result;
  result.indices.resize(static_cast<std::size_t>(tokens * topK));
  result.weights.resize(static_cast<std::size_t>(tokens * topK));
  std::vector<float> probabilities(static_cast<std::size_t>(experts));
  std::vector<std::int64_t> order(static_cast<std::size_t>(experts));
  for (std::int64_t token = 0; token < tokens; ++token) {
    float maximum = -std::numeric_limits<float>::infinity();
    for (std::int64_t expert = 0; expert < experts; ++expert) {
      double logit = 0;
      for (std::int64_t column = 0; column < hiddenSize; ++column)
        logit += static_cast<double>(hidden[static_cast<std::size_t>(token * hiddenSize + column)]) *
                 weight[static_cast<std::size_t>(expert * hiddenSize + column)];
      probabilities[static_cast<std::size_t>(expert)] = static_cast<float>(logit);
      maximum = std::max(maximum, probabilities[static_cast<std::size_t>(expert)]);
    }
    double total = 0;
    for (auto& value : probabilities) {
      value = std::exp(value - maximum);
      total += value;
    }
    for (auto& value : probabilities) value = static_cast<float>(value / total);
    std::iota(order.begin(), order.end(), 0);
    std::partial_sort(order.begin(), order.begin() + topK, order.end(),
      [&](auto left, auto right) {
        if (probabilities[static_cast<std::size_t>(left)] !=
            probabilities[static_cast<std::size_t>(right)])
          return probabilities[static_cast<std::size_t>(left)] >
                 probabilities[static_cast<std::size_t>(right)];
        return left < right;
      });
    double topTotal = 0;
    for (std::int64_t index = 0; index < topK; ++index)
      topTotal += probabilities[static_cast<std::size_t>(order[static_cast<std::size_t>(index)])];
    for (std::int64_t index = 0; index < topK; ++index) {
      const auto expert = order[static_cast<std::size_t>(index)];
      result.indices[static_cast<std::size_t>(token * topK + index)] = expert;
      result.weights[static_cast<std::size_t>(token * topK + index)] =
        static_cast<float>(probabilities[static_cast<std::size_t>(expert)] / topTotal);
    }
  }
  return result;
}

} // namespace ndnsf::di::qwen4
