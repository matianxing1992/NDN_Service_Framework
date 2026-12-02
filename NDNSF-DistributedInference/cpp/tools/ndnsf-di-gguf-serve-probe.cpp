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

#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"

#include <cstdio>
#include <cstring>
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
    auto runnerBackend = std::make_shared<ndnsf::di::deepseek::GgufServeBackend>(
      argv[1], argv[2], 16, 0, 128);
    ndnsf::di::deepseek::GgufLogitsRunner runner(std::move(runnerBackend));
    ndnsf::di::NamedTensor input;
    input.name = "input_ids";
    input.elementType = ndnsf::di::TensorElementType::Int64;
    input.shape = {1};
    input.payload.resize(sizeof(std::int64_t));
    const std::int64_t token = 1;
    std::memcpy(input.payload.data(), &token, sizeof(token));
    ndnsf::di::TensorBundle bundle;
    bundle.name = "input_ids";
    bundle.payload = ndnsf::di::encodeTensorBundle({input});
    bundle.expectedBytes = bundle.payload.size();
    ndnsf::di::RoleExecutionContext context;
    context.inputsByScope["tokens"] = std::move(bundle);
    ndnsf::di::RegistryNativeModelRunnerFactory factory;
    ndnsf::di::deepseek::registerGgufServeBackend(factory);
    ndnsf::di::NativeModelRunnerSpec spec;
    spec.backend = "gguf-llama-serve";
    spec.metadata = {{"gguf_runner", argv[1]}, {"gguf_model", argv[2]},
                     {"gguf_threads", "16"}, {"gguf_gpu_layers", "0"},
                     {"gguf_context", "128"}};
    const auto factoryRunner = factory.create(spec);
    const auto factoryOutputs = factoryRunner->run(context);
    const auto factoryDecoded = ndnsf::di::decodeTensorBundle(
      factoryOutputs.at("logits").payload);
    std::printf("factory count %ld first %.6f %.6f %.6f\n",
                static_cast<long>(factoryDecoded.at(0).shape.at(0)),
                reinterpret_cast<const float*>(factoryDecoded.at(0).payload.data())[0],
                reinterpret_cast<const float*>(factoryDecoded.at(0).payload.data())[1],
                reinterpret_cast<const float*>(factoryDecoded.at(0).payload.data())[2]);
    const auto outputs = runner.run(context);
    const auto decoded = ndnsf::di::decodeTensorBundle(outputs.at("logits").payload);
    std::printf("runner count %ld first %.6f %.6f %.6f\n",
                static_cast<long>(decoded.at(0).shape.at(0)),
                reinterpret_cast<const float*>(decoded.at(0).payload.data())[0],
                reinterpret_cast<const float*>(decoded.at(0).payload.data())[1],
                reinterpret_cast<const float*>(decoded.at(0).payload.data())[2]);
    return logits.size() == 129280 && second.size() == 129280 &&
           decoded.at(0).shape.at(0) == 129280 &&
           factoryDecoded.at(0).shape.at(0) == 129280 ? 0 : 1;
  } catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
  }
}
