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
  if (argc < 2) {
    std::cerr << "usage: ndnsf-di-gguf-index SHARD..." << std::endl;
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
