#include <onnxruntime_cxx_api.h>
#include <cstdio>
#include <vector>
int main(int argc, char** argv) {
  try {
    Ort::Env env(ORT_LOGGING_LEVEL_WARNING, "cuda-probe");
    Ort::SessionOptions options;
    OrtCUDAProviderOptions cuda{};
    cuda.device_id = 0;
    options.AppendExecutionProvider_CUDA(cuda);
    options.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
    Ort::Session session(env, argv[1], options);
    const auto available = Ort::GetAvailableProviders();
    std::printf("available providers:");
    for (const auto& provider : available) std::printf(" %s", provider.c_str());
    std::printf("\n");
    const std::vector<int64_t> shape{2, 2};
    std::vector<float> a{1, 2, 3, 4}, b{5, 6, 7, 8};
    Ort::MemoryInfo mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    std::vector<Ort::Value> inputs;
    inputs.push_back(Ort::Value::CreateTensor<float>(mem, a.data(), a.size(), shape.data(), 2));
    inputs.push_back(Ort::Value::CreateTensor<float>(mem, b.data(), b.size(), shape.data(), 2));
    const char* inNames[] = {"a", "b"};
    const char* outNames[] = {"c"};
    auto outputs = session.Run(Ort::RunOptions{nullptr}, inNames, inputs.data(), inputs.size(), outNames, 1);
    const auto* result = outputs.front().GetTensorData<float>();
    std::printf("MATMUL_RESULT %.1f %.1f %.1f %.1f\n", result[0], result[1], result[2], result[3]);
    return 0;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "ORT_CUDA_PROBE_FAILED %s\n", e.what());
    return 1;
  }
}
