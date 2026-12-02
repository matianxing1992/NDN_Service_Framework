#include "gguf-cpu-kv-compressor.hpp"
#include "gguf-cpu-graph.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <mutex>

namespace ndnsf::di::deepseek {
namespace {

constexpr char SCOPE[] = "GGUF_CPU_KV_COMPRESSOR";
constexpr int GRAPH_NODES = 64;

struct Weight
{
  const GgufShardIndex* shard;
  const GgufTensorInfo* tensor;
};

struct Layer
{
  std::uint32_t ratio;
  Weight kv;
  std::optional<Weight> gate;
  Weight norm;
  Weight indexKey;
  Weight indexNorm;
};

bool
isFinite(float value)
{
  return std::isfinite(value);
}

} // namespace

class GgufCpuKvCompressor::Impl
{
public:
  Impl(std::shared_ptr<const GgufPipelineMaterials> materials, std::uint64_t workspace,
       int threads)
    : m_materials(std::move(materials)), m_workspace(workspace), m_threads(threads)
  {
    if (!m_materials || !m_materials->contract || workspace == 0 || threads < 1 ||
        threads > GGML_MAX_N_THREADS) {
      throw std::invalid_argument("GGUF_CPU_KV_COMPRESSOR_CONFIGURATION");
    }
    const auto graph = nativeReadGgufPipelineGraph(*m_materials);
    m_hidden = graph.hiddenSize;
    m_context = graph.maxContextTokens;
    m_rms = graph.rmsEpsilon;
    m_keyWidth = graph.windowAttention.keyWidth;
    m_rotaryWidth = graph.windowAttention.rotaryWidth;
    m_facts = graph.compressedAttention;
    if (m_hidden == 0 || m_hidden > 65536 || m_context == 0 ||
        m_context > std::numeric_limits<std::int32_t>::max() ||
        m_rms <= 0 || m_keyWidth == 0 || m_keyWidth > 1024 || m_facts.indexWidth > 1024 ||
        m_rotaryWidth == 0 || m_rotaryWidth % 2 || m_rotaryWidth > m_keyWidth ||
        m_rotaryWidth > m_facts.indexWidth || m_facts.rotaryScaling != "yarn" ||
        m_facts.originalContextTokens == 0 || m_facts.originalContextTokens > m_context ||
        m_facts.rotaryBase <= 1.0f || m_facts.rotaryFactor < 1.0f ||
        m_facts.yarnBetaFast < m_facts.yarnBetaSlow || m_facts.yarnBetaSlow <= 0.0f) {
      throw std::invalid_argument("GGUF_CPU_KV_COMPRESSOR_METADATA");
    }

    std::map<std::string, Weight> tensors;
    for (const auto& shard : m_materials->shards) {
      for (const auto& tensor : shard.tensors) {
        if (!tensors.emplace(tensor.name, Weight{&shard, &tensor}).second)
          throw std::invalid_argument("GGUF_CPU_KV_COMPRESSOR_DUPLICATE: " + tensor.name);
      }
    }
    const auto& role = *m_materials->contract;
    for (auto layer = role.layerBegin; layer < role.layerEnd; ++layer) {
      const auto& facts = graph.layers.at(layer);
      if (facts.kvSource != layer)
        continue;
      const auto prefix = "blk." + std::to_string(layer) + ".";
      const auto bind = [&](const char* suffix, const std::vector<std::uint64_t>& shape,
                            bool norm = false) {
        const auto key = prefix + suffix + ".weight";
        const auto found = tensors.find(key);
        if (found == tensors.end() || found->second.tensor->shape != shape ||
            (found->second.tensor->type != GgufTensorType::F32 &&
             (norm || found->second.tensor->type != GgufTensorType::BF16))) {
          throw std::invalid_argument("GGUF_CPU_KV_COMPRESSOR_WEIGHT: " + key);
        }
        return found->second;
      };
      const auto kv = bind("attn_compressor_kv", {m_hidden, m_keyWidth});
      std::optional<Weight> gate;
      if (facts.compressRatio == 2)
        gate = bind("attn_compressor_gate", {m_hidden, m_keyWidth});
      m_layers.emplace(layer, Layer{facts.compressRatio, kv, gate,
        bind("attn_compressor_norm", {m_keyWidth}, true),
        bind("indexer.attn_k", {m_keyWidth, m_facts.indexWidth}),
        bind("indexer.k_norm", {m_facts.indexWidth}, true)});
    }
  }

  GgufCompressedKvDelta
  run(std::uint64_t layer, std::uint64_t begin, const std::vector<float>& input,
      const GgufKvCompressorState& prior, const std::function<void()>& requireActive)
  {
    const auto active = [&] {
      if (requireActive)
        requireActive();
    };
    active();
    std::unique_lock<std::mutex> lock(m_execution, std::try_to_lock);
    if (!lock.owns_lock())
      throw std::runtime_error("GGUF_CPU_KV_COMPRESSOR_BUSY");
    const auto found = m_layers.find(layer);
    if (found == m_layers.end())
      throw std::invalid_argument("GGUF_CPU_KV_COMPRESSOR_NOT_OWNER");
    const auto& w = found->second;
    const auto tokens = input.size() / m_hidden;
    if (tokens == 0 || input.size() % m_hidden || begin >= m_context ||
        tokens > m_context - begin || !std::all_of(input.begin(), input.end(), isFinite)) {
      throw std::invalid_argument("GGUF_CPU_KV_COMPRESSOR_INPUT");
    }
    const auto pending = begin % w.ratio;
    if (begin != prior.m_nextPosition ||
        (begin && (prior.m_layer != layer || prior.m_materials.lock() != m_materials)) ||
        prior.m_partialKv.size() != pending * m_keyWidth ||
        prior.m_partialGate.size() != pending * m_keyWidth) {
      throw std::invalid_argument("GGUF_CPU_KV_COMPRESSOR_STATE");
    }

    const auto rowCount = (pending + tokens) / w.ratio;
    const auto remainder = (pending + tokens) % w.ratio;
    const auto rowWidth = m_keyWidth + m_facts.indexWidth;
    auto available = m_workspace;
    const auto charge = [&](std::uint64_t bytes) {
      if (bytes > available)
        throw std::runtime_error("GGUF_CPU_KV_COMPRESSOR_WORKSPACE");
      available -= bytes;
    };
    charge((1U << 20) * std::uint64_t{2});
    charge(rowCount * (sizeof(std::int32_t) + rowWidth * sizeof(ggml_fp16_t)));
    charge(remainder * m_keyWidth * sizeof(float) * 2);
    const auto graphBytes = ggml_tensor_overhead() * GRAPH_NODES +
                            ggml_graph_overhead_custom(GRAPH_NODES, false);
    charge(graphBytes);
    std::unique_ptr<ggml_context, decltype(&ggml_free)> context(
      ggml_init({graphBytes, nullptr, true}), ggml_free);
    if (!context)
      throw std::runtime_error("GGUF_CPU_KV_COMPRESSOR_GRAPH_ALLOC");
    auto* ctx = context.get();
    std::vector<std::vector<std::uint8_t>> ranges;
    const auto load = [&](const Weight& source) {
      active();
      const auto& tensor = *source.tensor;
      charge(tensor.dataBytes);
      ranges.push_back(nativeReadGgufTensorRange(source.shard->path, *source.shard,
                                                 tensor.name, 0, tensor.dataBytes));
      const auto type = tensor.type == GgufTensorType::BF16 ? GGML_TYPE_BF16 : GGML_TYPE_F32;
      auto* weight = tensor.shape.size() == 2 ?
        ggml_new_tensor_2d(ctx, type, tensor.shape[0], tensor.shape[1]) :
        ggml_new_tensor_1d(ctx, type, tensor.shape[0]);
      if (ranges.back().size() != ggml_nbytes(weight))
        throw std::runtime_error("GGUF_CPU_KV_COMPRESSOR_WEIGHT_BYTES");
      weight->data = ranges.back().data();
      return weight;
    };
    auto* x = ggml_new_tensor_2d(ctx, GGML_TYPE_F32, m_hidden, tokens);
    x->data = const_cast<float*>(input.data());
    auto* kv = ggml_mul_mat(ctx, load(w.kv), x);
    auto* score = w.gate ? ggml_mul_mat(ctx, load(*w.gate), x) : nullptr;
    auto* graph = ggml_new_graph_custom(ctx, GRAPH_NODES, false);
    if (remainder) {
      ggml_set_output(kv);
      ggml_set_output(score);
      ggml_build_forward_expand(graph, kv);
      ggml_build_forward_expand(graph, score);
    }

    const auto firstRow = begin / w.ratio;
    std::vector<std::int32_t> positions(rowCount);
    ggml_tensor* rows = nullptr;
    if (rowCount) {
      auto* latent = kv;
      if (score) {
        const auto group = [&](ggml_tensor* fresh, const std::vector<float>& partial) {
          if (pending) {
            auto* head = ggml_new_tensor_2d(ctx, GGML_TYPE_F32, m_keyWidth, pending);
            head->data = const_cast<float*>(partial.data());
            fresh = ggml_concat(ctx, head, fresh, 1);
          }
          auto* prefix = ggml_view_2d(ctx, fresh, m_keyWidth, rowCount * w.ratio, fresh->nb[1], 0);
          auto* grouped = ggml_reshape_3d(ctx, prefix, m_keyWidth, w.ratio, rowCount);
          return ggml_cont(ctx, ggml_permute(ctx, grouped, 1, 0, 2, 3));
        };
        const auto values = group(kv, prior.m_partialKv);
        const auto gates = ggml_soft_max(ctx, group(score, prior.m_partialGate));
        const auto mixed = ggml_sum_rows(ctx, ggml_mul(ctx, values, gates));
        latent = ggml_cont_2d(ctx, ggml_permute(ctx, mixed, 1, 0, 2, 3), m_keyWidth, rowCount);
      }
      const auto normalize = [&](ggml_tensor* value, const Weight& norm) {
        return ggml_mul(ctx, ggml_rms_norm(ctx, value, m_rms), load(norm));
      };
      latent = normalize(latent, w.norm);
      auto* ik = normalize(ggml_mul_mat(ctx, load(w.indexKey), latent), w.indexNorm);
      for (std::uint64_t j = 0; j < rowCount; ++j)
        positions[j] = static_cast<std::int32_t>((firstRow + j) * w.ratio);
      auto* pos = ggml_new_tensor_1d(ctx, GGML_TYPE_I32, rowCount);
      pos->data = positions.data();
      const auto rotate = [&](ggml_tensor* value, std::uint32_t width) {
        const auto scale = 1.0f / m_facts.rotaryFactor;
        const auto correction = 1.0f / (1.0f + 0.1f * std::log(m_facts.rotaryFactor));
        auto* shaped = ggml_reshape_3d(ctx, value, width, 1, rowCount);
        auto* rotated = ggml_rope_ext(ctx, shaped, pos, nullptr, m_rotaryWidth,
          GGML_ROPE_TYPE_NORMAL, m_facts.originalContextTokens, m_facts.rotaryBase,
          scale, 1.0f, correction, m_facts.yarnBetaFast, m_facts.yarnBetaSlow);
        return ggml_rope_set_offset(rotated, width - m_rotaryWidth);
      };
      rows = ggml_cast(ctx, ggml_concat(ctx, rotate(latent, m_keyWidth),
                                      rotate(ik, m_facts.indexWidth), 0), GGML_TYPE_F16);
      ggml_set_output(rows);
      ggml_build_forward_expand(graph, rows);
    }
    const auto storage = computeGgufCpuAllocatedGraph(graph, m_threads, available,
                                                     requireActive, SCOPE);
    GgufCompressedKvDelta result;
    result.firstRow = firstRow;
    result.rowWidth = rowWidth;
    if (rows) {
      const auto head = static_cast<const ggml_fp16_t*>(rows->data);
      const auto tail = head + rowCount * rowWidth;
      if (!std::all_of(head, tail, [](auto x) { return isFinite(ggml_fp16_to_fp32(x)); }))
        throw std::runtime_error("GGUF_CPU_KV_COMPRESSOR_NUMERICS");
      result.rows.assign(head, tail);
    }
    auto& next = result.nextState;
    next.m_nextPosition = begin + tokens;
    next.m_layer = layer;
    next.m_materials = m_materials;
    if (remainder) {
      const auto copyLast = [&](const ggml_tensor* source, std::vector<float>& target) {
        const auto end = static_cast<const float*>(source->data) + tokens * m_keyWidth;
        const auto start = end - remainder * m_keyWidth;
        if (!std::all_of(start, end, isFinite))
          throw std::runtime_error("GGUF_CPU_KV_COMPRESSOR_NUMERICS");
        target.assign(start, end);
      };
      copyLast(kv, next.m_partialKv);
      copyLast(score, next.m_partialGate);
    }
    active();
    return result;
  }

private:
  std::shared_ptr<const GgufPipelineMaterials> m_materials;
  std::uint64_t m_workspace;
  int m_threads;
  std::uint32_t m_hidden = 0;
  std::uint32_t m_context = 0;
  std::uint32_t m_keyWidth = 0;
  std::uint32_t m_rotaryWidth = 0;
  float m_rms = 0;
  GgufCompressedAttentionFacts m_facts;
  std::map<std::uint64_t, Layer> m_layers;
  std::mutex m_execution;
};

GgufCpuKvCompressor::GgufCpuKvCompressor(std::shared_ptr<const GgufPipelineMaterials> materials,
                                       std::uint64_t maxWorkspaceBytes, int threads)
  : m_impl(std::make_unique<Impl>(std::move(materials), maxWorkspaceBytes, threads))
{
}

GgufCpuKvCompressor::~GgufCpuKvCompressor() = default;

GgufCompressedKvDelta
GgufCpuKvCompressor::run(std::uint64_t layer, std::uint64_t beginPosition,
                         const std::vector<float>& input, const GgufKvCompressorState& prior,
                         const std::function<void()>& requireActive)
{
  return m_impl->run(layer, beginPosition, input, prior, requireActive);
}

} // namespace ndnsf::di::deepseek
