#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-expert-cache.hpp"

#include <stdexcept>
#include <utility>

namespace ndnsf::di::deepseek {
namespace {

std::string
keyFor(const std::string& tensorName, std::uint64_t expertId)
{
  return tensorName + "#" + std::to_string(expertId);
}

} // namespace

GgufExpertCache::GgufExpertCache(std::filesystem::path shard,
                                 GgufShardIndex index,
                                 std::uint64_t capacityBytes)
  : GgufExpertCache(std::move(shard), std::make_shared<const GgufShardIndex>(std::move(index)),
                    capacityBytes)
{
}

GgufExpertCache::GgufExpertCache(std::filesystem::path shard,
                                 std::shared_ptr<const GgufShardIndex> index,
                                 std::uint64_t capacityBytes)
  : m_shard(std::move(shard))
  , m_index(std::move(index))
  , m_capacity(capacityBytes)
{
  if (!m_index || m_capacity == 0)
    throw std::invalid_argument("GGUF_EXPERT_CACHE_CAPACITY");
  m_stats.capacityBytes = m_capacity;
}

void
GgufExpertCache::evictFor(std::uint64_t required)
{
  auto position = m_lru.end();
  while (position != m_lru.begin() && m_stats.bytesResident + required > m_capacity) {
    auto current = std::prev(position);
    auto entry = m_entries.find(*current);
    if (entry != m_entries.end() && entry->second.bytes.use_count() == 1) {
      m_stats.bytesResident -= entry->second.size;
      m_entries.erase(entry);
      position = m_lru.erase(current);
      ++m_stats.evictions;
    } else {
      position = current;
    }
  }
  if (m_stats.bytesResident + required > m_capacity)
    throw std::runtime_error("GGUF_EXPERT_CACHE_PRESSURE");
}

GgufExpertCache::Lease
GgufExpertCache::acquire(const std::string& tensorName, std::uint64_t expertId)
{
  const auto key = keyFor(tensorName, expertId);
  std::lock_guard<std::mutex> lock(m_mutex);
  auto found = m_entries.find(key);
  if (found != m_entries.end()) {
    ++m_stats.hits;
    m_lru.splice(m_lru.begin(), m_lru, found->second.position);
    return found->second.bytes;
  }
  ++m_stats.misses;
  const auto slice = nativeGgufRoutedExpertSlice(*m_index, tensorName, expertId);
  if (slice.bytes > m_capacity)
    throw std::runtime_error("GGUF_EXPERT_CACHE_ENTRY_TOO_LARGE");
  evictFor(slice.bytes);
  auto bytes = std::make_shared<Bytes>(
    nativeReadGgufTensorRange(m_shard, *m_index, tensorName, expertId * slice.bytes,
                              slice.bytes));
  m_stats.filePayloadBytes += bytes->size();
  m_lru.push_front(key);
  auto lease = Lease(bytes);
  m_entries.emplace(key, Entry{lease, m_lru.begin(), slice.bytes});
  m_stats.bytesResident += slice.bytes;
  m_stats.entries = m_entries.size();
  return lease;
}

GgufExpertCache::Stats
GgufExpertCache::stats() const
{
  std::lock_guard<std::mutex> lock(m_mutex);
  auto value = m_stats;
  value.entries = m_entries.size();
  return value;
}

} // namespace ndnsf::di::deepseek
