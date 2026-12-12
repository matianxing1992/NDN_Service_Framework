#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-gguf-folder.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-manifest.hpp"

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
#include <utility>
#include <variant>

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

std::pair<const deepseek::GgufShardIndex*, const deepseek::GgufTensorInfo*>
findUniqueTensor(const NativeGgufFolder& folder, const char* name, const char* duplicateError)
{
  const deepseek::GgufShardIndex* owner = nullptr;
  const deepseek::GgufTensorInfo* tensor = nullptr;
  for (const auto& shard : folder.shards) {
    const auto found = std::find_if(shard.tensors.begin(), shard.tensors.end(),
      [name] (const auto& item) { return item.name == name; });
    if (found == shard.tensors.end())
      continue;
    if (tensor != nullptr)
      throw std::invalid_argument(duplicateError);
    owner = &shard;
    tensor = &*found;
  }
  return {owner, tensor};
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
  if (text.empty() || text.size() > MAX_MANIFEST_BYTES)
    throw std::invalid_argument("DI_GGUF_FOLDER_MANIFEST_SIZE");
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

NativeStoredGgufIndex
parseNativeStoredGgufIndex(const std::string& text, const ndn::Name& indexName,
  const std::function<std::optional<std::uint64_t>(const ndn::Name&)>& admittedBytes,
  const NativeGgufFolderAdmission& admission)
{
  if (admission.requireActive)
    admission.requireActive();
  if (text.empty() || text.size() > MAX_STORED_GGUF_INDEX_BYTES)
    throw std::invalid_argument("DI_GGUF_STORED_INDEX_SIZE");
  const auto index = nativeParseJson(text, 8);
  if (!index.is_object() || index.size() != 3 || index.at("schema") != STORED_GGUF_INDEX_SCHEMA)
    throw std::invalid_argument("DI_GGUF_STORED_INDEX_SCHEMA");
  auto manifest = parseManifest(nativeCanonicalJson(index.at("manifest")), admission.maxSourceBytes);
  if (nativePlanningDigest(manifest.canonical) != admission.expectedDigest)
    throw std::invalid_argument("DI_GGUF_FOLDER_MANIFEST_DIGEST");
  const auto& files = index.at("files");
  if (!files.is_object() || files.size() != manifest.shards.size())
    throw std::invalid_argument("DI_GGUF_STORED_FILE_TABLE");

  NativeStoredGgufIndex result{std::move(manifest.canonical),
                               std::move(manifest.tokenizerDigest), manifest.sourceBytes, {}};
  std::set<ndn::Name> assigned{indexName};
  for (const auto& shard : manifest.shards) {
    if (admission.requireActive)
      admission.requireActive();
    const auto names = files.find(shard.file);
    if (names == files.end() || !names->is_array() || names->empty() ||
        names->size() > STORED_MODEL_PART_OBJECT_LIMIT)
      throw std::invalid_argument("DI_GGUF_STORED_FILE_TABLE");
    auto& chunks = result.chunksByFile[shard.file];
    chunks.reserve(names->size());
    auto remaining = shard.bytes;
    for (const auto& value : *names) {
      if (admission.requireActive)
        admission.requireActive();
      const auto& uri = value.get_ref<const std::string&>();
      const ndn::Name name(uri);
      const auto size = admittedBytes(name);
      if (!size || !assigned.insert(name).second ||
          uri != name.toUri(ndn::name::UriFormat::CANONICAL))
        throw std::invalid_argument("DI_GGUF_STORED_CHUNK_NOT_ADMITTED");
      if (*size == 0 || *size > STORED_MODEL_PART_BUNDLE_LIMIT || *size > remaining)
        throw std::invalid_argument("DI_GGUF_STORED_CHUNK_SIZE");
      remaining -= *size;
      chunks.push_back(name);
    }
    if (remaining != 0)
      throw std::invalid_argument("DI_GGUF_STORED_CHUNK_SIZE");
  }
  return result;
}

NativeGgufStrataProfile
openNativeGgufStrataProfile(const fs::path& manifest,
                          const std::string& profileDigest,
                          const std::string& sourceDigest, std::uint64_t maxBytes,
                          const std::function<void()>& requireActive)
{
  if (requireActive)
    requireActive();
  if (!isDigest(profileDigest) || !isDigest(sourceDigest) || maxBytes == 0 ||
      !manifest.is_absolute() || fs::canonical(manifest) != manifest) {
    throw std::invalid_argument("DI_GGUF_STRATA_PROFILE_PATH");
  }
  const auto profile = nativeParseJson(readManifest(manifest), 4);
  if (!profile.is_object() || profile.size() != 4 ||
      profile.at("schema") != GGUF_STRATA_SCHEMA ||
      profile.at("sourceDigest") != sourceDigest ||
      nativePlanningDigest(nativeCanonicalJson(profile)) != profileDigest) {
    throw std::invalid_argument("DI_GGUF_STRATA_PROFILE_IDENTITY");
  }
  const auto& arguments = profile.at("arguments");
  const auto& files = profile.at("files");
  if (!arguments.is_array() || arguments.empty() || arguments.size() > 128 ||
      !files.is_array() || files.empty() || files.size() > 256) {
    throw std::invalid_argument("DI_GGUF_STRATA_PROFILE_EXTENT");
  }
  NativeGgufStrataProfile result;
  const auto root = manifest.parent_path().string();
  constexpr std::string_view rootPlaceholder = "{root}";
  for (const auto& field : arguments) {
    auto argument = field.get<std::string>();
    if (argument.empty() || argument.size() > 4096 || argument.find('\0') != argument.npos)
      throw std::invalid_argument("DI_GGUF_STRATA_PROFILE_ARGUMENT");
    for (auto pos = argument.find(rootPlaceholder); pos != argument.npos;
         pos = argument.find(rootPlaceholder, pos + root.size())) {
      argument.replace(pos, rootPlaceholder.size(), root);
    }
    result.arguments.push_back(std::move(argument));
  }
  std::set<fs::path> seen;
  std::uint64_t remainingBytes = maxBytes;
  for (const auto& row : files) {
    if (requireActive)
      requireActive();
    if (!row.is_object() || row.size() != 3 || !row.at("bytes").is_number_unsigned())
      throw std::invalid_argument("DI_GGUF_STRATA_PROFILE_FILE");
    const auto local = row.at("path").get<std::string>();
    const fs::path relative(local);
    const auto bytes = row.at("bytes").get<std::uint64_t>();
    const auto digest = row.at("digest").get<std::string>();
    if (relative.empty() || relative.is_absolute() || relative != relative.lexically_normal() ||
        local.find('\0') != local.npos ||
        std::find(relative.begin(), relative.end(), fs::path("..")) != relative.end() ||
        !seen.insert(relative).second || bytes == 0 || bytes > remainingBytes ||
        !isDigest(digest)) {
      throw std::invalid_argument("DI_GGUF_STRATA_PROFILE_FILE");
    }
    const auto path = manifest.parent_path() / relative;
    if (fs::canonical(path) != path)
      throw std::invalid_argument("DI_GGUF_STRATA_PROFILE_FILE");
    const auto identity = deepseek::nativeGgufFileIdentity(path);
    if (identity.size != bytes || deepseek::nativeGgufShardSha256(
          path, bytes, requireActive, deepseek::GgufIntegrityReadMode::DROP_BEHIND) != digest ||
        deepseek::nativeGgufFileIdentity(path) != identity) {
      throw std::invalid_argument("DI_GGUF_STRATA_PROFILE_FILE_DIGEST");
    }
    remainingBytes -= bytes;
    result.files.push_back(identity);
  }
  const auto& entry = result.arguments.front();
  if (std::none_of(result.files.begin(), result.files.end(),
      [&entry](const auto& identity) { return identity.path == entry; })) {
    throw std::invalid_argument("DI_GGUF_STRATA_PROFILE_EXECUTABLE");
  }
  return result;
}

NativeGgufFolder
openNativeGgufFolder(const fs::path& directory, const std::string& expectedDigest,
                     std::uint64_t maxSourceBytes, bool verifyPayload,
                     const std::function<void()>& requireActive,
                     std::vector<deepseek::GgufFileIdentity>* verifiedShardIdentities)
{
  if (verifiedShardIdentities && !verifyPayload)
    throw std::invalid_argument("GGUF file identities require payload verification");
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
  std::vector<deepseek::GgufFileIdentity> identities;
  // A serving Provider can rehash the folder while an existing model uses its cached pages.
  const auto readMode = verifiedShardIdentities != nullptr
    ? deepseek::GgufIntegrityReadMode::DROP_BEHIND
    : deepseek::GgufIntegrityReadMode::BUFFERED;
  for (const auto& file : manifest.shards) {
    if (requireActive)
      requireActive();
    const auto path = directory / file.file;
    if (!fs::is_regular_file(fs::symlink_status(path)) || fs::file_size(path) != file.bytes)
      throw std::invalid_argument("DI_GGUF_FOLDER_SHARD_FILE");
    const auto before = verifiedShardIdentities
      ? std::optional(deepseek::nativeGgufFileIdentity(path)) : std::nullopt;
    if (indexBytes == 0)
      throw std::invalid_argument("DI_GGUF_FOLDER_INDEX_BUDGET");
    auto shard = deepseek::nativeReadGgufShardIndex(path, indexBytes);
    indexBytes -= shard.dataOffset + 128 * (shard.tensors.size() + shard.metadataCount);
    const auto number = result.shards.size();
    if (metadataNumber(shard, "split.no").value_or(0) != number ||
        metadataNumber(shard, "split.count").value_or(1) != manifest.shards.size())
      throw std::invalid_argument("DI_GGUF_FOLDER_SPLIT_METADATA");
    if (verifyPayload &&
        deepseek::nativeGgufShardSha256(path, file.bytes, requireActive, readMode) !=
          file.digest)
      throw std::invalid_argument("DI_GGUF_FOLDER_SHARD_DIGEST");
    if (before) {
      if (*before != deepseek::nativeGgufFileIdentity(path))
        throw std::invalid_argument("DI_GGUF_RESIDENT_FILE_IDENTITY");
      identities.push_back(*before);
    }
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
  const auto embedding = findUniqueTensor(result, "token_embd.weight",
                                          "DI_GGUF_FOLDER_EMBEDDING_AMBIGUOUS").second;
  constexpr auto MAX_RUNTIME_TOKENS = std::numeric_limits<std::int32_t>::max();
  if (blocks <= extra || blocks > 4096 || context == 0 || context > MAX_RUNTIME_TOKENS ||
      embedding == nullptr || embedding->shape.size() != 2 ||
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
  if (verifiedShardIdentities)
    *verifiedShardIdentities = std::move(identities);
  return result;
}

const std::string&
nativeGgufFolderPlePath(const NativeGgufFolder& folder)
{
  const auto owner = findUniqueTensor(folder, "per_layer_token_embd.weight",
                                      "DI_GGUF_STRATA_PLE_AMBIGUOUS").first;
  if (owner == nullptr)
    throw std::invalid_argument("DI_GGUF_STRATA_PLE_MISSING");
  return owner->path;
}

std::string
nativeGgufFolderRangeDigest(const NativeGgufFolder& folder, std::uint64_t begin, std::uint64_t end)
{
  if (begin >= end || end > folder.layerCount)
    throw std::invalid_argument("DI_GGUF_FOLDER_RANGE");
  if (begin == 0 && end == folder.layerCount)
    return folder.digest;
  if (folder.architecture != "qwen4exp" ||
      folder.residualStreams != GGUF_STRATA_QWEN4_STREAMS || !folder.embeddingWidth ||
      folder.embeddingWidth > GGUF_STRATA_MAX_EMBEDDING_WIDTH)
    throw std::invalid_argument("DI_GGUF_FOLDER_RANGE_ARCHITECTURE");
  return nativePlanningDigest(nativeCanonicalJson(NativeJson{
    {"schema", "ndnsf-di-gguf-folder-range-v1"}, {"manifest", folder.digest},
    {"begin", begin}, {"end", end}}));
}

GgufStrataGeometry
nativeGgufStrataGeometry(const NativeGgufFolder& folder)
{
  constexpr auto MAX_UINT32 = std::numeric_limits<std::uint32_t>::max();
  if (folder.architecture != "qwen4exp" ||
      folder.residualStreams != GGUF_STRATA_QWEN4_STREAMS ||
      folder.layerCount == 0 || folder.layerCount > MAX_UINT32 ||
      folder.embeddingWidth == 0 ||
      folder.embeddingWidth > GGUF_STRATA_MAX_EMBEDDING_WIDTH)
    throw std::invalid_argument("DI_GGUF_STRATA_GEOMETRY");
  // The v1 range ABI carries four concatenated residual streams, the pending
  // write and the injection coefficients.  The model fixes only the width.
  const auto prefill = folder.embeddingWidth * GGUF_STRATA_QWEN4_STREAMS;
  const auto verify = prefill + folder.embeddingWidth + GGUF_STRATA_QWEN4_STREAMS;
  if (prefill > MAX_UINT32 || verify > MAX_UINT32)
    throw std::invalid_argument("DI_GGUF_STRATA_GEOMETRY");
  return {static_cast<std::uint32_t>(folder.layerCount),
          static_cast<std::uint32_t>(folder.embeddingWidth),
          static_cast<std::uint32_t>(prefill), static_cast<std::uint32_t>(verify)};
}

std::optional<std::uint64_t>
nativeGgufStrataBoundaryWidth(const std::vector<NativeAssemblyTensorContractV3>& ports,
                              std::string_view name)
{
  const auto found = std::find_if(ports.begin(), ports.end(),
    [name] (const auto& port) { return port.name == name; });
  if (found == ports.end() || found->dtype != "float32" || found->shape.size() != 3)
    return std::nullopt;
  const auto* streams = std::get_if<std::int64_t>(&found->shape[1]);
  const auto* width = std::get_if<std::int64_t>(&found->shape[2]);
  if (streams == nullptr || *streams != 1 || width == nullptr || *width <= 0)
    return std::nullopt;
  return static_cast<std::uint64_t>(*width);
}

void
visitNativeGgufFolderShards(const fs::path& sourceManifest, const fs::path& directory,
                           const NativeGgufShardTransfer& transfer)
{
  const auto source = fs::absolute(directory).lexically_normal();
  requireFolder(source);
  const auto manifest =
    parseManifest(readManifest(sourceManifest), std::numeric_limits<std::uint64_t>::max());
  const auto digest = nativePlanningDigest(manifest.canonical);
  for (const auto& shard : manifest.shards)
    transfer(digest, source / shard.file, shard.digest, shard.bytes);
}

NativeJson
stageNativeGgufFolder(const std::string& manifestBytes, const fs::path& cacheRoot,
                     const NativeGgufShardTransfer& materialize,
                     const NativeGgufFolderAdmission& admission)
{
  const auto requireActive = [&admission] {
    if (admission.requireActive)
      admission.requireActive();
  };
  requireActive();
  const auto root = fs::absolute(cacheRoot).lexically_normal();
  const auto manifest = parseManifest(manifestBytes, admission.maxSourceBytes);
  const auto digest = nativePlanningDigest(manifest.canonical);
  if (!admission.expectedDigest.empty() && digest != admission.expectedDigest)
    throw std::invalid_argument("DI_GGUF_FOLDER_MANIFEST_DIGEST");
  requireActive();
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
        requireActive();
        materialize(digest, staging / shard.file, shard.digest, shard.bytes);
      }
      requireActive();
      std::ofstream marker(staging / FOLDER_MANIFEST, std::ios::binary);
      marker << manifest.canonical;
      marker.close();
      if (!marker)
        throw std::runtime_error("DI_GGUF_FOLDER_STAGE_MANIFEST");
      (void)openNativeGgufFolder(staging, digest, manifest.sourceBytes, true, requireActive);
      requireActive();
      std::error_code error;
      fs::rename(staging, entry, error);
      if (error) {
        if (!fs::exists(fs::symlink_status(entry)))
          throw fs::filesystem_error("DI_GGUF_FOLDER_PUBLISH", entry, error);
        (void)openNativeGgufFolder(entry, digest, manifest.sourceBytes, true, requireActive);
        requireActive();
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
    (void)openNativeGgufFolder(entry, digest, manifest.sourceBytes, true, requireActive);
    requireActive();
  }
  return NativeJson{{"schema", "ndnsf-di-model-source-cache-handle-v1"},
                    {"cacheRoot", root.string()}, {"entryId", digest},
                    {"directory", entry.string()}, {"sourceDigest", digest}};
}

NativeJson
prepareNativeGgufFolder(const fs::path& sourceManifest, const fs::path& sourceDirectory,
                       const fs::path& cacheRoot)
{
  const auto source = fs::absolute(sourceDirectory).lexically_normal();
  requireFolder(source);
  return stageNativeGgufFolder(readManifest(sourceManifest), cacheRoot,
    [&source] (const std::string&, const fs::path& destination, const std::string&,
               std::uint64_t bytes) {
      const auto file = source / destination.filename();
      if (!fs::is_regular_file(fs::symlink_status(file)) || fs::file_size(file) != bytes)
        throw std::invalid_argument("DI_GGUF_FOLDER_SHARD_FILE");
      std::error_code error;
      fs::create_hard_link(file, destination, error);
      if (error == std::errc::cross_device_link)
        fs::copy_file(file, destination);
      else if (error)
        throw fs::filesystem_error("DI_GGUF_FOLDER_STAGE_SHARD", file, error);
    });
}

} // namespace ndnsf::di
