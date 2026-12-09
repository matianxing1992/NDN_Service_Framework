#ifndef NDNSF_DI_NATIVE_GGUF_FOLDER_HPP
#define NDNSF_DI_NATIVE_GGUF_FOLDER_HPP

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-gguf.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace ndnsf::di {

inline constexpr auto GGUF_FOLDER_SCHEMA = "ndnsf-di-gguf-folder-v1";
inline constexpr auto GGUF_FOLDER_ADAPTER = "gguf-llama-folder";
inline constexpr auto GGUF_FOLDER_CPU_BACKEND = "gguf-llama-folder-cpu";
inline constexpr auto GGUF_FOLDER_CUDA_BACKEND = "gguf-llama-folder-cuda";
inline constexpr auto GGUF_FOLDER_SPLITTER = "GGUF_FOLDER";
inline constexpr auto GGUF_FOLDER_WHOLE_ABI = "ndnsf-di-gguf-llama-folder-v1";
inline constexpr auto GGUF_FOLDER_RANGE_ABI = "ndnsf-di-gguf-llama-qwen4-range-v1";
inline constexpr auto GGUF_STRATA_CUDA_BACKEND = "gguf-strata-folder-cuda";
inline constexpr auto GGUF_STRATA_WHOLE_ABI = "ndnsf-di-gguf-strata-greedy-v1";
inline constexpr auto GGUF_STRATA_RANGE_ABI = "ndnsf-di-gguf-strata-qwen4-range-v1";
inline constexpr std::uint32_t GGUF_STRATA_QWEN4_LAYERS = 40;
inline constexpr std::uint32_t GGUF_STRATA_QWEN4_EMBEDDING = 2048;
inline constexpr std::uint32_t GGUF_STRATA_QWEN4_STREAMS = 4;
inline constexpr auto GGUF_STRATA_QWEN4_PREFILL_WIDTH =
  GGUF_STRATA_QWEN4_STREAMS * GGUF_STRATA_QWEN4_EMBEDDING;
inline constexpr auto GGUF_STRATA_QWEN4_VERIFY_WIDTH =
  GGUF_STRATA_QWEN4_PREFILL_WIDTH + GGUF_STRATA_QWEN4_EMBEDDING + GGUF_STRATA_QWEN4_STREAMS;

inline bool
isGgufFolderRangeAbi(std::string_view abi)
{
  return abi == GGUF_FOLDER_RANGE_ABI || abi == GGUF_STRATA_RANGE_ABI;
}
inline constexpr auto GGUF_STRATA_SCHEMA = "ndnsf-di-gguf-strata-profile-v1";
inline constexpr std::uint64_t GGUF_FOLDER_INDEX_BYTES = 64U << 20;
// Include transient offset validation and the parser's retained index.
inline constexpr std::size_t GGUF_FOLDER_PREPARATION_BYTES = 4 * GGUF_FOLDER_INDEX_BYTES;

/** Verified provider-local process arguments and the exact files they use. */
struct NativeGgufStrataProfile
{
  std::vector<std::string> arguments;
  std::vector<deepseek::GgufFileIdentity> files;
};

/** Verify the sealed launch profile and payload before opening a Strata child. */
NativeGgufStrataProfile
openNativeGgufStrataProfile(const std::filesystem::path& manifest,
                          const std::string& profileDigest,
                          const std::string& sourceDigest,
                          std::uint64_t maxBytes,
                          const std::function<void()>& requireActive = {});

inline bool
isGgufFolderBackend(std::string_view backend)
{
  return backend == GGUF_FOLDER_CPU_BACKEND || backend == GGUF_FOLDER_CUDA_BACKEND ||
         backend == GGUF_STRATA_CUDA_BACKEND;
}

/** Verified directory material and the text geometry identified by its first shard. */
struct NativeGgufFolder
{
  std::string digest;
  std::string architecture;
  std::string tokenizerDigest;
  std::uint64_t sourceBytes = 0;
  std::uint64_t layerCount = 0;
  std::uint64_t vocabSize = 0;
  std::uint64_t embeddingWidth = 0;
  std::uint64_t residualStreams = 0;
  std::uint64_t contextTokens = 0;
  std::int64_t eosTokenId = -1;
  std::vector<deepseek::GgufShardIndex> shards;
};

/** Bind the actual decoder interval to the same pinned model directory. */
std::string
nativeGgufFolderRangeDigest(const NativeGgufFolder& folder, std::uint64_t begin, std::uint64_t end);

/** Prepare a digest-keyed, name-preserving model directory without a Repo. */
NativeJson
prepareNativeGgufFolder(const std::filesystem::path& sourceManifest,
                       const std::filesystem::path& sourceDirectory,
                       const std::filesystem::path& cacheRoot);

/** Open a digest-bound directory and check the complete GGUF split identity. */
NativeGgufFolder
openNativeGgufFolder(const std::filesystem::path& directory, const std::string& expectedDigest,
                     std::uint64_t maxSourceBytes, bool verifyPayload,
                     const std::function<void()>& requireActive = {},
                     std::vector<deepseek::GgufFileIdentity>* verifiedShardIdentities = nullptr);

} // namespace ndnsf::di

#endif // NDNSF_DI_NATIVE_GGUF_FOLDER_HPP
