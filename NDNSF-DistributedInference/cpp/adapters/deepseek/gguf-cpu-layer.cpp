#include "NDNSF-DistributedInference/cpp/adapters/deepseek/gguf-cpu-layer.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/gguf-cpu-graph.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <stdexcept>

namespace ndnsf::di::deepseek {
namespace {

constexpr std::size_t STREAMS = 4;
constexpr std::size_t MIX_COLS = STREAMS * (STREAMS + 2);

struct Weight
{
  const GgufShardIndex* shard;
  const GgufTensorInfo* tensor;
};

struct Sublayer
{
  Weight projection;
  Weight scale;
  Weight base;
  Weight norm;
};

struct Layer
{
  Sublayer attention;
  Sublayer ffn;
};

struct Mix
{
  std::vector<float> pre;
  std::vector<float> post;
  std::vector<float> comb;
};

std::vector<float>
readWeight(const Weight& weight)
{
  const auto bytes = nativeReadGgufTensorRange(weight.shard->path, *weight.shard,
                                              weight.tensor->name, 0, weight.tensor->dataBytes);
  std::vector<float> output(bytes.size() / sizeof(float));
  std::memcpy(output.data(), bytes.data(), bytes.size());
  if (!std::all_of(output.begin(), output.end(), [](float x) { return std::isfinite(x); }))
    throw std::runtime_error("GGUF_CPU_LAYER_WEIGHT_NUMERICS");
  return output;
}

float
inverseRms(const float* row, std::size_t cols, float epsilon)
{
  // Reproduce ggml_compute_forward_rms_norm_f32's rounding order.
  double sum = 0;
  for (std::size_t i = 0; i < cols; ++i)
    sum += static_cast<double>(row[i] * row[i]);
  const float mean = static_cast<float>(sum / static_cast<double>(cols));
  return 1.0f / std::sqrt(mean + epsilon);
}

void
requireFinite(const std::vector<float>& input, const char* error)
{
  if (!std::all_of(input.begin(), input.end(), [](float x) { return std::isfinite(x); }))
    throw std::runtime_error(error);
}

} // namespace

class GgufCpuDecoderLayer::Impl
{
public:
  Impl(std::shared_ptr<const GgufPipelineMaterials> materials, std::uint64_t maxHostCacheBytes,
       std::uint64_t maxExpertWorkspaceBytes, std::uint64_t maxBoundaryWorkspaceBytes, int threads,
       GgufExpertBackend expertBackend)
    : m_materials(std::move(materials))
    , m_expert(m_materials, maxHostCacheBytes, maxExpertWorkspaceBytes, threads,
               std::move(expertBackend))
    , m_workspace(maxBoundaryWorkspaceBytes)
    , m_threads(threads)
  {
    const auto graph = nativeReadGgufPipelineGraph(*m_materials);
    if (graph.hiddenStreams != STREAMS || graph.rmsEpsilon <= 0 ||
        graph.hyperConnectionEpsilon <= 0 || graph.sinkhornIterations == 0 ||
        graph.sinkhornIterations > 1024) {
      throw std::invalid_argument("GGUF_CPU_LAYER_MHC_CONTRACT");
    }
    m_hidden = graph.hiddenSize;
    m_rms = graph.rmsEpsilon;
    m_epsilon = graph.hyperConnectionEpsilon;
    m_iterations = graph.sinkhornIterations;
    const auto& contract = *m_materials->contract;
    m_first = contract.layerBegin;
    for (const auto layer : graph.engramLayers) {
      if (layer >= contract.layerBegin && layer < contract.layerEnd)
        m_engramLayers.push_back(layer);
    }
    if (!m_engramLayers.empty())
      m_engram = std::make_unique<GgufCpuEngram>(m_materials, m_workspace, threads);
    std::map<std::string, Weight> tensors;
    for (const auto& shard : m_materials->shards) {
      for (const auto& tensor : shard.tensors)
        tensors.emplace(tensor.name, Weight{&shard, &tensor});
    }
    const auto get = [&](const std::string& key, const std::vector<std::uint64_t>& shape) {
      const auto found = tensors.find(key);
      if (found == tensors.end() || found->second.tensor->type != GgufTensorType::F32 ||
          found->second.tensor->shape != shape) {
        throw std::invalid_argument("GGUF_CPU_LAYER_WEIGHT_CONTRACT: " + key);
      }
      return found->second;
    };
    for (auto layer = m_first; layer < contract.layerEnd; ++layer) {
      const auto prefix = "blk." + std::to_string(layer) + ".";
      const auto bind = [&](const std::string& side) {
        const auto sub = prefix + "hc_" + side + "_";
        return Sublayer{get(sub + "fn.weight", {STREAMS * m_hidden, MIX_COLS}),
                        get(sub + "scale.weight", {3}), get(sub + "base.weight", {MIX_COLS}),
                        get(prefix + side + "_norm.weight", {m_hidden})};
      };
      m_layers.push_back({bind("attn"), bind("ffn")});
    }
  }

  GgufDecoderLayerState
  run(std::uint64_t layer, const GgufDecoderLayerState& input, GgufExpertTier tier,
      const Attention& attention, const std::function<void()>& requireActive,
      const GgufTextTokenChunk* chunk, const NativeTensorObserver& observeTensor,
      NativeWorkStatistics* statistics)
  {
    const auto active = [&] {
      if (requireActive)
        requireActive();
    };
    active();
    std::unique_lock<std::mutex> lock(m_execution, std::try_to_lock);
    if (!lock.owns_lock())
      throw std::runtime_error("GGUF_CPU_LAYER_BUSY");
    const auto stride = m_hidden * STREAMS;
    if (layer < m_first || layer - m_first >= m_layers.size() || !attention ||
        input.hidden.empty() || input.hidden.size() % stride != 0 ||
        (tier != GgufExpertTier::HOST && tier != GgufExpertTier::NVME)) {
      throw std::invalid_argument("GGUF_CPU_LAYER_INPUT");
    }
    const auto tokens = input.hidden.size() / stride;
    if (input.preMix.size() != (layer == 0 ? 0 : tokens * STREAMS))
      throw std::invalid_argument("GGUF_CPU_LAYER_PRE_MIX");
    const bool usesEngram = std::binary_search(m_engramLayers.begin(), m_engramLayers.end(), layer);
    if (usesEngram && (!chunk || chunk->tokens.size() != tokens))
      throw std::invalid_argument("GGUF_CPU_LAYER_ENGRAM_TOKENS");
    const auto& weights = m_layers[layer - m_first];
    // Two expanded hidden tensors, four collapsed tensors, two sets of mixes,
    // plus the largest verified weight read and its materialized FP32 copy.
    const auto expandedTensors = usesEngram ? 3 : 2;
    const auto bytesPerToken =
      (expandedTensors * stride + 4 * m_hidden + 2 * MIX_COLS + stride + MIX_COLS +
       STREAMS * STREAMS) * sizeof(float);
    const auto readBytes = (2 * MIX_COLS * stride + MIX_COLS + 3) * sizeof(float) + (1U << 20);
    if (m_workspace < readBytes || tokens > (m_workspace - readBytes) / bytesPerToken ||
        tokens > std::numeric_limits<std::size_t>::max() / bytesPerToken) {
      throw std::runtime_error("GGUF_CPU_LAYER_WORKSPACE");
    }
    requireFinite(input.hidden, "GGUF_CPU_LAYER_INPUT_NUMERICS");
    requireFinite(input.preMix, "GGUF_CPU_LAYER_INPUT_NUMERICS");

    auto augmented = usesEngram ? m_engram->run(layer, input.hidden, *chunk, requireActive,
                                               observeTensor)
                                : std::vector<float>{};
    const auto& layerInput = usesEngram ? augmented : input.hidden;
    const auto attnMix = mix(layerInput, weights.attention, active);
    const auto attnInput = collapseAndNormalize(layerInput, input.preMix, weights.attention,
                                                 active, observeTensor,
                                                 "hc_attn_pre-" + std::to_string(layer));
    auto attnOutput = attention(attnInput);
    active();
    if (attnOutput.size() != attnInput.size())
      throw std::invalid_argument("GGUF_CPU_LAYER_ATTENTION_SHAPE");
    requireFinite(attnOutput, "GGUF_CPU_LAYER_ATTENTION_NUMERICS");
    const auto transformed = expand(layerInput, attnOutput, attnMix, active);
    auto ffnMix = mix(transformed, weights.ffn, active);
    const auto ffnInput = collapseAndNormalize(transformed, attnMix.pre, weights.ffn, active,
                                                observeTensor,
                                                "hc_ffn_pre-" + std::to_string(layer));
    if (observeTensor)
      observeGgufTensor(observeTensor, "ffn_norm-" + std::to_string(layer),
                        {tokens, m_hidden}, ffnInput);
    const auto ffnOutput = m_expert.runMoe(layer, ffnInput, tier, requireActive, observeTensor,
                                           statistics);
    auto hidden = expand(transformed, ffnOutput.output, ffnMix, active);
    active();
    return {std::move(hidden), std::move(ffnMix.pre)};
  }

private:
  Mix
  mix(const std::vector<float>& hidden, const Sublayer& weights,
      const std::function<void()>& active) const
  {
    active();
    const auto projection = readWeight(weights.projection);
    const auto scale = readWeight(weights.scale);
    const auto base = readWeight(weights.base);
    const auto stride = m_hidden * STREAMS;
    const auto tokens = hidden.size() / stride;
    Mix result{std::vector<float>(tokens * STREAMS), std::vector<float>(tokens * STREAMS),
               std::vector<float>(tokens * STREAMS * STREAMS)};
    // Use the same ggml kernels as the reference graph for the mHC parameter
    // computation: rms_norm -> mul_mat -> affine/sigmoid -> dsv4_hc_comb.
    constexpr int GRAPH_NODES = 16;
    const auto graphBytes = ggml_tensor_overhead() * GRAPH_NODES +
                            ggml_graph_overhead_custom(GRAPH_NODES, false);
    std::unique_ptr<ggml_context, decltype(&ggml_free)> context(
      ggml_init({graphBytes, nullptr, true}), ggml_free);
    if (!context)
      throw std::runtime_error("GGUF_CPU_LAYER_MHC_GRAPH");
    std::vector<float> flatNormData(tokens * stride);
    std::vector<float> mixData(tokens * MIX_COLS);
    std::vector<float> combData(tokens * STREAMS * STREAMS);
    auto* flat = ggml_new_tensor_2d(context.get(), GGML_TYPE_F32, stride, tokens);
    auto* projectionT = ggml_new_tensor_2d(context.get(), GGML_TYPE_F32, stride, MIX_COLS);
    auto* scaleT = ggml_new_tensor_1d(context.get(), GGML_TYPE_F32, 3);
    auto* baseT = ggml_new_tensor_1d(context.get(), GGML_TYPE_F32, MIX_COLS);
    flat->data = const_cast<float*>(hidden.data());
    projectionT->data = const_cast<float*>(projection.data());
    scaleT->data = const_cast<float*>(scale.data());
    baseT->data = const_cast<float*>(base.data());
    auto* flatNorm = ggml_rms_norm(context.get(), flat, m_rms);
    flatNorm->data = flatNormData.data();
    auto* mixes = ggml_mul_mat(context.get(), projectionT, flatNorm);
    mixes->data = mixData.data();
    auto* combT = ggml_dsv4_hc_comb(context.get(), mixes, scaleT, baseT, m_epsilon,
                                    static_cast<std::int32_t>(m_iterations));
    combT->data = combData.data();
    auto* graph = ggml_new_graph_custom(context.get(), GRAPH_NODES, false);
    ggml_build_forward_expand(graph, combT);
    auto plan = ggml_graph_plan(graph, m_threads, nullptr);
    if (computeGgufCpuGraph(graph, plan, active) != GGML_STATUS_SUCCESS)
      throw std::runtime_error("GGUF_CPU_LAYER_MHC_COMPUTE");
    const auto sigmoid = [](float value) {
      return 1.0f / (1.0f + std::exp(-value));
    };
    for (std::size_t token = 0; token < tokens; ++token) {
      for (std::size_t col = 0; col < MIX_COLS; ++col) {
        const auto group = std::min(col / STREAMS, std::size_t{2});
        const auto value = mixData[token * MIX_COLS + col] * scale[group] + base[col];
        if (!std::isfinite(value))
          throw std::runtime_error("GGUF_CPU_LAYER_MHC_NUMERICS");
        if (col < STREAMS)
          result.pre[token * STREAMS + col] = sigmoid(value) + m_epsilon;
        else if (col < 2 * STREAMS)
          result.post[token * STREAMS + col - STREAMS] = 2.0f * sigmoid(value);
      }
    }
    std::copy(combData.begin(), combData.end(), result.comb.begin());
    return result;
  }

  std::vector<float>
  collapseAndNormalize(const std::vector<float>& hidden, const std::vector<float>& pre,
                       const Sublayer& weights, const std::function<void()>& active,
                       const NativeTensorObserver& observer, const std::string& name) const
  {
    active();
    const auto norm = readWeight(weights.norm);
    const auto tokens = hidden.size() / (m_hidden * STREAMS);
    std::vector<float> output(tokens * m_hidden);
    for (std::size_t token = 0; token < tokens; ++token) {
      active();
      auto* row = output.data() + token * m_hidden;
      const auto* source = hidden.data() + token * STREAMS * m_hidden;
      if (pre.empty()) {
        std::copy_n(source, m_hidden, row);
      }
      else {
        for (std::size_t col = 0; col < m_hidden; ++col) {
          row[col] = source[col] * pre[token * STREAMS];
          for (std::size_t stream = 1; stream < STREAMS; ++stream)
            row[col] += source[stream * m_hidden + col] * pre[token * STREAMS + stream];
        }
      }
    }
    if (observer && layer0Capture(name))
      observeGgufTensor(observer, name, {tokens, m_hidden}, output);
    for (std::size_t token = 0; token < tokens; ++token) {
      auto* row = output.data() + token * m_hidden;
      const auto inv = inverseRms(row, m_hidden, m_rms);
      for (std::size_t col = 0; col < m_hidden; ++col)
        row[col] = row[col] * inv * norm[col];
    }
    requireFinite(output, "GGUF_CPU_LAYER_NORM_NUMERICS");
    return output;
  }

  static bool layer0Capture(const std::string& name)
  {
    return name.find("-0") != std::string::npos;
  }

  std::vector<float>
  expand(const std::vector<float>& residual, const std::vector<float>& output,
         const Mix& mix, const std::function<void()>& active) const
  {
    std::vector<float> hidden(residual.size());
    for (std::size_t token = 0; token < output.size() / m_hidden; ++token) {
      active();
      const auto* comb = mix.comb.data() + token * STREAMS * STREAMS;
      const auto* source = residual.data() + token * STREAMS * m_hidden;
      auto* target = hidden.data() + token * STREAMS * m_hidden;
      for (std::size_t dst = 0; dst < STREAMS; ++dst) {
        const auto post = mix.post[token * STREAMS + dst];
        for (std::size_t col = 0; col < m_hidden; ++col) {
          auto value = output[token * m_hidden + col] * post;
          for (std::size_t src = 0; src < STREAMS; ++src)
            value += source[src * m_hidden + col] * comb[src * STREAMS + dst];
          target[dst * m_hidden + col] = value;
        }
      }
    }
    requireFinite(hidden, "GGUF_CPU_LAYER_EXPAND_NUMERICS");
    return hidden;
  }

  std::shared_ptr<const GgufPipelineMaterials> m_materials;
  GgufCpuExpert m_expert;
  std::uint64_t m_workspace;
  int m_threads = 1;
  std::size_t m_hidden = 0;
  std::uint64_t m_first = 0;
  float m_rms = 0;
  float m_epsilon = 0;
  std::uint32_t m_iterations = 0;
  std::vector<Layer> m_layers;
  std::vector<std::uint32_t> m_engramLayers;
  std::unique_ptr<GgufCpuEngram> m_engram;
  std::mutex m_execution;
};

GgufCpuDecoderLayer::GgufCpuDecoderLayer(std::shared_ptr<const GgufPipelineMaterials> materials,
                                       std::uint64_t maxHostCacheBytes,
                                       std::uint64_t maxExpertWorkspaceBytes,
                                       std::uint64_t maxBoundaryWorkspaceBytes, int threads,
                                       GgufExpertBackend expertBackend)
  : m_impl(std::make_unique<Impl>(std::move(materials), maxHostCacheBytes, maxExpertWorkspaceBytes,
                                 maxBoundaryWorkspaceBytes, threads, std::move(expertBackend)))
{
}

GgufCpuDecoderLayer::~GgufCpuDecoderLayer() = default;

GgufDecoderLayerState
GgufCpuDecoderLayer::run(std::uint64_t layer, const GgufDecoderLayerState& input,
                         GgufExpertTier tier, const Attention& attention,
                         const std::function<void()>& requireActive, const GgufTextTokenChunk* chunk,
                         const NativeTensorObserver& observeTensor,
                         NativeWorkStatistics* statistics)
{
  return m_impl->run(layer, input, tier, attention, requireActive, chunk, observeTensor, statistics);
}

} // namespace ndnsf::di::deepseek
