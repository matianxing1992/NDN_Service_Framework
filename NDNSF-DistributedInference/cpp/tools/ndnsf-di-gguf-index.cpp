/** Emit the validated GGUF material inventory used by T50 preparation. */
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-gguf.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"

#include <algorithm>
#include <charconv>
#include <exception>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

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

} // namespace

int
main(int argc, char** argv)
{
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
  if (argc == 3 && std::string(argv[1]) == "--roles-from-index") {
    try {
      std::cout << ndnsf::di::deepseek::nativeGgufRoleMaterialsFromIndex(argv[2]) << '\n';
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
    std::cerr << "usage: ndnsf-di-gguf-index SHARD... | --roles SHARD... | "
                 "--roles-from-index INDEX | --verify INDEX [ROLE_INDEX] | "
                 "--verify-pinned INDEX ROLE_INDEX DIGEST SHARD_DIRECTORY [MATERIAL_ROLE ...] | "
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
