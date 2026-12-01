// Spec273 T20c: DeepSeek tensor-parallel slice plan.
//
// The per-rank slice plan is the contract the per-rank lowering consumes: every
// non-replicated axis is split into contiguous, block-aligned slices covering the
// frozen extent exactly once, replicated axes stay whole, and the routed-expert
// axis is owned through the expert-parallel declaration.

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-tp.hpp"

#include <boost/test/unit_test.hpp>

#include <cstdint>
#include <string>
#include <vector>

using namespace ndnsf::di::deepseek;

namespace {

DeepSeekV41ShardableAxis
axis(const std::string& name, DeepSeekV41ShardAxisKind kind, std::uint64_t extent,
     std::uint64_t block, bool replicated = false, bool stateOwner = false)
{
  DeepSeekV41ShardableAxis value;
  value.name = name;
  value.kind = kind;
  value.extent = extent;
  value.blockMultiple = block;
  value.replicable = replicated;
  value.stateOwner = stateOwner;
  return value;
}

DeepSeekV41ParallelFacts
parallel(std::uint64_t hiddenBlock = 32, std::uint64_t expertMultiple = 1,
         std::uint64_t experts = 384)
{
  DeepSeekV41ParallelFacts facts;
  facts.shardableAxes = {
    axis("query_heads", DeepSeekV41ShardAxisKind::QUERY_HEADS, 64, 1),
    axis("hidden", DeepSeekV41ShardAxisKind::HIDDEN, 1024, hiddenBlock),
    axis("lora", DeepSeekV41ShardAxisKind::HIDDEN, 128, 1, true),
  };
  facts.expertParallel = {experts, 6, expertMultiple};
  facts.blockMultiple = 32;
  facts.legalDegrees = {1, 2, 4, 8};
  facts.engramMode = "host-gather";
  return facts;
}


DeepSeekV41TensorSpec
tensor(const std::string& name, std::uint64_t elementBytes,
       std::vector<std::uint64_t> dims, const std::string& axis = "",
       std::uint32_t shardDimension = 0)
{
  DeepSeekV41TensorSpec spec;
  spec.name = name;
  spec.elementBytes = elementBytes;
  spec.dims = std::move(dims);
  spec.shardAxis = axis;
  spec.shardDimension = shardDimension;
  return spec;
}

const DeepSeekV41RankTensorSlice&
findTensorSlice(const std::vector<DeepSeekV41RankTensorSlice>& slices, const std::string& name)
{
  for (const auto& slice : slices) {
    if (slice.name == name)
      return slice;
  }
  BOOST_FAIL("missing tensor slice for " + name);
  throw std::logic_error("unreachable");
}


DeepSeekV41InitializerSpec
initializer(const std::string& name, std::uint32_t bits, std::vector<std::uint64_t> dims,
            std::uint64_t byteCount, const std::string& axis = "",
            std::uint32_t shardDimension = 0)
{
  DeepSeekV41InitializerSpec spec;
  spec.name = name;
  spec.elementBits = bits;
  spec.dims = std::move(dims);
  spec.bytes.assign(byteCount, 0x5a);
  spec.shardAxis = axis;
  spec.shardDimension = shardDimension;
  return spec;
}

const DeepSeekV41AxisSlice&
findSlice(const std::vector<DeepSeekV41AxisSlice>& slices, const std::string& name)
{
  for (const auto& slice : slices) {
    if (slice.axis == name)
      return slice;
  }
  BOOST_FAIL("missing slice for axis " + name);
  throw std::logic_error("unreachable");
}

} // namespace

BOOST_AUTO_TEST_SUITE(Spec273DeepSeekTpSlices)

BOOST_AUTO_TEST_CASE(RankRoleNamingFollowsTheSharedConvention)
{
  BOOST_CHECK_EQUAL(nativeDeepSeekRankRole("/deepseek/pipeline/stage/0", 1, 0),
                    "/deepseek/pipeline/stage/0");
  BOOST_CHECK_EQUAL(nativeDeepSeekRankRole("/deepseek/pipeline/stage/0", 4, 0),
                    "/deepseek/pipeline/stage/0#0");
  BOOST_CHECK_EQUAL(nativeDeepSeekRankRole("/deepseek/pipeline/stage/0", 4, 3),
                    "/deepseek/pipeline/stage/0#3");
  BOOST_CHECK_THROW(nativeDeepSeekRankRole("/deepseek/pipeline/stage/0", 4, 4),
                    std::invalid_argument);
  BOOST_CHECK_THROW(nativeDeepSeekRankRole("", 1, 0), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(AxesAreSplitIntoContiguousBlockAlignedSlices)
{
  const auto ranks = nativeDeepSeekRankSlices(parallel(), 4);
  BOOST_REQUIRE_EQUAL(ranks.size(), 4u);
  std::uint64_t nextQuery = 0;
  std::uint64_t nextHidden = 0;
  for (std::uint64_t rank = 0; rank < 4; ++rank) {
    const auto& slices = ranks.at(rank);
    const auto& query = findSlice(slices, "query_heads");
    const auto& hidden = findSlice(slices, "hidden");
    const auto& lora = findSlice(slices, "lora");
    BOOST_CHECK_EQUAL(query.begin, nextQuery);
    BOOST_CHECK_EQUAL(query.end, nextQuery + 16);
    BOOST_CHECK_EQUAL(query.end - query.begin, 16u);
    nextQuery = query.end;
    BOOST_CHECK_EQUAL(hidden.begin, nextHidden);
    BOOST_CHECK_EQUAL(hidden.end, nextHidden + 256);
    // 256 is a multiple of the declared hidden block of 32.
    BOOST_CHECK_EQUAL((hidden.end - hidden.begin) % 32, 0u);
    nextHidden = hidden.end;
    // The replicable axis keeps its full extent on every rank.
    BOOST_CHECK(lora.replicated);
    BOOST_CHECK_EQUAL(lora.begin, 0u);
    BOOST_CHECK_EQUAL(lora.end, 128u);
  }
  BOOST_CHECK_EQUAL(nextQuery, 64u);
  BOOST_CHECK_EQUAL(nextHidden, 1024u);
  // The expert axis belongs to the expert-parallel declaration, not the slice list.
  for (const auto& slices : ranks) {
    for (const auto& slice : slices)
      BOOST_CHECK_NE(slice.axis, std::string("experts"));
  }
}

BOOST_AUTO_TEST_CASE(DegreeEightHalvesEveryShardWidth)
{
  const auto ranks = nativeDeepSeekRankSlices(parallel(), 8);
  BOOST_REQUIRE_EQUAL(ranks.size(), 8u);
  for (std::uint64_t rank = 0; rank < 8; ++rank) {
    BOOST_CHECK_EQUAL(findSlice(ranks.at(rank), "query_heads").end -
                      findSlice(ranks.at(rank), "query_heads").begin, 8u);
    BOOST_CHECK_EQUAL(findSlice(ranks.at(rank), "hidden").end -
                      findSlice(ranks.at(rank), "hidden").begin, 128u);
  }
}

BOOST_AUTO_TEST_CASE(InvalidDegreesAndBlocksAreRejected)
{
  // 3 is not one of the declared legal degrees.
  BOOST_CHECK_THROW(nativeDeepSeekRankSlices(parallel(), 3), std::invalid_argument);

  // The hidden rank slice (1024/4=256) is not a multiple of 512.
  BOOST_CHECK_THROW(nativeDeepSeekRankSlices(parallel(512), 4), std::invalid_argument);

  // 384/4=96 experts per rank is not a multiple of 100.
  BOOST_CHECK_THROW(nativeDeepSeekRankSlices(parallel(32, 100), 4), std::invalid_argument);

  // Expert count must be divisible by the degree.
  BOOST_CHECK_THROW(nativeDeepSeekRankSlices(parallel(32, 1, 385), 4),
                    std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(SlicesCoverTheWholeExtentExactlyOnce)
{
  const auto ranks = nativeDeepSeekRankSlices(parallel(), 4);
  const auto covered = [&](const std::string& name) {
    std::uint64_t total = 0;
    for (const auto& slices : ranks) {
      const auto& slice = findSlice(slices, name);
      if (slice.replicated)
        return std::uint64_t{0};
      total += slice.end - slice.begin;
    }
    return total;
  };
  BOOST_CHECK_EQUAL(covered("query_heads"), 64u);
  BOOST_CHECK_EQUAL(covered("hidden"), 1024u);
  BOOST_CHECK_EQUAL(covered("lora"), 0u);  // replicated, not counted as coverage
}


BOOST_AUTO_TEST_CASE(PerRankWeightsConserveBytes)
{
  // hidden [64,1024] FP16 sharded along hidden; LoRA [128,64] FP16 replicated.
  const std::vector<DeepSeekV41TensorSpec> tensors = {
    tensor("attn.hidden", 2, {64, 1024}, "hidden", 1),
    tensor("lora.replicated", 2, {128, 64}),
  };
  for (const auto degree : {2u, 4u, 8u}) {
    const auto plans = nativeDeepSeekRankWeightPlan(parallel(), degree, tensors);
    BOOST_REQUIRE_EQUAL(plans.size(), degree);
    const auto shardWidth = 1024u / degree;
    for (std::uint64_t rank = 0; rank < degree; ++rank) {
      BOOST_CHECK_EQUAL(plans.at(rank).slices.size(), 2u);
      const auto& hidden = findTensorSlice(plans.at(rank).slices, "attn.hidden");
      BOOST_CHECK_EQUAL(hidden.begin, shardWidth * rank);
      BOOST_CHECK_EQUAL(hidden.end, shardWidth * (rank + 1));
      BOOST_CHECK_EQUAL(hidden.bytes, 64u * shardWidth * 2u);
      const auto& lora = findTensorSlice(plans.at(rank).slices, "lora.replicated");
      BOOST_CHECK(lora.replicated);
      BOOST_CHECK_EQUAL(lora.bytes, 128u * 64u * 2u);
      BOOST_CHECK_EQUAL(plans.at(rank).bytes, hidden.bytes + lora.bytes);
    }
    const auto summary = nativeDeepSeekWeightByteSummary(parallel(), degree, tensors);
    BOOST_CHECK(summary.shardBytesConserved);
    BOOST_CHECK_EQUAL(summary.shardedFullBytes, 64u * 1024u * 2u);
    BOOST_CHECK_EQUAL(summary.replicatedFullBytes, 128u * 64u * 2u);
    std::uint64_t sum = 0;
    for (const auto bytes : summary.rankBytes)
      sum += bytes;
    BOOST_CHECK_EQUAL(sum, summary.shardedFullBytes +
                             degree * summary.replicatedFullBytes);
    BOOST_CHECK_EQUAL(summary.worstRankBytes,
                      (64u * (1024u / degree) * 2u) + (128u * 64u * 2u));
  }
}

BOOST_AUTO_TEST_CASE(PerRankWeightsRejectMalformedTensors)
{
  const auto check = [](const std::vector<DeepSeekV41TensorSpec>& tensors,
                        const std::string& message) {
    BOOST_CHECK_EXCEPTION(nativeDeepSeekRankWeightPlan(parallel(), 4, tensors),
                          std::invalid_argument,
                          [&message](const std::exception& error) {
                            return std::string(error.what()).find(message) !=
                                   std::string::npos;
                          });
  };
  // Shard dimension differs from the declared axis extent.
  check({tensor("bad.extent", 2, {64, 512}, "hidden", 1)}, "extent");
  auto packed = tensor("packed.hidden", 2, {64, 2048}, "hidden", 1);
  packed.elementsPerAxisUnit = 2;
  const auto plans = nativeDeepSeekRankWeightPlan(parallel(), 4, {packed});
  BOOST_REQUIRE_EQUAL(plans.size(), 4u);
  BOOST_CHECK_EQUAL(plans.at(1).slices.front().begin, 512u);
  BOOST_CHECK_EQUAL(plans.at(1).slices.front().end, 1024u);
  BOOST_CHECK_EQUAL(plans.at(1).slices.front().extent, 2048u);
  BOOST_CHECK_EQUAL(plans.at(1).slices.front().bytes, 64u * 512u * 2u);
  packed.elementsPerAxisUnit = 0;
  check({packed}, "extent");
  // Undeclared axis.
  check({tensor("bad.axis", 2, {64, 1024}, "ffn", 1)}, "undeclared");
  // Zero element size.
  check({tensor("bad.dtype", 0, {64, 1024}, "hidden", 1)}, "element size");
  // Shard dimension outside the shape.
  check({tensor("bad.dim", 2, {64, 1024}, "hidden", 2)}, "shard dimension");
  // The hidden block of 512 leaves a 256-wide slice at degree 4.
  DeepSeekV41ParallelFacts coarse = parallel(512);
  BOOST_CHECK_THROW(nativeDeepSeekRankWeightPlan(coarse, 4,
    {tensor("misaligned", 2, {64, 1024}, "hidden", 1)}), std::invalid_argument);
}


BOOST_AUTO_TEST_CASE(PerRankInitializerRangesTilePackedBytes)
{
  // FP16 hidden [64,1024] sharded along hidden at degree 4.
  const std::vector<DeepSeekV41InitializerSpec> fp16 = {
    initializer("attn.hidden", 16, {1024, 64}, 1024 * 64 * 2, "hidden", 0),
  };
  const auto fp16Ranks = nativeDeepSeekRankInitializerSlices(parallel(), 4, fp16);
  BOOST_REQUIRE_EQUAL(fp16Ranks.size(), 4u);
  std::uint64_t expectedOffset = 0;
  for (std::uint64_t rank = 0; rank < 4; ++rank) {
    const auto& slice = fp16Ranks.at(rank).front();
    BOOST_CHECK_EQUAL(slice.name, "attn.hidden");
    BOOST_CHECK(!slice.replicated);
    BOOST_CHECK_EQUAL(slice.byteOffset, expectedOffset);
    BOOST_CHECK_EQUAL(slice.byteLength, 256u * 64u * 2u);
    expectedOffset += slice.byteLength;
  }
  BOOST_CHECK_EQUAL(expectedOffset, 1024u * 64u * 2u);

  // FP8 routed experts [384,512] sharded along the expert dimension.
  const auto fp8Ranks = nativeDeepSeekRankInitializerSlices(parallel(), 4,
    {initializer("moe.experts", 8, {384, 512}, 384 * 512, "experts", 0)});
  BOOST_CHECK_EQUAL(fp8Ranks.at(0).front().byteLength, 96u * 512u);
  BOOST_CHECK_EQUAL(fp8Ranks.at(3).front().byteOffset, 3u * 96u * 512u);

  // FP4-packed [64,1024] sharded along hidden: 2 values per byte.
  const auto fp4Ranks = nativeDeepSeekRankInitializerSlices(parallel(), 4,
    {initializer("moe.packed", 4, {1024, 64}, 1024 * 64 / 2, "hidden", 0)});
  for (std::uint64_t rank = 0; rank < 4; ++rank) {
    BOOST_CHECK_EQUAL(fp4Ranks.at(rank).front().byteOffset, rank * (256u * 64u / 2));
    BOOST_CHECK_EQUAL(fp4Ranks.at(rank).front().byteLength, 256u * 64u / 2);
  }
}

BOOST_AUTO_TEST_CASE(ReplicatedInitializersStayWholeOnEveryRank)
{
  const auto ranks = nativeDeepSeekRankInitializerSlices(parallel(), 4,
    {initializer("lora.replicated", 16, {128, 64}, 128 * 64 * 2)});
  for (std::uint64_t rank = 0; rank < 4; ++rank) {
    const auto& slice = ranks.at(rank).front();
    BOOST_CHECK(slice.replicated);
    BOOST_CHECK_EQUAL(slice.byteOffset, 0u);
    BOOST_CHECK_EQUAL(slice.byteLength, 128u * 64u * 2u);
    // The unified range view must also describe a replicated tensor.
    BOOST_REQUIRE_EQUAL(slice.byteRanges.size(), 1u);
    BOOST_CHECK_EQUAL(slice.byteRanges.front().first, 0u);
    BOOST_CHECK_EQUAL(slice.byteRanges.front().second, 128u * 64u * 2u);
  }
}

BOOST_AUTO_TEST_CASE(MalformedInitializersAreRejected)
{
  const auto check = [](const std::vector<DeepSeekV41InitializerSpec>& specs,
                        std::uint64_t degree, const std::string& message) {
    BOOST_CHECK_EXCEPTION(
      nativeDeepSeekRankInitializerSlices(parallel(), degree, specs), std::invalid_argument,
      [&message](const std::exception& error) {
        return std::string(error.what()).find(message) != std::string::npos;
      });
  };
  // Byte size disagrees with the packed shape.
  check({initializer("bad.size", 16, {1024, 64}, 1024)}, 4, "byte size");
  // Unsupported element width.
  check({initializer("bad.bits", 12, {64}, 64)}, 1, "element width");
  // Undeclared axis.
  check({initializer("bad.axis", 8, {1024, 64}, 1024 * 64, "ffn", 0)}, 4, "undeclared");
  // Shard extent differs from the axis extent.
  check({initializer("bad.extent", 8, {512, 64}, 512 * 64, "hidden", 0)}, 4, "extent");
  // 4-bit slice that does not start on a byte boundary: 6 query heads at degree 2
  // leaves 3 elements per rank = 12 bits.
  DeepSeekV41ParallelFacts oddHeads;
  oddHeads.legalDegrees = {1, 2, 4, 8};
  oddHeads.shardableAxes = {
    axis("query_heads", DeepSeekV41ShardAxisKind::QUERY_HEADS, 6, 1)};
  oddHeads.expertParallel = {384, 6, 1};
  oddHeads.blockMultiple = 1;
  oddHeads.engramMode = "none";
  BOOST_CHECK_THROW(nativeDeepSeekRankInitializerSlices(oddHeads, 2,
    {initializer("odd.packed", 4, {6}, 3, "query_heads", 0)}), std::invalid_argument);
}


BOOST_AUTO_TEST_CASE(InnerDimensionShardsProduceStridedRanges)
{
  // [64,1024] FP16 sharded along hidden (dimension 1): each rank owns a
  // 256-element column slice of every outer row.
  const auto ranks = nativeDeepSeekRankInitializerSlices(parallel(), 4,
    {initializer("attn.inner", 16, {64, 1024}, 64 * 1024 * 2, "hidden", 1)});
  BOOST_REQUIRE_EQUAL(ranks.size(), 4u);
  for (std::uint64_t rank = 0; rank < 4; ++rank) {
    const auto& slice = ranks.at(rank).front();
    BOOST_REQUIRE_EQUAL(slice.byteRanges.size(), 64u);
    BOOST_CHECK_EQUAL(slice.byteOffset, rank * 256u * 2u);
    BOOST_CHECK_EQUAL(slice.byteLength, 256u * 2u);
    std::uint64_t covered = 0;
    for (std::uint64_t row = 0; row < 64; ++row) {
      BOOST_CHECK_EQUAL(slice.byteRanges.at(row).first,
                        row * (1024u * 2u) + rank * (256u * 2u));
      BOOST_CHECK_EQUAL(slice.byteRanges.at(row).second, 256u * 2u);
      covered += slice.byteRanges.at(row).second;
    }
    BOOST_CHECK_EQUAL(covered, 64u * 256u * 2u);
  }

  // A packed 4-bit inner shard whose rank width is not byte aligned fails.
  DeepSeekV41ParallelFacts odd;
  odd.legalDegrees = {1, 2, 4, 8};
  odd.shardableAxes = {axis("query_heads", DeepSeekV41ShardAxisKind::QUERY_HEADS, 6, 1)};
  odd.expertParallel = {384, 6, 1};
  odd.blockMultiple = 1;
  odd.engramMode = "none";
  BOOST_CHECK_THROW(nativeDeepSeekRankInitializerSlices(odd, 2,
    {initializer("odd.inner", 4, {2, 6}, 6, "query_heads", 1)}), std::invalid_argument);
}

BOOST_AUTO_TEST_SUITE_END()
