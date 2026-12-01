#ifndef NDNSF_DI_DEEPSEEK_V41_RANK_ARTIFACT_HPP
#define NDNSF_DI_DEEPSEEK_V41_RANK_ARTIFACT_HPP

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-tp.hpp"

#include <cstdint>
#include <functional>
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

/** One quantized weight's scale tensor as it appears in the frozen graph. */
struct DeepSeekV41ScaleTensorSpec
{
  std::string name;
  /** Frozen weight tensor whose rank slice selects this scale range. */
  std::string weightName;
  /** Dimension of the scale tensor that follows the sharded weight dimension. */
  std::uint32_t dimension = 0;
  /** Weight elements per one scale element along that dimension (FP8 32, FP4 32). */
  std::uint64_t unitsPerScale = 0;
  std::vector<std::uint64_t> dims;
};

/** Convert weight slices into the matching rank scale-tensor slices.
 *
 * A replicated weight keeps the full scale tensor. A sharded weight must align
 * to whole scale blocks; the scale range is `[begin/units, end/units)` and must
 * stay inside the declared scale shape.
 */
std::vector<DeepSeekV41RankInitializerSlice>
nativeRankArtifactScaleSlices(const DeepSeekV41RankWeightPlan& plan,
                              const std::vector<DeepSeekV41ScaleTensorSpec>& scales);

/** Resolve one ONNX external-data location to its full file bytes. */
using DeepSeekV41ExternalDataLoader =
  std::function<std::vector<std::uint8_t>(const std::string& location)>;

std::vector<std::uint8_t>
nativeMaterializeRankOnnx(const std::vector<std::uint8_t>& frozenModel,
                          const std::vector<DeepSeekV41RankInitializerSlice>& slices,
                          const DeepSeekV41ExternalDataLoader& externalData = {});

} // namespace ndnsf::di::deepseek

#endif // NDNSF_DI_DEEPSEEK_V41_RANK_ARTIFACT_HPP
