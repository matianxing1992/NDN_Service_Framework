#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_KV_COMPRESSOR_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_KV_COMPRESSOR_HPP

#include "deepseek-v41-gguf.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace ndnsf::di::deepseek {

class GgufKvCompressorState
{
public:
  std::uint64_t nextPosition() const noexcept { return m_nextPosition; }

private:
  friend class GgufCpuKvCompressor;

  std::uint64_t m_nextPosition = 0;
  std::uint64_t m_layer = 0;
  std::weak_ptr<const GgufPipelineMaterials> m_materials;
  std::vector<float> m_partialKv;
  std::vector<float> m_partialGate;
};

struct GgufCompressedKvDelta
{
  std::uint64_t firstRow = 0;
  std::uint32_t rowWidth = 0;
  // Each completed FP16 row contains the rotated latent followed by the rotated index key.
  std::vector<std::uint16_t> rows;
  GgufKvCompressorState nextState;
};

/** The compressed KV source layers consume their normalized attention input. */
class GgufCpuKvCompressor
{
public:
  GgufCpuKvCompressor(std::shared_ptr<const GgufPipelineMaterials> materials,
                      std::uint64_t maxWorkspaceBytes, int threads);
  ~GgufCpuKvCompressor();

  /** Return completed rows and an uncommitted partial group without changing prior state. */
  GgufCompressedKvDelta
  run(std::uint64_t layer, std::uint64_t beginPosition, const std::vector<float>& input,
      const GgufKvCompressorState& prior, const std::function<void()>& requireActive = {});

private:
  class Impl;
  std::unique_ptr<Impl> m_impl;
};

} // namespace ndnsf::di::deepseek

#endif // NDNSF_DI_ADAPTERS_DEEPSEEK_GGUF_CPU_KV_COMPRESSOR_HPP
