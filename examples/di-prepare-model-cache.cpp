// Prepare one reusable NDNSF-DI model source cache entry from a sealed asset
// package.  The layout is the same one NativeFilesystemSourceProvider reads:
// <cache-root>/<entry-id>/payloads/sha256/<xx>/<digest> plus cache-identity.json.
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-gguf-folder.hpp"

#ifdef NDNSF_DI_PREPARE_CACHE_WITH_REPO
#include "ndnsf-distributed-repo/ArtifactRepositoryApi.hpp"
#endif

#include <openssl/evp.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <unistd.h>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;
using ndnsf::di::NativeJson;

namespace {

std::string
readText(const fs::path& path, std::uint64_t limit)
{
  const auto size = fs::file_size(path);
  if (size == 0 || size > limit)
    throw std::runtime_error("PREPARE_CACHE_FILE_SIZE_INVALID: " + path.string());
  std::ifstream input(path, std::ios::binary);
  std::string bytes(static_cast<std::size_t>(size), '\0');
  if (!input.read(bytes.data(), bytes.size()) || input.peek() != std::char_traits<char>::eof())
    throw std::runtime_error("PREPARE_CACHE_FILE_READ_FAILED: " + path.string());
  return bytes;
}

std::string
sha256Hex(const void* data, std::size_t size)
{
  unsigned char out[EVP_MAX_MD_SIZE];
  unsigned int length = 0;
  EVP_MD_CTX* context = EVP_MD_CTX_new();
  if (!context) throw std::runtime_error("PREPARE_CACHE_CRYPTO_UNAVAILABLE");
  const bool ok = EVP_DigestInit_ex(context, EVP_sha256(), nullptr) == 1 &&
                  EVP_DigestUpdate(context, data, size) == 1 &&
                  EVP_DigestFinal_ex(context, out, &length) == 1;
  EVP_MD_CTX_free(context);
  if (!ok || length != 32) throw std::runtime_error("PREPARE_CACHE_CRYPTO_FAILED");
  static const char* hex = "0123456789abcdef";
  std::string result(64, '0');
  for (unsigned int i = 0; i < length; ++i) {
    result[2 * i] = hex[out[i] >> 4];
    result[2 * i + 1] = hex[out[i] & 0xF];
  }
  return result;
}

std::string
sha256File(const fs::path& path, std::uint64_t maxBytes)
{
  const auto size = fs::file_size(path);
  if (size > maxBytes) throw std::runtime_error("PREPARE_CACHE_OBJECT_TOO_LARGE: " + path.string());
  std::ifstream input(path, std::ios::binary);
  EVP_MD_CTX* context = EVP_MD_CTX_new();
  if (!context) throw std::runtime_error("PREPARE_CACHE_CRYPTO_UNAVAILABLE");
  bool ok = EVP_DigestInit_ex(context, EVP_sha256(), nullptr) == 1;
  unsigned char buffer[1 << 20];
  while (ok && input) {
    input.read(reinterpret_cast<char*>(buffer), sizeof(buffer));
    const auto got = input.gcount();
    if (got > 0) ok = EVP_DigestUpdate(context, buffer, static_cast<std::size_t>(got)) == 1;
  }
  unsigned char out[EVP_MAX_MD_SIZE];
  unsigned int length = 0;
  ok = ok && EVP_DigestFinal_ex(context, out, &length) == 1 && length == 32;
  EVP_MD_CTX_free(context);
  if (!ok) throw std::runtime_error("PREPARE_CACHE_CRYPTO_FAILED: " + path.string());
  static const char* hex = "0123456789abcdef";
  std::string result(64, '0');
  for (unsigned int i = 0; i < length; ++i) {
    result[2 * i] = hex[out[i] >> 4];
    result[2 * i + 1] = hex[out[i] & 0xF];
  }
  return result;
}

std::string
digestOf(const std::string& value)
{
  return "sha256:" + sha256Hex(value.data(), value.size());
}

struct FileRow
{
  fs::path path;
  std::uint64_t bytes = 0;
  std::string digest;
};

FileRow
row(const fs::path& root, const NativeJson& recipe, const std::string& name)
{
  const auto& item = recipe.at("files").at(name);
  FileRow result;
  result.path = root / item.at("path").get<std::string>();
  result.bytes = item.at("bytes").get<std::uint64_t>();
  result.digest = "sha256:" + item.at("sha256").get<std::string>();
  return result;
}

void
verifyFile(const FileRow& file, std::uint64_t maxBytes)
{
  std::error_code error;
  if (!fs::is_regular_file(file.path, error) || fs::is_symlink(file.path, error) || error)
    throw std::runtime_error("PREPARE_CACHE_OBJECT_MISSING: " + file.path.string());
  if (fs::file_size(file.path) != file.bytes)
    throw std::runtime_error("PREPARE_CACHE_OBJECT_SIZE_MISMATCH: " + file.path.string());
  if (sha256File(file.path, maxBytes) != file.digest.substr(7))
    throw std::runtime_error("PREPARE_CACHE_OBJECT_DIGEST_MISMATCH: " + file.path.string());
}

void
place(const fs::path& target, const fs::path& source, const FileRow& file, std::uint64_t maxBytes)
{
  std::error_code error;
  fs::create_directories(target.parent_path(), error);
  if (error) throw std::runtime_error("PREPARE_CACHE_DIRECTORY_FAILED: " + error.message());
  if (fs::exists(target)) return;
  fs::create_hard_link(source, target, error);
  if (!error) return;
  error.clear();
  fs::copy_file(source, target, fs::copy_options::none, error);
  if (error) throw std::runtime_error("PREPARE_CACHE_COPY_FAILED: " + error.message());
  if (sha256File(target, maxBytes) != file.digest.substr(7))
    throw std::runtime_error("PREPARE_CACHE_COPY_DIGEST_MISMATCH");
}

#ifdef NDNSF_DI_PREPARE_CACHE_WITH_REPO
NativeJson
transferGgufRepoFolder(const fs::path& manifest, const fs::path& root, const std::string& producer,
                       bool publish, const fs::path& directory,
                       const ndnsf::di::NativeGgufFolderAdmission& admission)
{
  using ndnsf_distributed_repo::ArtifactReference;
  using ndnsf_distributed_repo::ArtifactRepositoryApi;
  if (!fs::is_regular_file(fs::symlink_status(manifest)))
    throw std::invalid_argument("DI_GGUF_FOLDER_MANIFEST_FILE");
  const ndn::Name publisher(producer);
  if (producer.empty() || producer.front() != '/' || publisher.empty())
    throw std::invalid_argument("GGUF_REPO_PRODUCER_REQUIRED");
  const auto identity = publisher.toUri(ndn::name::UriFormat::CANONICAL);
  std::optional<ArtifactRepositoryApi> repo;
  auto objects = NativeJson::array();
  const auto transfer = [&] (const std::string& folderDigest, const fs::path& shard,
                            const std::string& shardDigest, std::uint64_t bytes) {
    auto name = publisher;
    name.append("model").append("gguf").append(folderDigest.substr(7))
      .append(shard.filename().string());
    ArtifactReference reference;
    reference.logicalName = name.toUri(ndn::name::UriFormat::CANONICAL);
    reference.contentDigest = shardDigest.substr(7);
    reference.sizeBytes = bytes;
    reference.formatVersion = "raw-file-v1";
    reference.publisherIdentity = identity;
    reference.policyEpoch = "gguf-model-cache-v1";
    if (!repo)
      repo.emplace(ArtifactRepositoryApi::makeInApp({root, identity, {}}));
    if (publish) {
      if (!fs::is_regular_file(fs::symlink_status(shard)))
        throw std::invalid_argument("DI_GGUF_FOLDER_SHARD_FILE");
      auto result = repo->publishFile(shard.string(), reference);
      if (!result.handle || !result.receipt || !result.receipt->localCommit ||
          result.handle->reference != reference)
        throw std::runtime_error("GGUF_REPO_SHARD_COMMIT_MISSING");
      objects.push_back({{"name", reference.logicalName}, {"digest", shardDigest}, {"bytes", bytes}});
    }
    else {
      repo->fetchFile(reference, shard.string());
    }
  };
  if (!publish)
    return ndnsf::di::stageNativeGgufFolder(readText(manifest, 65'536), directory,
                                           transfer, admission);
  ndnsf::di::visitNativeGgufFolderShards(manifest, directory, transfer);
  return {{"schema", "ndnsf-di-gguf-repo-publication-v1"}, {"objects", std::move(objects)}};
}
#endif

} // namespace

int
main(int argc, char** argv)
try {
#ifdef NDNSF_DI_PREPARE_CACHE_WITH_REPO
  if ((argc == 9 || argc == 13) && std::string(argv[1]) == "--gguf-manifest" &&
      std::string(argv[3]) == "--gguf-repo-dir" && std::string(argv[5]) == "--producer") {
    const std::string destination = argv[7];
    if (destination != "--gguf-source-dir" && destination != "--cache-root")
      throw std::invalid_argument("GGUF_REPO_REQUIRES_SOURCE_OR_CACHE_DIRECTORY");
    ndnsf::di::NativeGgufFolderAdmission admission;
    if (argc == 13) {
      if (destination != "--cache-root" || std::string_view(argv[9]) != "--source-digest" ||
          std::string_view(argv[11]) != "--max-source-bytes" || std::string_view(argv[10]).empty())
        throw std::invalid_argument("GGUF_REPO_INVALID_SOURCE_ADMISSION");
      admission.expectedDigest = argv[10];
      const std::string_view bytes(argv[12]);
      const auto end = bytes.data() + bytes.size();
      const auto parsed = std::from_chars(bytes.data(), end, admission.maxSourceBytes);
      if (parsed.ec != std::errc{} || parsed.ptr != end || admission.maxSourceBytes == 0)
        throw std::invalid_argument("GGUF_REPO_INVALID_SOURCE_ADMISSION");
    }
    std::cout << transferGgufRepoFolder(argv[2], argv[4], argv[6],
                                       destination == "--gguf-source-dir", argv[8], admission).dump()
              << std::endl;
    return 0;
  }
#endif
  if (argc == 7 && std::string(argv[1]) == "--gguf-manifest" &&
      std::string(argv[3]) == "--gguf-source-dir" && std::string(argv[5]) == "--cache-root") {
    std::cout << ndnsf::di::prepareNativeGgufFolder(argv[2], argv[4], argv[6]).dump()
              << std::endl;
    return 0;
  }
  if (argc != 7 || std::string(argv[1]) != "--asset-manifest" ||
      std::string(argv[3]) != "--recipe" || std::string(argv[5]) != "--cache-root")
    throw std::invalid_argument(
      "usage: di-prepare-model-cache --asset-manifest MANIFEST --recipe RECIPE --cache-root DIR"
      "\n       di-prepare-model-cache --gguf-manifest MANIFEST --gguf-source-dir DIR "
#ifdef NDNSF_DI_PREPARE_CACHE_WITH_REPO
      "--cache-root DIR\n       di-prepare-model-cache --gguf-manifest MANIFEST --gguf-repo-dir DIR "
      "--producer PREFIX (--gguf-source-dir DIR | --cache-root DIR "
      "[--source-digest DIGEST --max-source-bytes BYTES])");
#else
      "--cache-root DIR");
#endif
  const fs::path manifestPath = fs::absolute(argv[2]);
  const fs::path recipePath = fs::absolute(argv[4]);
  const fs::path cacheRoot = fs::absolute(argv[6]);
  constexpr std::uint64_t maxJson = 16ULL << 20;
  const auto manifestBytes = readText(manifestPath, maxJson);
  const auto recipeBytes = readText(recipePath, maxJson);
  NativeJson manifest = NativeJson::parse(manifestBytes);
  NativeJson recipe = NativeJson::parse(recipeBytes);
  if (manifest.at("schema") != "ndnsf-model-assets-v1" ||
      manifest.at("state") != "SEALED")
    throw std::runtime_error("PREPARE_CACHE_PACKAGE_SCHEMA_INVALID");
  const auto recipeIdentity = sha256Hex(recipe.dump().data(), recipe.dump().size());
  if (manifest.at("recipeDigest").get<std::string>() != recipeIdentity)
    throw std::runtime_error("PREPARE_CACHE_RECIPE_IDENTITY_MISMATCH");
  const auto assetRoot = manifestPath.parent_path();
  const auto graph = row(assetRoot, recipe, "canonicalGraph");
  const auto weights = row(assetRoot, recipe, "canonicalWeights");
  const auto maxBytes = std::max<std::uint64_t>(graph.bytes, weights.bytes);
  verifyFile(graph, maxBytes);
  verifyFile(weights, maxBytes);

  NativeJson marker = NativeJson::object();
  marker["assetManifestDigest"] = digestOf(manifestBytes);
  marker["initializerDigest"] = weights.digest;
  marker["schema"] = "ndnsf-di-model-source-cache-v1";
  marker["sourceDigest"] = graph.digest;
  const auto markerBytes = marker.dump();
  const auto entryId = sha256Hex(markerBytes.data(), markerBytes.size());
  std::error_code error;
  fs::create_directories(cacheRoot, error);
  if (error || fs::is_symlink(cacheRoot))
    throw std::runtime_error("PREPARE_CACHE_ROOT_INVALID: " + cacheRoot.string());
  fs::permissions(cacheRoot, fs::perms::owner_all, error);
  const auto target = cacheRoot / entryId;
  auto validEntry = [&] {
    const auto markerPath = target / "cache-identity.json";
    if (!fs::is_regular_file(markerPath) || fs::is_symlink(markerPath)) return false;
    if (readText(markerPath, 65536) != markerBytes) return false;
    for (const auto& file : {graph, weights}) {
      const auto path = target / "payloads" / "sha256" / file.digest.substr(7, 2) /
                        file.digest.substr(7);
      if (!fs::is_regular_file(path) || sha256File(path, maxBytes) != file.digest.substr(7))
        return false;
    }
    return true;
  };
  if (!validEntry()) {
    if (fs::exists(target))
      throw std::runtime_error("PREPARE_CACHE_EXISTING_ENTRY_INVALID");
    const auto staging = cacheRoot / (".pending-" + std::to_string(::getpid()));
    fs::remove_all(staging, error);
    fs::create_directories(staging / "cache", error);
    if (error) throw std::runtime_error("PREPARE_CACHE_STAGING_FAILED: " + error.message());
    for (const auto& file : {graph, weights}) {
      place(staging / "cache" / "payloads" / "sha256" / file.digest.substr(7, 2) /
              file.digest.substr(7),
            file.path, file, maxBytes);
    }
    std::ofstream markerFile(staging / "cache" / "cache-identity.json",
                             std::ios::binary | std::ios::trunc);
    markerFile.write(markerBytes.data(), static_cast<std::streamsize>(markerBytes.size()));
    markerFile.close();
    fs::rename(staging / "cache", target, error);
    if (error) {
      // A concurrent preparer may have published the same immutable entry
      // between our staging write and rename. Converge on that entry only if
      // it validates; any other rename failure remains an error.
      fs::remove_all(staging, error);
      if (!validEntry())
        throw std::runtime_error("PREPARE_CACHE_PUBLISH_FAILED: " + error.message());
    }
    fs::remove_all(staging, error);
  }
  if (!validEntry()) throw std::runtime_error("PREPARE_CACHE_ENTRY_VALIDATION_FAILED");
  std::cout << NativeJson{{"schema", "ndnsf-di-model-source-cache-handle-v1"},
                          {"cacheRoot", cacheRoot.string()},
                          {"entryId", "sha256:" + entryId},
                          {"directory", target.string()},
                          {"assetManifestDigest", digestOf(manifestBytes)},
                          {"sourceDigest", graph.digest},
                          {"initializerDigest", weights.digest}}.dump()
            << std::endl;
  return 0;
}
catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
