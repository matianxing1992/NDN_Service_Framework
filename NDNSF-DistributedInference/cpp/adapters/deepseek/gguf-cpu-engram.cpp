#include "NDNSF-DistributedInference/cpp/adapters/deepseek/gguf-cpu-engram.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/gguf-cpu-graph.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <stdexcept>

namespace ndnsf::di::deepseek {
namespace {

constexpr std::uint64_t STREAMS = 4;
constexpr std::size_t GRAPH_NODES = 8;

struct Weight
{
  const GgufShardIndex* shard;
  const GgufTensorInfo* tensor;

  std::vector<std::uint8_t>
  read() const
  {
    return nativeReadGgufTensorRange(shard->path, *shard, tensor->name, 0, tensor->dataBytes);
  }
};

struct Layer
{
  Weight projection;
  Weight gate;
};

ggml_type
projectionType(GgufTensorType type)
{
  switch (type) {
    case GgufTensorType::Q5_K: return GGML_TYPE_Q5_K;
    case GgufTensorType::Q6_K: return GGML_TYPE_Q6_K;
    case GgufTensorType::F32: return GGML_TYPE_F32;
    default: throw std::invalid_argument("GGUF_CPU_ENGRAM_PROJECTION_TYPE");
  }
}

// Match ggml_compute_forward_rms_norm_f32's float rounding order.
float
rmsScale(const float* row, std::size_t cols, float epsilon)
{
  double sum = 0;
  for (std::size_t i = 0; i < cols; ++i)
    sum += static_cast<double>(row[i] * row[i]);
  const float mean = static_cast<float>(sum / static_cast<double>(cols));
  return 1.0f / std::sqrt(mean + epsilon);
}

} // namespace

class GgufCpuEngram::Impl
{
public:
  Impl(std::shared_ptr<const GgufPipelineMaterials> materials, std::uint64_t maxWorkspaceBytes,
       int threads)
    : m_materials(std::move(materials))
    , m_workspace(maxWorkspaceBytes)
    , m_threads(threads)
  {
    if (!m_materials || m_workspace == 0 || threads < 1 || threads > GGML_MAX_N_THREADS)
      throw std::invalid_argument("GGUF_CPU_ENGRAM_CONFIGURATION");
    if (!m_materials->contract || m_materials->contract->ggufMaterialIndexDigest.empty() ||
        m_materials->contract->adapterId != "deepseek-v41") {
      throw std::invalid_argument("GGUF_CPU_ENGRAM_ROLE");
    }
    const auto graph = nativeReadGgufPipelineGraph(*m_materials);
    if (graph.hiddenStreams != STREAMS || graph.rmsEpsilon <= 0 || graph.engramLayers.empty() ||
        graph.hiddenSize > std::numeric_limits<int>::max() / (STREAMS + 1)) {
      throw std::invalid_argument("GGUF_CPU_ENGRAM_GRAPH");
    }
    m_hidden = graph.hiddenSize;
    m_rms = graph.rmsEpsilon;
    m_context = graph.maxContextTokens;
    std::map<std::string, Weight> tensors;
    for (const auto& shard : m_materials->shards) {
      if (shard.blockDigests.empty())
        throw std::invalid_argument("GGUF_CPU_ENGRAM_UNVERIFIED_SHARD");
      if (shard.metadata.count("deepseek41.block_count"))
        m_index = nativeReadGgufEngramIndex(shard);
      for (const auto& tensor : shard.tensors) {
        if (!tensors.emplace(tensor.name, Weight{&shard, &tensor}).second)
          throw std::invalid_argument("GGUF_CPU_ENGRAM_DUPLICATE_TENSOR");
      }
    }
    auto table = tensors.find(GGUF_ENGRAM_TABLE);
    if (!m_index || m_index->layers() != graph.engramLayers || table == tensors.end() ||
        table->second.tensor->type != GgufTensorType::IQ4_NL ||
        table->second.tensor->shape != std::vector<std::uint64_t>{
          m_index->rowWidth(), m_index->requiredTableRows()}) {
      throw std::invalid_argument("GGUF_CPU_ENGRAM_TABLE_CONTRACT");
    }
    m_table = table->second.shard;
    m_columns = m_index->rowsPerToken() * m_index->rowWidth();
    if (m_columns == 0 || m_columns > std::numeric_limits<int>::max())
      throw std::invalid_argument("GGUF_CPU_ENGRAM_ROWS_CONTRACT");
    const auto& role = *m_materials->contract;
    const auto get = [&](const std::string& key, const std::vector<std::uint64_t>& shape) {
      const auto found = tensors.find(key);
      if (found == tensors.end() || found->second.tensor->shape != shape)
        throw std::invalid_argument("GGUF_CPU_ENGRAM_WEIGHT_CONTRACT: " + key);
      return found->second;
    };
    for (const auto layer : graph.engramLayers) {
      if (layer < role.layerBegin || layer >= role.layerEnd)
        continue;
      const auto prefix = "blk." + std::to_string(layer) + ".engram_";
      const auto projection = get(prefix + "kv.weight", {m_columns, m_hidden * (STREAMS + 1)});
      const auto gate = get(prefix + "gate.weight", {m_hidden, STREAMS});
      const auto type = projectionType(projection.tensor->type);
      if (m_columns % ggml_blck_size(type) != 0 ||
          ggml_type_size(type) != nativeGgufTypeBlockBytes(projection.tensor->type) ||
          gate.tensor->type != GgufTensorType::F32) {
        throw std::invalid_argument("GGUF_CPU_ENGRAM_WEIGHT_TYPE");
      }
      m_layers.emplace(layer, Layer{projection, gate});
    }
    if (m_layers.empty())
      throw std::invalid_argument("GGUF_CPU_ENGRAM_LAYER");
  }

  std::vector<float>
  run(std::uint64_t layer, const std::vector<float>& hidden, const GgufTextTokenChunk& chunk,
      const std::function<void()>& requireActive, const NativeTensorObserver& observeTensor) const
  {
    const auto active = [&] {
      if (requireActive)
        requireActive();
    };
    active();
    std::unique_lock<std::mutex> lock(m_execution, std::try_to_lock);
    if (!lock.owns_lock())
      throw std::runtime_error("GGUF_CPU_ENGRAM_BUSY");
    const auto found = m_layers.find(layer);
    const auto tokens = chunk.tokens.size();
    if (found == m_layers.end() || tokens == 0 || tokens > std::numeric_limits<int>::max() ||
        hidden.size() % (m_hidden * STREAMS) != 0 || hidden.size() / (m_hidden * STREAMS) != tokens) {
      throw std::invalid_argument("GGUF_CPU_ENGRAM_INPUT");
    }
    if (chunk.history.size() != std::min<std::uint64_t>(m_index->historyLength(),
                                                       chunk.beginPosition) ||
        (m_context && (chunk.beginPosition > m_context || tokens > m_context - chunk.beginPosition))) {
      throw std::invalid_argument("GGUF_CPU_ENGRAM_TOKEN_HISTORY");
    }
    if (!std::all_of(hidden.begin(), hidden.end(), [](float x) { return std::isfinite(x); }))
      throw std::invalid_argument("GGUF_CPU_ENGRAM_INPUT_NUMERICS");
    auto workspace = m_workspace;
    const auto charge = [&](std::uint64_t bytes) {
      if (bytes > workspace)
        throw std::runtime_error("GGUF_CPU_ENGRAM_WORKSPACE");
      workspace -= bytes;
    };
    const auto& weights = found->second;
    charge(weights.projection.tensor->dataBytes);
    charge(weights.gate.tensor->dataBytes);
    charge((1U << 20) + m_index->rowWidth() * std::uint64_t{sizeof(float)});
    const auto kvWidth = m_hidden * (STREAMS + 1);
    const auto perToken = (m_columns + kvWidth + m_hidden * STREAMS) * sizeof(float) +
                         m_index->rowsPerToken() * (sizeof(std::uint32_t) + sizeof(std::size_t));
    if (tokens > workspace / perToken || tokens > std::numeric_limits<std::size_t>::max() / perToken)
      throw std::runtime_error("GGUF_CPU_ENGRAM_WORKSPACE");
    charge(tokens * perToken);
    const auto graphBytes = ggml_tensor_overhead() * GRAPH_NODES +
                            ggml_graph_overhead_custom(GRAPH_NODES, false);
    charge(graphBytes);
    std::unique_ptr<ggml_context, decltype(&ggml_free)> context(
      ggml_init({graphBytes, nullptr, true}), ggml_free);
    if (!context)
      throw std::runtime_error("GGUF_CPU_ENGRAM_GRAPH_ALLOC");
    auto* matrix = ggml_new_tensor_2d(context.get(), projectionType(weights.projection.tensor->type),
                                      m_columns, kvWidth);
    auto* rows = ggml_new_tensor_2d(context.get(), GGML_TYPE_F32, m_columns, tokens);
    auto* kv = ggml_mul_mat(context.get(), matrix, rows);
    auto* graph = ggml_new_graph_custom(context.get(), GRAPH_NODES, false);
    ggml_build_forward_expand(graph, kv);
    auto plan = ggml_graph_plan(graph, m_threads, nullptr);
    charge(plan.work_size);

    const auto ids = m_index->rowIds(layer, chunk.tokens, chunk.history);
    auto tableRows = nativeReadGgufEngramRows(*m_table, ids, tokens * m_columns * sizeof(float),
                                             requireActive);
    active();
    auto projection = weights.projection.read();
    if (projection.size() != ggml_nbytes(matrix))
      throw std::runtime_error("GGUF_CPU_ENGRAM_PROJECTION_BYTES");
    std::vector<float> projected(tokens * kvWidth);
    matrix->data = projection.data();
    rows->data = tableRows.data();
    kv->data = projected.data();
    active();
    if (computeGgufCpuGraph(graph, plan, requireActive) != GGML_STATUS_SUCCESS)
      throw std::runtime_error("GGUF_CPU_ENGRAM_PROJECTION");
    active();
    const auto gate = weights.gate.read();
    const auto scale = 1.0f / std::sqrt(static_cast<float>(m_hidden));
    std::vector<float> output(hidden.size());
    for (std::size_t token = 0; token < tokens; ++token) {
      active();
      const auto* key = projected.data() + token * kvWidth;
      const auto* value = key + m_hidden * STREAMS;
      for (std::size_t stream = 0; stream < STREAMS; ++stream) {
        const auto offset = (token * STREAMS + stream) * m_hidden;
        const auto* h = hidden.data() + offset;
        const auto* k = key + stream * m_hidden;
        const auto hScale = rmsScale(h, m_hidden, m_rms);
        const auto kScale = rmsScale(k, m_hidden, m_rms);
        // Match build_engram's graph: rms_norm(x) * rms_norm(key) * egate,
        // sum_rows (double accumulation), scale, abs/clamp/sqrt, step,
        // sigmoid, then x + value * gate.
        double sum = 0;
        for (std::size_t col = 0; col < m_hidden; ++col) {
          float factor;
          std::memcpy(&factor, gate.data() + (stream * m_hidden + col) * sizeof(float),
                      sizeof(float));
          const auto normalizedH = h[col] * hScale;
          const auto normalizedK = k[col] * kScale;
          const auto product = normalizedH * normalizedK;
          const auto gated = product * factor;
          sum += static_cast<double>(gated);
        }
        const auto dot = static_cast<float>(sum) * scale;
        if (!std::isfinite(dot))
          throw std::runtime_error("GGUF_CPU_ENGRAM_GATE_NUMERICS");
        const auto magnitude = std::sqrt(std::max(std::fabs(dot), 1e-6f));
        const auto sign = -dot > 0.0f ? -1.0f : 1.0f;
        const auto scalar = 1.0f / (1.0f + std::exp((-magnitude) * sign));
        for (std::size_t col = 0; col < m_hidden; ++col) {
          auto& target = output[offset + col];
          const auto added = value[col] * scalar;
          target = h[col] + added;
          if (!std::isfinite(target))
            throw std::runtime_error("GGUF_CPU_ENGRAM_OUTPUT_NUMERICS");
        }
      }
    }
    if (observeTensor) {
      std::vector<std::int32_t> rowIds;
      rowIds.reserve(ids.size());
      for (const auto id : ids) {
        if (id > std::numeric_limits<std::int32_t>::max())
          throw std::runtime_error("GGUF_ENGRAM_OBSERVATION_ROW_RANGE");
        rowIds.push_back(static_cast<std::int32_t>(id));
      }
      const auto suffix = "-" + std::to_string(layer);
      const auto rows = static_cast<std::int64_t>(tokens);
      const auto heads = static_cast<std::int64_t>(m_index->rowsPerToken());
      const auto width = static_cast<std::int64_t>(m_index->rowWidth());
      observeGgufTensor(observeTensor, "engram_ids" + suffix, {rows, heads}, rowIds);
      observeGgufTensor(observeTensor, "engram_rows" + suffix, {rows, heads, width}, tableRows);
      observeGgufTensor(observeTensor, "engram_out" + suffix,
                        {rows, STREAMS, static_cast<std::int64_t>(m_hidden)}, output);
    }
    active();
    return output;
  }

private:
  std::shared_ptr<const GgufPipelineMaterials> m_materials;
  std::uint64_t m_workspace;
  int m_threads;
  std::optional<GgufEngramIndex> m_index;
  const GgufShardIndex* m_table = nullptr;
  std::uint64_t m_hidden = 0;
  std::uint64_t m_columns = 0;
  std::uint64_t m_context = 0;
  float m_rms = 0;
  std::map<std::uint64_t, Layer> m_layers;
  mutable std::mutex m_execution;
};

GgufCpuEngram::GgufCpuEngram(std::shared_ptr<const GgufPipelineMaterials> materials,
                             std::uint64_t maxWorkspaceBytes, int threads)
  : m_impl(std::make_unique<Impl>(std::move(materials), maxWorkspaceBytes, threads))
{
}

GgufCpuEngram::~GgufCpuEngram() = default;

std::vector<float>
GgufCpuEngram::run(std::uint64_t layer, const std::vector<float>& hidden,
                   const GgufTextTokenChunk& chunk,
                   const std::function<void()>& requireActive,
                   const NativeTensorObserver& observeTensor) const
{
  return m_impl->run(layer, hidden, chunk, requireActive, observeTensor);
}

} // namespace ndnsf::di::deepseek
