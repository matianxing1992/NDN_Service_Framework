/** Real-expert cache probe for the frozen 1017 GGUF. */
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-expert-cache.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-expert-supply.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-gguf.hpp"
#ifdef NDNSF_DI_GGUF_EXPERT_PROBE_CPU
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/gguf-cpu-expert.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/gguf-cpu-indexer.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/gguf-cpu-kv-compressor.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/gguf-cpu-layer.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/gguf-cpu-swa.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"

#include <ggml-backend.h>

#include <fstream>
#include <limits>
#include <optional>
#endif

#include <cstdio>
#include <exception>

#ifdef NDNSF_DI_GGUF_EXPERT_PROBE_CPU
namespace {

using namespace ndnsf::di;
using namespace ndnsf::di::deepseek;

template<typename T>
std::vector<T>
readValues(const char* inputPath, std::uint64_t maxBytes = 4U << 20)
{
  const auto inputBytes = std::filesystem::file_size(inputPath);
  if (inputBytes % sizeof(T) || inputBytes > maxBytes)
    throw std::invalid_argument("invalid CPU expert probe input size");
  std::ifstream source(inputPath, std::ios::binary);
  std::vector<T> input(inputBytes / sizeof(T));
  if (!source || (inputBytes != 0 &&
      !source.read(reinterpret_cast<char*>(input.data()), inputBytes)))
    throw std::runtime_error("CPU expert probe input read failed");
  return input;
}

template<typename T>
void
writeValues(const char* path, const std::vector<T>& result)
{
  std::ofstream output(path, std::ios::binary);
  if (!output || (!result.empty() &&
      !output.write(reinterpret_cast<const char*>(result.data()), result.size() * sizeof(T)))) {
    throw std::runtime_error("CPU expert probe output write failed");
  }
}

std::shared_ptr<const GgufPipelineMaterials>
openMaterial(char* argv[], std::uint64_t layer, std::optional<std::uint64_t> end = {})
{
  if (layer >= 1024 || (end && (*end <= layer || *end > 1024)))
    throw std::invalid_argument("layer is outside the supported diagnostic range");
  auto role = std::make_shared<NativeSelectionRoleV3>();
  role->adapterId = "deepseek-v41";
  role->layerBegin = layer;
  role->layerEnd = end.value_or(layer + 1);
  role->ggufMaterialIndexDigest = argv[3];
  return std::make_shared<const GgufPipelineMaterials>(GgufPipelineMaterials{
    role, nativeOpenPinnedGgufMaterialIndexFile(argv[2], argv[3])});
}

void
runExpert(char* argv[], bool moe, GgufExpertBackend backend = {})
{
  const auto layer = std::stoull(argv[4]);
  const auto input = readValues<float>(argv[moe ? 5 : 6]);
  GgufCpuExpert evaluator(openMaterial(argv, layer), 64U << 20, 64U << 20, 2, std::move(backend));
  std::vector<float> result;
  if (moe) {
    const auto report = [](const GgufCpuMoeResult& value) {
      auto result = NativeJson::array();
      for (const auto& row : value.routes)
        result.push_back({{"expertIds", row.expertIds}, {"weights", row.weights}});
      return result;
    };
    auto cold = evaluator.runMoe(layer, input, GgufExpertTier::NVME);
    const auto host = evaluator.runMoe(layer, input, GgufExpertTier::HOST);
    const auto warm = evaluator.runMoe(layer, input, GgufExpertTier::HOST);
    const auto routes = report(cold);
    if (cold.output != host.output || host.output != warm.output ||
        routes != report(host) || routes != report(warm)) {
      throw std::runtime_error("MoE probe differs between cold and cached reads");
    }
    std::ofstream routeOutput(argv[7]);
    if (!(routeOutput << nativeCanonicalJson(routes) << '\n'))
      throw std::runtime_error("CPU MoE probe routes write failed");
    result = std::move(cold.output);
  }
  else {
    const auto expert = std::stoull(argv[5]);
    result = evaluator.run(layer, expert, input, GgufExpertTier::NVME);
    const auto host = evaluator.run(layer, expert, input, GgufExpertTier::HOST);
    if (result != host || host != evaluator.run(layer, expert, input, GgufExpertTier::HOST))
      throw std::runtime_error("CPU expert probe differs between cold and cached reads");
  }
  writeValues(argv[moe ? 6 : 7], result);
}

void
runCpuLayer(char* argv[])
{
  const auto layer = std::stoull(argv[4]);
  const GgufDecoderLayerState input{readValues<float>(argv[5]), readValues<float>(argv[6])};
  const auto attentionOutput = readValues<float>(argv[7]);
  GgufCpuDecoderLayer evaluator(openMaterial(argv, layer), 64U << 20, 64U << 20, 16U << 20, 2);
  std::vector<float> attentionInput;
  const auto result = evaluator.run(layer, input, GgufExpertTier::NVME, [&](const auto& value) {
    attentionInput = value;
    return attentionOutput;
  });
  writeValues(argv[8], result.hidden);
  writeValues(argv[9], result.preMix);
  writeValues(argv[10], attentionInput);
}

void
runCpuEngram(char* argv[])
{
  const auto layer = std::stoull(argv[4]);
  const auto begin = std::stoull(argv[5]);
  const auto hidden = readValues<float>(argv[6]);
  const auto tokens = readValues<std::uint32_t>(argv[7]);
  const auto history = readValues<std::uint32_t>(argv[8]);
  GgufCpuEngram engram(openMaterial(argv, layer), 160U << 20, 2);
  const auto result = engram.run(layer, hidden, {begin, tokens, history});
  writeValues(argv[9], result);
}

void
runCpuSwa(int argc, char* argv[])
{
  const auto layer = std::stoull(argv[4]);
  const int threads = getenv("NDNSF_PROBE_THREADS") ? std::atoi(getenv("NDNSF_PROBE_THREADS")) : 2;
  GgufCpuSwa evaluator(openMaterial(argv, layer), 256U << 20, threads);
  GgufSwaState state;
  std::vector<float> output;
  for (int index = 6; index < argc; ++index) {
    const auto chunk = readValues<float>(argv[index]);
    constexpr auto MAX_FLOATS = (4U << 20) / sizeof(float);
    if (chunk.size() > MAX_FLOATS - output.size())
      throw std::invalid_argument("CPU attention probe exceeds the total input budget");
    auto result = evaluator.run(layer, state.nextPosition(), chunk, state);
    state = std::move(result.nextState);
    output.insert(output.end(), result.output.begin(), result.output.end());
  }
  writeValues(argv[5], output);
  std::printf("tokens %llu retained_rows %zu\n",
              static_cast<unsigned long long>(state.nextPosition()), state.retainedRows());
}

void
runCpuCompressedAttention(int argc, char* argv[])
{
  const auto layer = std::stoull(argv[4]);
  const int threads = getenv("NDNSF_PROBE_THREADS") ? std::atoi(getenv("NDNSF_PROBE_THREADS")) : 2;
  const auto material = openMaterial(argv, layer);
  GgufCpuSwa attention(material, 256U << 20, threads, 64U << 20);
  GgufCpuKvCompressor compressor(material, 64U << 20, threads);
  GgufKvCompressorState compressedState;
  GgufSwaState window;
  std::vector<std::uint16_t> rows;
  std::vector<float> output;
  for (int index = 6; index < argc; ++index) {
    const auto input = readValues<float>(argv[index]);
    constexpr auto MAX_FLOATS = (4U << 20) / sizeof(float);
    if (input.size() > MAX_FLOATS - output.size())
      throw std::invalid_argument("CPU attention probe exceeds the total input budget");
    const auto begin = window.nextPosition();
    auto delta = compressor.run(layer, begin, input, compressedState);
    if (delta.firstRow != rows.size() / delta.rowWidth)
      throw std::runtime_error("CPU attention probe compressed row offset mismatch");
    rows.insert(rows.end(), delta.rows.begin(), delta.rows.end());
    const GgufCompressedAttentionChunk compressed{layer, rows};
    auto result = attention.run(layer, begin, input, window, {}, &compressed);
    window = std::move(result.nextState);
    compressedState = std::move(delta.nextState);
    output.insert(output.end(), result.output.begin(), result.output.end());
  }
  writeValues(argv[5], output);
  std::printf("tokens %llu retained_rows %zu\n",
              static_cast<unsigned long long>(window.nextPosition()), window.retainedRows());
}

void
runCpuKvCompressor(int argc, char* argv[])
{
  const auto layer = std::stoull(argv[4]);
  GgufCpuKvCompressor evaluator(openMaterial(argv, layer), 64U << 20, 2);
  GgufKvCompressorState state;
  std::vector<std::uint16_t> rows;
  std::uint32_t width = 0;
  std::size_t remainingInput = (4U << 20) / sizeof(float);
  for (int index = 6; index < argc; ++index) {
    const auto chunk = readValues<float>(argv[index]);
    if (chunk.size() > remainingInput)
      throw std::invalid_argument("CPU compressor probe exceeds the total input budget");
    remainingInput -= chunk.size();
    auto delta = evaluator.run(layer, state.nextPosition(), chunk, state);
    width = delta.rowWidth;
    if (delta.firstRow != rows.size() / width)
      throw std::runtime_error("CPU compressor probe row offset mismatch");
    rows.insert(rows.end(), delta.rows.begin(), delta.rows.end());
    state = std::move(delta.nextState);
  }
  writeValues(argv[5], rows);
  std::printf("tokens %llu completed_rows %zu row_width %u\n",
              static_cast<unsigned long long>(state.nextPosition()), rows.size() / width, width);
}

void
runCpuIndexer(int argc, char* argv[])
{
  const auto layer = std::stoull(argv[4]);
  const auto begin = std::stoull(argv[5]);
  const auto refine = argc == 13 ? std::optional<std::uint64_t>{std::stoull(argv[10])} :
                                  std::nullopt;
  if (refine && (*refine <= layer || *refine >= 1024))
    throw std::invalid_argument("invalid CPU indexer refinement layer");
  GgufCpuIndexer indexer(openMaterial(argv, layer, refine ? *refine + 1 : layer + 1),
                         64U << 20, 2);
  const auto rows = readValues<std::uint16_t>(argv[8], 64U << 20);
  const auto selected = indexer.run(layer, begin, readValues<float>(argv[6]),
                                    readValues<float>(argv[7]), layer, rows);
  NativeJson report{{"rows", selected.rows()}, {"candidateBlocks", selected.candidateBlocks()}};
  if (refine) {
    const auto refined = indexer.run(*refine, begin, readValues<float>(argv[11]),
                                     readValues<float>(argv[12]), layer, rows, &selected);
    report["refinedRows"] = refined.rows();
  }
  std::ofstream output(argv[9]);
  if (!(output << nativeCanonicalJson(report) << '\n'))
    throw std::runtime_error("CPU indexer probe output write failed");
}

} // namespace
#endif

int
main(int argc, char** argv)
{
  try {
#ifdef NDNSF_DI_GGUF_EXPERT_PROBE_CPU
    if (argc == 2 && std::string_view(argv[1]) == "--cuda-link-check") {
      if (!ggml_backend_reg_by_name("CUDA") || !ggml_backend_reg_by_name("CPU"))
        throw std::runtime_error("GGUF_CUDA_BACKEND_NOT_LINKED");
      std::puts("GGUF_CUDA_LINK_CHECK_PASS");
      return 0;
    }
    if (argc > 1 && std::string_view(argv[1]) == "--cpu-compressed-attention") {
      if (argc < 7) {
        std::fprintf(stderr, "usage: %s --cpu-compressed-attention INDEX PIN LAYER OUTPUT "
                            "CHUNK [CHUNK...]\n", argv[0]);
        return 2;
      }
      runCpuCompressedAttention(argc, argv);
      return 0;
    }
    if (argc > 1 && std::string_view(argv[1]) == "--cpu-indexer") {
      if (argc != 10 && argc != 13) {
        std::fprintf(stderr, "usage: %s --cpu-indexer INDEX PIN LAYER BEGIN INPUT QR KV OUTPUT "
                            "[REFINE_LAYER REFINE_INPUT REFINE_QR]\n", argv[0]);
        return 2;
      }
      runCpuIndexer(argc, argv);
      return 0;
    }
    if (argc > 1 && std::string_view(argv[1]) == "--cpu-kv-compressor") {
      if (argc < 7) {
        std::fprintf(stderr, "usage: %s --cpu-kv-compressor INDEX PIN LAYER ROWS CHUNK [CHUNK...]\n",
                     argv[0]);
        return 2;
      }
      runCpuKvCompressor(argc, argv);
      return 0;
    }
    if (argc > 1 && std::string_view(argv[1]) == "--cpu-swa") {
      if (argc < 7) {
        std::fprintf(stderr, "usage: %s --cpu-swa INDEX PIN LAYER OUTPUT CHUNK [CHUNK...]\n", argv[0]);
        return 2;
      }
      runCpuSwa(argc, argv);
      return 0;
    }
    if (argc > 1 && std::string_view(argv[1]) == "--cpu-engram") {
      if (argc != 10) {
        std::fprintf(stderr, "usage: %s --cpu-engram INDEX PIN LAYER POSITION HIDDEN "
                            "TOKENS HISTORY OUT_HIDDEN\n", argv[0]);
        return 2;
      }
      runCpuEngram(argv);
      return 0;
    }
    if (argc > 1 && std::string_view(argv[1]) == "--cpu-layer") {
      if (argc != 11) {
        std::fprintf(stderr, "usage: %s --cpu-layer INDEX PIN LAYER HIDDEN PRE ATTENTION "
                            "OUT_HIDDEN OUT_PRE ATTENTION_INPUT\n", argv[0]);
        return 2;
      }
      runCpuLayer(argv);
      return 0;
    }
    if (argc > 1 && (std::string_view(argv[1]) == "--cpu" ||
                     std::string_view(argv[1]) == "--cpu-moe")) {
      if (argc != 8) {
        std::fprintf(stderr, "usage: %s --cpu INDEX PIN LAYER EXPERT INPUT OUTPUT\n"
                            "       %s --cpu-moe INDEX PIN LAYER INPUT OUTPUT ROUTES\n",
                     argv[0], argv[0]);
        return 2;
      }
      runExpert(argv, std::string_view(argv[1]) == "--cpu-moe");
      return 0;
    }
    if (argc > 1 && std::string_view(argv[1]) == "--cuda-moe") {
      if (argc != 11) {
        std::fprintf(stderr, "usage: %s --cuda-moe INDEX PIN LAYER INPUT OUTPUT ROUTES "
                            "CUDA_SLOT WEIGHT_BYTES GRAPH_BYTES\n", argv[0]);
        return 2;
      }
      const auto slot = std::stoull(argv[8]);
      if (slot > std::numeric_limits<std::uint32_t>::max())
        throw std::invalid_argument("invalid CUDA slot");
      runExpert(argv, true, makeGgufCudaExpertBackend(static_cast<std::uint32_t>(slot),
        std::stoull(argv[9]), std::stoull(argv[10])));
      return 0;
    }
#endif
    if (argc < 3) {
      std::fprintf(stderr, "usage: %s EXPERT_SHARD TENSOR [EXPERT_ID]\n", argv[0]);
      return 2;
    }
    const std::uint64_t expert = argc > 3 ? std::stoull(argv[3]) : 0;
    const auto index = ndnsf::di::deepseek::nativeReadGgufShardIndex(argv[1]);
    ndnsf::di::deepseek::GgufExpertCache cache(argv[1], index, 8 * 1024 * 1024);
    const auto lease = cache.acquire(argv[2], expert);
    const auto repeat = cache.acquire(argv[2], expert);
    const auto stats = cache.stats();
    struct FakeDevice final : ndnsf::di::deepseek::GgufExpertDevice
    {
      std::size_t uploads = 0;
      ndnsf::di::deepseek::GgufExpertBytes
      upload(const std::vector<std::uint8_t>& bytes) override
      {
        ++uploads;
        return std::make_shared<const std::vector<std::uint8_t>>(bytes);
      }
    };
    auto device = std::make_shared<FakeDevice>();
    ndnsf::di::deepseek::GgufExpertSupply supply(argv[1], index, cache, device);
    const auto nvme = supply.acquire(argv[2], expert,
      ndnsf::di::deepseek::GgufExpertTier::NVME);
    const auto host = supply.acquire(argv[2], expert,
      ndnsf::di::deepseek::GgufExpertTier::HOST);
    const auto deviceBytes = supply.acquire(argv[2], expert,
      ndnsf::di::deepseek::GgufExpertTier::DEVICE);
    std::printf("tiers nvme %zu host %zu device %zu uploads %zu equal %d\n",
                nvme->size(), host->size(), deviceBytes->size(), device->uploads,
                static_cast<int>(*nvme == *host && *host == *deviceBytes));
    std::printf("expert %llu bytes %zu first %u repeat %u misses %llu hits %llu resident %llu\n",
                static_cast<unsigned long long>(expert), lease->size(),
                static_cast<unsigned>(lease->at(0)),
                static_cast<unsigned>(repeat->at(0)),
                static_cast<unsigned long long>(stats.misses),
                static_cast<unsigned long long>(stats.hits),
                static_cast<unsigned long long>(stats.bytesResident));
    return lease->empty() ? 1 : 0;
  } catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
  }
}
