#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_EXPERT_SUPPLY_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_EXPERT_SUPPLY_HPP

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-expert-cache.hpp"

#include <functional>
#include <memory>
#include <string>

namespace ndnsf::di::deepseek {

enum class GgufExpertTier
{
  NVME,
  HOST,
  DEVICE,
};

using GgufExpertBytes = std::shared_ptr<const std::vector<std::uint8_t>>;

/** Device upload hook; tests provide a deterministic fake. */
class GgufExpertDevice
{
public:
  virtual ~GgufExpertDevice() = default;
  virtual GgufExpertBytes upload(const std::vector<std::uint8_t>& hostBytes) = 0;
};

/** Three-tier routed-expert supply: NVMe read, bounded host cache, device copy. */
class GgufExpertSupply
{
public:
  GgufExpertSupply(std::filesystem::path shard, GgufShardIndex index,
                   GgufExpertCache& hostCache,
                   std::shared_ptr<GgufExpertDevice> device = nullptr);
  GgufExpertSupply(std::filesystem::path shard, std::shared_ptr<const GgufShardIndex> index,
                   GgufExpertCache& hostCache,
                   std::shared_ptr<GgufExpertDevice> device = nullptr);

  GgufExpertBytes
  acquire(const std::string& tensorName, std::uint64_t expertId,
          GgufExpertTier tier);

private:
  std::filesystem::path m_shard;
  std::shared_ptr<const GgufShardIndex> m_index;
  GgufExpertCache& m_hostCache;
  std::shared_ptr<GgufExpertDevice> m_device;
};

} // namespace ndnsf::di::deepseek

#endif // NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_EXPERT_SUPPLY_HPP
