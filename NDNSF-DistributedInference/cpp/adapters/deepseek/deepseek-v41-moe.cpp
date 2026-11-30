#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-moe.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <stdexcept>

namespace ndnsf::di::deepseek {
namespace {

void
require(bool condition, const std::string& message)
{
  if (!condition)
    throw std::invalid_argument("deepseek v41 moe reference: " + message);
}

} // namespace

std::vector<DeepSeekV41MoeRoute>
referenceMoeRouting(const std::vector<float>& logits, std::uint64_t tokens,
                    std::uint64_t experts, std::uint64_t topK)
{
  require(tokens > 0 && experts > 0, "routing shape is empty");
  require(topK > 0 && topK <= experts, "topK is outside the expert range");
  require(logits.size() == tokens * experts, "logit count differs from [tokens, experts]");
  std::vector<DeepSeekV41MoeRoute> routes(tokens);
  for (std::uint64_t token = 0; token < tokens; ++token) {
    std::vector<std::pair<float, std::uint64_t>> scored;
    scored.reserve(experts);
    float total = 0.0f;
    for (std::uint64_t expert = 0; expert < experts; ++expert) {
      const auto logit = logits.at(token * experts + expert);
      require(std::isfinite(logit), "router logit is not finite");
      const auto gate = 1.0f / (1.0f + std::exp(-logit));
      scored.emplace_back(gate, expert);
      total += gate;
    }
    std::sort(scored.begin(), scored.end(), [](const auto& left, const auto& right) {
      if (left.first != right.first)
        return left.first > right.first;
      return left.second < right.second;
    });
    auto& route = routes.at(token);
    float selected = 0.0f;
    for (std::uint64_t index = 0; index < topK; ++index) {
      route.expertIds.push_back(scored.at(index).second);
      selected += scored.at(index).first;
    }
    require(selected > 0.0f, "selected expert gates sum to zero");
    for (std::uint64_t index = 0; index < topK; ++index)
      route.weights.push_back(scored.at(index).first / selected);
  }
  return routes;
}

std::vector<float>
referenceSinkhorn(const std::vector<float>& matrix, std::uint64_t rows,
                  std::uint64_t cols, std::uint64_t iterations)
{
  require(rows > 0 && cols > 0, "sinkhorn shape is empty");
  require(matrix.size() == rows * cols, "sinkhorn size differs from [rows, cols]");
  require(iterations > 0, "sinkhorn iteration count is zero");
  std::vector<float> result = matrix;
  for (const auto value : result)
    require(std::isfinite(value) && value > 0.0f, "sinkhorn entry is not positive");
  for (std::uint64_t iteration = 0; iteration < iterations; ++iteration) {
    for (std::uint64_t row = 0; row < rows; ++row) {
      float sum = 0.0f;
      for (std::uint64_t col = 0; col < cols; ++col)
        sum += result.at(row * cols + col);
      for (std::uint64_t col = 0; col < cols; ++col)
        result.at(row * cols + col) /= sum;
    }
    for (std::uint64_t col = 0; col < cols; ++col) {
      float sum = 0.0f;
      for (std::uint64_t row = 0; row < rows; ++row)
        sum += result.at(row * cols + col);
      for (std::uint64_t row = 0; row < rows; ++row)
        result.at(row * cols + col) /= sum;
    }
  }
  return result;
}

std::vector<float>
referenceAttentionSinkSoftmax(const std::vector<float>& scores, float sinkLogit)
{
  require(!scores.empty(), "attention score row is empty");
  require(std::isfinite(sinkLogit), "sink logit is not finite");
  std::vector<float> logits = scores;
  logits.push_back(sinkLogit);
  const auto maximum = *std::max_element(logits.begin(), logits.end());
  float total = 0.0f;
  for (const auto logit : logits) {
    require(std::isfinite(logit), "attention logit is not finite");
    total += std::exp(logit - maximum);
  }
  std::vector<float> result;
  result.reserve(logits.size());
  for (const auto logit : logits)
    result.push_back(std::exp(logit - maximum) / total);
  return result;
}

} // namespace ndnsf::di::deepseek
