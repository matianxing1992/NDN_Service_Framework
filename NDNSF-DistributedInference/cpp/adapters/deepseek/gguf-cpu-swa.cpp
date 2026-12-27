#include "gguf-cpu-swa.hpp"
#include "gguf-cpu-graph.hpp"
#include "gguf-cpu-rope.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <map>
#include <mutex>
#include <stdexcept>

namespace ndnsf::di::deepseek {
namespace {

constexpr int GRAPH_NODES = 64;

ggml_type
cpuType(GgufTensorType type)
{
  switch (type) {
    case GgufTensorType::F32: return GGML_TYPE_F32;
    case GgufTensorType::Q8_0: return GGML_TYPE_Q8_0;
    case GgufTensorType::Q5_K: return GGML_TYPE_Q5_K;
    case GgufTensorType::Q6_K: return GGML_TYPE_Q6_K;
    default: throw std::invalid_argument("GGUF_CPU_SWA_WEIGHT_TYPE");
  }
}

struct Weight
{
  const GgufShardIndex* shard;
  const GgufTensorInfo* tensor;
  ggml_type type;
};

enum WeightPort : std::size_t
{
  QUERY_A, QUERY_NORM, QUERY_B, KV, KV_NORM, SINKS, OUTPUT_A, OUTPUT_B, WEIGHT_COUNT
};

} // namespace

class GgufCpuSwa::Impl
{
public:
  Impl(std::shared_ptr<const GgufPipelineMaterials> materials, std::uint64_t workspace,
       int threads, std::uint64_t indexWorkspace)
    : m_materials(std::move(materials)), m_workspace(workspace), m_threads(threads)
  {
    if (!m_materials || !m_materials->contract || threads < 1 || workspace == 0)
      throw std::invalid_argument("GGUF_CPU_SWA_CONFIGURATION");
    m_graph = nativeReadGgufPipelineGraph(*m_materials);
    const auto& graph = m_graph;
    m_hidden = graph.hiddenSize;
    m_context = graph.maxContextTokens;
    m_rms = graph.rmsEpsilon;
    m_facts = graph.windowAttention;
    const auto& f = m_facts;
    if (m_hidden == 0 || m_hidden > 65536 || m_context == 0 ||
        m_context > std::numeric_limits<std::int32_t>::max() || m_rms <= 0 ||
        f.heads == 0 || f.heads > 256 || f.kvHeads != 1 || f.keyWidth == 0 ||
        f.keyWidth > 1024 || f.valueWidth != f.keyWidth ||
        f.queryRank == 0 || f.queryRank > m_hidden || f.outputGroups == 0 ||
        f.heads % f.outputGroups != 0 || f.outputRank == 0 || f.outputRank > m_hidden ||
        f.window == 0 || f.window > m_context || f.rotaryWidth == 0 ||
        f.rotaryWidth % 2 != 0 || f.rotaryWidth > f.keyWidth || f.rotaryBase <= 1) {
      throw std::invalid_argument("GGUF_CPU_SWA_METADATA");
    }

    std::map<std::string, std::pair<const GgufShardIndex*, const GgufTensorInfo*>> tensors;
    for (const auto& shard : m_materials->shards) {
      for (const auto& tensor : shard.tensors) {
        if (!tensors.emplace(tensor.name, std::make_pair(&shard, &tensor)).second)
          throw std::invalid_argument("GGUF_CPU_SWA_DUPLICATE_TENSOR: " + tensor.name);
      }
    }
    const auto& role = *m_materials->contract;
    const auto headColumns = std::uint64_t{f.heads} * f.keyWidth;
    const auto groupColumns = std::uint64_t{f.outputGroups} * f.outputRank;
    for (auto layer = role.layerBegin; layer < role.layerEnd; ++layer) {
      if (graph.layers.at(layer).compressRatio != 0 && indexWorkspace == 0)
        continue;
      const auto prefix = "blk." + std::to_string(layer) + ".attn_";
      const auto bind = [&](const char* name, const std::vector<std::uint64_t>& shape,
                            bool floatOnly = false, bool grouped = false) {
        const auto key = prefix + name + ".weight";
        const auto found = tensors.find(key);
        if (found == tensors.end())
          throw std::invalid_argument("GGUF_CPU_SWA_WEIGHT: " + key);
        const auto [shard, tensor] = found->second;
        const auto flattened = grouped && tensor->shape ==
          std::vector<std::uint64_t>{shape[0], shape[1] * shape[2]};
        const auto type = cpuType(tensor->type);
        if ((tensor->shape != shape && !flattened) || (floatOnly && type != GGML_TYPE_F32) ||
            shape.front() % ggml_blck_size(type) != 0 ||
            ggml_type_size(type) != nativeGgufTypeBlockBytes(tensor->type)) {
          throw std::invalid_argument("GGUF_CPU_SWA_WEIGHT: " + key);
        }
        return Weight{shard, tensor, type};
      };
      m_layers.emplace(layer, std::array<Weight, WEIGHT_COUNT>{
        bind("q_a", {m_hidden, f.queryRank}), bind("q_a_norm", {f.queryRank}, true),
        bind("q_b", {f.queryRank, headColumns}), bind("kv", {m_hidden, f.keyWidth}),
        bind("kv_a_norm", {f.keyWidth}, true), bind("sinks", {f.heads}, true),
        bind("output_a", {headColumns / f.outputGroups, f.outputRank, f.outputGroups},
             false, true), bind("output_b", {groupColumns, m_hidden})});
    }
    if (indexWorkspace) {
      m_indexer = std::make_unique<GgufCpuIndexer>(m_materials, indexWorkspace, threads);
    }
  }

  GgufSwaResult
  run(std::uint64_t layer, std::uint64_t beginPosition, const std::vector<float>& input,
      const GgufSwaState& state, const std::function<void()>& requireActive,
      const GgufCompressedAttentionChunk* compressed)
  {
    const auto active = [&] {
      if (requireActive)
        requireActive();
    };
    active();
    std::unique_lock<std::mutex> lock(m_execution, std::try_to_lock);
    if (!lock.owns_lock())
      throw std::runtime_error("GGUF_CPU_SWA_BUSY");
    const auto found = m_layers.find(layer);
    if (found == m_layers.end())
      throw std::invalid_argument("GGUF_CPU_SWA_LAYER");
    const auto& geometry = m_graph.layers[layer];
    if ((geometry.compressRatio != 0) != (compressed != nullptr) || (compressed && !m_indexer))
      throw std::invalid_argument("GGUF_CPU_SWA_COMPRESSED_INPUT");
    const auto& f = m_facts;
    const auto tokens = input.size() / m_hidden;
    const auto history = std::min<std::uint64_t>(beginPosition, f.window - 1);
    if (beginPosition != state.m_nextPosition ||
        (beginPosition && (state.m_layer != layer || state.m_materials.lock() != m_materials)) ||
        state.m_rows.size() != history * f.keyWidth || state.m_rowCount != history) {
      throw std::invalid_argument("GGUF_CPU_SWA_STATE");
    }
    if (tokens == 0 || input.size() % m_hidden != 0 || beginPosition >= m_context ||
        tokens > m_context - beginPosition ||
        !std::all_of(input.begin(), input.end(), [](float x) { return std::isfinite(x); })) {
      throw std::invalid_argument("GGUF_CPU_SWA_INPUT");
    }
    const auto& c = m_graph.compressedAttention;
    const auto compressedWidth = f.keyWidth + c.indexWidth;
    if (compressed && (geometry.kvSource != compressed->kvLayer ||
        compressed->completedRows.size() % compressedWidth != 0 ||
        compressed->completedRows.size() / compressedWidth !=
          (beginPosition + tokens) / geometry.compressRatio)) {
      throw std::invalid_argument("GGUF_CPU_SWA_COMPRESSED_ROWS");
    }
    if (compressed && geometry.indexSource != layer && !compressed->incomingIndex)
      throw std::invalid_argument("GGUF_CPU_SWA_INDEX_REQUIRED");

    auto workspace = m_workspace;
    const auto charge = [&](std::uint64_t bytes) {
      if (bytes > workspace)
        throw std::runtime_error("GGUF_CPU_SWA_WORKSPACE");
      workspace -= bytes;
    };
    const auto keys = history + tokens;
    const auto retained = std::min<std::uint64_t>(beginPosition + tokens, f.window - 1);
    const auto chargeRows = [&](std::uint64_t rowBytes) {
      if (tokens > workspace / rowBytes ||
          tokens > std::numeric_limits<std::size_t>::max() / rowBytes) {
        throw std::runtime_error("GGUF_CPU_SWA_WORKSPACE");
      }
      charge(tokens * rowBytes);
    };
    if (!compressed) {
      chargeRows(keys * sizeof(ggml_fp16_t));
    }
    else {
      chargeRows(std::uint64_t{f.queryRank} * sizeof(float));
    }
    charge(tokens * sizeof(std::int32_t));
    charge(retained * f.keyWidth * sizeof(ggml_fp16_t));
    charge(input.size() * sizeof(float));
    charge((1U << 20) * std::uint64_t{2}); // Verified range scratch, including the final block.
    for (const auto& weight : found->second)
      charge(weight.tensor->dataBytes);

    const auto graphBytes = ggml_tensor_overhead() * GRAPH_NODES +
                            ggml_graph_overhead_custom(GRAPH_NODES, false) * (compressed ? 2 : 1);
    charge(graphBytes);
    std::unique_ptr<ggml_context, decltype(&ggml_free)> context(
      ggml_init({graphBytes, nullptr, true}), ggml_free);
    if (!context)
      throw std::runtime_error("GGUF_CPU_SWA_GRAPH_ALLOC");
    auto* ctx = context.get();
    const auto headWidth = static_cast<std::int64_t>(f.keyWidth);
    const auto groupWidth = headWidth * f.heads / f.outputGroups;
    std::array<ggml_tensor*, WEIGHT_COUNT> w{};
    std::array<std::vector<std::uint8_t>, WEIGHT_COUNT> storage;
    for (std::size_t i = 0; i < w.size(); ++i) {
      const auto& weight = found->second[i];
      const auto& shape = weight.tensor->shape;
      active();
      storage[i] = nativeReadGgufTensorRange(weight.shard->path, *weight.shard,
                                             weight.tensor->name, 0, weight.tensor->dataBytes);
      if (i == OUTPUT_A) {
        w[i] = ggml_new_tensor_3d(ctx, weight.type, groupWidth, f.outputRank, f.outputGroups);
      }
      else {
        const std::vector<std::int64_t> dims(shape.begin(), shape.end());
        w[i] = ggml_new_tensor(ctx, weight.type, dims.size(), dims.data());
      }
      if (storage[i].size() != ggml_nbytes(w[i]))
        throw std::runtime_error("GGUF_CPU_SWA_WEIGHT_BYTES");
      w[i]->data = storage[i].data();
    }

    std::vector<std::int32_t> positions(tokens);
    const auto masked = ggml_fp32_to_fp16(-std::numeric_limits<float>::infinity());
    std::vector<ggml_fp16_t> mask;
    if (!compressed)
      mask.assign(tokens * keys, masked);
    for (std::size_t t = 0; t < tokens; ++t) {
      active();
      positions[t] = static_cast<std::int32_t>(beginPosition + t);
      if (!compressed) {
        const auto end = history + t + 1;
        const auto visible = std::min<std::uint64_t>(f.window, end);
        std::fill_n(mask.begin() + t * keys + end - visible, visible, ggml_fp32_to_fp16(0.0f));
      }
    }
    auto* x = ggml_new_tensor_2d(ctx, GGML_TYPE_F32, m_hidden, tokens);
    x->data = const_cast<float*>(input.data());
    auto* pos = ggml_new_tensor_1d(ctx, GGML_TYPE_I32, tokens);
    pos->data = positions.data();
    const auto projectNormalized = [&](WeightPort matrix, WeightPort norm) {
      return ggml_mul(ctx, ggml_rms_norm(ctx, ggml_mul_mat(ctx, w[matrix], x), m_rms), w[norm]);
    };
    const auto rotary = [&](ggml_tensor* value, bool inverse) {
      if (compressed)
        return applyGgufCompressedRotary(ctx, value, pos, f.rotaryWidth, c, inverse);
      const auto op = inverse ? ggml_rope_ext_back : ggml_rope_ext;
      return ggml_rope_set_offset(op(ctx, value, pos, nullptr, f.rotaryWidth, GGML_ROPE_TYPE_NORMAL,
                                     0, f.rotaryBase, 1.0f, 0.0f, 1.0f, 0.0f, 0.0f),
                                  headWidth - f.rotaryWidth);
    };
    auto* qr = projectNormalized(QUERY_A, QUERY_NORM);
    auto* kv = projectNormalized(KV, KV_NORM);
    kv = rotary(ggml_reshape_3d(ctx, kv, headWidth, 1, tokens), false);
    kv = ggml_reshape_2d(ctx, ggml_cast(ctx, kv, GGML_TYPE_F16), headWidth, tokens);
    if (history) {
      auto* oldKv = ggml_new_tensor_2d(ctx, GGML_TYPE_F16, headWidth, history);
      oldKv->data = const_cast<std::uint16_t*>(state.m_rows.data());
      kv = ggml_concat(ctx, oldKv, kv, 1);
    }
    ggml_set_output(kv);

    GgufSwaResult result;
    const auto keepWindow = [&] {
      const auto* allKeys = static_cast<const ggml_fp16_t*>(kv->data);
      if (!std::all_of(allKeys + history * headWidth, allKeys + keys * headWidth,
                       [](auto x) { return std::isfinite(ggml_fp16_to_fp32(x)); })) {
        throw std::runtime_error("GGUF_CPU_SWA_NUMERICS");
      }
      result.nextState.m_rows.assign(allKeys + (keys - retained) * headWidth,
                                     allKeys + keys * headWidth);
    };
    std::vector<float> queryLatents;
    std::vector<ggml_fp16_t> gathered;
    ggml_tensor* kqMask = nullptr;
    auto* attnKeys = kv;
    // b11870 gathers the selected rows per query for short batches. Longer
    // single-sequence batches share one key/value plane across queries.
    const bool gatherPerQuery = compressed && tokens <= 32;
    if (compressed) {
      auto* pre = ggml_new_graph_custom(ctx, GRAPH_NODES, false);
      ggml_set_output(qr);
      ggml_build_forward_expand(pre, qr);
      ggml_build_forward_expand(pre, kv);
      const auto projected = computeGgufCpuAllocatedGraph(pre, m_threads, workspace,
                                                          requireActive, "GGUF_CPU_SWA");
      const auto* qrData = static_cast<const float*>(qr->data);
      queryLatents.assign(qrData, qrData + tokens * f.queryRank);
      const GgufIndexSelection* selection = compressed->incomingIndex;
      if (geometry.indexSource == layer) {
        result.indexSelection = m_indexer->run(layer, beginPosition, input, queryLatents,
          compressed->kvLayer, compressed->completedRows, selection, requireActive);
        selection = &*result.indexSelection;
      }
      const auto& rows = m_indexer->resolve(layer, beginPosition, tokens, *selection);
      const auto padded = [](std::uint64_t count) {
        return std::max<std::uint64_t>(1, (count + 255) / 256) * 256;
      };
      const auto maxVisible = (beginPosition + tokens) / geometry.compressRatio;
      const auto rawSlots = padded(beginPosition + tokens);
      const auto compSlots = gatherPerQuery ? std::min<std::uint64_t>(padded(maxVisible), c.indexTopK)
                                            : padded(maxVisible);
      const auto stride = rawSlots + compSlots;
      const auto streams = gatherPerQuery ? tokens : 1;
      const auto queries = gatherPerQuery ? 1 : tokens;

      // The projection graph remains live until the window has been retained.
      const auto projectionBytes = ggml_gallocr_get_buffer_size(projected.get(), 0);
      charge(projectionBytes);
      chargeRows(stride * sizeof(ggml_fp16_t));
      charge(streams * stride * headWidth * sizeof(ggml_fp16_t));
      const auto flags = gatherPerQuery ? 0 : maxVisible;
      charge(flags);
      std::vector<std::uint8_t> copied(flags, 0);
      gathered.assign(streams * stride * headWidth, ggml_fp16_t{0});
      mask.assign(tokens * stride, masked);

      // Keep raw positions in their original slots. Compacting them after an
      // eviction changes where the CPU kernel splits the sum across threads.
      const auto* window = static_cast<const ggml_fp16_t*>(kv->data);
      if (!gatherPerQuery) {
        std::copy_n(window, keys * headWidth,
                    gathered.data() + (beginPosition - history) * headWidth);
      }
      const auto unmasked = ggml_fp32_to_fp16(0.0f);
      for (std::size_t token = 0; token < tokens; ++token) {
        active();
        const auto end = beginPosition + token + 1;
        const auto visible = std::min<std::uint64_t>(f.window, end);
        const auto first = end - visible;
        auto* plane = gathered.data() + (gatherPerQuery ? token * stride * headWidth : 0);
        auto* queryMask = mask.data() + token * stride;
        if (gatherPerQuery) {
          std::copy_n(window + (history + token + 1 - visible) * headWidth, visible * headWidth,
                      plane + first * headWidth);
        }
        std::fill_n(queryMask + first, visible, unmasked);

        const auto visibleComp = end / geometry.compressRatio;
        std::size_t count = 0;
        for (const auto row : rows[token]) {
          if (row >= visibleComp)
            continue;
          if (count >= visibleComp || count >= compSlots)
            throw std::runtime_error("GGUF_CPU_SWA_INDEX_COUNT");
          const auto slot = rawSlots + (gatherPerQuery ? count : row);
          ++count;
          queryMask[slot] = unmasked;
          if (!gatherPerQuery && copied[row])
            continue;
          const auto* source = compressed->completedRows.data() +
                               std::uint64_t{row} * compressedWidth;
          if (!std::all_of(source, source + headWidth,
                           [](auto x) { return std::isfinite(ggml_fp16_to_fp32(x)); })) {
            throw std::runtime_error("GGUF_CPU_SWA_NUMERICS");
          }
          std::copy_n(source, headWidth, plane + slot * headWidth);
          if (!gatherPerQuery)
            copied[row] = 1;
        }
      }
      keepWindow();
      workspace += projectionBytes + flags;
      attnKeys = ggml_new_tensor_4d(ctx, GGML_TYPE_F16, headWidth, stride, 1, streams);
      attnKeys->data = gathered.data();
      kqMask = ggml_new_tensor_4d(ctx, GGML_TYPE_F16, stride, queries, 1, streams);
      qr = ggml_new_tensor_2d(ctx, GGML_TYPE_F32, f.queryRank, tokens);
      qr->data = queryLatents.data();
    }
    else {
      kqMask = ggml_new_tensor_2d(ctx, GGML_TYPE_F16, keys, tokens);
    }
    kqMask->data = mask.data();
    auto* q = ggml_mul_mat(ctx, w[QUERY_B], qr);
    q = rotary(ggml_reshape_3d(ctx, q, headWidth, f.heads, tokens), false);
    if (gatherPerQuery)
      q = ggml_reshape_4d(ctx, q, headWidth, f.heads, 1, tokens);
    auto* attended = ggml_flash_attn_ext(ctx, ggml_permute(ctx, q, 0, 2, 1, 3),
                                        attnKeys, attnKeys, kqMask,
                                        1.0f / std::sqrt(float(headWidth)), 0.0f, 0.0f);
    ggml_flash_attn_ext_add_sinks(attended, w[SINKS]);
    if (gatherPerQuery)
      attended = ggml_reshape_3d(ctx, attended, headWidth, f.heads, tokens);
    attended = rotary(attended, true);
    auto* grouped = ggml_reshape_3d(ctx, attended, groupWidth, f.outputGroups, tokens);
    auto* outA = ggml_mul_mat(ctx, w[OUTPUT_A], ggml_permute(ctx, grouped, 0, 2, 1, 3));
    outA = ggml_cont_2d(ctx, ggml_permute(ctx, outA, 0, 2, 1, 3),
                        std::int64_t{f.outputGroups} * f.outputRank, tokens);
    auto* output = ggml_mul_mat(ctx, w[OUTPUT_B], outA);
    ggml_set_output(output);

    auto* graph = ggml_new_graph_custom(ctx, GRAPH_NODES, false);
    ggml_build_forward_expand(graph, output);
    const auto storageOwner = computeGgufCpuAllocatedGraph(graph, m_threads, workspace,
                                                          requireActive, "GGUF_CPU_SWA");
    const auto* data = static_cast<const float*>(output->data);
    if (!std::all_of(data, data + input.size(), [](float x) { return std::isfinite(x); })) {
      throw std::runtime_error("GGUF_CPU_SWA_NUMERICS");
    }
    active();
    if (!compressed)
      keepWindow();
    result.output.assign(data, data + input.size());
    result.nextState.m_layer = layer;
    result.nextState.m_nextPosition = beginPosition + tokens;
    result.nextState.m_rowCount = retained;
    result.nextState.m_materials = m_materials;
    active();
    return result;
  }

private:
  std::shared_ptr<const GgufPipelineMaterials> m_materials;
  std::uint64_t m_workspace;
  int m_threads;
  std::uint32_t m_hidden = 0;
  std::uint32_t m_context = 0;
  float m_rms = 0;
  GgufWindowAttentionFacts m_facts;
  GgufPipelineGraph m_graph;
  std::unique_ptr<GgufCpuIndexer> m_indexer;
  std::map<std::uint64_t, std::array<Weight, WEIGHT_COUNT>> m_layers;
  std::mutex m_execution;
};

GgufCpuSwa::GgufCpuSwa(std::shared_ptr<const GgufPipelineMaterials> materials,
                       std::uint64_t maxWorkspaceBytes, int threads,
                       std::uint64_t maxIndexerWorkspaceBytes)
  : m_impl(std::make_unique<Impl>(std::move(materials), maxWorkspaceBytes, threads,
                                  maxIndexerWorkspaceBytes))
{
}

GgufCpuSwa::~GgufCpuSwa() = default;

GgufSwaResult
GgufCpuSwa::run(std::uint64_t layer, std::uint64_t beginPosition, const std::vector<float>& input,
                const GgufSwaState& state, const std::function<void()>& requireActive,
                const GgufCompressedAttentionChunk* compressed)
{
  return m_impl->run(layer, beginPosition, input, state, requireActive, compressed);
}

} // namespace ndnsf::di::deepseek
