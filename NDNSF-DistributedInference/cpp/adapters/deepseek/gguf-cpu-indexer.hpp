#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_INDEXER_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_INDEXER_HPP

#include "deepseek-v41-gguf.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace ndnsf::di::deepseek {

class GgufIndexSelection
{
public:
  using TokenRows = std::vector<std::vector<std::uint32_t>>;

  const TokenRows& rows() const noexcept { return m_rows; }
  const TokenRows& candidateBlocks() const noexcept { return m_candidateBlocks; }

private:
  friend class GgufCpuIndexer;

  std::weak_ptr<const GgufPipelineMaterials> m_materials;
  std::uint64_t m_layer = 0;
  std::uint64_t m_beginPosition = 0;
  TokenRows m_rows;
  TokenRows m_candidateBlocks;
};

/** Select compressed rows for each token using the authenticated index-writer weights. */
class GgufCpuIndexer
{
public:
  GgufCpuIndexer(std::shared_ptr<const GgufPipelineMaterials> materials,
                 std::uint64_t maxWorkspaceBytes, int threads);
  ~GgufCpuIndexer();

  /** Rows are the stage-owned, contiguous FP16 compressor prefix including this chunk. */
  GgufIndexSelection
  run(std::uint64_t layer, std::uint64_t beginPosition,
      const std::vector<float>& normalizedInput, const std::vector<float>& queryLatents,
      std::uint64_t kvLayer, const std::vector<std::uint16_t>& compressedKv,
      const GgufIndexSelection* candidate = nullptr,
      const std::function<void()>& requireActive = {});

  /** Verify the same request chunk's index writer before a shared layer consumes the rows. */
  const GgufIndexSelection::TokenRows&
  resolve(std::uint64_t layer, std::uint64_t beginPosition, std::size_t tokens,
          const GgufIndexSelection& selection) const;

private:
  class Impl;
  std::unique_ptr<Impl> m_impl;
};

} // namespace ndnsf::di::deepseek

#endif // NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_INDEXER_HPP
