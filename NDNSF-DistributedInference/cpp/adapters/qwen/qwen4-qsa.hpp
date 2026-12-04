#ifndef NDNSF_DI_ADAPTERS_QWEN_QWEN4_QSA_HPP
#define NDNSF_DI_ADAPTERS_QWEN_QWEN4_QSA_HPP

#include <cstdint>
#include <vector>

namespace ndnsf::di::qwen4 {

/** Select token indices from QSA pooled key blocks for one query token. */
std::vector<std::int64_t>
qwen4QsaSelect(const std::vector<float>& query, std::int64_t queryHeads,
               std::int64_t headDim, const std::vector<float>& rawKeys,
               std::int64_t tokens, std::int64_t blockSize, std::int64_t blockTopK);

/** Per-query causal mask [queryTokens,keyTokens], with cached keys before new keys. */
std::vector<std::int64_t>
qwen4QsaSelectRopeMask(const std::vector<float>& query, std::int64_t queryHeads,
                       std::int64_t headDim, const std::vector<float>& rawKeys,
                       std::int64_t queryTokens, std::int64_t keyTokens,
                       const std::vector<float>& keyNorm,
                       const std::vector<float>& cos, const std::vector<float>& sin,
                       std::int64_t blockSize, std::int64_t blockTopK);

/** Select QSA token indices with pooled-key normalization and RoPE. */
std::vector<std::int64_t>
qwen4QsaSelectRope(const std::vector<float>& query, std::int64_t queryHeads,
                   std::int64_t headDim, const std::vector<float>& rawKeys,
                   std::int64_t tokens, const std::vector<float>& keyNorm,
                   const std::vector<float>& cos, const std::vector<float>& sin,
                   std::int64_t blockSize, std::int64_t blockTopK);

} // namespace ndnsf::di::qwen4

#endif
