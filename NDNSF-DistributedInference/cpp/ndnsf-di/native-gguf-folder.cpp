#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-gguf-folder.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <limits>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string_view>

namespace ndnsf::di {
namespace {

namespace fs = std::filesystem;

constexpr auto FOLDER_MANIFEST = "cache-identity.json";
constexpr std::uint64_t MAX_MANIFEST_BYTES = 65'536;
constexpr std::size_t MAX_SHARDS = 64;

bool
isDigest(std::string_view value)
{
  if (value.size() != 71 || value.substr(0, 7) != "sha256:")
    return false;
  return value.substr(7).find_first_not_of("0123456789abcdef") == std::string_view::npos;
}

std::string
readManifest(const fs::path& path)
{
  if (!fs::is_regular_file(fs::symlink_status(path)))
    throw std::invalid_argument("DI_GGUF_FOLDER_MANIFEST_FILE");
  const auto bytes = fs::file_size(path);
  if (bytes == 0 || bytes > MAX_MANIFEST_BYTES)
    throw std::invalid_argument("DI_GGUF_FOLDER_MANIFEST_SIZE");
  std::string text(static_cast<std::size_t>(bytes), '\0');
  std::ifstream input(path, std::ios::binary);
  if (!input.read(text.data(), text.size()) || input.peek() != std::char_traits<char>::eof())
    throw std::runtime_error("DI_GGUF_FOLDER_MANIFEST_READ");
  return text;
}

std::optional<std::uint64_t>
metadataNumber(const deepseek::GgufShardIndex& shard, const std::string& key)
{
  const auto found = shard.metadata.find(key);
  if (found == shard.metadata.end())
    return std::nullopt;
  const auto& text = found->second;
  std::uint64_t number = 0;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), number);
  if (error != std::errc{} || end != text.data() + text.size())
    throw std::invalid_argument("DI_GGUF_FOLDER_METADATA: " + key);
  return number;
}

std::string
splitSuffix(std::size_t number, std::size_t count)
{
  std::ostringstream suffix;
  suffix << '-' << std::setfill('0') << std::setw(5) << number
         << "-of-" << std::setw(5) << count << ".gguf";
  return suffix.str();
}

struct FolderManifest
{
  struct Shard
  {
    std::string file;
    std::uint64_t bytes;
    std::string digest;
  };

  std::string canonical;
  std::string architecture;
  std::string tokenizerDigest;
  std::uint64_t sourceBytes = 0;
  std::vector<Shard> shards;
};

FolderManifest
parseManifest(const std::string& text, std::uint64_t maxSourceBytes)
{
  const auto json = nativeParseJson(text, 4);
  if (!json.is_object() || json.size() != 4 || json.at("schema") != GGUF_FOLDER_SCHEMA)
    throw std::invalid_argument("DI_GGUF_FOLDER_MANIFEST_SCHEMA");
  FolderManifest result;
  result.canonical = nativeCanonicalJson(json);
  result.architecture = json.at("architecture").get<std::string>();
  result.tokenizerDigest = json.at("tokenizerDigest").get<std::string>();
  const auto& shards = json.at("shards");
  if (result.architecture.empty() || result.architecture.size() > 64 ||
      result.architecture.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") !=
        std::string::npos || !isDigest(result.tokenizerDigest) ||
      !shards.is_array() || shards.empty() || shards.size() > MAX_SHARDS) {
    throw std::invalid_argument("DI_GGUF_FOLDER_MANIFEST_IDENTITY");
  }
  std::set<std::string> files;
  std::string splitBase;
  for (const auto& item : shards) {
    if (!item.is_object() || item.size() != 3 || !item.at("bytes").is_number_unsigned())
      throw std::invalid_argument("DI_GGUF_FOLDER_SHARD_SCHEMA");
    auto file = item.at("file").get<std::string>();
    auto digest = item.at("digest").get<std::string>();
    const auto bytes = item.at("bytes").get<std::uint64_t>();
    if (file.size() <= 5 || file.size() > 255 || file.front() == '.' ||
        file.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_.") !=
          std::string::npos || file.substr(file.size() - 5) != ".gguf" ||
        !files.insert(file).second || !isDigest(digest) || bytes == 0 ||
        bytes > maxSourceBytes - result.sourceBytes) {
      throw std::invalid_argument("DI_GGUF_FOLDER_SHARD_IDENTITY");
    }
    if (shards.size() > 1) {
      const auto suffix = splitSuffix(result.shards.size() + 1, shards.size());
      if (result.shards.empty() && file.size() > suffix.size())
        splitBase = file.substr(0, file.size() - suffix.size());
      if (splitBase.empty() || file != splitBase + suffix)
        throw std::invalid_argument("DI_GGUF_FOLDER_SPLIT_NAME");
    }
    result.sourceBytes += bytes;
    result.shards.push_back({std::move(file), bytes, std::move(digest)});
  }
  return result;
}

void
requireFolder(const fs::path& directory)
{
  if (!directory.is_absolute() || !fs::is_directory(fs::symlink_status(directory)) ||
      fs::canonical(directory) != directory)
    throw std::invalid_argument("DI_GGUF_FOLDER_DIRECTORY");
}

} // namespace

NativeGgufFolder
openNativeGgufFolder(const fs::path& directory, const std::string& expectedDigest,
                     std::uint64_t maxSourceBytes, bool verifyPayload,
                     const std::function<void()>& requireActive)
{
  requireFolder(directory);
  const auto manifest = parseManifest(readManifest(directory / FOLDER_MANIFEST), maxSourceBytes);
  if (!isDigest(expectedDigest) || nativePlanningDigest(manifest.canonical) != expectedDigest)
    throw std::invalid_argument("DI_GGUF_FOLDER_MANIFEST_DIGEST");

  NativeGgufFolder result;
  result.digest = expectedDigest;
  result.architecture = manifest.architecture;
  result.tokenizerDigest = manifest.tokenizerDigest;
  result.sourceBytes = manifest.sourceBytes;
  auto indexBytes = GGUF_FOLDER_INDEX_BYTES;
  for (const auto& file : manifest.shards) {
    if (requireActive)
      requireActive();
    const auto path = directory / file.file;
    if (!fs::is_regular_file(fs::symlink_status(path)) || fs::file_size(path) != file.bytes)
      throw std::invalid_argument("DI_GGUF_FOLDER_SHARD_FILE");
    if (indexBytes == 0)
      throw std::invalid_argument("DI_GGUF_FOLDER_INDEX_BUDGET");
    auto shard = deepseek::nativeReadGgufShardIndex(path, indexBytes);
    indexBytes -= shard.dataOffset + 128 * (shard.tensors.size() + shard.metadataCount);
    const auto number = result.shards.size();
    if (metadataNumber(shard, "split.no").value_or(0) != number ||
        metadataNumber(shard, "split.count").value_or(1) != manifest.shards.size())
      throw std::invalid_argument("DI_GGUF_FOLDER_SPLIT_METADATA");
    if (verifyPayload && deepseek::nativeGgufShardSha256(path, file.bytes, requireActive) !=
                           file.digest)
      throw std::invalid_argument("DI_GGUF_FOLDER_SHARD_DIGEST");
    result.shards.push_back(std::move(shard));
  }
  const auto& first = result.shards.front();
  const auto architecture = first.metadata.find("general.architecture");
  if (architecture == first.metadata.end() || architecture->second != result.architecture)
    throw std::invalid_argument("DI_GGUF_FOLDER_ARCHITECTURE");
  const auto blocks = metadataNumber(first, result.architecture + ".block_count").value_or(0);
  const auto extra =
    metadataNumber(first, result.architecture + ".nextn_predict_layers").value_or(0);
  const auto context =
    metadataNumber(first, result.architecture + ".context_length").value_or(0);
  const auto eos = metadataNumber(first, "tokenizer.ggml.eos_token_id");
  const auto embedding = std::find_if(first.tensors.begin(), first.tensors.end(),
    [](const auto& tensor) { return tensor.name == "token_embd.weight"; });
  constexpr auto MAX_RUNTIME_TOKENS = std::numeric_limits<std::int32_t>::max();
  if (blocks <= extra || blocks > 4096 || context == 0 || context > MAX_RUNTIME_TOKENS ||
      embedding == first.tensors.end() || embedding->shape.size() != 2 ||
      embedding->shape.back() > MAX_RUNTIME_TOKENS || !eos || *eos >= embedding->shape.back()) {
    throw std::invalid_argument("DI_GGUF_FOLDER_TEXT_FACTS");
  }
  result.layerCount = blocks - extra;
  result.vocabSize = embedding->shape.back();
  result.embeddingWidth = embedding->shape.front();
  result.residualStreams =
    metadataNumber(first, result.architecture + ".hyper_connection.count").value_or(0);
  result.contextTokens = context;
  result.eosTokenId = static_cast<std::int64_t>(*eos);
  return result;
}

std::string
nativeGgufFolderRangeDigest(const NativeGgufFolder& folder, std::uint64_t begin, std::uint64_t end)
{
  if (begin >= end || end > folder.layerCount)
    throw std::invalid_argument("DI_GGUF_FOLDER_RANGE");
  if (begin == 0 && end == folder.layerCount)
    return folder.digest;
  if (folder.architecture != "qwen4exp" || folder.residualStreams != 4 || !folder.embeddingWidth ||
      folder.embeddingWidth > 16384)
    throw std::invalid_argument("DI_GGUF_FOLDER_RANGE_ARCHITECTURE");
  return nativePlanningDigest(nativeCanonicalJson(NativeJson{
    {"schema", "ndnsf-di-gguf-folder-range-v1"}, {"manifest", folder.digest},
    {"begin", begin}, {"end", end}}));
}

NativeJson
prepareNativeGgufFolder(const fs::path& sourceManifest, const fs::path& sourceDirectory,
                       const fs::path& cacheRoot)
{
  const auto source = fs::absolute(sourceDirectory).lexically_normal();
  const auto root = fs::absolute(cacheRoot).lexically_normal();
  requireFolder(source);
  const auto manifest =
    parseManifest(readManifest(sourceManifest), std::numeric_limits<std::uint64_t>::max());
  const auto digest = nativePlanningDigest(manifest.canonical);
  fs::create_directories(root);
  requireFolder(root);
  const auto entry = root / digest.substr(7);
  if (!fs::exists(fs::symlink_status(entry))) {
    auto pattern = (root / ".pending-gguf-XXXXXX").string();
    if (::mkdtemp(pattern.data()) == nullptr)
      throw std::runtime_error("DI_GGUF_FOLDER_STAGE_DIRECTORY");
    const fs::path staging(pattern);
    try {
      for (const auto& shard : manifest.shards) {
        const auto file = source / shard.file;
        if (!fs::is_regular_file(fs::symlink_status(file)) || fs::file_size(file) != shard.bytes)
          throw std::invalid_argument("DI_GGUF_FOLDER_SHARD_FILE");
        std::error_code error;
        fs::create_hard_link(file, staging / shard.file, error);
        if (error == std::errc::cross_device_link)
          fs::copy_file(file, staging / shard.file);
        else if (error)
          throw fs::filesystem_error("DI_GGUF_FOLDER_STAGE_SHARD", file, error);
      }
      std::ofstream marker(staging / FOLDER_MANIFEST, std::ios::binary);
      marker << manifest.canonical;
      marker.close();
      if (!marker)
        throw std::runtime_error("DI_GGUF_FOLDER_STAGE_MANIFEST");
      (void)openNativeGgufFolder(staging, digest, manifest.sourceBytes, true);
      std::error_code error;
      fs::rename(staging, entry, error);
      if (error) {
        if (!fs::exists(fs::symlink_status(entry)))
          throw fs::filesystem_error("DI_GGUF_FOLDER_PUBLISH", entry, error);
        (void)openNativeGgufFolder(entry, digest, manifest.sourceBytes, true);
        fs::remove_all(staging);
      }
    }
    catch (...) {
      std::error_code ignored;
      fs::remove_all(staging, ignored);
      throw;
    }
  }
  else {
    (void)openNativeGgufFolder(entry, digest, manifest.sourceBytes, true);
  }
  return NativeJson{{"schema", "ndnsf-di-model-source-cache-handle-v1"},
                    {"cacheRoot", root.string()}, {"entryId", digest},
                    {"directory", entry.string()}, {"sourceDigest", digest}};
}

} // namespace ndnsf::di
