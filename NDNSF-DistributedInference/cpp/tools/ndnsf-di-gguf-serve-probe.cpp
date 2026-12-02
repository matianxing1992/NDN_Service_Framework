/** Real-model probe for the NDNSF GGUF serve backend.
 *
 * Build outside Waf against the installed NDNSF library and llama.cpp runner:
 *   g++ -std=c++17 -O2 -I<checkout> serve-probe.cpp \
 *     -L<checkout>/build -Wl,-rpath,<checkout>/build \
 *     -lndnsf-distributed-inference -o gguf-serve-probe
 *
 * Run with the runner binary and the first GGUF shard on a host that can load
 * the 248.83 GB frozen model. This is a diagnostic/acceptance probe, not a
 * Provider entry point.
 */
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-gguf-logits-runner.hpp"

#include <cstdio>
#include <exception>

int
main(int argc, char** argv)
{
  try {
    if (argc != 3) {
      std::fprintf(stderr, "usage: %s RUNNER MODEL\n", argv[0]);
      return 2;
    }
    ndnsf::di::deepseek::GgufServeBackend backend(argv[1], argv[2], 16, 0, 128);
    const auto logits = backend.logits({1});
    std::printf("first count %zu first %.6f %.6f %.6f\n", logits.size(),
                logits.at(0), logits.at(1), logits.at(2));
    const auto second = backend.logits({1, 2});
    std::printf("second count %zu first %.6f %.6f %.6f\n", second.size(),
                second.at(0), second.at(1), second.at(2));
    return logits.size() == 129280 && second.size() == 129280 ? 0 : 1;
  } catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
  }
}
