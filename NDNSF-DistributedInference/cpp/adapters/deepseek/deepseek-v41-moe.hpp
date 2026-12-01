#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_MOE_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_MOE_HPP

#include <cstdint>
#include <vector>

namespace ndnsf::di::deepseek {

/** Selected experts and normalized gate weight of one token. */
struct DeepSeekV41MoeRoute
{
  std::vector<std::uint64_t> expertIds;
  std::vector<float> weights;
};

/** Reference MoE routing for the frozen DeepSeek layout.
 *
 * `logits` is row-major `[tokens, experts]`. Gating uses the sigmoid score; the
 * top-K experts are chosen by descending score with ties resolved by the lower
 * expert id, and the selected scores are normalized to sum to one. This is the
 * independent CPU reference for the routing kernel (C15/T40c), not a fast path.
 */
std::vector<DeepSeekV41MoeRoute>
referenceMoeRouting(const std::vector<float>& logits, std::uint64_t tokens,
                    std::uint64_t experts, std::uint64_t topK);


/** Reference group-limited MoE routing (the frozen DeepSeek grouping).
 *
 * Experts are divided into equal `groups`; the group score is the sum of the
 * `groupTopK` highest selection scores in that group (selection score is the
 * sigmoid affinity plus the optional per-expert bias), only the top
 * `groupTopK` groups stay eligible, and the final `topK` experts are chosen from
 * them by selection score (ties by lower id). Returned weights are the original
 * sigmoid affinities of the selected experts, normalized to one.
 */
std::vector<DeepSeekV41MoeRoute>
referenceGroupLimitedMoeRouting(const std::vector<float>& logits, std::uint64_t tokens,
                                std::uint64_t experts, std::uint64_t groups,
                                std::uint64_t groupTopK, std::uint64_t topK,
                                const std::vector<float>& expertBias = {});

/** Reference Sinkhorn normalization of a positive `[rows, cols]` matrix.
 *
 * Alternates row normalization and column normalization for `iterations` passes;
 * the result is approximately doubly stochastic and preserves the input's
 * relative ordering. Non-positive entries or an empty shape are rejected.
 */
std::vector<float>
referenceSinkhorn(const std::vector<float>& matrix, std::uint64_t rows,
                  std::uint64_t cols, std::uint64_t iterations);

/** Reference attention-sink softmax for one query row.
 *
 * The sink logit participates as an extra softmax class: the returned vector has
 * `scores.size() + 1` entries whose sum is one, the last entry being the sink.
 */
std::vector<float>
referenceAttentionSinkSoftmax(const std::vector<float>& scores, float sinkLogit);

} // namespace ndnsf::di::deepseek

#endif // NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_MOE_HPP
