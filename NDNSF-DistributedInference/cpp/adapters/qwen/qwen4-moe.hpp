#ifndef NDNSF_DI_ADAPTERS_QWEN_QWEN4_MOE_HPP
#define NDNSF_DI_ADAPTERS_QWEN_QWEN4_MOE_HPP

#include <ndn-cxx/util/span.hpp>

#include <cstdint>
#include <vector>

namespace ndnsf::di::qwen4 {

struct MoeRouting
{
  std::vector<std::int64_t> indices;
  std::vector<float> weights;
};

/** Qwen4 softmax router with top-k normalization. */
MoeRouting
qwen4MoeRoute(const std::vector<float>& hidden, std::int64_t tokens,
              std::int64_t hiddenSize, std::int64_t experts, std::int64_t topK,
              const std::vector<float>& weight);

/** Compute the [lo, hi) intermediate-channel expert contribution for one token batch. */
std::vector<float>
qwen4MoePartial(const std::vector<float>& hidden, const MoeRouting& routing,
                std::int64_t tokens, std::int64_t hiddenSize, std::int64_t intermediate,
                std::int64_t topK, const std::vector<float>& gateUp,
                const std::vector<float>& down, std::int64_t lo, std::int64_t hi);

struct MoeChannelRange
{
  std::int64_t lo = 0;
  std::int64_t hi = 0;
};

/** Compute the routed contribution of experts [expertBegin, expertEnd). */
std::vector<float>
qwen4MoeExpertPartial(const std::vector<float>& hidden, const MoeRouting& routing,
                      std::int64_t tokens, std::int64_t hiddenSize,
                      std::int64_t intermediate, std::int64_t topK,
                      const std::vector<float>& gateUp,
                      const std::vector<float>& down,
                      std::int64_t expertBegin, std::int64_t expertEnd);

/** Expert-range partial reading BF16 expert rows without a full F32 copy. */
std::vector<float>
qwen4MoeExpertPartialBf16(const std::vector<float>& hidden, const MoeRouting& routing,
                          std::int64_t tokens, std::int64_t hiddenSize,
                          std::int64_t intermediate, std::int64_t topK,
                          const std::vector<std::uint16_t>& gateUp,
                          const std::vector<std::uint16_t>& down,
                          std::int64_t expertBegin, std::int64_t expertEnd);

/**
 * Compute the expert-range partial over borrowed, native-endian BF16 weights.
 * A supplied diagnostic span records the expert completed at each routing slot, or -1.
 */
std::vector<float>
qwen4MoeExpertPartialBf16Local(const std::vector<float>& hidden,
                               const MoeRouting& routing, std::int64_t tokens,
                               std::int64_t hiddenSize, std::int64_t intermediate,
                               std::int64_t topK,
                               ndn::span<const std::uint8_t> gateUp,
                               ndn::span<const std::uint8_t> down,
                               std::int64_t localExperts, std::int64_t globalOffset,
                               std::int64_t globalBegin, std::int64_t globalEnd,
                               ndn::span<std::int64_t> executed = {});

/** Split 512 intermediate channels evenly across ranks. */
MoeChannelRange
qwen4MoeChannelRange(std::int64_t rank, std::int64_t ranks, std::int64_t intermediate);

/** Sum two rank partials after exact rank/epoch/layer/edge identity checks. */
std::vector<float>
qwen4MoeSumChecked(const std::vector<std::vector<float>>& partials,
                   std::size_t elements, const std::vector<std::int64_t>& ranks,
                   std::int64_t epoch, std::int64_t layer, std::int64_t edge,
                   std::int64_t expectedEpoch, std::int64_t expectedLayer,
                   std::int64_t expectedEdge);

/** Sum the rank partials in rank order with a fixed element count. */
std::vector<float>
qwen4MoeSum(const std::vector<std::vector<float>>& partials, std::size_t elements);

/** Qwen4 shared expert with its sigmoid gate. */
std::vector<float>
qwen4MoeShared(const std::vector<float>& hidden, std::int64_t tokens,
               std::int64_t hiddenSize, std::int64_t intermediate,
               const std::vector<float>& gateProj, const std::vector<float>& upProj,
               const std::vector<float>& downProj, const std::vector<float>& gate);

/** Combine routed partials and the shared expert into one MoE output. */
std::vector<float>
qwen4MoeBlock(const std::vector<std::vector<float>>& routedPartials,
              const std::vector<float>& shared, std::size_t elements);

struct MoeWeights
{
  std::vector<float> router;
  std::vector<float> gateUp;
  std::vector<float> down;
  std::vector<float> sharedGateProj;
  std::vector<float> sharedUpProj;
  std::vector<float> sharedDownProj;
  std::vector<float> sharedGate;
};

/** Full local MoE block: route, routed partial over [lo,hi), shared expert, combine. */
std::vector<float>
qwen4MoeForward(const std::vector<float>& hidden, std::int64_t tokens,
                std::int64_t hiddenSize, std::int64_t intermediate,
                std::int64_t experts, std::int64_t topK, const MoeWeights& weights,
                std::int64_t lo, std::int64_t hi);

} // namespace ndnsf::di::qwen4

#endif
