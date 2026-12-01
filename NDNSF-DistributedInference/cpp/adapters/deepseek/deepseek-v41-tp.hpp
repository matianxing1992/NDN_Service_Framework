#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_TP_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_TP_HPP

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-facts.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace ndnsf::di::deepseek {

/** Rank role id of one multi-rank DeepSeek layout.
 *
 * Degree 1 keeps the logical role name; degree>1 appends `#<rank>` with rank
 * starting at zero, matching the shared plan/artifact naming convention.
 */
std::string
nativeDeepSeekRankRole(const std::string& baseRole, std::uint64_t degree,
                       std::uint64_t rank);

/** One contiguous slice of a model axis owned by one rank. */
struct DeepSeekV41AxisSlice
{
  /** Shardable axis name from the parallel facts. */
  std::string axis;
  /** True when the whole axis is replicated instead of sliced. */
  bool replicated = false;
  std::uint64_t rank = 0;
  /** Half-open range `[begin, end)` of the true axis extent. */
  std::uint64_t begin = 0;
  std::uint64_t end = 0;
  /** True extent of the axis in the frozen model. */
  std::uint64_t extent = 0;
};

/** Per-rank slice plan of one tensor-parallel degree.
 *
 * Every non-replicable shardable axis is split into `degree` contiguous,
 * block-aligned slices covering the whole extent exactly once; a replicated
 * axis keeps its full extent for every rank. The routed-expert axis is sliced
 * through `parallel.expertParallel` and must satisfy its `shardMultiple`.
 * Throws `std::invalid_argument` when the facts do not admit the degree.
 */
std::vector<std::vector<DeepSeekV41AxisSlice>>
nativeDeepSeekRankSlices(const DeepSeekV41ParallelFacts& parallel, std::uint64_t degree);


/** One frozen initializer/tensor as it appears in the sealed source graph. */
struct DeepSeekV41TensorSpec
{
  std::string name;
  /** Bytes per element (1 for FP8, 0.5-quarter packing is expressed by the caller
   *  through the packed dimension; the helper only does integer bytes). */
  std::uint64_t elementBytes = 0;
  std::vector<std::uint64_t> dims;
  /** Shardable axis name from the parallel facts; empty means replicated. */
  std::string shardAxis;
  /** Dimension index the shardable axis maps to. */
  std::uint32_t shardDimension = 0;
  /** Contiguous elements of that dimension in one logical axis unit, such as one head. */
  std::uint64_t elementsPerAxisUnit = 1;
};

/** The bytes one rank owns (or replicates) for one tensor. */
struct DeepSeekV41RankTensorSlice
{
  std::string name;
  bool replicated = false;
  /** Half-open element range along the shard dimension; full extent when replicated. */
  std::uint64_t begin = 0;
  std::uint64_t end = 0;
  std::uint64_t extent = 0;
  /** Bytes this rank stores for the tensor. */
  std::uint64_t bytes = 0;
};

/** Per-rank weight placement of one multi-rank layout. */
struct DeepSeekV41RankWeightPlan
{
  std::uint64_t rank = 0;
  std::vector<DeepSeekV41RankTensorSlice> slices;
  std::uint64_t bytes = 0;
};

/** Aggregate byte accounting of one per-rank weight plan. */
struct DeepSeekV41WeightByteSummary
{
  /** Bytes stored by each rank, index = rank. */
  std::vector<std::uint64_t> rankBytes;
  /** Larger value stored by any rank (the admission-relevant worst case). */
  std::uint64_t worstRankBytes = 0;
  /** Sum of sharded tensors' full bytes (independent of degree). */
  std::uint64_t shardedFullBytes = 0;
  /** Sum of replicated tensors' full bytes (stored once per rank). */
  std::uint64_t replicatedFullBytes = 0;
  /** True when every sharded tensor's slices sum exactly to its full bytes. */
  bool shardBytesConserved = false;
};

/** Build the per-rank placement of the declared tensors and its byte summary.
 *
 * A sharded tensor must name a declared axis, map that axis to a real dimension
 * whose extent equals the axis extent times its elements per unit. Each rank
 * is aligned to logical axis blocks and keeps whole units. A replicated tensor
 * keeps its full bytes on every rank.
 * Byte conservation (sum of rank slices == full tensor bytes) and the
 * worst-rank total are checked here, so a per-rank artifact plan cannot silently
 * drop or double count weight bytes.
 */
std::vector<DeepSeekV41RankWeightPlan>
nativeDeepSeekRankWeightPlan(const DeepSeekV41ParallelFacts& parallel, std::uint64_t degree,
                             const std::vector<DeepSeekV41TensorSpec>& tensors);

/** Byte summary of the plan above; throws when a tensor is malformed or loses bytes. */
DeepSeekV41WeightByteSummary
nativeDeepSeekWeightByteSummary(const DeepSeekV41ParallelFacts& parallel, std::uint64_t degree,
                                const std::vector<DeepSeekV41TensorSpec>& tensors);


/** One sealed ONNX initializer as raw packed bytes (row-major, contiguous). */
struct DeepSeekV41InitializerSpec
{
  std::string name;
  /** 4, 8, 16 or 32 bits per element; 4-bit values are packed two per byte. */
  std::uint32_t elementBits = 0;
  std::vector<std::uint64_t> dims;
  /** Raw little-endian row-major bytes of the packed tensor. */
  std::vector<std::uint8_t> bytes;
  /** Shardable axis name; empty means replicated. */
  std::string shardAxis;
  std::uint32_t shardDimension = 0;
};

/** Byte range one rank owns (or replicates) from one initializer. */
struct DeepSeekV41InitializerSlice
{
  std::string name;
  bool replicated = false;
  /** Half-open element range along the shard dimension. */
  std::uint64_t begin = 0;
  std::uint64_t end = 0;
  /** First (and for outermost-dimension shards only) byte range. */
  std::uint64_t byteOffset = 0;
  std::uint64_t byteLength = 0;
  /** All byte ranges this rank owns; one row per outer index for a shard on a
   *  non-outermost dimension (row-major strided slice). */
  std::vector<std::pair<std::uint64_t, std::uint64_t>> byteRanges;
};

/** Per-rank initializer byte ranges; the ranges of one sharded tensor tile its
 *  source bytes exactly once, and a replicated tensor appears whole on each rank.
 *  A non-outermost shard dimension yields one strided range per outer index. */
std::vector<std::vector<DeepSeekV41InitializerSlice>>
nativeDeepSeekRankInitializerSlices(const DeepSeekV41ParallelFacts& parallel,
                                    std::uint64_t degree,
                                    const std::vector<DeepSeekV41InitializerSpec>& initializers);

} // namespace ndnsf::di::deepseek

#endif // NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_TP_HPP
