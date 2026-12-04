#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-moe.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <cstring>
#include <stdexcept>

namespace ndnsf::di::qwen4 {

MoeRouting
qwen4MoeRoute(const std::vector<float>& hidden, std::int64_t tokens,
              std::int64_t hiddenSize, std::int64_t experts, std::int64_t topK,
              const std::vector<float>& weight)
{
  if (tokens <= 0 || hiddenSize <= 0 || experts <= 0 || topK <= 0 || topK > experts ||
      std::max(tokens, experts) > std::numeric_limits<std::int64_t>::max() / hiddenSize ||
      tokens > std::numeric_limits<std::int64_t>::max() / topK ||
      hidden.size() != static_cast<std::size_t>(tokens * hiddenSize) ||
      weight.size() != static_cast<std::size_t>(experts * hiddenSize))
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

std::vector<float>
qwen4MoePartial(const std::vector<float>& hidden, const MoeRouting& routing,
                std::int64_t tokens, std::int64_t hiddenSize, std::int64_t intermediate,
                std::int64_t topK, const std::vector<float>& gateUp,
                const std::vector<float>& down, std::int64_t lo, std::int64_t hi)
{
  if (tokens <= 0 || hiddenSize <= 0 || intermediate <= 0 || topK <= 0 || lo < 0 ||
      hi <= lo || hi > intermediate ||
      hidden.size() != static_cast<std::size_t>(tokens * hiddenSize) ||
      routing.indices.size() != static_cast<std::size_t>(tokens * topK) ||
      routing.weights.size() != routing.indices.size() ||
      gateUp.size() % static_cast<std::size_t>(2 * intermediate * hiddenSize) != 0 ||
      down.size() % static_cast<std::size_t>(hiddenSize * intermediate) != 0)
    throw std::invalid_argument("QWEN4_MOE_PARTIAL");
  const auto experts = gateUp.size() / static_cast<std::size_t>(2 * intermediate * hiddenSize);
  if (down.size() / static_cast<std::size_t>(hiddenSize * intermediate) != experts)
    throw std::invalid_argument("QWEN4_MOE_PARTIAL");
  std::vector<float> output(static_cast<std::size_t>(tokens * hiddenSize), 0.0F);
  for (std::int64_t token = 0; token < tokens; ++token)
    for (std::int64_t choice = 0; choice < topK; ++choice) {
      const auto expert = routing.indices[static_cast<std::size_t>(token * topK + choice)];
      const auto weight = routing.weights[static_cast<std::size_t>(token * topK + choice)];
      if (expert < 0 || expert >= experts || !std::isfinite(weight))
        throw std::invalid_argument("QWEN4_MOE_ROUTING");
      for (std::int64_t channel = lo; channel < hi; ++channel) {
        double gate = 0;
        double up = 0;
        for (std::int64_t column = 0; column < hiddenSize; ++column) {
          const auto input = hidden[static_cast<std::size_t>(token * hiddenSize + column)];
          gate += static_cast<double>(input) *
            gateUp[static_cast<std::size_t>((expert * 2 * intermediate + channel) * hiddenSize +
                                            column)];
          up += static_cast<double>(input) *
            gateUp[static_cast<std::size_t>((expert * 2 * intermediate + intermediate + channel) *
                                            hiddenSize + column)];
        }
        const auto activated = static_cast<float>(gate) /
          (1.0F + std::exp(-static_cast<float>(gate))) * static_cast<float>(up);
        for (std::int64_t column = 0; column < hiddenSize; ++column)
          output[static_cast<std::size_t>(token * hiddenSize + column)] +=
            weight * activated *
            down[static_cast<std::size_t>((expert * hiddenSize + column) * intermediate +
                                          channel)];
      }
    }
  return output;
}

MoeChannelRange
qwen4MoeChannelRange(std::int64_t rank, std::int64_t ranks, std::int64_t intermediate)
{
  if (rank < 0 || ranks <= 0 || rank >= ranks || intermediate <= 0 ||
      intermediate % ranks != 0)
    throw std::invalid_argument("QWEN4_MOE_CHANNEL_RANGE");
  const auto width = intermediate / ranks;
  return {rank * width, (rank + 1) * width};
}

std::vector<float>
qwen4MoeSum(const std::vector<std::vector<float>>& partials, std::size_t elements)
{
  if (partials.empty() || elements == 0)
    throw std::invalid_argument("QWEN4_MOE_SUM");
  std::vector<float> output(elements, 0.0F);
  for (const auto& partial : partials) {
    if (partial.size() != elements) throw std::invalid_argument("QWEN4_MOE_SUM_SHAPE");
    for (std::size_t index = 0; index < elements; ++index) output[index] += partial[index];
  }
  return output;
}

std::vector<float>
qwen4MoeShared(const std::vector<float>& hidden, std::int64_t tokens,
               std::int64_t hiddenSize, std::int64_t intermediate,
               const std::vector<float>& gateProj, const std::vector<float>& upProj,
               const std::vector<float>& downProj, const std::vector<float>& gate)
{
  if (tokens <= 0 || hiddenSize <= 0 || intermediate <= 0 ||
      hidden.size() != static_cast<std::size_t>(tokens * hiddenSize) ||
      gateProj.size() != static_cast<std::size_t>(intermediate * hiddenSize) ||
      upProj.size() != gateProj.size() ||
      downProj.size() != static_cast<std::size_t>(hiddenSize * intermediate) ||
      gate.size() != static_cast<std::size_t>(hiddenSize))
    throw std::invalid_argument("QWEN4_MOE_SHARED");
  std::vector<float> output(static_cast<std::size_t>(tokens * hiddenSize), 0.0F);
  std::vector<float> intermediateValue(static_cast<std::size_t>(intermediate));
  for (std::int64_t token = 0; token < tokens; ++token) {
    for (std::int64_t row = 0; row < intermediate; ++row) {
      double gateDot = 0;
      double upDot = 0;
      for (std::int64_t column = 0; column < hiddenSize; ++column) {
        const auto value = hidden[static_cast<std::size_t>(token * hiddenSize + column)];
        gateDot += static_cast<double>(value) *
          gateProj[static_cast<std::size_t>(row * hiddenSize + column)];
        upDot += static_cast<double>(value) *
          upProj[static_cast<std::size_t>(row * hiddenSize + column)];
      }
      const auto activated = static_cast<float>(gateDot) /
        (1.0F + std::exp(-static_cast<float>(gateDot)));
      intermediateValue[static_cast<std::size_t>(row)] = activated * static_cast<float>(upDot);
    }
    double gateDot = 0;
    for (std::int64_t column = 0; column < hiddenSize; ++column)
      gateDot += static_cast<double>(hidden[static_cast<std::size_t>(token * hiddenSize + column)]) *
                 gate[static_cast<std::size_t>(column)];
    const auto gateValue = 1.0F / (1.0F + std::exp(-static_cast<float>(gateDot)));
    for (std::int64_t column = 0; column < hiddenSize; ++column) {
      double value = 0;
      for (std::int64_t row = 0; row < intermediate; ++row)
        value += static_cast<double>(intermediateValue[static_cast<std::size_t>(row)]) *
                 downProj[static_cast<std::size_t>(column * intermediate + row)];
      output[static_cast<std::size_t>(token * hiddenSize + column)] =
        static_cast<float>(value) * gateValue;
    }
  }
  return output;
}

std::vector<float>
qwen4MoeBlock(const std::vector<std::vector<float>>& routedPartials,
              const std::vector<float>& shared, std::size_t elements)
{
  if (shared.size() != elements)
    throw std::invalid_argument("QWEN4_MOE_BLOCK");
  auto output = qwen4MoeSum(routedPartials, elements);
  for (std::size_t index = 0; index < elements; ++index) output[index] += shared[index];
  return output;
}

std::vector<float>
qwen4MoeForward(const std::vector<float>& hidden, std::int64_t tokens,
                std::int64_t hiddenSize, std::int64_t intermediate,
                std::int64_t experts, std::int64_t topK, const MoeWeights& weights,
                std::int64_t lo, std::int64_t hi)
{
  const auto routing = qwen4MoeRoute(hidden, tokens, hiddenSize, experts, topK,
                                     weights.router);
  const auto routed = qwen4MoePartial(hidden, routing, tokens, hiddenSize, intermediate,
                                      topK, weights.gateUp, weights.down, lo, hi);
  const auto shared = qwen4MoeShared(hidden, tokens, hiddenSize, intermediate,
                                     weights.sharedGateProj, weights.sharedUpProj,
                                     weights.sharedDownProj, weights.sharedGate);
  return qwen4MoeBlock({routed}, shared, static_cast<std::size_t>(tokens * hiddenSize));
}


std::vector<float>
qwen4MoeExpertPartial(const std::vector<float>& hidden, const MoeRouting& routing,
                      std::int64_t tokens, std::int64_t hiddenSize,
                      std::int64_t intermediate, std::int64_t topK,
                      const std::vector<float>& gateUp,
                      const std::vector<float>& down,
                      std::int64_t expertBegin, std::int64_t expertEnd)
{
  if (tokens <= 0 || hiddenSize <= 0 || intermediate <= 0 || topK <= 0 ||
      expertBegin < 0 || expertEnd <= expertBegin ||
      hidden.size() != static_cast<std::size_t>(tokens * hiddenSize) ||
      routing.indices.size() != static_cast<std::size_t>(tokens * topK) ||
      routing.weights.size() != routing.indices.size() ||
      gateUp.size() % static_cast<std::size_t>(2 * intermediate * hiddenSize) != 0 ||
      down.size() % static_cast<std::size_t>(hiddenSize * intermediate) != 0)
    throw std::invalid_argument("QWEN4_MOE_EXPERT_PARTIAL");
  const auto experts = gateUp.size() / static_cast<std::size_t>(2 * intermediate * hiddenSize);
  if (expertEnd > static_cast<std::int64_t>(experts) ||
      down.size() / static_cast<std::size_t>(hiddenSize * intermediate) != experts)
    throw std::invalid_argument("QWEN4_MOE_EXPERT_PARTIAL");
  std::vector<float> output(static_cast<std::size_t>(tokens * hiddenSize), 0.0F);
  for (std::int64_t token = 0; token < tokens; ++token)
    for (std::int64_t choice = 0; choice < topK; ++choice) {
      const auto expert = routing.indices[static_cast<std::size_t>(token * topK + choice)];
      const auto weight = routing.weights[static_cast<std::size_t>(token * topK + choice)];
      if (expert < 0 || expert >= static_cast<std::int64_t>(experts) || !std::isfinite(weight))
        throw std::invalid_argument("QWEN4_MOE_ROUTING");
      if (expert < expertBegin || expert >= expertEnd) continue;
      for (std::int64_t channel = 0; channel < intermediate; ++channel) {
        double gate = 0;
        double up = 0;
        for (std::int64_t column = 0; column < hiddenSize; ++column) {
          const auto input = hidden[static_cast<std::size_t>(token * hiddenSize + column)];
          gate += static_cast<double>(input) *
            gateUp[static_cast<std::size_t>((expert * 2 * intermediate + channel) * hiddenSize + column)];
          up += static_cast<double>(input) *
            gateUp[static_cast<std::size_t>((expert * 2 * intermediate + intermediate + channel) *
                                            hiddenSize + column)];
        }
        const auto activated = static_cast<float>(gate) /
          (1.0F + std::exp(-static_cast<float>(gate))) * static_cast<float>(up);
        for (std::int64_t column = 0; column < hiddenSize; ++column)
          output[static_cast<std::size_t>(token * hiddenSize + column)] +=
            weight * activated *
            down[static_cast<std::size_t>((expert * hiddenSize + column) * intermediate + channel)];
      }
    }
  return output;
}


std::vector<float>
qwen4MoeSumChecked(const std::vector<std::vector<float>>& partials,
                   std::size_t elements, const std::vector<std::int64_t>& ranks,
                   std::int64_t epoch, std::int64_t layer, std::int64_t edge,
                   std::int64_t expectedEpoch, std::int64_t expectedLayer,
                   std::int64_t expectedEdge)
{
  if (partials.size() != 2 || ranks.size() != 2 || elements == 0 ||
      ranks.at(0) != 0 || ranks.at(1) != 1 ||
      epoch != expectedEpoch || layer != expectedLayer || edge != expectedEdge)
    throw std::invalid_argument("QWEN4_MOE_SUM_IDENTITY");
  for (const auto& partial : partials)
    if (partial.size() != elements)
      throw std::invalid_argument("QWEN4_MOE_SUM_SIZE");
  std::vector<float> output(elements, 0.0F);
  for (const auto& partial : partials)
    for (std::size_t index = 0; index < elements; ++index)
      output[index] += partial[index];
  return output;
}


std::vector<float>
qwen4MoeExpertPartialBf16(const std::vector<float>& hidden, const MoeRouting& routing,
                          std::int64_t tokens, std::int64_t hiddenSize,
                          std::int64_t intermediate, std::int64_t topK,
                          const std::vector<std::uint16_t>& gateUp,
                          const std::vector<std::uint16_t>& down,
                          std::int64_t expertBegin, std::int64_t expertEnd)
{
  if (tokens <= 0 || hiddenSize <= 0 || intermediate <= 0 || topK <= 0 ||
      expertBegin < 0 || expertEnd <= expertBegin ||
      hidden.size() != static_cast<std::size_t>(tokens * hiddenSize) ||
      routing.indices.size() != static_cast<std::size_t>(tokens * topK) ||
      routing.weights.size() != routing.indices.size() ||
      gateUp.size() % static_cast<std::size_t>(2 * intermediate * hiddenSize) != 0 ||
      down.size() % static_cast<std::size_t>(hiddenSize * intermediate) != 0)
    throw std::invalid_argument("QWEN4_MOE_EXPERT_PARTIAL_BF16");
  const auto experts = gateUp.size() / static_cast<std::size_t>(2 * intermediate * hiddenSize);
  if (expertEnd > static_cast<std::int64_t>(experts) ||
      down.size() / static_cast<std::size_t>(hiddenSize * intermediate) != experts)
    throw std::invalid_argument("QWEN4_MOE_EXPERT_PARTIAL_BF16");
  const auto toFloat = [] (std::uint16_t bits) {
    const auto wide = static_cast<std::uint32_t>(bits) << 16;
    float value = 0;
    std::memcpy(&value, &wide, sizeof(value));
    return value;
  };
  std::vector<float> output(static_cast<std::size_t>(tokens * hiddenSize), 0.0F);
  for (std::int64_t token = 0; token < tokens; ++token)
    for (std::int64_t choice = 0; choice < topK; ++choice) {
      const auto expert = routing.indices[static_cast<std::size_t>(token * topK + choice)];
      const auto weight = routing.weights[static_cast<std::size_t>(token * topK + choice)];
      if (expert < 0 || expert >= static_cast<std::int64_t>(experts) || !std::isfinite(weight))
        throw std::invalid_argument("QWEN4_MOE_ROUTING");
      if (expert < expertBegin || expert >= expertEnd) continue;
      for (std::int64_t channel = 0; channel < intermediate; ++channel) {
        double gate = 0;
        double up = 0;
        for (std::int64_t column = 0; column < hiddenSize; ++column) {
          const auto input = hidden[static_cast<std::size_t>(token * hiddenSize + column)];
          const auto gateIndex = static_cast<std::size_t>(
            (expert * 2 * intermediate + channel) * hiddenSize + column);
          const auto upIndex = static_cast<std::size_t>(
            (expert * 2 * intermediate + intermediate + channel) * hiddenSize + column);
          gate += static_cast<double>(input) * toFloat(gateUp[gateIndex]);
          up += static_cast<double>(input) * toFloat(gateUp[upIndex]);
        }
        const auto activated = static_cast<float>(gate) /
          (1.0F + std::exp(-static_cast<float>(gate))) * static_cast<float>(up);
        for (std::int64_t column = 0; column < hiddenSize; ++column) {
          const auto downIndex = static_cast<std::size_t>(
            (expert * hiddenSize + column) * intermediate + channel);
          output[static_cast<std::size_t>(token * hiddenSize + column)] +=
            weight * activated * toFloat(down[downIndex]);
        }
      }
    }
  return output;
}


std::vector<float>
qwen4MoeExpertPartialBf16Local(const std::vector<float>& hidden,
                               const MoeRouting& routing, std::int64_t tokens,
                               std::int64_t hiddenSize, std::int64_t intermediate,
                               std::int64_t topK,
                               ndn::span<const std::uint8_t> gateUp,
                               ndn::span<const std::uint8_t> down,
                               std::int64_t localExperts, std::int64_t globalOffset,
                               std::int64_t globalBegin, std::int64_t globalEnd,
                               ndn::span<std::int64_t> executed)
{
  constexpr auto maxExtent = std::numeric_limits<std::int64_t>::max();
  if (tokens <= 0 || hiddenSize <= 0 || intermediate <= 0 || topK <= 0 ||
      localExperts <= 0 || globalOffset < 0 || globalBegin < globalOffset ||
      globalEnd <= globalBegin || globalEnd - globalOffset > localExperts ||
      tokens > maxExtent / hiddenSize || tokens > maxExtent / topK ||
      hiddenSize > maxExtent / intermediate ||
      localExperts > maxExtent / (hiddenSize * intermediate) / 4 ||
      hidden.size() != static_cast<std::size_t>(tokens * hiddenSize) ||
      routing.indices.size() != static_cast<std::size_t>(tokens * topK) ||
      routing.weights.size() != routing.indices.size() ||
      (!executed.empty() && executed.size() != routing.indices.size()) ||
      gateUp.size() != static_cast<std::size_t>(localExperts * 4 * intermediate * hiddenSize) ||
      down.size() != gateUp.size() / 2)
    throw std::invalid_argument("QWEN4_MOE_EXPERT_PARTIAL_BF16_LOCAL");
  const auto toFloat = [] (ndn::span<const std::uint8_t> weights, std::size_t index) {
    std::uint16_t bits;
    std::memcpy(&bits, weights.data() + sizeof(bits) * index, sizeof(bits));
    const auto wide = static_cast<std::uint32_t>(bits) << 16;
    float value = 0;
    std::memcpy(&value, &wide, sizeof(value));
    return value;
  };
  std::fill(executed.begin(), executed.end(), -1);
  std::vector<float> output(static_cast<std::size_t>(tokens * hiddenSize), 0.0F);
  for (std::int64_t token = 0; token < tokens; ++token)
    for (std::int64_t choice = 0; choice < topK; ++choice) {
      const auto slot = static_cast<std::size_t>(token * topK + choice);
      const auto globalExpert = routing.indices[slot];
      const auto weight = routing.weights[slot];
      if (globalExpert < 0 || !std::isfinite(weight))
        throw std::invalid_argument("QWEN4_MOE_ROUTING");
      if (globalExpert < globalBegin || globalExpert >= globalEnd) continue;
      const auto expert = globalExpert - globalOffset;
      for (std::int64_t channel = 0; channel < intermediate; ++channel) {
        double gate = 0;
        double up = 0;
        for (std::int64_t column = 0; column < hiddenSize; ++column) {
          const auto input = hidden[static_cast<std::size_t>(token * hiddenSize + column)];
          const auto gateIndex = static_cast<std::size_t>(
            (expert * 2 * intermediate + channel) * hiddenSize + column);
          const auto upIndex = static_cast<std::size_t>(
            (expert * 2 * intermediate + intermediate + channel) * hiddenSize + column);
          gate += static_cast<double>(input) * toFloat(gateUp, gateIndex);
          up += static_cast<double>(input) * toFloat(gateUp, upIndex);
        }
        const auto activated = static_cast<float>(gate) /
          (1.0F + std::exp(-static_cast<float>(gate))) * static_cast<float>(up);
        for (std::int64_t column = 0; column < hiddenSize; ++column) {
          const auto downIndex = static_cast<std::size_t>(
            (expert * hiddenSize + column) * intermediate + channel);
          output[static_cast<std::size_t>(token * hiddenSize + column)] +=
            weight * activated * toFloat(down, downIndex);
        }
      }
      if (!executed.empty())
        executed[slot] = globalExpert;
    }
  return output;
}

} // namespace ndnsf::di::qwen4
