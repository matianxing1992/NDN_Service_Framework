#include "gguf-cpu-indexer.hpp"
#include "gguf-cpu-graph.hpp"
#include "gguf-cpu-rope.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <map>
#include <mutex>
#include <numeric>

namespace ndnsf::di::deepseek {
namespace {

constexpr char SCOPE[] = "GGUF_CPU_INDEXER";
constexpr int GRAPH_NODES = 32;

struct Weight
{
  const GgufShardIndex* shard;
  const GgufTensorInfo* tensor;
};

struct Layer
{
  Weight query;
  Weight headWeights;
};

bool
finite(float value)
{
  return std::isfinite(value);
}

void
keepBest(std::vector<std::uint32_t>& ids, const float* scores, std::size_t count)
{
  if (ids.size() <= count)
    return;
  std::partial_sort(ids.begin(), ids.begin() + count, ids.end(), [&](auto a, auto b) {
    return scores[a] > scores[b] || (scores[a] == scores[b] && a < b);
  });
  ids.resize(count);
  std::sort(ids.begin(), ids.end());
}

} // namespace

class GgufCpuIndexer::Impl
{
public:
  Impl(std::shared_ptr<const GgufPipelineMaterials> materials, std::uint64_t workspace,
       int threads)
    : m_materials(std::move(materials)), m_workspace(workspace), m_threads(threads)
  {
    if (!m_materials || !m_materials->contract || workspace == 0 || threads < 1 ||
        threads > GGML_MAX_N_THREADS) {
      throw std::invalid_argument("GGUF_CPU_INDEXER_CONFIGURATION");
    }
    m_graph = nativeReadGgufPipelineGraph(*m_materials);
    const auto& f = m_graph.compressedAttention;
    const auto& a = m_graph.windowAttention;
    if (m_graph.hiddenSize == 0 || m_graph.hiddenSize > 65536 ||
        m_graph.maxContextTokens == 0 ||
        m_graph.maxContextTokens > std::numeric_limits<std::int32_t>::max() ||
        a.queryRank == 0 || a.queryRank > m_graph.hiddenSize || a.keyWidth > 1024 ||
        f.indexWidth > 1024 || f.indexHeads == 0 || f.indexHeads > 256 || f.indexTopK == 0 ||
        !supportsGgufCompressedRotary(m_graph)) {
      throw std::invalid_argument("GGUF_CPU_INDEXER_METADATA");
    }
    std::map<std::string, Weight> tensors;
    for (const auto& shard : m_materials->shards) {
      for (const auto& tensor : shard.tensors) {
        if (!tensors.emplace(tensor.name, Weight{&shard, &tensor}).second)
          throw std::invalid_argument("GGUF_CPU_INDEXER_DUPLICATE: " + tensor.name);
      }
    }
    const auto& role = *m_materials->contract;
    for (auto layer = role.layerBegin; layer < role.layerEnd; ++layer) {
      if (m_graph.layers.at(layer).indexSource != layer)
        continue;
      const auto prefix = "blk." + std::to_string(layer) + ".indexer.";
      const auto bind = [&](const char* suffix, const std::vector<std::uint64_t>& shape) {
        const auto key = prefix + suffix + ".weight";
        const auto found = tensors.find(key);
        if (found == tensors.end() || found->second.tensor->shape != shape ||
            (found->second.tensor->type != GgufTensorType::BF16 &&
             found->second.tensor->type != GgufTensorType::F32)) {
          throw std::invalid_argument("GGUF_CPU_INDEXER_WEIGHT: " + key);
        }
        return found->second;
      };
      m_layers.emplace(layer, Layer{
        bind("attn_q_b", {a.queryRank, std::uint64_t{f.indexWidth} * f.indexHeads}),
        bind("proj", {m_graph.hiddenSize, f.indexHeads})});
    }
  }

  GgufIndexSelection
  run(std::uint64_t layer, std::uint64_t begin, const std::vector<float>& input,
      const std::vector<float>& queryLatents, std::uint64_t kvLayer,
      const std::vector<std::uint16_t>& compressedKv, const GgufIndexSelection* candidate,
      const std::function<void()>& requireActive)
  {
    const auto active = [&] {
      if (requireActive)
        requireActive();
    };
    active();
    std::unique_lock<std::mutex> lock(m_execution, std::try_to_lock);
    if (!lock.owns_lock())
      throw std::runtime_error("GGUF_CPU_INDEXER_BUSY");
    const auto found = m_layers.find(layer);
    if (found == m_layers.end())
      throw std::invalid_argument("GGUF_CPU_INDEXER_NOT_WRITER");
    const auto& info = m_graph.layers[layer];
    const auto& f = m_graph.compressedAttention;
    const auto& a = m_graph.windowAttention;
    const auto hidden = m_graph.hiddenSize;
    const auto tokens = input.size() / hidden;
    if (tokens == 0 || input.size() % hidden || begin >= m_graph.maxContextTokens ||
        tokens > m_graph.maxContextTokens - begin || queryLatents.size() % a.queryRank ||
        queryLatents.size() / a.queryRank != tokens ||
        !std::all_of(input.begin(), input.end(), finite) ||
        !std::all_of(queryLatents.begin(), queryLatents.end(), finite)) {
      throw std::invalid_argument("GGUF_CPU_INDEXER_INPUT");
    }
    if (info.kvSource != kvLayer)
      throw std::invalid_argument("GGUF_CPU_INDEXER_KV_OWNER");
    const auto rowWidth = a.keyWidth + f.indexWidth;
    const auto maxRows = (begin + tokens) / info.compressRatio;
    if (compressedKv.size() / rowWidth != maxRows || compressedKv.size() % rowWidth)
      throw std::invalid_argument("GGUF_CPU_INDEXER_KV_ROWS");
    if (candidate != nullptr) {
      if (!info.candidateSource || candidate->m_candidateBlocks.size() != tokens)
        throw std::invalid_argument("GGUF_CPU_INDEXER_CANDIDATE");
      requireSelection(*candidate, *info.candidateSource, begin, tokens,
                       "GGUF_CPU_INDEXER_CANDIDATE");
    }
    else if (info.candidateSource) {
      throw std::invalid_argument("GGUF_CPU_INDEXER_CANDIDATE");
    }

    const auto produceBlocks = f.candidateLayer == layer;
    const auto maxBlocks = produceBlocks ? (maxRows + f.candidateBlockSize - 1) /
                                           f.candidateBlockSize : 0;
    auto available = m_workspace;
    const auto charge = [&](std::uint64_t bytes) {
      if (bytes > available)
        throw std::runtime_error("GGUF_CPU_INDEXER_WORKSPACE");
      available -= bytes;
    };
    const auto resultBytesPerToken = sizeof(std::vector<std::uint32_t>) * (produceBlocks ? 2 : 1) +
      (std::min<std::uint64_t>(maxRows, f.indexTopK) +
       std::min<std::uint64_t>(maxBlocks, f.candidateTopK)) * sizeof(std::uint32_t);
    charge(tokens * resultBytesPerToken);
    GgufIndexSelection result;
    result.m_materials = m_materials;
    result.m_layer = layer;
    result.m_beginPosition = begin;
    result.m_rows.resize(tokens);
    if (produceBlocks)
      result.m_candidateBlocks.resize(tokens);
    if (maxRows == 0)
      return result;

    if (tokens > std::numeric_limits<std::size_t>::max() / maxRows)
      throw std::runtime_error("GGUF_CPU_INDEXER_WORKSPACE");
    charge(tokens * maxRows * sizeof(ggml_fp16_t));
    charge(tokens * sizeof(std::int32_t));
    charge((1U << 20) * std::uint64_t{2});
    charge(maxRows * sizeof(std::uint32_t) + maxBlocks * (sizeof(float) + sizeof(std::uint32_t)));
    const auto graphBytes = ggml_tensor_overhead() * GRAPH_NODES +
                            ggml_graph_overhead_custom(GRAPH_NODES, false);
    charge(graphBytes);
    std::unique_ptr<ggml_context, decltype(&ggml_free)> context(
      ggml_init({graphBytes, nullptr, true}), ggml_free);
    if (!context)
      throw std::runtime_error("GGUF_CPU_INDEXER_GRAPH_ALLOC");
    auto* ctx = context.get();
    std::array<std::vector<std::uint8_t>, 2> ranges;
    const auto load = [&](const Weight& source, std::size_t slot) {
      active();
      const auto& tensor = *source.tensor;
      charge(tensor.dataBytes);
      auto& range = ranges[slot];
      range = nativeReadGgufTensorRange(source.shard->path, *source.shard,
                                       tensor.name, 0, tensor.dataBytes);
      const auto type = tensor.type == GgufTensorType::BF16 ? GGML_TYPE_BF16 : GGML_TYPE_F32;
      auto* weight = ggml_new_tensor_2d(ctx, type, tensor.shape[0], tensor.shape[1]);
      if (range.size() != ggml_nbytes(weight))
        throw std::runtime_error("GGUF_CPU_INDEXER_WEIGHT_BYTES");
      weight->data = range.data();
      return weight;
    };
    std::vector<std::int32_t> positions(tokens);
    const auto hiddenRow = ggml_new_tensor_2d(ctx, GGML_TYPE_F32, hidden, tokens);
    hiddenRow->data = const_cast<float*>(input.data());
    const auto qr = ggml_new_tensor_2d(ctx, GGML_TYPE_F32, a.queryRank, tokens);
    qr->data = const_cast<float*>(queryLatents.data());
    auto* q = ggml_mul_mat(ctx, load(found->second.query, 0), qr);
    q = ggml_reshape_3d(ctx, q, f.indexWidth, f.indexHeads, tokens);
    auto* pos = ggml_new_tensor_1d(ctx, GGML_TYPE_I32, tokens);
    pos->data = positions.data();
    q = applyGgufCompressedRotary(ctx, q, pos, a.rotaryWidth, f);
    auto* weights = ggml_mul_mat(ctx, load(found->second.headWeights, 1), hiddenRow);
    weights = ggml_scale(ctx, weights, 1.0f / std::sqrt(float(f.indexWidth * f.indexHeads)));
    auto* packed = ggml_new_tensor_2d(ctx, GGML_TYPE_F16, rowWidth, maxRows);
    packed->data = const_cast<std::uint16_t*>(compressedKv.data());
    auto* indexKeys = ggml_view_3d(ctx, packed, f.indexWidth, 1, maxRows, packed->nb[1],
                                   packed->nb[1], a.keyWidth * sizeof(ggml_fp16_t));
    const auto masked = ggml_fp32_to_fp16(-std::numeric_limits<float>::infinity());
    std::vector<ggml_fp16_t> mask(tokens * maxRows, masked);
    for (std::size_t token = 0; token < tokens; ++token) {
      active();
      positions[token] = static_cast<std::int32_t>(begin + token);
      const auto visible = (begin + token + 1) / info.compressRatio;
      std::fill_n(mask.begin() + token * maxRows, visible, ggml_fp32_to_fp16(0.0f));
    }
    auto* maskTensor = ggml_new_tensor_2d(ctx, GGML_TYPE_F16, maxRows, tokens);
    maskTensor->data = mask.data();
    auto* scores = ggml_lightning_indexer(ctx, q, indexKeys, weights, maskTensor);
    auto* graph = ggml_new_graph_custom(ctx, GRAPH_NODES, false);
    ggml_set_output(scores);
    ggml_build_forward_expand(graph, scores);
    const auto storage = computeGgufCpuAllocatedGraph(graph, m_threads, available,
                                                     requireActive, SCOPE);

    std::vector<std::uint32_t> selected;
    selected.reserve(maxRows);
    std::vector<float> blockScores;
    std::vector<std::uint32_t> selectedBlocks;
    blockScores.reserve(maxBlocks);
    selectedBlocks.reserve(maxBlocks);
    for (std::size_t token = 0; token < tokens; ++token) {
      active();
      const auto visible = (begin + token + 1) / info.compressRatio;
      if (visible == 0)
        continue;
      const auto* score = static_cast<const float*>(scores->data) + token * maxRows;
      if (!std::all_of(score, score + visible, finite))
        throw std::runtime_error("GGUF_CPU_INDEXER_NUMERICS");
      if (produceBlocks) {
        const auto blocks = (visible + f.candidateBlockSize - 1) / f.candidateBlockSize;
        blockScores.resize(blocks);
        for (std::size_t block = 0; block < blocks; ++block) {
          const auto first = block * f.candidateBlockSize;
          const auto stop = std::min<std::uint64_t>(visible, first + f.candidateBlockSize);
          blockScores[block] = *std::max_element(score + first, score + stop);
        }
        blockScores.back() = std::numeric_limits<float>::infinity();
        selectedBlocks.resize(blocks);
        std::iota(selectedBlocks.begin(), selectedBlocks.end(), 0u);
        keepBest(selectedBlocks, blockScores.data(), f.candidateTopK);
        result.m_candidateBlocks[token] = selectedBlocks;
      }
      selected.clear();
      if (candidate) {
        for (const auto block : candidate->m_candidateBlocks[token]) {
          const auto start = std::uint64_t{block} * f.candidateBlockSize;
          const auto end = std::min<std::uint64_t>(visible, start + f.candidateBlockSize);
          for (auto row = start; row < end; ++row)
            selected.push_back(row);
        }
      }
      else {
        selected.resize(visible);
        std::iota(selected.begin(), selected.end(), 0u);
      }
      keepBest(selected, score, f.indexTopK);
      result.m_rows[token] = selected;
    }
    active();
    return result;
  }

  const GgufIndexSelection::TokenRows&
  resolve(std::uint64_t layer, std::uint64_t begin, std::size_t tokens,
          const GgufIndexSelection& selection) const
  {
    const auto& role = *m_materials->contract;
    if (layer < role.layerBegin || layer >= role.layerEnd || !m_graph.layers[layer].indexSource)
      throw std::invalid_argument("GGUF_CPU_INDEXER_CONSUMER");
    requireSelection(selection, *m_graph.layers[layer].indexSource, begin, tokens,
                     "GGUF_CPU_INDEXER_SELECTION");
    return selection.m_rows;
  }

private:
  void
  requireSelection(const GgufIndexSelection& selection, std::uint64_t writer,
                   std::uint64_t begin, std::size_t tokens, const char* reason) const
  {
    if (selection.m_materials.lock() != m_materials || selection.m_layer != writer ||
        selection.m_beginPosition != begin || selection.m_rows.size() != tokens) {
      throw std::invalid_argument(reason);
    }
  }

  std::shared_ptr<const GgufPipelineMaterials> m_materials;
  std::uint64_t m_workspace;
  int m_threads;
  GgufPipelineGraph m_graph;
  std::map<std::uint64_t, Layer> m_layers;
  std::mutex m_execution;
};

GgufCpuIndexer::GgufCpuIndexer(std::shared_ptr<const GgufPipelineMaterials> materials,
                               std::uint64_t maxWorkspaceBytes, int threads)
  : m_impl(std::make_unique<Impl>(std::move(materials), maxWorkspaceBytes, threads))
{
}

GgufCpuIndexer::~GgufCpuIndexer() = default;

GgufIndexSelection
GgufCpuIndexer::run(std::uint64_t layer, std::uint64_t beginPosition,
                    const std::vector<float>& input, const std::vector<float>& queryLatents,
                    std::uint64_t kvLayer, const std::vector<std::uint16_t>& compressedKv,
                    const GgufIndexSelection* candidate, const std::function<void()>& requireActive)
{
  return m_impl->run(layer, beginPosition, input, queryLatents, kvLayer, compressedKv, candidate,
                     requireActive);
}

const GgufIndexSelection::TokenRows&
GgufCpuIndexer::resolve(std::uint64_t layer, std::uint64_t beginPosition, std::size_t tokens,
                        const GgufIndexSelection& selection) const
{
  return m_impl->resolve(layer, beginPosition, tokens, selection);
}

} // namespace ndnsf::di::deepseek
