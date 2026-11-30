#ifndef NDNSF_DI_DEEPSEEK_V41_RANK_ARTIFACT_HPP
#define NDNSF_DI_DEEPSEEK_V41_RANK_ARTIFACT_HPP

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-tp.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace ndnsf::di::deepseek {

/** One initializer slice of a tensor-parallel rank artifact.
 *
 * `name` selects the frozen graph initializer; `dimension` is 0 (row shard) or
 * 1 (column shard); `offset`/`extent` are in elements along that dimension and
 * must stay inside the declared shape.
 */
struct DeepSeekV41RankInitializerSlice
{
  std::string name;
  std::uint32_t dimension = 0;
  std::uint64_t offset = 0;
  std::uint64_t extent = 0;
};

/** Materialize a derived ONNX graph for one rank.
 *
 * Parses the frozen ONNX model, applies every declared initializer slice (only
 * raw_data float/bfloat16 tensors are supported), shrinks the matching
 * dimensions and returns the serialized derived ModelProto. The frozen input is
 * never modified; every slice must resolve to exactly one initializer and stay
 * inside its shape.
 */
/** Convert a sealed per-rank weight plan into ONNX initializer slices.
 *
 * Replicated tensors are not sliced (every rank keeps the full initializer);
 * every sharded slice must name a declared tensor, map to a real dimension and
 * stay inside that dimension's extent, so the derived artifact cannot silently
 * drop or double count weights.
 */
std::vector<DeepSeekV41RankInitializerSlice>
nativeRankArtifactSlices(const DeepSeekV41RankWeightPlan& plan,
                         const std::vector<DeepSeekV41TensorSpec>& tensors);

std::vector<std::uint8_t>
nativeMaterializeRankOnnx(const std::vector<std::uint8_t>& frozenModel,
                          const std::vector<DeepSeekV41RankInitializerSlice>& slices);

} // namespace ndnsf::di::deepseek

#endif // NDNSF_DI_DEEPSEEK_V41_RANK_ARTIFACT_HPP
