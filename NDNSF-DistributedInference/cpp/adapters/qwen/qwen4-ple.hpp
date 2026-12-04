#ifndef NDNSF_DI_ADAPTERS_QWEN_QWEN4_PLE_HPP
#define NDNSF_DI_ADAPTERS_QWEN_QWEN4_PLE_HPP

#include <cstdint>
#include <vector>

namespace ndnsf::di::qwen4 {

/** Immutable facts needed to derive Qwen4 PLE n-gram row indices. */
struct PleConfig
{
  std::int64_t vocabSize = 248320;
  std::int64_t eosTokenId = 248044;
  std::int64_t ngramVocabSizeBase = 10000000;
  std::int64_t ngramSize = 3;
  std::int64_t headsPerNgram = 8;
  std::int64_t pleLayerIndex = 0;
  std::int64_t seed = 1234;
};

/** Return [tokens, headsPerNgram * (ngramSize - 1)] row indices in table order. */
std::vector<std::int64_t>
qwen4PleNgramIds(const std::vector<std::int64_t>& inputIds, const PleConfig& config);

} // namespace ndnsf::di::qwen4

#endif
