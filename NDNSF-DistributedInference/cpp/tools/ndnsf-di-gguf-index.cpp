/** Emit the validated GGUF material inventory used by T50 preparation. */
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-gguf.hpp"

#include <exception>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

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
  if (argc < 2 || std::string(argv[1]).rfind("--", 0) == 0) {
    std::cerr << "usage: ndnsf-di-gguf-index SHARD... | --roles SHARD... | "
                 "--roles-from-index INDEX | --verify INDEX [ROLE_INDEX] | "
                 "--verify-pinned INDEX ROLE_INDEX DIGEST SHARD_DIRECTORY [MATERIAL_ROLE ...]\n";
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
