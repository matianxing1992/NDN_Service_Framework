#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-qsa.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <stdexcept>

namespace ndnsf::di::qwen4 {

std::vector<std::int64_t>
qwen4QsaSelect(const std::vector<float>& query, std::int64_t queryHeads,
               std::int64_t headDim, const std::vector<float>& rawKeys,
               std::int64_t tokens, std::int64_t blockSize, std::int64_t blockTopK)
{
  if (queryHeads <= 0 || headDim <= 0 || tokens <= 0 || blockSize <= 0 || blockTopK <= 0 ||
      query.size() != static_cast<std::size_t>(queryHeads * headDim) ||
      rawKeys.size() != static_cast<std::size_t>(tokens * headDim))
    throw std::invalid_argument("QWEN4_QSA_SELECT");
  const auto blocks = tokens / blockSize;
  const auto selectedBlocks = std::min(blockTopK, blocks);
  std::vector<double> scores(static_cast<std::size_t>(blocks), 0.0);
  std::vector<float> pooled(static_cast<std::size_t>(headDim));
  for (std::int64_t block = 0; block < blocks; ++block) {
    std::fill(pooled.begin(), pooled.end(), 0.0F);
    for (std::int64_t offset = 0; offset < blockSize; ++offset) {
      const auto* key = rawKeys.data() + (block * blockSize + offset) * headDim;
      for (std::int64_t column = 0; column < headDim; ++column) pooled[column] += key[column];
    }
    for (auto& value : pooled) value /= static_cast<float>(blockSize);
    for (std::int64_t head = 0; head < queryHeads; ++head) {
      double dot = 0;
      for (std::int64_t column = 0; column < headDim; ++column)
        dot += static_cast<double>(query[head * headDim + column]) * pooled[column];
      scores[static_cast<std::size_t>(block)] += std::max(0.0, dot);
    }
    scores[static_cast<std::size_t>(block)] /= std::sqrt(static_cast<double>(headDim));
  }
  std::vector<std::int64_t> order(static_cast<std::size_t>(blocks));
  std::iota(order.begin(), order.end(), 0);
  std::partial_sort(order.begin(), order.begin() + selectedBlocks, order.end(),
    [&](auto left, auto right) {
      const auto a = scores[static_cast<std::size_t>(left)];
      const auto b = scores[static_cast<std::size_t>(right)];
      return a != b ? a > b : left < right;
    });
  std::vector<std::int64_t> selected;
  for (std::int64_t index = 0; index < selectedBlocks; ++index) {
    const auto block = order[static_cast<std::size_t>(index)];
    for (std::int64_t offset = 0; offset < blockSize; ++offset)
      selected.push_back(block * blockSize + offset);
  }
  for (auto tail = blocks * blockSize; tail < tokens; ++tail) selected.push_back(tail);
  std::sort(selected.begin(), selected.end());
  return selected;
}


std::vector<std::int64_t>
qwen4QsaSelectRope(const std::vector<float>& query, std::int64_t queryHeads,
                   std::int64_t headDim, const std::vector<float>& rawKeys,
                   std::int64_t tokens, const std::vector<float>& keyNorm,
                   const std::vector<float>& cos, const std::vector<float>& sin,
                   std::int64_t blockSize, std::int64_t blockTopK)
{
  const auto rotaryDim = tokens > 0 ? cos.size() / tokens : 0;
  if (queryHeads <= 0 || headDim <= 0 || tokens <= 0 || blockSize <= 0 ||
      blockTopK <= 0 || keyNorm.size() != static_cast<std::size_t>(headDim) ||
      rotaryDim == 0 || rotaryDim > static_cast<std::size_t>(headDim) || rotaryDim % 2 != 0 ||
      cos.size() != tokens * rotaryDim || sin.size() != cos.size() ||
      query.size() != static_cast<std::size_t>(queryHeads * headDim) ||
      rawKeys.size() != static_cast<std::size_t>(tokens * headDim))
    throw std::invalid_argument("QWEN4_QSA_SELECT_ROPE");
  const auto blocks = tokens / blockSize;
  const auto selectedBlocks = std::min(blockTopK, blocks);
  std::vector<double> scores(static_cast<std::size_t>(blocks), 0.0);
  for (std::int64_t blockIndex = 0; blockIndex < blocks; ++blockIndex) {
    std::vector<float> pooled(static_cast<std::size_t>(headDim), 0.0F);
    for (std::int64_t offset = 0; offset < blockSize; ++offset) {
      const auto* key = rawKeys.data() + (blockIndex * blockSize + offset) * headDim;
      for (std::int64_t column = 0; column < headDim; ++column) pooled[column] += key[column];
    }
    for (auto& value : pooled) value /= static_cast<float>(blockSize);
    double sum = 0;
    for (const auto value : pooled) sum += static_cast<double>(value) * value;
    const auto scale = static_cast<float>(1.0 / std::sqrt(sum / headDim + 1e-6));
    for (std::int64_t column = 0; column < headDim; ++column)
      pooled[column] *= scale * (1.0F + keyNorm[column]);
    const auto base = blockIndex * blockSize * rotaryDim;
    const auto half = rotaryDim / 2;
    for (std::size_t column = 0; column < half; ++column) {
      const auto first = pooled[column];
      const auto second = pooled[column + half];
      const auto cosFirst = cos[base + column];
      const auto sinFirst = sin[base + column];
      const auto cosSecond = cos[base + column + half];
      const auto sinSecond = sin[base + column + half];
      pooled[column] = first * cosFirst - second * sinFirst;
      pooled[column + half] = second * cosSecond + first * sinSecond;
    }
    for (std::int64_t head = 0; head < queryHeads; ++head) {
      double dot = 0;
      for (std::int64_t column = 0; column < headDim; ++column)
        dot += static_cast<double>(query[head * headDim + column]) * pooled[column];
      scores[static_cast<std::size_t>(blockIndex)] += std::max(0.0, dot);
    }
    scores[static_cast<std::size_t>(blockIndex)] /= std::sqrt(static_cast<double>(headDim));
  }
  std::vector<std::int64_t> order(static_cast<std::size_t>(blocks));
  std::iota(order.begin(), order.end(), 0);
  std::partial_sort(order.begin(), order.begin() + selectedBlocks, order.end(),
    [&](auto left, auto right) {
      const auto a = scores[static_cast<std::size_t>(left)];
      const auto b = scores[static_cast<std::size_t>(right)];
      return a != b ? a > b : left < right;
    });
  std::vector<std::int64_t> selected;
  for (std::int64_t index = 0; index < selectedBlocks; ++index) {
    const auto blockIndex = order[static_cast<std::size_t>(index)];
    for (std::int64_t offset = 0; offset < blockSize; ++offset)
      selected.push_back(blockIndex * blockSize + offset);
  }
  for (auto tail = blocks * blockSize; tail < tokens; ++tail) selected.push_back(tail);
  std::sort(selected.begin(), selected.end());
  return selected;
}


std::vector<std::int64_t>
qwen4QsaSelectRopeMask(const std::vector<float>& query, std::int64_t queryHeads,
                       std::int64_t headDim, const std::vector<float>& rawKeys,
                       std::int64_t queryTokens, std::int64_t keyTokens,
                       const std::vector<float>& keyNorm,
                       const std::vector<float>& cos, const std::vector<float>& sin,
                       std::int64_t blockSize, std::int64_t blockTopK)
{
  const auto rotaryDim = keyTokens > 0 ? cos.size() / keyTokens : 0;
  if (queryTokens <= 0 || keyTokens < queryTokens || queryHeads <= 0 ||
      headDim <= 0 || blockSize <= 0 ||
      blockTopK <= 0 ||
      query.size() != static_cast<std::size_t>(queryTokens * queryHeads * headDim) ||
      rawKeys.size() != static_cast<std::size_t>(keyTokens * headDim) ||
      keyNorm.size() != static_cast<std::size_t>(headDim) ||
      rotaryDim == 0 || rotaryDim > static_cast<std::size_t>(headDim) || rotaryDim % 2 != 0 ||
      cos.size() != keyTokens * rotaryDim || sin.size() != cos.size())
    throw std::invalid_argument("QWEN4_QSA_SELECT_ROPE_MASK");
  const auto cachedTokens = keyTokens - queryTokens;
  std::vector<std::int64_t> mask(static_cast<std::size_t>(queryTokens * keyTokens), 0);
  for (std::int64_t queryIndex = 0; queryIndex < queryTokens; ++queryIndex) {
    const auto visible = cachedTokens + queryIndex + 1;
    std::vector<float> querySlice(
      query.begin() + queryIndex * queryHeads * headDim,
      query.begin() + (queryIndex + 1) * queryHeads * headDim);
    std::vector<float> keySlice(rawKeys.begin(), rawKeys.begin() + visible * headDim);
    std::vector<float> cosSlice(cos.begin(), cos.begin() + visible * rotaryDim);
    std::vector<float> sinSlice(sin.begin(), sin.begin() + visible * rotaryDim);
    const auto selected = qwen4QsaSelectRope(
      querySlice, queryHeads, headDim, keySlice, visible, keyNorm, cosSlice, sinSlice,
      blockSize, blockTopK);
    for (const auto token : selected) {
      if (token < 0 || token >= visible)
        throw std::invalid_argument("QWEN4_QSA_SELECT_ROPE_MASK");
      mask[static_cast<std::size_t>(queryIndex * keyTokens + token)] = 1;
    }
  }
  return mask;
}

} // namespace ndnsf::di::qwen4
