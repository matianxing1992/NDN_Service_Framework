/** Emit the validated GGUF material inventory used by T50 preparation. */
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-gguf.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestCatalog.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-gguf-folder.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

volatile std::sig_atomic_t interrupted = 0;

void
interruptStaging(int)
{
  interrupted = 1;
}

void
requireStagingActive()
{
  if (interrupted)
    throw std::runtime_error("GGUF_STAGE_CANCELLED");
}

std::uint64_t
stagingDiskReserve()
{
  const auto* configured = std::getenv("NDNSF_DISK_RESERVE_BYTES");
  if (!configured)
    return std::uint64_t{2} << 30;
  const std::string_view value(configured);
  std::uint64_t bytes = 0;
  const auto end = value.data() + value.size();
  const auto parsed = std::from_chars(value.data(), end, bytes);
  if (parsed.ec != std::errc{} || parsed.ptr != end)
    throw std::invalid_argument("GGUF_STAGE_DISK_RESERVE_INVALID");
  return bytes;
}

std::uint32_t
parseUint32(std::string_view value)
{
  const auto end = value.data() + value.size();
  std::uint32_t number = 0;
  const auto parsed = std::from_chars(value.data(), end, number);
  if (parsed.ec != std::errc{} || parsed.ptr != end)
    throw std::invalid_argument("GGUF_DIAGNOSTIC_UINT32");
  return number;
}

ndnsf::di::NativeJson
inspectPipelineMaterial(const std::filesystem::path& requesterPath, const char* selectedRole,
                        const char* shardDirectory, const char* stageSource = nullptr)
{
  using namespace ndnsf::di;
  std::ifstream input(requesterPath, std::ios::binary | std::ios::ate);
  if (!input)
    throw std::runtime_error("GGUF_PIPELINE_REQUESTER_FILE: " + requesterPath.string());
  const auto size = input.tellg();
  if (size <= 0 || static_cast<std::uint64_t>(size) > NATIVE_RUNTIME_CONFIG_MAX_BYTES)
    throw std::invalid_argument("GGUF_PIPELINE_REQUESTER_SIZE");
  std::string configuration(static_cast<std::size_t>(size), '\0');
  input.seekg(0);
  if (!input.read(configuration.data(), static_cast<std::streamsize>(size)))
    throw std::runtime_error("GGUF_PIPELINE_REQUESTER_READ");
  const auto requester = nativeParseJson(configuration, 64);
  if (requester.at("schema") != "ndnsf-di-native-requester-v1")
    throw std::invalid_argument("GGUF_PIPELINE_REQUESTER_SCHEMA");
  const auto& root = requester.at("catalog");
  if (!NativeRequestCatalog::usesLocalGguf(root))
    throw std::invalid_argument("GGUF_PIPELINE_CATALOG_KIND");
  const auto& sourceBytes = requester.at("limits").at("max_source_bytes");
  if (!sourceBytes.is_number_unsigned() || sourceBytes == 0)
    throw std::invalid_argument("GGUF_PIPELINE_CATALOG_SOURCE_BUDGET");
  const NativeAssemblyControl control{std::chrono::steady_clock::time_point::max(),
                                      requireStagingActive,
                                      sourceBytes.get<std::uint64_t>(), 0};
  const auto catalog = NativeRequestCatalog::load(nativeCanonicalJson(root), {}, control);
  const auto& source = root.at("source");
  const auto index = source.at("gguf_material_index").get<std::string>();
  const auto inventory = source.at("gguf_role_index").get<std::string>();
  const auto& pin = catalog.model.canonicalSourceDigest;
  auto roles = NativeJson::array();
  for (const auto& role : catalog.planningCache->candidates.at(0).roles) {
    if (selectedRole && role.selectedRole != selectedRole)
      continue;
    auto material = deepseek::nativePlanGgufPipelineRoleMaterial(index, inventory, pin, role);
    if (material.artifactDigest != role.artifactDigest || material.sourceBytes != role.maxSourceBytes)
      throw std::runtime_error("GGUF_PIPELINE_ROLE_MATERIAL_CHANGED: " + role.selectedRole);
    if (stageSource) {
      deepseek::nativeStageGgufPipelineRoleMaterial(index, inventory, pin, stageSource,
        shardDirectory, role, stagingDiskReserve(), control.requireActive);
    }
    else if (selectedRole) {
      (void)deepseek::nativeOpenGgufPipelineRoleMaterial(index, inventory, pin, shardDirectory, role);
    }
    roles.push_back({{"role", role.selectedRole}, {"layerBegin", role.layerBegin},
                     {"layerEnd", role.layerEnd}, {"artifactDigest", role.artifactDigest},
                     {"sourceBytes", material.sourceBytes},
                     {"shards", std::move(material.shardBasenames)}});
  }
  if (roles.empty())
    throw std::invalid_argument("GGUF_PIPELINE_ROLE_UNKNOWN");
  return {{"schema", "ndnsf-di-gguf-pipeline-staging-v1"},
          {"materialIndexDigest", pin}, {"modelManifestDigest", catalog.model.modelManifestDigest},
          {"stagedMaterialVerified", selectedRole != nullptr}, {"roles", std::move(roles)}};
}

} // namespace

int
main(int argc, char** argv)
{
  if (argc >= 2 && std::string_view(argv[1]) == "--folder-facts") {
    try {
      if (argc != 5 && (argc != 6 || std::string_view(argv[5]) != "--strata-range"))
        throw std::invalid_argument("usage: ndnsf-di-gguf-index --folder-facts DIR DIGEST MAX_BYTES "
                                    "[--strata-range]");
      std::uint64_t maxBytes = 0;
      const std::string_view limit(argv[4]);
      const auto end = limit.data() + limit.size();
      const auto parsed = std::from_chars(limit.data(), end, maxBytes);
      if (parsed.ec != std::errc{} || parsed.ptr != end || maxBytes == 0)
        throw std::invalid_argument("invalid GGUF folder size bound");

      const auto folder = ndnsf::di::openNativeGgufFolder(argv[2], argv[3], maxBytes, false);
      ndnsf::di::NativeJson facts{{"sourceDigest", folder.digest},
        {"layerCount", folder.layerCount}, {"eosTokenId", folder.eosTokenId},
        {"contextTokens", folder.contextTokens}, {"embeddingWidth", folder.embeddingWidth},
        {"residualStreams", folder.residualStreams},
        {"prefillChunkTokens", ndnsf::di::NATIVE_PREFILL_CHUNK_TOKENS_V1}};
      if (argc == 6)
        facts["strataVerifyWidth"] = ndnsf::di::nativeGgufStrataGeometry(folder).verifyWidth;
      std::cout << ndnsf::di::nativeCanonicalJson(facts) << '\n';
      return 0;
    }
    catch (const std::exception& error) {
      std::cerr << error.what() << '\n';
      return 1;
    }
  }
  if (argc >= 3 && std::string(argv[1]) == "--roles") {
    std::vector<std::filesystem::path> shards;
    shards.reserve(static_cast<std::size_t>(argc - 2));
    for (int index = 2; index < argc; ++index)
      shards.emplace_back(argv[index]);
    try {
      std::cout << ndnsf::di::deepseek::nativeGgufRoleMaterialIndexJson(shards) << '\n';
      return 0;
    } catch (const std::exception& error) {
      std::cerr << error.what() << '\n';
      return 1;
    }
  }
  if ((argc == 3 || argc == 4) && std::string(argv[1]) == "--roles-from-index") {
    try {
      using ndnsf::di::deepseek::nativeGgufRoleMaterialsFromIndex;
      std::cout << (argc == 4 ? nativeGgufRoleMaterialsFromIndex(argv[2], argv[3])
                             : nativeGgufRoleMaterialsFromIndex(argv[2])) << '\n';
      return 0;
    } catch (const std::exception& error) {
      std::cerr << error.what() << '\n';
      return 1;
    }
  }
  if ((argc == 3 || argc == 4) && std::string(argv[1]) == "--verify") {
    try {
      if (argc == 4) {
        ndnsf::di::deepseek::nativeVerifyGgufRoleMaterialIndexFile(argv[2], argv[3]);
        std::cout << "{\"ok\":true}\n";
      } else {
        const auto shards = ndnsf::di::deepseek::nativeReadGgufMaterialIndexFile(argv[2]);
        std::cout << "{\"ok\":true,\"shards\":" << shards.size() << "}\n";
      }
      return 0;
    } catch (const std::exception& error) {
      std::cerr << error.what() << '\n';
      return 1;
    }
  }
  if (argc >= 6 && std::string(argv[1]) == "--verify-pinned") {
    try {
      const std::vector<std::string> materialRoles(argv + 6, argv + argc);
      const auto shards = ndnsf::di::deepseek::nativeOpenPinnedGgufRoleMaterialIndexFile(
        argv[2], argv[3], argv[4], argv[5], materialRoles);
      std::cout << "{\"ok\":true,\"shards\":" << shards.size() << "}\n";
      return 0;
    } catch (const std::exception& error) {
      std::cerr << error.what() << '\n';
      return 1;
    }
  }
  if ((argc == 3 || argc == 5) && std::string_view(argv[1]) == "--pipeline-material") {
    try {
      const auto material = inspectPipelineMaterial(argv[2], argc == 5 ? argv[3] : nullptr,
                                                    argc == 5 ? argv[4] : nullptr);
      std::cout << ndnsf::di::nativeCanonicalJson(material) << '\n';
      return 0;
    }
    catch (const std::exception& error) {
      std::cerr << error.what() << '\n';
      return 1;
    }
  }
  if (argc == 6 && std::string_view(argv[1]) == "--stage-pipeline-material") {
    try {
      if (std::signal(SIGINT, interruptStaging) == SIG_ERR ||
          std::signal(SIGTERM, interruptStaging) == SIG_ERR)
        throw std::runtime_error("GGUF_STAGE_SIGNAL_HANDLER");
      const auto material = inspectPipelineMaterial(argv[2], argv[3], argv[5], argv[4]);
      std::cout << ndnsf::di::nativeCanonicalJson(material) << '\n';
      return 0;
    }
    catch (const std::exception& error) {
      std::cerr << error.what() << '\n';
      return 1;
    }
  }
  if (argc == 7 && std::string(argv[1]) == "--pipeline-graph") {
    using namespace ndnsf::di;
    try {
      const auto graph = deepseek::nativeReadPinnedGgufPipelineGraph(argv[2], argv[3], argv[4]);
      graph.requireClosedRange(parseUint32(argv[5]), parseUint32(argv[6]));
      auto layers = NativeJson::array();
      const auto source = [](const auto& value) -> NativeJson {
        return value ? NativeJson(*value) : NativeJson(nullptr);
      };
      for (const auto& layer : graph.layers) {
        layers.push_back({{"compressRatio", layer.compressRatio},
                          {"kvSource", source(layer.kvSource)},
                          {"indexSource", source(layer.indexSource)},
                          {"candidateSource", source(layer.candidateSource)}});
      }
      const NativeJson result = {{"hiddenSize", graph.hiddenSize},
                                 {"hiddenStreams", graph.hiddenStreams},
                                 {"maxContextTokens", graph.maxContextTokens},
                                 {"eosTokenId", source(graph.eosTokenId)},
                                 {"routedExpertClamps", graph.routedExpertClamps},
                                 {"layers", std::move(layers)}};
      std::cout << nativeCanonicalJson(result) << '\n';
      return 0;
    }
    catch (const std::exception& error) {
      std::cerr << error.what() << '\n';
      return 1;
    }
  }
  if (argc >= 5 && std::string(argv[1]) == "--engram-rows") {
    using namespace ndnsf::di::deepseek;
    try {
      std::vector<std::uint32_t> rowIds;
      for (int index = 4; index < argc; ++index)
        rowIds.push_back(parseUint32(argv[index]));
      const auto shards = nativeOpenPinnedGgufMaterialIndexFile(argv[2], argv[3]);
      const auto hasTable = [](const GgufShardIndex& shard) {
        return std::any_of(shard.tensors.begin(), shard.tensors.end(), [](const auto& tensor) {
          return tensor.name == GGUF_ENGRAM_TABLE;
        });
      };
      if (std::count_if(shards.begin(), shards.end(), hasTable) != 1)
        throw std::runtime_error("GGUF_ENGRAM_TABLE_SHARD_COUNT");
      const auto& shard = *std::find_if(shards.begin(), shards.end(), hasTable);
      constexpr std::uint64_t MAX_DIAGNOSTIC_OUTPUT_BYTES = 1U << 20;
      const auto values = nativeReadGgufEngramRows(shard, rowIds, MAX_DIAGNOSTIC_OUTPUT_BYTES);
      ndnsf::di::NativeJson result = {{"rowIds", rowIds}, {"width", values.size() / rowIds.size()},
                                    {"values", values}};
      std::cout << ndnsf::di::nativeCanonicalJson(result) << '\n';
      return 0;
    } catch (const std::exception& error) {
      std::cerr << error.what() << '\n';
      return 1;
    }
  }
  if (argc >= 7 && std::string(argv[1]) == "--engram-row-ids") {
    using namespace ndnsf::di::deepseek;
    try {
      const auto layer = parseUint32(argv[4]);
      const auto separator = std::find_if(argv + 5, argv + argc, [](std::string_view argument) {
        return argument == "--";
      });
      if (separator == argv + argc || separator + 1 == argv + argc)
        throw std::invalid_argument("GGUF_ENGRAM_DIAGNOSTIC_TOKENS");
      std::vector<std::uint32_t> history;
      std::vector<std::uint32_t> tokens;
      std::transform(argv + 5, separator, std::back_inserter(history), parseUint32);
      std::transform(separator + 1, argv + argc, std::back_inserter(tokens), parseUint32);
      const auto shards = nativeOpenPinnedGgufMaterialIndexFile(argv[2], argv[3]);
      const auto hasMap = [](const GgufShardIndex& shard) {
        return shard.metadata.count(GGUF_ENGRAM_TOKEN_MAP) != 0;
      };
      if (std::count_if(shards.begin(), shards.end(), hasMap) != 1)
        throw std::runtime_error("GGUF_ENGRAM_METADATA_SHARD_COUNT");
      const auto index = nativeReadGgufEngramIndex(*std::find_if(shards.begin(), shards.end(), hasMap));
      const ndnsf::di::NativeJson result = {{"layer", layer}, {"rowWidth", index.rowWidth()},
        {"requiredTableRows", index.requiredTableRows()}, {"rowIds", index.rowIds(layer, tokens, history)}};
      std::cout << ndnsf::di::nativeCanonicalJson(result) << '\n';
      return 0;
    } catch (const std::exception& error) {
      std::cerr << error.what() << '\n';
      return 1;
    }
  }
  if (argc < 2 || std::string(argv[1]).rfind("--", 0) == 0) {
    std::cerr << "usage: ndnsf-di-gguf-index SHARD... | "
                 "--folder-facts DIR DIGEST MAX_BYTES [--strata-range] | --roles SHARD... | "
                 "--roles-from-index INDEX [PIN] | --verify INDEX [ROLE_INDEX] | "
                 "--verify-pinned INDEX ROLE_INDEX DIGEST SHARD_DIRECTORY [MATERIAL_ROLE ...] | "
                 "--pipeline-material REQUESTER_CONFIG [ROLE STAGED_SHARD_DIRECTORY] | "
                 "--stage-pipeline-material REQUESTER_CONFIG ROLE SOURCE_DIRECTORY DESTINATION | "
                 "--pipeline-graph INDEX DIGEST SHARD_DIRECTORY BEGIN END | "
                 "--engram-rows INDEX DIGEST ROW_ID... | "
                 "--engram-row-ids INDEX DIGEST LAYER [HISTORY_TOKEN ...] -- TOKEN...\n";
    return 2;
  }
  std::vector<std::filesystem::path> shards;
  shards.reserve(static_cast<std::size_t>(argc - 1));
  for (int index = 1; index < argc; ++index)
    shards.emplace_back(argv[index]);
  try {
    std::cout << ndnsf::di::deepseek::nativeGgufMaterialIndexJson(shards) << '\n';
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
