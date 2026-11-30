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
