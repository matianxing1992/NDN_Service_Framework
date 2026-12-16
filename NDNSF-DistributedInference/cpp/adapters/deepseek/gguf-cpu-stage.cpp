#include "gguf-cpu-stage.hpp"
#include "gguf-cpu-graph.hpp"
#include "gguf-cpu-kv-compressor.hpp"
#include "gguf-cpu-swa.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <stdexcept>

namespace ndnsf::di::deepseek {
namespace {

constexpr char SCOPE[] = "GGUF_CPU_STAGE_EDGE";
constexpr int GRAPH_NODES = 16;

struct Weight
{
  const GgufShardIndex* shard;
  const GgufTensorInfo* tensor;

  std::vector<std::uint8_t>
  read(std::uint64_t offset, std::uint64_t bytes) const
  {
    return nativeReadGgufTensorRange(shard->path, *shard, tensor->name, offset, bytes);
  }
};

struct LayerState
{
  GgufSwaState window;
  GgufKvCompressorState compressor;
  std::vector<std::uint16_t> completedRows;
};

ggml_type
edgeType(const Weight& weight)
{
  if (weight.tensor->type == GgufTensorType::F32)
    return GGML_TYPE_F32;
  if (weight.tensor->type == GgufTensorType::Q5_K)
    return GGML_TYPE_Q5_K;
  if (weight.tensor->type == GgufTensorType::Q6_K)
    return GGML_TYPE_Q6_K;
  if (weight.tensor->type == GgufTensorType::Q8_0)
    return GGML_TYPE_Q8_0;
  throw std::invalid_argument("GGUF_CPU_STAGE_EDGE_TYPE: " + weight.tensor->name);
}

bool
finite(float value)
{
  return std::isfinite(value);
}

} // namespace

class GgufCpuStage::Impl
{
public:
  Impl(std::shared_ptr<const GgufPipelineMaterials> materials, GgufCpuStageLimits limits,
       GgufExpertBackend expertBackend)
    : m_materials(std::move(materials)), m_limits(limits)
  {
    if (!m_materials || !m_materials->contract || !limits.contextTokens || !limits.stateBytes ||
        limits.threads < 1 || limits.threads > GGML_MAX_N_THREADS ||
        (limits.expertTier != GgufExpertTier::HOST && limits.expertTier != GgufExpertTier::NVME)) {
      throw std::invalid_argument("GGUF_CPU_STAGE_CONFIGURATION");
    }
    m_graph = nativeReadGgufPipelineGraph(*m_materials);
    const auto& role = *m_materials->contract;
    m_first = role.layerBegin;
    const auto layerCount = role.layerEnd - role.layerBegin;
    const auto& attention = m_graph.windowAttention;
    if (limits.contextTokens > m_graph.maxContextTokens || !attention.window ||
        m_graph.hiddenStreams != 4 || m_graph.hiddenSize == 0 || m_graph.hiddenSize > 65536 ||
        attention.keyWidth == 0 || attention.keyWidth > 1024 ||
        m_graph.compressedAttention.indexWidth > 1024) {
      throw std::invalid_argument("GGUF_CPU_STAGE_METADATA");
    }
    const bool compressed = std::any_of(m_graph.layers.begin() + m_first,
      m_graph.layers.begin() + role.layerEnd, [](const auto& layer) { return layer.compressRatio; });
    if (compressed && (!limits.indexWorkspaceBytes || !limits.compressorWorkspaceBytes))
      throw std::invalid_argument("GGUF_CPU_STAGE_COMPRESSED_LIMITS");

    const bool ownsEngram = std::any_of(m_graph.engramLayers.begin(), m_graph.engramLayers.end(),
      [&](auto layer) { return layer >= role.layerBegin && layer < role.layerEnd; });
    if (ownsEngram) {
      for (const auto& shard : m_materials->shards) {
        if (shard.metadata.count("deepseek41.block_count"))
          m_historyLength = nativeReadGgufEngramIndex(shard).historyLength();
      }
    }

    // Reserve the completed prefixes once. Speculative appends require no duplicate prefix.
    auto budget = limits.stateBytes;
    const auto charge = [&](std::uint64_t bytes) {
      if (bytes > budget)
        throw std::runtime_error("GGUF_CPU_STAGE_STATE_BUDGET");
      budget -= bytes;
    };
    const auto rawRows = std::min(limits.contextTokens, attention.window - 1);
    charge(layerCount * rawRows * attention.keyWidth * sizeof(std::uint16_t) * 2);
    charge(m_historyLength * sizeof(std::uint32_t) * 2);
    const auto rowWidth = attention.keyWidth + m_graph.compressedAttention.indexWidth;
    std::vector<std::size_t> capacities(layerCount, 0);
    for (std::size_t i = 0; i < layerCount; ++i) {
      const auto layer = m_first + i;
      const auto& facts = m_graph.layers[layer];
      if (facts.kvSource == layer) {
        const auto capacity = std::uint64_t{limits.contextTokens / facts.compressRatio} * rowWidth;
        if (capacity > std::numeric_limits<std::size_t>::max())
          throw std::runtime_error("GGUF_CPU_STAGE_STATE_BUDGET");
        charge(capacity * sizeof(std::uint16_t));
        if (facts.compressRatio == 2)
          charge(attention.keyWidth * sizeof(float) * 4);
        capacities[i] = capacity;
      }
    }
    m_layers.resize(layerCount);
    for (std::size_t i = 0; i < layerCount; ++i)
      m_layers[i].completedRows.reserve(capacities[i]);

    if (m_first == 0 || role.layerEnd == m_graph.layers.size()) {
      if (!limits.edgeWorkspaceBytes)
        throw std::invalid_argument("GGUF_CPU_STAGE_EDGE_LIMIT");
      if (m_first == 0)
        m_embedding = bindEdge("token_embd.weight", false);
      if (role.layerEnd == m_graph.layers.size()) {
        m_head = bindEdge("output.weight", false);
        m_headNorm = bindEdge("output_norm.weight", true);
      }
      if (m_embedding && m_head && m_embedding->tensor->shape != m_head->tensor->shape)
        throw std::invalid_argument("GGUF_CPU_STAGE_VOCABULARY");
    }
    m_decoder = std::make_unique<GgufCpuDecoderLayer>(m_materials, limits.hostExpertCacheBytes,
      limits.expertWorkspaceBytes, limits.layerWorkspaceBytes, limits.threads,
      std::move(expertBackend));
    m_attention = std::make_unique<GgufCpuSwa>(m_materials, limits.attentionWorkspaceBytes,
      limits.threads, compressed ? limits.indexWorkspaceBytes : 0);
    if (compressed) {
      m_compressor = std::make_unique<GgufCpuKvCompressor>(m_materials,
        limits.compressorWorkspaceBytes, limits.threads);
    }
  }

  GgufCpuStageResult
  run(std::uint64_t begin, const std::vector<std::uint32_t>& tokens, GgufDecoderLayerState hidden,
      const std::function<void()>& requireActive,
      const std::function<void(const GgufCpuStageResult&)>& prepareOutput,
      const NativeTensorObserver& observeTensor, NativeWorkStatistics* statistics)
  {
    const auto active = [&] {
      if (requireActive)
        requireActive();
    };
    active();
    std::unique_lock<std::mutex> lock(m_execution, std::try_to_lock);
    if (!lock.owns_lock())
      throw std::runtime_error("GGUF_CPU_STAGE_BUSY");
    if (begin != m_next || tokens.empty() || tokens.size() > m_limits.contextTokens - m_next)
      throw std::invalid_argument("GGUF_CPU_STAGE_POSITION");
    if (m_embedding) {
      if (!hidden.hidden.empty() || !hidden.preMix.empty())
        throw std::invalid_argument("GGUF_CPU_STAGE_EMBEDDING_BOUNDARY");
      hidden.hidden = embed(tokens, requireActive);
    }
    else if (hidden.hidden.size() != tokens.size() * std::uint64_t{m_graph.hiddenSize} * 4 ||
             hidden.preMix.size() != tokens.size() * std::uint64_t{4}) {
      throw std::invalid_argument("GGUF_CPU_STAGE_BOUNDARY");
    }
    if (m_head && std::any_of(tokens.begin(), tokens.end(), [&](auto id) {
          return id >= m_head->tensor->shape[1];
        })) {
      throw std::invalid_argument("GGUF_CPU_STAGE_TOKEN");
    }

    const GgufTextTokenChunk chunk{begin, tokens, m_history};
    std::vector<std::size_t> priorRows;
    for (const auto& layer : m_layers)
      priorRows.push_back(layer.completedRows.size());
    std::vector<GgufSwaState> windows(m_layers.size());
    std::vector<GgufKvCompressorState> compressors(m_layers.size());
    std::vector<std::optional<GgufIndexSelection>> indexes(m_layers.size());
    try {
      for (std::size_t i = 0; i < m_layers.size(); ++i) {
        active();
        const auto layer = m_first + i;
        const auto& facts = m_graph.layers[layer];
        const auto runAttention = [&](const std::vector<float>& input) {
          std::optional<GgufCompressedAttentionChunk> compressed;
          if (facts.kvSource) {
            auto& owner = m_layers.at(*facts.kvSource - m_first);
            if (*facts.kvSource == layer) {
              auto delta = m_compressor->run(layer, begin, input, owner.compressor, requireActive);
              auto& rows = owner.completedRows;
              if (delta.firstRow != rows.size() / delta.rowWidth ||
                  delta.rows.size() > rows.capacity() - rows.size()) {
                throw std::runtime_error("GGUF_CPU_STAGE_COMPRESSED_APPEND");
              }
              rows.insert(rows.end(), delta.rows.begin(), delta.rows.end());
              compressors[i] = std::move(delta.nextState);
            }
            const auto source = facts.indexSource == layer ? facts.candidateSource : facts.indexSource;
            const GgufIndexSelection* incoming = nullptr;
            if (source) {
              const auto& index = indexes.at(*source - m_first);
              if (!index)
                throw std::runtime_error("GGUF_CPU_STAGE_INDEX_ORDER");
              incoming = &*index;
            }
            compressed.emplace(GgufCompressedAttentionChunk{*facts.kvSource, owner.completedRows,
                                                            incoming});
          }
          auto result = m_attention->run(layer, begin, input, m_layers[i].window, requireActive,
                                          compressed ? &*compressed : nullptr);
          windows[i] = std::move(result.nextState);
          indexes[i] = std::move(result.indexSelection);
          return std::move(result.output);
        };
        hidden = m_decoder->run(layer, hidden, m_limits.expertTier, runAttention,
                                requireActive, &chunk, observeTensor, statistics);
      }
      GgufCpuStageResult result;
      if (m_head)
        result.logits = projectHead(hidden, tokens.size(), requireActive);
      else
        result.boundary = std::move(hidden);

      std::vector<std::uint32_t> tail;
      const auto freshCount = std::min(tokens.size(), m_historyLength);
      const auto olderCount = std::min(m_history.size(), m_historyLength - freshCount);
      tail.reserve(freshCount + olderCount);
      tail.insert(tail.end(), m_history.end() - olderCount, m_history.end());
      tail.insert(tail.end(), tokens.end() - freshCount, tokens.end());
      if (prepareOutput)
        prepareOutput(result);
      active();
      for (std::size_t i = 0; i < m_layers.size(); ++i) {
        m_layers[i].window = std::move(windows[i]);
        if (m_graph.layers[m_first + i].kvSource == m_first + i)
          m_layers[i].compressor = std::move(compressors[i]);
      }
      m_history = std::move(tail);
      m_next += tokens.size();
      return result;
    }
    catch (...) {
      for (std::size_t i = 0; i < m_layers.size(); ++i)
        m_layers[i].completedRows.resize(priorRows[i]);
      throw;
    }
  }

private:
  Weight
  bindEdge(const char* name, bool norm) const
  {
    for (const auto& shard : m_materials->shards) {
      for (const auto& tensor : shard.tensors) {
        if (tensor.name != name)
          continue;
        const Weight weight{&shard, &tensor};
        const auto type = edgeType(weight);
        if (tensor.shape.size() != (norm ? 1 : 2) || tensor.shape.front() != m_graph.hiddenSize ||
            (norm && type != GGML_TYPE_F32) || m_graph.hiddenSize % ggml_blck_size(type) != 0 ||
            (!norm && tensor.shape[1] > std::numeric_limits<std::int32_t>::max())) {
          throw std::invalid_argument(std::string("GGUF_CPU_STAGE_EDGE_GEOMETRY: ") + name);
        }
        return weight;
      }
    }
    throw std::invalid_argument(std::string("GGUF_CPU_STAGE_EDGE_MISSING: ") + name);
  }

  std::vector<float>
  embed(const std::vector<std::uint32_t>& tokens, const std::function<void()>& active) const
  {
    const auto& weight = *m_embedding;
    const auto type = edgeType(weight);
    const auto width = m_graph.hiddenSize;
    const auto rowBytes = ggml_row_size(type, width);
    const auto stride = std::uint64_t{width} * 4;
    const auto scratch = (1U << 20) * std::uint64_t{2} + rowBytes;
    if (scratch > m_limits.edgeWorkspaceBytes ||
        tokens.size() > (m_limits.edgeWorkspaceBytes - scratch) / (stride * sizeof(float))) {
      throw std::runtime_error("GGUF_CPU_STAGE_EDGE_WORKSPACE");
    }
    if (std::any_of(tokens.begin(), tokens.end(), [&](auto id) {
          return id >= weight.tensor->shape[1];
        })) {
      throw std::invalid_argument("GGUF_CPU_STAGE_TOKEN");
    }
    std::vector<float> hidden(tokens.size() * stride);
    for (std::size_t t = 0; t < tokens.size(); ++t) {
      if (active)
        active();
      const auto packed = weight.read(tokens[t] * rowBytes, rowBytes);
      auto* row = hidden.data() + t * stride;
      if (type == GGML_TYPE_F32)
        std::memcpy(row, packed.data(), rowBytes);
      else
        ggml_get_type_traits(type)->to_float(packed.data(), row, width);
      if (!std::all_of(row, row + width, finite))
        throw std::runtime_error("GGUF_CPU_STAGE_EDGE_NUMERICS");
      for (std::size_t stream = 1; stream < 4; ++stream)
        std::copy_n(row, width, row + stream * width);
    }
    return hidden;
  }

  std::vector<float>
  projectHead(const GgufDecoderLayerState& hidden, std::size_t tokens,
              const std::function<void()>& active) const
  {
    const auto width = m_graph.hiddenSize;
    const auto& weight = *m_head;
    const auto vocab = weight.tensor->shape[1];
    auto available = m_limits.edgeWorkspaceBytes;
    const auto charge = [&](std::uint64_t bytes) {
      if (bytes > available)
        throw std::runtime_error("GGUF_CPU_STAGE_EDGE_WORKSPACE");
      available -= bytes;
    };
    charge(weight.tensor->dataBytes);
    charge(m_headNorm->tensor->dataBytes);
    charge((1U << 20) * std::uint64_t{2});
    if (tokens > available / ((vocab + width) * sizeof(float)))
      throw std::runtime_error("GGUF_CPU_STAGE_EDGE_WORKSPACE");
    charge(tokens * (vocab + width) * sizeof(float));
    const auto metaBytes = ggml_tensor_overhead() * GRAPH_NODES +
                           ggml_graph_overhead_custom(GRAPH_NODES, false);
    charge(metaBytes);
    std::unique_ptr<ggml_context, decltype(&ggml_free)> ctx(
      ggml_init({metaBytes, nullptr, true}), ggml_free);
    if (!ctx)
      throw std::runtime_error("GGUF_CPU_STAGE_EDGE_GRAPH_ALLOC");
    if (active)
      active();
    auto packed = weight.read(0, weight.tensor->dataBytes);
    if (active)
      active();
    auto scale = m_headNorm->read(0, m_headNorm->tensor->dataBytes);
    std::vector<float> collapsed(tokens * width);
    for (std::size_t t = 0; t < tokens; ++t) {
      if (active)
        active();
      for (std::size_t stream = 0; stream < 4; ++stream) {
        const auto factor = hidden.preMix[t * 4 + stream];
        const auto* input = hidden.hidden.data() + (t * 4 + stream) * width;
        auto* output = collapsed.data() + t * width;
        for (std::size_t i = 0; i < width; ++i)
          output[i] += input[i] * factor;
      }
    }
    auto* input = ggml_new_tensor_2d(ctx.get(), GGML_TYPE_F32, width, tokens);
    auto* norm = ggml_new_tensor_1d(ctx.get(), GGML_TYPE_F32, width);
    auto* matrix = ggml_new_tensor_2d(ctx.get(), edgeType(weight), width, vocab);
    if (ggml_nbytes(matrix) != packed.size() || ggml_nbytes(norm) != scale.size())
      throw std::runtime_error("GGUF_CPU_STAGE_EDGE_BYTES");
    input->data = collapsed.data();
    norm->data = scale.data();
    matrix->data = packed.data();
    auto* normalized = ggml_mul(ctx.get(), ggml_rms_norm(ctx.get(), input, m_graph.rmsEpsilon), norm);
    auto* output = ggml_mul_mat(ctx.get(), matrix, normalized);
    ggml_set_output(output);
    auto* graph = ggml_new_graph_custom(ctx.get(), GRAPH_NODES, false);
    ggml_build_forward_expand(graph, output);
    const auto storage = computeGgufCpuAllocatedGraph(graph, m_limits.threads, available, active,
                                                     SCOPE);
    const auto* data = static_cast<const float*>(output->data);
    const auto* end = data + tokens * vocab;
    if (!std::all_of(data, end, finite))
      throw std::runtime_error("GGUF_CPU_STAGE_EDGE_NUMERICS");
    return {data, end};
  }

  std::shared_ptr<const GgufPipelineMaterials> m_materials;
  const GgufCpuStageLimits m_limits;
  GgufPipelineGraph m_graph;
  std::uint64_t m_first = 0;
  std::uint64_t m_next = 0;
  std::size_t m_historyLength = 0;
  std::vector<std::uint32_t> m_history;
  std::vector<LayerState> m_layers;
  std::optional<Weight> m_embedding;
  std::optional<Weight> m_head;
  std::optional<Weight> m_headNorm;
  std::unique_ptr<GgufCpuDecoderLayer> m_decoder;
  std::unique_ptr<GgufCpuSwa> m_attention;
  std::unique_ptr<GgufCpuKvCompressor> m_compressor;
  std::mutex m_execution;
};

GgufCpuStage::GgufCpuStage(std::shared_ptr<const GgufPipelineMaterials> materials,
                           GgufCpuStageLimits limits, GgufExpertBackend expertBackend)
  : m_impl(std::make_unique<Impl>(std::move(materials), limits, std::move(expertBackend)))
{
}

GgufCpuStage::~GgufCpuStage() = default;

GgufCpuStageResult
GgufCpuStage::run(std::uint64_t beginPosition, const std::vector<std::uint32_t>& tokens,
                  GgufDecoderLayerState boundary, const std::function<void()>& requireActive,
                  const std::function<void(const GgufCpuStageResult&)>& prepareOutput,
                  const NativeTensorObserver& observeTensor, NativeWorkStatistics* statistics)
{
  return m_impl->run(beginPosition, tokens, std::move(boundary), requireActive, prepareOutput,
                     observeTensor, statistics);
}

} // namespace ndnsf::di::deepseek
