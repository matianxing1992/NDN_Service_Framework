/** Real-expert cache probe for the frozen 1017 GGUF. */
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-expert-cache.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-expert-supply.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-gguf.hpp"

#include <cstdio>
#include <exception>

int
main(int argc, char** argv)
{
  try {
    if (argc < 3) {
      std::fprintf(stderr, "usage: %s EXPERT_SHARD TENSOR [EXPERT_ID]\n", argv[0]);
      return 2;
    }
    const std::uint64_t expert = argc > 3 ? std::stoull(argv[3]) : 0;
    const auto index = ndnsf::di::deepseek::nativeReadGgufShardIndex(argv[1]);
    ndnsf::di::deepseek::GgufExpertCache cache(argv[1], index, 8 * 1024 * 1024);
    const auto lease = cache.acquire(argv[2], expert);
    const auto repeat = cache.acquire(argv[2], expert);
    const auto stats = cache.stats();
    struct FakeDevice final : ndnsf::di::deepseek::GgufExpertDevice
    {
      std::size_t uploads = 0;
      ndnsf::di::deepseek::GgufExpertBytes
      upload(const std::vector<std::uint8_t>& bytes) override
      {
        ++uploads;
        return std::make_shared<const std::vector<std::uint8_t>>(bytes);
      }
    };
    auto device = std::make_shared<FakeDevice>();
    ndnsf::di::deepseek::GgufExpertSupply supply(argv[1], index, cache, device);
    const auto nvme = supply.acquire(argv[2], expert,
      ndnsf::di::deepseek::GgufExpertTier::NVME);
    const auto host = supply.acquire(argv[2], expert,
      ndnsf::di::deepseek::GgufExpertTier::HOST);
    const auto deviceBytes = supply.acquire(argv[2], expert,
      ndnsf::di::deepseek::GgufExpertTier::DEVICE);
    std::printf("tiers nvme %zu host %zu device %zu uploads %zu equal %d\n",
                nvme->size(), host->size(), deviceBytes->size(), device->uploads,
                static_cast<int>(*nvme == *host && *host == *deviceBytes));
    std::printf("expert %llu bytes %zu first %u repeat %u misses %llu hits %llu resident %llu\n",
                static_cast<unsigned long long>(expert), lease->size(),
                static_cast<unsigned>(lease->at(0)),
                static_cast<unsigned>(repeat->at(0)),
                static_cast<unsigned long long>(stats.misses),
                static_cast<unsigned long long>(stats.hits),
                static_cast<unsigned long long>(stats.bytesResident));
    return lease->empty() ? 1 : 0;
  } catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
  }
}
