/** Minimal native GGUF runner prototype for T51.
 *
 * It uses llama.cpp's C API to load the frozen DeepSeek-V4.1 GGUF and run a
 * greedy generation. It is a reference/runner prototype, not yet a Provider
 * adapter: NDNSF role, epoch, authorization and result-publication ownership
 * remain with the caller. Build it against llama.cpp b11870 or newer:
 *
 *   g++ -std=c++17 -I<llama.cpp>/include -I<llama.cpp>/ggml/include runner.cpp \
 *       -L<llama.cpp>/build/bin -Wl,-rpath,<llama.cpp>/build/bin \
 *       -lllama -lggml -lggml-base -lggml-cpu -o ndnsf-di-gguf-runner
 *
 * `--cpu-moe` keeps every routed MoE expert tensor in host memory.
 * `--moe-cache-mib N` enables the llama.cpp device cache for those experts and
 * requires both `--cpu-moe` and a positive `-ngl` on a GPU build.
 * `--moe-cache-cpu-share-pct P` computes P percent of those cache misses on the
 * host CPU instead of uploading them. It requires the same conditions plus a
 * non-zero `--moe-cache-mib`; the default 0 preserves older invocations.
 *
 * `--serve --serve-incremental` selects the child-only incremental protocol.
 * Each input line is `reset <csv>` or `append <csv>`; the CSV of `append` is
 * the new token suffix only. `reset` clears sequence 0 and decodes positions
 * from 0; `append` requires a prior reset and decodes at the tracked next
 * position. Both enforce the configured context and token-ID range. A
 * successful request writes one uint32 vocabulary count followed by that many
 * float logits. Any invalid or failed request exits without a success frame.
 *
 * `--stage-layer-begin B --stage-layer-end E` selects the experimental Qwen4
 * trunk interval [B, E) and requires `--serve --serve-incremental` plus a
 * stage-enabled llama.cpp build. After each token line, a stage with B > 0
 * reads exactly tokens * n_embd_out F32 residuals with no count; a stage with
 * B == 0 reads none. A non-final stage replies with a uint32 residual count
 * followed by all residuals, while the final stage replies with the
 * vocabulary count and logits. With `--report-resident-device-memory`, the
 * reply to `clear` also carries a uint64 device allocation in MiB. Zero means
 * the selected SDK does not supply a device allocation observation.
 */
#include "NDNSF-DistributedInference/cpp/ndnsf-di/gguf-capture-blocks.hpp"

#include "llama.h"

#ifdef NDNSF_DI_LLAMA_RESIDENT_MEMORY
#include <llama-ext.h>
#endif

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace {

// The MoE cache is a device cache; keep the operator-supplied MiB value far
// below any overflow while still allowing the largest practical host caches.
constexpr std::uint32_t MAX_MOE_CACHE_MIB = 1U << 20; // 1 TiB

// The CPU share is a percentage of cache misses; keep it a plain integer.
constexpr std::uint32_t MAX_MOE_CACHE_CPU_SHARE_PCT = 100;

// A stage response frame carries one uint32 float count followed by that many
// F32 values. Keep the frames inside the parent's bounded tensor budget.
constexpr std::uint32_t MAX_STAGE_FRAME_FLOATS = 1U << 24;

std::uint32_t
parseStageLayer(std::string_view text, std::string_view flag)
{
  std::uint32_t value = 0;
  const auto end = text.data() + text.size();
  const auto parsed = std::from_chars(text.data(), end, value);
  if (parsed.ec != std::errc{} || parsed.ptr != end)
    throw std::runtime_error("invalid " + std::string(flag));
  return value;
}

std::uint32_t
parseMoeCacheMib(std::string_view text)
{
  std::uint32_t value = 0;
  const auto end = text.data() + text.size();
  const auto parsed = std::from_chars(text.data(), end, value);
  if (parsed.ec != std::errc{} || parsed.ptr != end || value > MAX_MOE_CACHE_MIB)
    throw std::runtime_error("moe cache MiB must be an integer from 0 to " +
                             std::to_string(MAX_MOE_CACHE_MIB));
  return value;
}

std::uint32_t
parseMoeCacheCpuSharePct(std::string_view text)
{
  std::uint32_t value = 0;
  const auto end = text.data() + text.size();
  const auto parsed = std::from_chars(text.data(), end, value);
  if (parsed.ec != std::errc{} || parsed.ptr != end ||
      value > MAX_MOE_CACHE_CPU_SHARE_PCT) {
    throw std::runtime_error("moe cache CPU share must be an integer from 0 to " +
                             std::to_string(MAX_MOE_CACHE_CPU_SHARE_PCT));
  }
  return value;
}

struct Options
{
  std::string model;
  std::string prompt = "Hello";
  std::string tokenList;
  std::string logitsOutput;
  std::filesystem::path oracleDirectory;
  std::string oracleModelDigest;
  std::string oracleSourceRevision;
  int oracleCut = 0;
  bool oracleBlocks = false;
  std::vector<llama_token> oracleTokens;
  bool serve = false;
  bool serveIncremental = false;
  bool reportResidentDeviceMemory = false;
  bool stageLayerBeginSet = false;
  bool stageLayerEndSet = false;
  std::uint32_t stageLayerBegin = 0;
  std::uint32_t stageLayerEnd = 0;
  bool cpuMoe = false;
  std::uint32_t moeCacheMib = 0;
  std::uint32_t moeCacheCpuSharePct = 0;
  std::int32_t cudaDevice = -1;
  int32_t maxTokens = 16;
  int32_t gpuLayers = 0;
  int32_t threads = 8;
  int32_t context = 128;
};

Options
parse(int argc, char** argv)
{
  Options options;
  for (int index = 1; index < argc; ++index) {
    const std::string flag = argv[index];
    const auto value = [&] () -> const char* {
      if (index + 1 >= argc)
        throw std::runtime_error("missing value for " + flag);
      return argv[++index];
    };
    if (flag == "-m" || flag == "--model") options.model = value();
    else if (flag == "-p" || flag == "--prompt") options.prompt = value();
    else if (flag == "--tokens") options.tokenList = value();
    else if (flag == "--logits-out") options.logitsOutput = value();
    else if (flag == "--oracle-directory") options.oracleDirectory = value();
    else if (flag == "--oracle-blocks") options.oracleBlocks = true;
    else if (flag == "--oracle-model-digest") options.oracleModelDigest = value();
    else if (flag == "--oracle-source-revision") options.oracleSourceRevision = value();
    else if (flag == "--oracle-cut") {
      const std::string_view cut = value();
      const auto end = cut.data() + cut.size();
      const auto parsed = std::from_chars(cut.data(), end, options.oracleCut);
      if (parsed.ec != std::errc{} || parsed.ptr != end || options.oracleCut < 1 ||
          options.oracleCut >= 40) {
        throw std::runtime_error("oracle cut must be between layers 1 and 39");
      }
    }
    else if (flag == "--serve") options.serve = true;
    else if (flag == "--serve-incremental") options.serveIncremental = true;
    else if (flag == "--report-resident-device-memory")
      options.reportResidentDeviceMemory = true;
    else if (flag == "--stage-layer-begin") {
      if (options.stageLayerBeginSet)
        throw std::runtime_error("repeated --stage-layer-begin");
      options.stageLayerBegin = parseStageLayer(value(), flag);
      options.stageLayerBeginSet = true;
    }
    else if (flag == "--stage-layer-end") {
      if (options.stageLayerEndSet)
        throw std::runtime_error("repeated --stage-layer-end");
      options.stageLayerEnd = parseStageLayer(value(), flag);
      options.stageLayerEndSet = true;
    }
    else if (flag == "--cuda-device") {
      const std::string_view device = value();
      const auto end = device.data() + device.size();
      const auto parsed = std::from_chars(device.data(), end, options.cudaDevice);
      if (parsed.ec != std::errc{} || parsed.ptr != end || options.cudaDevice < 0)
        throw std::runtime_error("invalid CUDA device");
    }
    else if (flag == "--cpu-moe") options.cpuMoe = true;
    else if (flag == "--moe-cache-mib") options.moeCacheMib = parseMoeCacheMib(value());
    else if (flag == "--moe-cache-cpu-share-pct")
      options.moeCacheCpuSharePct = parseMoeCacheCpuSharePct(value());
    else if (flag == "-n" || flag == "--max-tokens") options.maxTokens = std::atoi(value());
    else if (flag == "-ngl" || flag == "--gpu-layers") options.gpuLayers = std::atoi(value());
    else if (flag == "-t" || flag == "--threads") options.threads = std::atoi(value());
    else if (flag == "-c" || flag == "--context") options.context = std::atoi(value());
    else throw std::runtime_error("unknown option: " + flag);
  }
  if (options.model.empty())
    throw std::runtime_error("usage: ndnsf-di-gguf-runner -m MODEL [-p PROMPT] [-n N]");
  if (options.maxTokens < 0 || options.gpuLayers < 0 || options.threads <= 0 ||
      options.context <= 0)
    throw std::runtime_error("invalid numeric option");
  if (options.moeCacheMib > 0 && (!options.cpuMoe || options.gpuLayers == 0))
    throw std::runtime_error("--moe-cache-mib requires --cpu-moe and GPU layers");
  if (options.moeCacheCpuSharePct > 0 &&
      (options.moeCacheMib == 0 || !options.cpuMoe || options.gpuLayers == 0)) {
    throw std::runtime_error(
      "--moe-cache-cpu-share-pct requires --moe-cache-mib, --cpu-moe and GPU layers");
  }
  if (options.serveIncremental && !options.serve)
    throw std::runtime_error("--serve-incremental requires --serve");
  if ((options.cudaDevice >= 0 && !options.serveIncremental) ||
      (options.serveIncremental && (options.gpuLayers > 0) != (options.cudaDevice >= 0)))
    throw std::runtime_error("incremental CUDA execution requires an explicit device and layers");
  if (options.serveIncremental && options.context > (1 << 20))
    throw std::runtime_error("incremental context exceeds supported limit");
  if (options.reportResidentDeviceMemory && (!options.serveIncremental || options.cudaDevice < 0))
    throw std::runtime_error("resident device memory reporting requires incremental CUDA serving");
  if (options.stageLayerBeginSet != options.stageLayerEndSet)
    throw std::runtime_error("--stage-layer-begin and --stage-layer-end must be supplied together");
  if (options.stageLayerBeginSet) {
#ifndef LLAMA_QWEN4_STAGE_EXPERIMENT
    throw std::runtime_error("stage layer range requires a Qwen4 stage-enabled llama.cpp build");
#endif
    if (!options.serve || !options.serveIncremental)
      throw std::runtime_error("stage layer range requires --serve --serve-incremental");
    if (options.stageLayerBegin >= options.stageLayerEnd)
      throw std::runtime_error("stage layer range must be non-empty");
  }
  if (!options.oracleDirectory.empty()) {
    const auto isHex = [](std::string_view text) {
      return text.find_first_not_of("0123456789abcdef") == std::string_view::npos;
    };
    if (options.oracleCut == 0 || options.oracleModelDigest.size() != 71 ||
        options.oracleModelDigest.compare(0, 7, "sha256:") != 0 ||
        !isHex(std::string_view(options.oracleModelDigest).substr(7)) ||
        options.oracleSourceRevision.size() != 40 || !isHex(options.oracleSourceRevision) ||
        options.serve || options.gpuLayers != 0 || options.tokenList.empty() ||
        options.cpuMoe || options.moeCacheMib != 0 ||
        options.moeCacheCpuSharePct != 0 ||
        options.maxTokens < 1 || options.maxTokens > 32 || options.context > 512) {
      throw std::runtime_error("oracle requires a cut, pinned source, explicit tokens, CPU, "
                               "no MoE offload, 1 to 32 generated tokens and context at most 512");
    }
    // The sealed 40-layer profile has a fixed vocabulary. Check before opening
    // the model or allocating a context, including all future append positions.
    std::string_view list = options.tokenList;
    while (true) {
      const auto comma = list.find(',');
      const auto part = list.substr(0, comma);
      llama_token token = 0;
      const auto end = part.data() + part.size();
      const auto parsed = std::from_chars(part.data(), end, token);
      if (parsed.ec != std::errc{} || parsed.ptr != end || token < 0 || token >= 129280)
        throw std::runtime_error("invalid oracle input token");
      options.oracleTokens.push_back(token);
      if (options.oracleTokens.size() > (options.oracleBlocks ? 129U : 32U) ||
          options.oracleTokens.size() + options.maxTokens - 1 >
            static_cast<std::size_t>(options.context)) {
        throw std::runtime_error("oracle prompt exceeds its capture or context budget");
      }
      if (comma == std::string_view::npos)
        break;
      list.remove_prefix(comma + 1);
    }
  }
  else if (options.oracleBlocks || options.oracleCut != 0 || !options.oracleModelDigest.empty() ||
           !options.oracleSourceRevision.empty()) {
    throw std::runtime_error("oracle options require --oracle-directory");
  }
  return options;
}

struct BackendLifetime
{
  BackendLifetime() { llama_backend_init(); }
  ~BackendLifetime() { llama_backend_free(); }
};

bool
hasGpuDevice()
{
  for (std::size_t index = 0; index < ggml_backend_dev_count(); ++index) {
    const auto type = ggml_backend_dev_type(ggml_backend_dev_get(index));
    if (type == GGML_BACKEND_DEVICE_TYPE_GPU || type == GGML_BACKEND_DEVICE_TYPE_IGPU)
      return true;
  }
  return false;
}

template<typename Params, typename = void>
struct HasMoeCacheCpuShare : std::false_type
{
};

template<typename Params>
struct HasMoeCacheCpuShare<Params, std::void_t<
  decltype(std::declval<Params&>().moe_cache_cpu_share)>> : std::true_type
{
};

// Older llama.cpp SDKs expose moe_cache_size without moe_cache_cpu_share. Keep
// the default zero path source-compatible and reject only an explicit non-zero
// request. Params is a template parameter so the discarded member access is not
// instantiated on such SDKs.
template<typename Params>
void
applyMoeCacheCpuShare(Params& params, std::uint32_t percent)
{
  if constexpr (HasMoeCacheCpuShare<Params>::value) {
    params.moe_cache_cpu_share = static_cast<float>(percent) / 100.0F;
  }
  else {
    throw std::runtime_error(
      "--moe-cache-cpu-share-pct is not supported by this llama.cpp SDK");
  }
}

template<typename Range>
void
writeArray(std::ostream& output, const Range& values)
{
  const char* separator = "";
  output << '[';
  for (const auto value : values) {
    output << separator << value;
    separator = ",";
  }
  output << ']';
}

class OracleCapture
{
public:
  explicit
  OracleCapture(const Options& options)
    : m_options(options)
    , m_cutLayer(std::to_string(options.oracleCut - 1))
    , m_hiddenNode("l_out-" + m_cutLayer)
    , m_preMixNode("hc_pre-" + m_cutLayer)
    , m_mixNode("hc_mixes-" + m_cutLayer)
    , m_ffnWeight("blk." + m_cutLayer + ".hc_ffn_fn.weight")
  {
  }

  void
  start()
  {
    if (!std::filesystem::create_directory(m_options.oracleDirectory))
      throw std::runtime_error("oracle output directory already exists");
    if (!m_options.oracleBlocks &&
        !std::filesystem::create_directory(m_options.oracleDirectory / "layers"))
      throw std::runtime_error("cannot create oracle layer directory");
    for (int layer = 0; layer < 40; ++layer) {
      const auto suffix = "-" + std::to_string(layer);
      m_layerTargets.emplace("ffn_moe_topk" + suffix, Observation::ROUTE_IDS);
      m_layerTargets.emplace("ffn_moe_weights_scaled" + suffix, Observation::ROUTE_WEIGHTS);
      m_layerTargets.emplace("ffn_shexp" + suffix, Observation::SHARED_EXPERT);
    }
    for (const auto name : {"hc_attn_pre-0", "hc_ffn_pre-0", "ffn_norm-0"})
      m_layerTargets.emplace(name, Observation::HIDDEN);
    for (const auto layer : {1, 14}) {
      const auto suffix = "-" + std::to_string(layer);
      m_layerTargets.emplace("engram_rows" + suffix, Observation::ENGRAM_ROWS);
      m_layerTargets.emplace("engram_out" + suffix, Observation::ENGRAM_OUTPUT);
    }
  }

  void
  begin(std::int64_t tokens)
  {
    m_tokens = tokens;
    if (m_options.oracleBlocks)
      m_blocks = std::make_unique<ndnsf::di::GgufBlockWriter>();
    m_states.clear();
    m_layerTensors.clear();
  }

  static bool
  evaluate(ggml_tensor* tensor, bool ask, void* userData) noexcept
  {
    auto& self = *static_cast<OracleCapture*>(userData);
    try {
      return self.observe(*tensor, ask);
    }
    catch (...) {
      self.m_callbackError = std::current_exception();
      return false;
    }
  }

  void
  check() const
  {
    if (m_callbackError)
      std::rethrow_exception(m_callbackError);
  }

  void
  writeEpoch(int epoch, llama_token token, const float* logits, std::size_t vocabulary) const
  {
    if (m_states.size() != 2 || vocabulary == 0 || vocabulary > (1U << 20) ||
        !std::all_of(logits, logits + vocabulary, [](float value) { return std::isfinite(value); })) {
      throw std::runtime_error("oracle epoch has incomplete or non-finite output");
    }
    if (m_layerTensors.size() != m_layerTargets.size() + 2) // two Engram ID tensors
      throw std::runtime_error("oracle epoch is missing routing or Engram tensors");
    if (m_blocks) {
      ndnsf::di::NativeJson identities = ndnsf::di::NativeJson::object();
      for (const auto& [name, state] : m_states) {
        identities[name] = {{"role", "Stage0"}, {"rank", 0}, {"epoch", epoch},
                            {"dtype", "float32"}, {"shape", state.shape}};
      }
      m_blocks->appendBytes("logits", "float32", {1, 1, static_cast<std::int64_t>(vocabulary)},
                            logits, vocabulary * sizeof(float));
      const ndnsf::di::NativeJson doc{{"schema", "ndnsf-di-gguf-reference-blocks-v1"},
        {"modelDigest", m_options.oracleModelDigest}, {"sourceRevision", m_options.oracleSourceRevision},
        {"epoch", epoch}, {"token", token}, {"stateIdentities", std::move(identities)}};
      const auto file = m_options.oracleDirectory / ("epoch-" + std::to_string(epoch) + ".ggcap");
      m_blocks->publish(file, doc, 256ULL << 20);
      return;
    }
    writeLayers(epoch);
    const auto file = m_options.oracleDirectory / ("epoch-" + std::to_string(epoch) + ".json");
    std::ofstream output(file);
    output << std::setprecision(std::numeric_limits<float>::max_digits10);
    output << "{\"schema\":\"ndnsf-di-deepseek-v41-oracle-capture-v3\",\"modelDigest\":\""
           << m_options.oracleModelDigest << "\",\"sourceRevision\":\""
           << m_options.oracleSourceRevision << "\",\"stateIdentities\":{";
    const char* separator = "";
    for (const auto& [name, state] : m_states) {
      output << separator << '"' << name << "\":{\"role\":\"Stage0\",\"rank\":0,\"epoch\":"
             << epoch << ",\"dtype\":\"float32\",\"shape\":";
      writeArray(output, state.shape);
      output << '}';
      separator = ",";
    }
    output << "},\"rounds\":[{\"tokens\":[" << token << "],\"logits\":[";
    for (std::size_t index = 0; index < vocabulary; ++index) {
      if (index != 0)
        output << ',';
      output << logits[index];
    }
    output << "],\"states\":{";
    separator = "";
    for (const auto& [name, state] : m_states) {
      output << separator << '"' << name << "\":";
      writeArray(output, state.values);
      separator = ",";
    }
    output << "}}]}\n";
    output.close();
    if (!output)
      throw std::runtime_error("cannot write oracle epoch");
  }

private:
  enum class Observation { ROUTE_IDS, ROUTE_WEIGHTS, SHARED_EXPERT, HIDDEN,
                           ENGRAM_ROWS, ENGRAM_OUTPUT };

  struct State
  {
    std::vector<std::int64_t> shape;
    std::vector<float> values;
  };

  struct LayerTensor
  {
    std::vector<std::int64_t> shape;
    std::variant<std::vector<std::int32_t>, std::vector<float>> values;
  };

  template<typename T>
  void
  recordLayerTensor(std::string name, const ggml_tensor& tensor, std::vector<std::int64_t> shape,
                    std::size_t width, std::size_t stride)
  {
    constexpr auto TYPE = std::is_same_v<T, float> ? GGML_TYPE_F32 : GGML_TYPE_I32;
    const auto rows = static_cast<std::size_t>(m_tokens);
    const auto bytes = width * sizeof(T);
    const auto* storage = tensor.view_src ? tensor.view_src : &tensor;
    if (tensor.type != TYPE || !storage->buffer || !tensor.data || tensor.nb[0] != sizeof(T) ||
        stride < bytes || ggml_nelements(&tensor) != static_cast<std::int64_t>(rows * width) ||
        ggml_nbytes(&tensor) != (rows - 1) * stride + bytes) {
      throw std::runtime_error("unexpected oracle layer tensor layout: " + name);
    }
    const auto valid = [&](T value) {
      if constexpr (std::is_same_v<T, float>)
        return std::isfinite(value);
      else
        return value >= 0 && value < (name.rfind("ffn_", 0) == 0 ? 384 : 768'022'850);
    };
    const auto copy = [&](std::size_t first, std::size_t count, void* buffer, std::size_t size) {
      if (size != bytes * count)
        throw std::runtime_error("unexpected oracle layer byte count");
      for (std::size_t row = 0; row < count; ++row) {
        auto* output = static_cast<std::uint8_t*>(buffer) + row * bytes;
        ggml_backend_tensor_get(&tensor, output, (first + row) * stride, bytes);
        for (std::size_t i = 0; i < width; ++i) {
          T item;
          std::memcpy(&item, output + i * sizeof(T), sizeof(T));
          if (!valid(item))
            throw std::runtime_error("invalid oracle layer tensor values: " + name);
        }
      }
    };
    std::vector<T> values;
    if (m_blocks) {
      m_blocks->append(name, std::is_same_v<T, float> ? "float32" : "int32", shape, copy);
    }
    else {
      values.resize(rows * width);
      copy(0, rows, values.data(), rows * bytes);
    }
    if (!m_layerTensors.emplace(std::move(name),
                                LayerTensor{std::move(shape), std::move(values)}).second) {
      throw std::runtime_error("duplicate oracle layer tensor");
    }
  }

  void
  observeLayer(const ggml_tensor& tensor, Observation observation)
  {
    // Dimensions come from the pinned 1017 text profile. GGML places the
    // innermost dimension first; the stored shapes are token-major.
    constexpr std::int64_t TOP_K = 6;
    constexpr std::int64_t HIDDEN = 5120;
    constexpr std::int64_t HEADS = 24;
    constexpr std::int64_t HEAD_WIDTH = 256;
    const auto dimensions = [&](std::int64_t a, std::int64_t b, std::int64_t c) {
      if (tensor.ne[0] != a || tensor.ne[1] != b || tensor.ne[2] != c || tensor.ne[3] != 1)
        throw std::runtime_error(std::string("unexpected oracle tensor dimensions: ") + tensor.name);
    };
    switch (observation) {
    case Observation::ROUTE_IDS:
      dimensions(TOP_K, m_tokens, 1);
      recordLayerTensor<std::int32_t>(tensor.name, tensor, {m_tokens, TOP_K}, TOP_K, tensor.nb[1]);
      break;
    case Observation::ROUTE_WEIGHTS:
      dimensions(1, TOP_K, m_tokens);
      if (tensor.nb[1] != sizeof(float))
        throw std::runtime_error("oracle route weights are not contiguous within a token");
      recordLayerTensor<float>(tensor.name, tensor, {m_tokens, TOP_K}, TOP_K, tensor.nb[2]);
      break;
    case Observation::SHARED_EXPERT:
      dimensions(HIDDEN, m_tokens, 1);
      recordLayerTensor<float>(tensor.name, tensor, {m_tokens, HIDDEN}, HIDDEN, tensor.nb[1]);
      break;
    case Observation::HIDDEN:
      dimensions(HIDDEN, m_tokens, 1);
      recordLayerTensor<float>(tensor.name, tensor, {m_tokens, HIDDEN}, HIDDEN, tensor.nb[1]);
      break;
    case Observation::ENGRAM_ROWS: {
      dimensions(HEADS * HEAD_WIDTH, m_tokens, 1);
      // IDs are graph inputs, so the scheduler never observes them as nodes.
      // Read the exact input of the evaluated gather through its reshape.
      const auto* gather = tensor.src[0];
      const auto* ids = gather && gather->op == GGML_OP_GET_ROWS ? gather->src[1] : nullptr;
      const auto idsName = "engram_ids" + std::string(tensor.name).substr(sizeof("engram_rows") - 1);
      if (tensor.op != GGML_OP_RESHAPE || !ids || ids->name != idsName ||
          ids->ne[0] != m_tokens * HEADS || !ggml_is_contiguous(ids)) {
        throw std::runtime_error("oracle Engram gather row IDs are unavailable");
      }
      recordLayerTensor<std::int32_t>(idsName, *ids, {m_tokens, HEADS}, HEADS,
                                     HEADS * sizeof(std::int32_t));
      recordLayerTensor<float>(tensor.name, tensor, {m_tokens, HEADS, HEAD_WIDTH},
                               HEADS * HEAD_WIDTH, tensor.nb[1]);
      break;
    }
    case Observation::ENGRAM_OUTPUT:
      dimensions(HIDDEN, 4, m_tokens);
      if (tensor.nb[1] != HIDDEN * sizeof(float))
        throw std::runtime_error("oracle Engram output is not contiguous within a stream");
      recordLayerTensor<float>(tensor.name, tensor, {m_tokens, 4, HIDDEN}, 4 * HIDDEN, tensor.nb[2]);
      break;
    }
  }

  void
  writeLayers(int epoch) const
  {
    const auto file = m_options.oracleDirectory / "layers" /
                      ("epoch-" + std::to_string(epoch) + ".json");
    std::ofstream output(file);
    output << std::setprecision(std::numeric_limits<float>::max_digits10)
           << "{\"schema\":\"ndnsf-di-gguf-layer-oracle-v1\",\"modelDigest\":\""
           << m_options.oracleModelDigest << "\",\"sourceRevision\":\""
           << m_options.oracleSourceRevision << "\",\"epoch\":" << epoch << ",\"tensors\":{";
    const char* separator = "";
    for (const auto& [name, tensor] : m_layerTensors) {
      output << separator << '"' << name << "\":{\"shape\":";
      writeArray(output, tensor.shape);
      std::visit([&](const auto& values) {
        using Value = typename std::decay_t<decltype(values)>::value_type;
        output << ",\"dtype\":\"" << (std::is_same_v<Value, float> ? "float32" : "int32")
               << "\",\"values\":";
        writeArray(output, values);
      }, tensor.values);
      output << '}';
      separator = ",";
    }
    output << "}}\n";
    output.close();
    if (!output)
      throw std::runtime_error("cannot write oracle layer epoch");
  }

  bool
  isFfnPreMix(const ggml_tensor& tensor) const
  {
    // At b11870 both pre-mixes have the same name. The first-source chain
    // of the returned pre-mix leads back to its own projection matrix.
    const ggml_tensor* source = &tensor;
    for (int step = 0; source && step < 8; ++step, source = source->src[0]) {
      if (source->name == m_mixNode)
        return source->op == GGML_OP_MUL_MAT && source->src[0] &&
               source->src[0]->name == m_ffnWeight;
    }
    return false;
  }

  bool
  observe(const ggml_tensor& tensor, bool ask)
  {
    if (m_callbackError || m_tokens == 0)
      return false;
    const auto layer = m_layerTargets.find(tensor.name);
    if (layer != m_layerTargets.end()) {
      if (!ask)
        observeLayer(tensor, layer->second);
      return true;
    }
    const bool hidden = tensor.name == m_hiddenNode;
    const bool preMix = tensor.name == m_preMixNode && isFfnPreMix(tensor);
    if (ask || (!hidden && !preMix))
      return hidden || preMix;

    // The reference's DeepSeek41 graph lays the hidden width fastest, then
    // the four streams and token rows. The NDNSF cut uses the same byte order.
    constexpr std::int64_t STREAMS = 4;
    constexpr std::int64_t MAX_ELEMENTS = 1U << 20;
    const auto expectedTokens = tensor.ne[hidden ? 2 : 1];
    const auto elements = ggml_nelements(&tensor);
    if (tensor.type != GGML_TYPE_F32 || !ggml_is_contiguous(&tensor) ||
        expectedTokens != m_tokens || tensor.ne[hidden ? 1 : 0] != STREAMS ||
        tensor.ne[3] != 1 || (!hidden && tensor.ne[2] != 1) ||
        elements <= 0 || (m_blocks ? (hidden && tensor.ne[0] != 5120)
                                  : elements > MAX_ELEMENTS)) {
      throw std::runtime_error("unexpected oracle cut tensor type or shape");
    }
    State state;
    state.shape = {m_tokens, STREAMS};
    if (hidden)
      state.shape.push_back(tensor.ne[0]);
    const auto name = std::string(hidden ? "h." : "pre_mix.") + std::to_string(m_options.oracleCut);
    if (m_blocks) {
      m_blocks->append(name, "float32", state.shape,
        [&](std::size_t first, std::size_t, void* dst, std::size_t size) {
          ggml_backend_tensor_get(&tensor, dst, first * (elements / m_tokens) * sizeof(float), size);
        });
    }
    else {
      state.values.resize(static_cast<std::size_t>(elements));
      ggml_backend_tensor_get(&tensor, state.values.data(), 0, state.values.size() * sizeof(float));
      if (!std::all_of(state.values.begin(), state.values.end(),
                       [](float value) { return std::isfinite(value); })) {
        throw std::runtime_error("non-finite oracle cut tensor");
      }
    }
    if (!m_states.emplace(name, std::move(state)).second)
      throw std::runtime_error("duplicate oracle cut tensor");
    return true;
  }

  const Options& m_options;
  const std::string m_cutLayer;
  const std::string m_hiddenNode;
  const std::string m_preMixNode;
  const std::string m_mixNode;
  const std::string m_ffnWeight;
  std::int64_t m_tokens = 0;
  std::map<std::string, State> m_states;
  std::map<std::string, Observation, std::less<>> m_layerTargets;
  std::map<std::string, LayerTensor> m_layerTensors;
  std::unique_ptr<ndnsf::di::GgufBlockWriter> m_blocks;
  std::exception_ptr m_callbackError;
};

std::string
piece(const llama_vocab* vocab, llama_token token)
{
  char buffer[256];
  const auto length = llama_token_to_piece(vocab, token, buffer, sizeof(buffer), 0, false);
  if (length < 0)
    throw std::runtime_error("llama_token_to_piece failed");
  return std::string(buffer, static_cast<std::size_t>(length));
}

void
appendJsonString(std::string& output, const std::string& text)
{
  output += '"';
  for (const auto character : text) {
    const auto value = static_cast<unsigned char>(character);
    switch (character) {
    case '"': output += "\\\""; break;
    case '\\': output += "\\\\"; break;
    case '\b': output += "\\b"; break;
    case '\f': output += "\\f"; break;
    case '\n': output += "\\n"; break;
    case '\r': output += "\\r"; break;
    case '\t': output += "\\t"; break;
    default:
      if (value < 0x20) {
        char escaped[7];
        std::snprintf(escaped, sizeof(escaped), "\\u%04x", value);
        output += escaped;
      } else {
        output += character;
      }
    }
  }
  output += '"';
}

struct StageServeConfig
{
  bool enabled = false;
  bool receivesResiduals = false;
  bool returnsResiduals = false;
  std::uint32_t residualWidth = 0;
};

int
decodeStage(llama_context* context, llama_batch batch, const float* residuals,
            std::size_t residualCount)
{
#ifdef LLAMA_QWEN4_STAGE_EXPERIMENT
  return llama_decode_qwen4_stage(context, batch, residuals, residualCount);
#else
  (void)context;
  (void)batch;
  (void)residuals;
  (void)residualCount;
  return -1;
#endif
}

struct IncrementalServeState
{
  bool reset = false;
  llama_pos nextPosition = 0;
};

std::vector<llama_token>
parseIncrementalTokens(std::string_view csv, std::size_t maximumTokens,
                       llama_token vocabularySize)
{
  std::vector<llama_token> tokens;
  if (csv.empty())
    throw std::runtime_error("incremental request has an empty token list");
  std::size_t begin = 0;
  while (true) {
    const auto end = csv.find(',', begin);
    const auto part = csv.substr(begin, end == std::string_view::npos
                                         ? std::string_view::npos : end - begin);
    if (part.empty() || part.find_first_not_of("0123456789") != std::string_view::npos)
      throw std::runtime_error("incremental request has an invalid token id");
    std::int64_t value = 0;
    const auto parsed = std::from_chars(part.data(), part.data() + part.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != part.data() + part.size() ||
        value >= vocabularySize) {
      throw std::runtime_error("incremental request token id is out of range");
    }
    if (tokens.size() >= maximumTokens)
      throw std::runtime_error("incremental request exceeds the configured context");
    tokens.push_back(static_cast<llama_token>(value));
    if (end == std::string_view::npos)
      break;
    begin = end + 1;
  }
  return tokens;
}

std::uint64_t
residentDeviceMemoryMb([[maybe_unused]] const llama_context* context,
                       [[maybe_unused]] ggml_backend_dev_t device)
{
#ifdef NDNSF_DI_LLAMA_RESIDENT_MEMORY
  std::uint64_t bytes = 0;
  for (const auto& [bufferType, usage] : llama_get_memory_breakdown(context)) {
    if (!ggml_backend_buft_is_host(bufferType) &&
        ggml_backend_buft_get_device(bufferType) == device) {
      bytes += usage.total();
    }
  }
  return bytes / (1024 * 1024);
#else
  return 0;
#endif
}

using LlamaContextOwner = std::unique_ptr<llama_context, decltype(&llama_free)>;

void
serveIncrementally(LlamaContextOwner& contextOwner, llama_model* model,
                   const llama_context_params& contextParams, const Options& options,
                   llama_token vocabularySize, const StageServeConfig& stage,
                   ggml_backend_dev_t reportDevice)
{
  const auto contextTokens = options.context;
  if (contextTokens <= 0 || vocabularySize <= 0)
    throw std::runtime_error("incremental serve requires a positive vocabulary and context");
  const auto residualWidth = static_cast<std::size_t>(stage.residualWidth);
  if (stage.enabled && residualWidth == 0)
    throw std::runtime_error("stage serve requires a positive residual width");
  auto* context = contextOwner.get();
  auto* memory = llama_get_memory(context);
  if (memory == nullptr)
    throw std::runtime_error("incremental serve has no memory");
  const auto configured = static_cast<std::uint64_t>(contextTokens);
  // Mixed CPU/GPU expert misses choose kernels based on prior cache contents.
  // Reuse the model but start the next admitted sequence with fresh placement.
  const bool resetPlacement = reportDevice && options.moeCacheCpuSharePct > 0;
  bool needsFreshContext = false;
  IncrementalServeState state;
  if (std::fwrite("GGUF", 1, 4, stdout) != 4 || std::fflush(stdout) != 0)
    throw std::runtime_error("incremental ready response write failed");
  std::string line;
  while (std::getline(std::cin, line)) {
    if (line == "clear") {
      llama_memory_clear(memory, true);
      needsFreshContext = resetPlacement && (needsFreshContext || state.reset);
      state = {};
      const std::uint32_t count = 0;
      const auto deviceMemory = reportDevice ? residentDeviceMemoryMb(context, reportDevice) : 0;
      if (std::fwrite(&count, sizeof(count), 1, stdout) != 1 ||
          (reportDevice && std::fwrite(&deviceMemory, sizeof(deviceMemory), 1, stdout) != 1) ||
          std::fflush(stdout) != 0)
        throw std::runtime_error("incremental clear response write failed");
      continue;
    }
    const auto separator = line.find(' ');
    if (separator == std::string::npos)
      throw std::runtime_error("incremental request has no command");
    const std::string_view command(line.data(), separator);
    const std::string_view csv(line.data() + separator + 1, line.size() - separator - 1);
    std::vector<llama_token> tokens;
    llama_pos position = 0;
    if (command == "reset") {
      tokens = parseIncrementalTokens(csv, static_cast<std::size_t>(contextTokens),
                                      vocabularySize);
    }
    else if (command == "append") {
      if (!state.reset)
        throw std::runtime_error("incremental append requires reset");
      if (state.nextPosition < 0 ||
          static_cast<std::uint64_t>(state.nextPosition) > configured)
        throw std::runtime_error("incremental state exceeds the configured context");
      position = state.nextPosition;
      const auto remaining = static_cast<std::size_t>(
        configured - static_cast<std::uint64_t>(state.nextPosition));
      tokens = parseIncrementalTokens(csv, remaining, vocabularySize);
    }
    else {
      throw std::runtime_error("unknown incremental command");
    }
    std::vector<float> residualInput;
    std::size_t residualCount = 0;
    if (stage.enabled && tokens.size() > MAX_STAGE_FRAME_FLOATS / residualWidth)
      throw std::runtime_error("stage residual exceeds the frame limit");
    if (stage.receivesResiduals) {
      residualCount = tokens.size() * residualWidth;
      residualInput.resize(residualCount);
      const auto bytes = static_cast<std::streamsize>(residualCount * sizeof(float));
      std::cin.read(reinterpret_cast<char*>(residualInput.data()), bytes);
      if (!std::cin || std::cin.gcount() != bytes)
        throw std::runtime_error("stage residual input is truncated");
      if (!std::all_of(residualInput.begin(), residualInput.end(),
                       [](float value) { return std::isfinite(value); })) {
        throw std::runtime_error("stage residual input is not finite");
      }
    }
    if (command == "reset") {
      if (resetPlacement && (needsFreshContext || state.reset)) {
        contextOwner.reset();
        contextOwner.reset(llama_init_from_model(model, contextParams));
        context = contextOwner.get();
        if (!context || !(memory = llama_get_memory(context)))
          throw std::runtime_error("incremental expert placement reset failed");
        needsFreshContext = false;
      }
      llama_memory_clear(memory, true);
    }
    auto batch = llama_batch_init(static_cast<int32_t>(tokens.size()), 0, 1);
    for (std::size_t index = 0; index < tokens.size(); ++index) {
      batch.token[index] = tokens[index];
      batch.pos[index] = position + static_cast<llama_pos>(index);
      batch.n_seq_id[index] = 1;
      batch.seq_id[index][0] = 0;
      batch.logits[index] = index + 1 == tokens.size();
    }
    batch.n_tokens = static_cast<int32_t>(tokens.size());
    int status = -1;
    if (stage.enabled)
      status = decodeStage(context, batch, residualInput.empty() ? nullptr : residualInput.data(),
                           residualCount);
    else
      status = llama_decode(context, batch);
    llama_batch_free(batch);
    if (status != 0)
      throw std::runtime_error("incremental decode failed");
#ifdef LLAMA_QWEN4_STAGE_EXPERIMENT
    const auto* values = stage.returnsResiduals ? llama_get_embeddings_nextn(context) :
                                                  llama_get_logits_ith(context, -1);
#else
    if (stage.returnsResiduals)
      throw std::runtime_error("stage residuals require a Qwen4 stage-enabled llama.cpp build");
    const auto* values = llama_get_logits_ith(context, -1);
#endif
    const auto count = stage.returnsResiduals ?
      static_cast<std::uint32_t>(tokens.size() * residualWidth) :
      static_cast<std::uint32_t>(vocabularySize);
    if (values == nullptr || count == 0 || (stage.enabled && count > MAX_STAGE_FRAME_FLOATS))
      throw std::runtime_error("incremental output has an invalid shape");
    if (std::fwrite(&count, sizeof(count), 1, stdout) != 1 ||
        std::fwrite(values, sizeof(float), count, stdout) != count || std::fflush(stdout) != 0) {
      throw std::runtime_error("incremental response write failed");
    }
    state.reset = true;
    state.nextPosition = position + static_cast<llama_pos>(tokens.size());
  }
}

llama_model*
loadRunnerModel(const Options& options, const llama_model_params& params)
{
  if (!options.stageLayerBeginSet)
    return llama_model_load_from_file(options.model.c_str(), params);
#ifdef LLAMA_QWEN4_STAGE_EXPERIMENT
  return llama_model_load_qwen4_stage(options.model.c_str(), params,
                                      options.stageLayerBegin, options.stageLayerEnd);
#else
  throw std::runtime_error("stage layer range requires a Qwen4 stage-enabled llama.cpp build");
#endif
}

} // namespace

int
main(int argc, char** argv)
{
  try {
    const auto options = parse(argc, argv);
    const bool captureOracle = !options.oracleDirectory.empty();
    OracleCapture capture(options);
    const BackendLifetime backend;
    // The cache is device-resident: require an actual GPU/IGPU backend, not
    // just a positive -ngl on a CPU-only build (CUDA on the target host).
    if (options.moeCacheMib > 0 && !hasGpuDevice())
      throw std::runtime_error("--moe-cache-mib requires a GPU backend");
    if (options.moeCacheCpuSharePct > 0 && !hasGpuDevice())
      throw std::runtime_error("--moe-cache-cpu-share-pct requires a GPU backend");
    // Mirror llama.cpp's --cpu-moe: every routed expert tensor stays in host
    // memory while the remaining layers follow -ngl.
    const llama_model_tensor_buft_override cpuMoeOverride = {
      "\\.ffn_(up|down|gate|gate_up)_(ch|)exps", ggml_backend_cpu_buffer_type()};
    const llama_model_tensor_buft_override cpuMoeOverrides[] = {
      cpuMoeOverride, {nullptr, nullptr}};
    auto modelParams = llama_model_default_params();
    modelParams.n_gpu_layers = options.gpuLayers;
    ggml_backend_dev_t devices[] = {nullptr, nullptr};
    if (options.serveIncremental) {
      if (options.cudaDevice >= 0) {
        const auto name = "CUDA" + std::to_string(options.cudaDevice);
        for (std::size_t index = 0; index < ggml_backend_dev_count(); ++index) {
          const auto device = ggml_backend_dev_get(index);
          if (ggml_backend_dev_type(device) == GGML_BACKEND_DEVICE_TYPE_GPU &&
              name == ggml_backend_dev_name(device)) {
            devices[0] = device;
            break;
          }
        }
        if (devices[0] == nullptr)
          throw std::runtime_error("requested CUDA device is unavailable");
        modelParams.split_mode = LLAMA_SPLIT_MODE_NONE;
        modelParams.main_gpu = 0;
      }
      modelParams.devices = devices;
    }
    if (options.cpuMoe)
      modelParams.tensor_buft_overrides = cpuMoeOverrides;
    const auto modelOwner = std::unique_ptr<llama_model, decltype(&llama_model_free)>(
      loadRunnerModel(options, modelParams), llama_model_free);
    auto* model = modelOwner.get();
    if (model == nullptr) {
      std::fprintf(stderr, "model load failed\n");
      return 2;
    }
    StageServeConfig stage;
    if (options.stageLayerBeginSet) {
      const auto layerCount = llama_model_n_layer(model);
      if (layerCount <= 0 ||
          options.stageLayerEnd > static_cast<std::uint32_t>(layerCount) ||
          options.stageLayerBegin >= options.stageLayerEnd) {
        throw std::runtime_error("stage layer range exceeds the loaded model");
      }
      const auto residualWidth = llama_model_n_embd_out(model);
      if (residualWidth <= 0)
        throw std::runtime_error("stage residual width is invalid");
      stage.enabled = true;
      stage.receivesResiduals = options.stageLayerBegin > 0;
      stage.returnsResiduals =
        options.stageLayerEnd < static_cast<std::uint32_t>(layerCount);
      stage.residualWidth = static_cast<std::uint32_t>(residualWidth);
    }
    const auto* vocab = llama_model_get_vocab(model);
    const auto eos = llama_vocab_eos(vocab);
    if (captureOracle) {
      char architecture[32] = {};
      if (llama_model_meta_val_str(model, "general.architecture", architecture,
                                  sizeof(architecture)) != 10 ||
          std::string_view(architecture) != "deepseek41" || llama_model_n_layer(model) != 40 ||
          llama_vocab_n_tokens(vocab) != 129280 || eos < 0 || eos >= llama_vocab_n_tokens(vocab)) {
        throw std::runtime_error("oracle expects the DeepSeek41 40-layer text profile");
      }
    }
    const auto modelTrainingContext = llama_model_n_ctx_train(model);
    if (modelTrainingContext > 0 &&
        static_cast<std::uint64_t>(options.context) >
          static_cast<std::uint64_t>(modelTrainingContext))
      throw std::runtime_error("context exceeds model training context");
    auto contextParams = llama_context_default_params();
    contextParams.n_ctx = static_cast<uint32_t>(options.context);
    contextParams.n_batch = static_cast<uint32_t>(options.context);
    contextParams.n_threads = options.threads;
    contextParams.n_threads_batch = options.threads;
    if (options.moeCacheMib > 0) {
      const auto bytes = static_cast<std::uint64_t>(options.moeCacheMib) * 1024U * 1024U;
      if (bytes > std::numeric_limits<std::size_t>::max())
        throw std::runtime_error("moe cache exceeds platform size_t");
      contextParams.moe_cache_size = static_cast<std::size_t>(bytes);
    }
    if (options.moeCacheCpuSharePct > 0)
      applyMoeCacheCpuShare(contextParams, options.moeCacheCpuSharePct);
    if (captureOracle) {
      contextParams.n_ubatch = contextParams.n_batch;
      contextParams.offload_kqv = false;
      contextParams.type_k = GGML_TYPE_F16;
      contextParams.type_v = GGML_TYPE_F16;
      contextParams.cb_eval = OracleCapture::evaluate;
      contextParams.cb_eval_user_data = &capture;
    }
    LlamaContextOwner contextOwner(llama_init_from_model(model, contextParams), llama_free);
    auto* context = contextOwner.get();
    if (context == nullptr) {
      std::fprintf(stderr, "context init failed\n");
      return 2;
    }
    if (options.serve) {
      const auto* vocabForServe = llama_model_get_vocab(model);
      const auto nVocabForServe = llama_vocab_n_tokens(vocabForServe);
      if (options.serveIncremental) {
        serveIncrementally(contextOwner, model, contextParams, options, nVocabForServe, stage,
                           options.reportResidentDeviceMemory ? devices[0] : nullptr);
        return 0;
      }
      std::string line;
      while (std::getline(std::cin, line)) {
        if (line.empty()) continue;
        std::vector<llama_token> requestTokens;
        std::size_t begin = 0;
        while (begin <= line.size()) {
          const auto end = line.find(',', begin);
          const auto part = line.substr(begin,
            end == std::string::npos ? std::string::npos : end - begin);
          if (part.empty())
            throw std::runtime_error("invalid serve token list");
          requestTokens.push_back(static_cast<llama_token>(std::stol(part)));
          if (end == std::string::npos) break;
          begin = end + 1;
        }
        if (requestTokens.empty())
          throw std::runtime_error("empty serve token list");
        llama_memory_clear(llama_get_memory(context), true);
        auto batch = llama_batch_init(static_cast<int32_t>(requestTokens.size()), 0, 1);
        for (std::size_t index = 0; index < requestTokens.size(); ++index) {
          batch.token[index] = requestTokens[index];
          batch.pos[index] = static_cast<llama_pos>(index);
          batch.n_seq_id[index] = 1;
          batch.seq_id[index][0] = 0;
          batch.logits[index] = index + 1 == requestTokens.size();
        }
        batch.n_tokens = static_cast<int32_t>(requestTokens.size());
        const auto status = llama_decode(context, batch);
        llama_batch_free(batch);
        if (status != 0)
          throw std::runtime_error("serve decode failed");
        const auto* logits = llama_get_logits_ith(context, -1);
        if (logits == nullptr)
          throw std::runtime_error("serve logits missing");
        const auto count = static_cast<std::uint32_t>(nVocabForServe);
        std::fwrite(&count, sizeof(count), 1, stdout);
        std::fwrite(logits, sizeof(float), nVocabForServe, stdout);
        std::fflush(stdout);
      }
      return 0;
    }
    std::vector<llama_token> tokens;
    int32_t count = 0;
    if (captureOracle) {
      tokens = options.oracleTokens;
      count = static_cast<int32_t>(tokens.size());
    }
    else if (!options.tokenList.empty()) {
      std::size_t begin = 0;
      while (begin <= options.tokenList.size()) {
        const auto end = options.tokenList.find(',', begin);
        const auto part = options.tokenList.substr(begin,
          end == std::string::npos ? std::string::npos : end - begin);
        if (part.empty())
          throw std::runtime_error("invalid --tokens list");
        tokens.push_back(static_cast<llama_token>(std::stol(part)));
        if (end == std::string::npos) break;
        begin = end + 1;
      }
      count = static_cast<int32_t>(tokens.size());
    } else {
      tokens.resize(static_cast<std::size_t>(options.context));
      count = llama_tokenize(vocab, options.prompt.c_str(),
        static_cast<int32_t>(options.prompt.size()), tokens.data(),
        static_cast<int32_t>(tokens.size()), true, true);
      if (count < 0) {
        tokens.resize(static_cast<std::size_t>(-count));
        count = llama_tokenize(vocab, options.prompt.c_str(),
          static_cast<int32_t>(options.prompt.size()), tokens.data(),
          static_cast<int32_t>(tokens.size()), true, true);
      }
    }
    if (count <= 0 || count > options.context) {
      std::fprintf(stderr, "tokenization failed\n");
      return 2;
    }
    tokens.resize(static_cast<std::size_t>(count));
    const auto nVocab = llama_vocab_n_tokens(vocab);
    if (captureOracle) {
      capture.start();
    }
    std::vector<llama_token> generated;
    int32_t position = 0;
    for (int32_t round = 0; round <= options.maxTokens; ++round) {
      const auto batchSize = round == 0 ? static_cast<int32_t>(tokens.size()) : 1;
      const auto* roundTokens = round == 0 ? tokens.data() : &generated.back();
      if (captureOracle)
        capture.begin(batchSize);
      auto batch = llama_batch_init(batchSize, 0, 1);
      for (int32_t index = 0; index < batchSize; ++index) {
        batch.token[index] = roundTokens[index];
        batch.pos[index] = position++;
        batch.n_seq_id[index] = 1;
        batch.seq_id[index][0] = 0;
        batch.logits[index] = index == batchSize - 1;
      }
      batch.n_tokens = batchSize;
      const auto status = llama_decode(context, batch);
      llama_batch_free(batch);
      if (captureOracle)
        capture.check();
      if (status != 0) {
        std::fprintf(stderr, "decode failed\n");
        return 2;
      }
      const auto* logits = llama_get_logits_ith(context, -1);
      if (logits == nullptr) {
        std::fprintf(stderr, "logits missing\n");
        return 2;
      }
      if (round == 0 && !options.logitsOutput.empty()) {
        std::FILE* output = std::fopen(options.logitsOutput.c_str(), "wb");
        if (output == nullptr)
          throw std::runtime_error("cannot open --logits-out");
        std::fwrite(logits, sizeof(float), static_cast<std::size_t>(nVocab), output);
        std::fclose(output);
      }
      if (round == options.maxTokens)
        break;
      llama_token best = 0;
      for (llama_token token = 1; token < nVocab; ++token)
        if (logits[token] > logits[best]) best = token;
      if (captureOracle)
        capture.writeEpoch(round, best, logits, nVocab);
      generated.push_back(best);
      if (captureOracle ? (best == eos || round + 1 == options.maxTokens)
                        : llama_vocab_is_eog(vocab, best))
        break;
    }
    if (captureOracle) {
      std::ofstream output(options.oracleDirectory / "complete.json");
      output << "{\"promptTokens\":";
      writeArray(output, tokens);
      output << ",\"generatedTokens\":";
      writeArray(output, generated);
      output << ",\"cut\":" << options.oracleCut << ",\"context\":" << options.context
             << ",\"llamaContext\":" << llama_n_ctx(context) << ",\"eosToken\":" << eos
             << ",\"maxNewTokens\":" << options.maxTokens << "}\n";
      output.close();
      if (!output)
        throw std::runtime_error("cannot finalize oracle capture");
    }
    std::string text;
    for (const auto token : generated) text += piece(vocab, token);
    std::string json = "{\"text\":";
    appendJsonString(json, text);
    json += ",\"tokens\":[";
    for (std::size_t index = 0; index < generated.size(); ++index) {
      if (index) json += ',';
      json += std::to_string(generated[index]);
    }
    json += "],\"promptTokens\":" + std::to_string(count) + "}\n";
    std::fwrite(json.data(), 1, json.size(), stdout);
    return 0;
  } catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 2;
  }
}
