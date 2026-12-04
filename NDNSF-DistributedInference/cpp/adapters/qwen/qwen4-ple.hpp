#ifndef NDNSF_DI_ADAPTERS_QWEN_QWEN4_PLE_HPP
#define NDNSF_DI_ADAPTERS_QWEN_QWEN4_PLE_HPP

#include <cstdint>
#include <vector>

namespace ndnsf::di::qwen4 {

/** Immutable facts needed to derive Qwen4 PLE n-gram row indices. */
struct PleTable
{
  const std::uint16_t* data = nullptr;
  std::int64_t rows = 0;
  std::int64_t columns = 0;
};

struct PleShardLayout
{
  std::int64_t rowsPerShard = 1250028;
  std::int64_t shardCount = 128;
  std::int64_t columns = 128;
};

struct PleRowLocation
{
  std::int64_t shard = 0;
  std::int64_t row = 0;
};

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

/** Same as qwen4PleNgramIds but with an explicit previous-token context. */
std::vector<std::int64_t>
qwen4PleNgramIdsWithContext(const std::vector<std::int64_t>& inputIds,
                            const std::vector<std::int64_t>& context,
                            const PleConfig& config);

/** Gather BF16 rows for n-gram ids; output is row-major [ids.size(), columns]. */
std::vector<std::uint16_t>
qwen4PleGatherBf16(const PleTable& table, const std::vector<std::int64_t>& ids);

/** Map a global PLE row id to the 128-shard layout. */
PleRowLocation
qwen4PleLocateRow(std::int64_t id, const PleShardLayout& layout);

struct PleShortConvResult
{
  std::vector<float> output;
  std::vector<float> state;
};

/** Qwen4 PLE short convolution: kernel 4, dilation 3, groups=channels, SiLU. */
PleShortConvResult
qwen4PleShortConv(const std::vector<float>& input, std::int64_t tokens,
                  std::int64_t channels, const std::vector<float>& weight,
                  const std::vector<float>& state);

/** Row-major F32 linear projection used by the PLE key/value projections. */
std::vector<float>
qwen4PleLinear(const std::vector<float>& input, std::int64_t tokens,
               std::int64_t inputSize, std::int64_t outputSize,
               const std::vector<float>& weight);

struct PleLayerWeights
{
  std::vector<float> key;
  std::vector<float> value;
  std::vector<float> normKey;
  std::vector<float> normQuery;
  std::vector<float> normConv;
  std::vector<float> conv;
};

/** Run the PLE layer after ids/table have been materialized. */
std::vector<float>
qwen4PleLayer(const std::vector<float>& hidden, const std::vector<std::int64_t>& ngramIds,
              const PleTable& table, std::int64_t tokens, std::int64_t streams,
              std::int64_t hiddenSize, const PleLayerWeights& weights,
              float epsilon, const std::vector<float>& convState,
              const std::vector<float>& convWeight, std::vector<float>* nextConvState);

/** Grouped RMSNorm used by the PLE key/query/conv projections. */
std::vector<float>
qwen4PleRmsNorm(const std::vector<float>& input, std::int64_t tokens,
                std::int64_t groups, std::int64_t groupSize, float epsilon,
                const std::vector<float>& weight);

/** Key/query gated value with shape [tokens, streams, hidden]. */
std::vector<float>
qwen4PleGateValue(const std::vector<float>& key, const std::vector<float>& query,
                  const std::vector<float>& value, std::int64_t tokens,
                  std::int64_t streams, std::int64_t hidden);

} // namespace ndnsf::di::qwen4

#endif
