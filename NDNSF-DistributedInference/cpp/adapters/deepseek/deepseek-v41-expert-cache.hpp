#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_EXPERT_CACHE_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_EXPERT_CACHE_HPP

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-gguf.hpp"

#include <cstdint>
#include <filesystem>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace ndnsf::di::deepseek {

/** Bounded, lease-aware cache for routed-expert byte ranges.
 *
 * The cache owns immutable expert slices keyed by tensor and expert id.  A
 * caller holds a shared lease while using the bytes; an eviction never removes
 * a slice whose lease is still alive.  This is the T51 supply/cache primitive,
 * not a runner and not a model-fact owner.
 */
class GgufExpertCache
{
public:
  using Bytes = std::vector<std::uint8_t>;
  using Lease = std::shared_ptr<const Bytes>;

  GgufExpertCache(std::filesystem::path shard,
                  GgufShardIndex index,
                  std::uint64_t capacityBytes);
  GgufExpertCache(std::filesystem::path shard, std::shared_ptr<const GgufShardIndex> index,
                  std::uint64_t capacityBytes);

  /** Acquire one expert slice, reading it from the shard on a miss. */
  Lease
  acquire(const std::string& tensorName, std::uint64_t expertId);

  struct Stats
  {
    std::uint64_t hits = 0;
    std::uint64_t misses = 0;
    std::uint64_t filePayloadBytes = 0;
    std::uint64_t evictions = 0;
    std::uint64_t bytesResident = 0;
    std::uint64_t entries = 0;
    std::uint64_t capacityBytes = 0;
  };

  Stats
  stats() const;

private:
  struct Entry
  {
    Lease bytes;
    std::list<std::string>::iterator position;
    std::uint64_t size = 0;
  };

  void
  evictFor(std::uint64_t required);

  std::filesystem::path m_shard;
  std::shared_ptr<const GgufShardIndex> m_index;
  std::uint64_t m_capacity;
  mutable std::mutex m_mutex;
  std::map<std::string, Entry> m_entries;
  std::list<std::string> m_lru;  // front = most recently used
  Stats m_stats;
};

} // namespace ndnsf::di::deepseek

#endif // NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_EXPERT_CACHE_HPP
