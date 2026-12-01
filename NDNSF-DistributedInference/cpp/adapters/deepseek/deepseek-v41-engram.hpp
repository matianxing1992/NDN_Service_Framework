#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_ENGRAM_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_ENGRAM_HPP

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-facts.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/host-module.hpp"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace ndnsf::di::deepseek {

/** One Engram table placement of a multi-rank layout (C13). */
struct DeepSeekV41EngramGatherSpec
{
  std::uint64_t layer = 0;
  /** `host-gather` or `tp-row-shard`. */
  std::string placement;
  /** Custom ONNX domain op the adapter registers for the gather. */
  std::string opType;
  /** Host module id for host-gather placements. */
  std::string hostModuleId;
  /** Decoded table identity the module must expose (C13 hostModule). */
  std::string hostModuleDigest;
  std::uint64_t hostModuleRows = 0;
  /** Ranks that gather from this table. */
  std::vector<std::uint64_t> ranks;
  /** Per-rank row range `[begin, end)` of a tp-row-shard table. */
  std::uint64_t rowBegin = 0;
  std::uint64_t rowEnd = 0;
  std::uint64_t rowExtent = 0;
  /** Gather bounds of the frozen C13 ABI: 24 rows, 6,336 packed bytes and
   *  12,288 output bytes per token per layer. */
  std::uint64_t rowsPerTokenMax = 0;
  std::uint64_t encodedBytesPerToken = 0;
  std::uint64_t outputBytesPerToken = 0;
};


/** One ONNX initializer of the sealed source graph that belongs to an Engram
 *  table. `kind` is `table` (E4M3 values) or `scale` (UE8M0 block scales). */
struct DeepSeekV41EngramInitializer
{
  std::string name;
  std::uint64_t layer = 0;
  /** `table` or `scale`. */
  std::string kind;
  /** Raw initializer byte count declared by the sealed graph. */
  std::uint64_t byteCount = 0;
};

/** Host-gather initializer removal plan (C13: the table must not stay as a
 *  second in-device copy once it is host-mapped). */
struct DeepSeekV41EngramRemovalPlan
{
  std::vector<std::string> removedNames;
  std::uint64_t removedBytes = 0;
  /** Initializers that stay in the graph (all non-Engram tensors). */
  std::uint64_t preservedCount = 0;
  /** Per-layer table byte accounting for the budget record. */
  std::map<std::uint64_t, std::uint64_t> removedBytesByLayer;
};


/** The custom ONNX node that replaces the in-graph Engram table (C13 §4). */
struct DeepSeekV41EngramGatherNode
{
  std::uint64_t layer = 0;
  std::string nodeName;
  std::string domain = "ndnsf.deepseek";
  std::string opType = "EngramGather";
  std::uint64_t version = 1;
  std::string moduleId;
  std::string tableDigest;
  /** `indices` is int64 [B,S,24]; `output` is bfloat16 [B,S,24,256]. */
  std::vector<std::int64_t> indicesShape;
  std::vector<std::int64_t> outputShape;
  std::uint64_t encodedBytesPerToken = 0;
  std::uint64_t outputBytesPerToken = 0;
};

/** Build the typed gather node of one host-gather Engram layer.
 *
 * The node carries the exact C13 ABI: `ndnsf.deepseek::EngramGather` v1, int64
 * `[B,S,K]` indices with K=24, bfloat16 `[B,S,K,256]` output, and the frozen
 * 6,336 encoded / 12,288 output bytes per token; the sealed host module id and
 * table digest bind it to its table.
 */
DeepSeekV41EngramGatherNode
nativeBuildEngramGatherNode(const DeepSeekV41EngramGatherSpec& spec,
                            const NativeHostModuleDescriptor& hostModule,
                            std::uint64_t batchSize, std::uint64_t sequenceLength);

/** Plan the removal of the Engram table/scale initializers for host-gather.
 *
 * Every Engram layer must own exactly one `table` (rowCount*256 bytes) and one
 * `scale` (rowCount*8 bytes) initializer whose byte counts match the sealed
 * hostModule; duplicate names, missing pairs or wrong sizes fail closed.
 * tp-row-shard keeps the sharded initializers and is rejected here.
 */
DeepSeekV41EngramRemovalPlan
nativePlanEngramInitializerRemoval(
  const std::vector<DeepSeekV41EngramGatherSpec>& gatherPlan,
  const std::map<std::uint64_t, NativeHostModuleDescriptor>& hostModules,
  const std::vector<DeepSeekV41EngramInitializer>& initializers);

/** Derive the Engram placement of one degree from the sealed facts.
 *
 * host-gather keeps one read-only host module shared by the Provider ranks;
 * tp-row-shard slices the declared Engram row axis per rank. The plan fails
 * closed when the facts declare Engram layers without a placement, when the
 * degree is not legal, or when a row-shard axis is missing or misaligned.
 */
std::vector<DeepSeekV41EngramGatherSpec>
nativeDeepSeekEngramPlan(const DeepSeekV41Facts& facts, std::uint64_t degree,
                         const std::map<std::uint64_t, NativeHostModuleDescriptor>&
                           hostModules = {});

} // namespace ndnsf::di::deepseek

#endif // NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_ENGRAM_HPP
