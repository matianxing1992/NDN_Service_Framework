#ifndef NDNSF_DI_NATIVE_GGUF_FOLDER_HPP
#define NDNSF_DI_NATIVE_GGUF_FOLDER_HPP

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-gguf.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <ndn-cxx/name.hpp>

namespace ndnsf::di {

inline constexpr auto GGUF_FOLDER_SCHEMA = "ndnsf-di-gguf-folder-v1";
inline constexpr auto GGUF_FOLDER_ADAPTER = "gguf-llama-folder";
inline constexpr auto GGUF_FOLDER_CPU_BACKEND = "gguf-llama-folder-cpu";
inline constexpr auto GGUF_FOLDER_CUDA_BACKEND = "gguf-llama-folder-cuda";
inline constexpr auto GGUF_FOLDER_SPLITTER = "GGUF_FOLDER";
inline constexpr auto GGUF_FOLDER_WHOLE_ABI = "ndnsf-di-gguf-llama-folder-v1";
inline constexpr auto GGUF_FOLDER_RANGE_ABI = "ndnsf-di-gguf-llama-qwen4-range-v1";
inline constexpr auto GGUF_CHAT_ADAPTER = "gguf-llama-chat";
inline constexpr auto GGUF_CHAT_CPU_BACKEND = "llama-server-cpu";
inline constexpr auto GGUF_CHAT_ABI = "ndnsf-di-gguf-llama-http-v1";
inline constexpr auto GGUF_STRATA_CUDA_BACKEND = "gguf-strata-folder-cuda";
inline constexpr auto GGUF_STRATA_WHOLE_ABI = "ndnsf-di-gguf-strata-greedy-v1";
inline constexpr auto GGUF_STRATA_RANGE_ABI = "ndnsf-di-gguf-strata-qwen4-range-v1";
inline constexpr std::uint32_t GGUF_STRATA_QWEN4_STREAMS = 4;
inline constexpr std::uint64_t GGUF_STRATA_MAX_EMBEDDING_WIDTH = 16384;

inline bool
isGgufFolderRangeAbi(std::string_view abi)
{
  return abi == GGUF_FOLDER_RANGE_ABI || abi == GGUF_STRATA_RANGE_ABI;
}
inline constexpr auto GGUF_STRATA_SCHEMA = "ndnsf-di-gguf-strata-profile-v1";
inline constexpr std::uint64_t GGUF_FOLDER_INDEX_BYTES = 64U << 20;
// Include transient offset validation and the parser's retained index.
inline constexpr std::size_t GGUF_FOLDER_PREPARATION_BYTES = 4 * GGUF_FOLDER_INDEX_BYTES;
inline constexpr std::uint64_t MAX_STORED_GGUF_INDEX_BYTES = 4U << 20;
inline constexpr auto STORED_GGUF_INDEX_SCHEMA = "ndnsf-di-stored-gguf-folder-v1";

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

inline bool
isGgufFolderAdapter(std::string_view adapter)
{
  return adapter == GGUF_FOLDER_ADAPTER || adapter == GGUF_CHAT_ADAPTER;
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

/** Widths and layer count of one qwen4exp four-stream Strata range boundary. */
struct GgufStrataGeometry
{
  std::uint32_t layerCount = 0;
  std::uint32_t embeddingWidth = 0;
  std::uint32_t prefillWidth = 0;
  std::uint32_t verifyWidth = 0;
};

/** Derive the Strata range geometry from verified folder facts.
 *
 * The four-stream boundary arithmetic stays fixed by the v1 range ABI; only
 * the decoder width and layer count come from the model.  Fails unless the
 * folder is a qwen4exp model with four residual streams and a width that the
 * v1 protocol can represent.
 */
GgufStrataGeometry
nativeGgufStrataGeometry(const NativeGgufFolder& folder);

/** Last-dimension width of one independently sealed `[tokens, 1, width]`
 *  float32 Strata boundary port, or nullopt when the port does not match that
 *  shape.  Both the Provider preparation and the resident runner use this to
 *  check the sealed role against the geometry derived from model facts.
 */
std::optional<std::uint64_t>
nativeGgufStrataBoundaryWidth(const std::vector<NativeAssemblyTensorContractV3>& ports,
                              std::string_view name);

/** Locate the unique Qwen4 PLE table in the selected GGUF directory. */
const std::string&
nativeGgufFolderPlePath(const NativeGgufFolder& folder);

/** Bind the actual decoder interval to the same pinned model directory. */
std::string
nativeGgufFolderRangeDigest(const NativeGgufFolder& folder, std::uint64_t begin, std::uint64_t end);

/** Prepare a digest-keyed, name-preserving model directory without a Repo. */
NativeJson
prepareNativeGgufFolder(const std::filesystem::path& sourceManifest,
                       const std::filesystem::path& sourceDirectory,
                       const std::filesystem::path& cacheRoot);

using NativeGgufShardTransfer = std::function<void(
  const std::string& folderDigest, const std::filesystem::path& shard,
  const std::string& shardDigest, std::uint64_t bytes)>;

/** Visit immutable shard commitments in a validated folder manifest. */
void
visitNativeGgufFolderShards(const std::filesystem::path& sourceManifest,
                           const std::filesystem::path& directory,
                           const NativeGgufShardTransfer& transfer);

struct NativeGgufFolderAdmission
{
  std::string expectedDigest;
  std::uint64_t maxSourceBytes = std::numeric_limits<std::uint64_t>::max();
  std::function<void()> requireActive;
};

struct NativeStoredGgufIndex
{
  std::string manifest;
  std::string tokenizerDigest;
  std::uint64_t sourceBytes = 0;
  std::map<std::string, std::vector<ndn::Name>> chunksByFile;
};

/** Check the folder and its full chunk coverage using admitted object descriptors. */
NativeStoredGgufIndex
parseNativeStoredGgufIndex(const std::string& text, const ndn::Name& indexName,
  const std::function<std::optional<std::uint64_t>(const ndn::Name&)>& admittedBytes,
  const NativeGgufFolderAdmission& admission);

/** Check the admitted manifest before reading any shard. Publish after full validation. */
NativeJson
stageNativeGgufFolder(const std::string& manifestBytes,
                     const std::filesystem::path& cacheRoot,
                     const NativeGgufShardTransfer& materialize,
                     const NativeGgufFolderAdmission& admission = {});

/** Open a digest-bound directory and check the complete GGUF split identity. */
NativeGgufFolder
openNativeGgufFolder(const std::filesystem::path& directory, const std::string& expectedDigest,
                     std::uint64_t maxSourceBytes, bool verifyPayload,
                     const std::function<void()>& requireActive = {},
                     std::vector<deepseek::GgufFileIdentity>* verifiedShardIdentities = nullptr);

} // namespace ndnsf::di

#endif // NDNSF_DI_NATIVE_GGUF_FOLDER_HPP
