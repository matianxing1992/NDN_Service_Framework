#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-expert-supply.hpp"

#include <stdexcept>

namespace ndnsf::di::deepseek {

GgufExpertSupply::GgufExpertSupply(std::filesystem::path shard,
                                   GgufShardIndex index,
                                   GgufExpertCache& hostCache,
                                   std::shared_ptr<GgufExpertDevice> device)
  : GgufExpertSupply(std::move(shard), std::make_shared<const GgufShardIndex>(std::move(index)),
                     hostCache, std::move(device))
{
}

GgufExpertSupply::GgufExpertSupply(std::filesystem::path shard,
                                   std::shared_ptr<const GgufShardIndex> index,
                                   GgufExpertCache& hostCache,
                                   std::shared_ptr<GgufExpertDevice> device)
  : m_shard(std::move(shard))
  , m_index(std::move(index))
  , m_hostCache(hostCache)
  , m_device(std::move(device))
{
  if (!m_index)
    throw std::invalid_argument("GGUF_EXPERT_SUPPLY_INDEX");
}

GgufExpertBytes
GgufExpertSupply::acquire(const std::string& tensorName, std::uint64_t expertId,
                          GgufExpertTier tier)
{
  if (tier == GgufExpertTier::NVME) {
    const auto slice = nativeGgufRoutedExpertSlice(*m_index, tensorName, expertId);
    return std::make_shared<const std::vector<std::uint8_t>>(
      nativeReadGgufTensorRange(m_shard, *m_index, tensorName,
                                expertId * slice.bytes, slice.bytes));
  }
  const auto host = m_hostCache.acquire(tensorName, expertId);
  if (tier == GgufExpertTier::HOST)
    return host;
  if (!m_device)
    throw std::runtime_error("GGUF_EXPERT_DEVICE_UNAVAILABLE");
  return m_device->upload(*host);
}

} // namespace ndnsf::di::deepseek
