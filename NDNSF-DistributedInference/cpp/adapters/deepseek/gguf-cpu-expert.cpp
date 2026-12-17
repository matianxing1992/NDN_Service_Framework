#include "NDNSF-DistributedInference/cpp/adapters/deepseek/gguf-cpu-expert.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/gguf-cpu-graph.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/request-work-statistics.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <list>
#include <map>
#include <numeric>
#include <set>
#include <stdexcept>
#include <tuple>

namespace ndnsf::di::deepseek {
namespace {

constexpr std::size_t GATE = 0;
constexpr std::size_t UP = 1;
constexpr std::size_t DOWN = 2;
constexpr std::size_t GRAPH_NODES = 16;

ggml_tensor*
makeExpertActivation(ggml_context* ctx, ggml_tensor* gate, ggml_tensor* up, float clamp)
{
  return clamp > 1e-6f ? ggml_swiglu_clamp(ctx, gate, up, clamp)
                       : ggml_swiglu_split(ctx, gate, up);
}

std::vector<float>
roundQ8kInput(const std::vector<float>& input, ggml_type weightType, std::size_t columns,
              const std::function<void()>& active)
{
  // The pinned SDK exposes the CPU contraction's quantizer. Q8_K has an FP32
  // scale, 256 signed codes, and 16 int16 block sums. Only the first two fields
  // are needed to expand the operand for the device's F32 matrix operation.
  constexpr std::size_t BLOCK_ELEMENTS = 256;
  constexpr auto BLOCK_BYTES = sizeof(float) + BLOCK_ELEMENTS + 16 * sizeof(std::int16_t);
  const auto* q8k = ggml_get_type_traits_cpu(GGML_TYPE_Q8_K);
  if (ggml_get_type_traits_cpu(weightType)->vec_dot_type != GGML_TYPE_Q8_K ||
      !q8k->from_float || ggml_blck_size(GGML_TYPE_Q8_K) != BLOCK_ELEMENTS ||
      ggml_type_size(GGML_TYPE_Q8_K) != BLOCK_BYTES || columns % BLOCK_ELEMENTS != 0) {
    throw std::runtime_error("GGUF_EXPERT_BACKEND_ACTIVATION_ABI");
  }
  std::vector<std::uint8_t> encoded(ggml_row_size(GGML_TYPE_Q8_K, columns));
  std::vector<float> rounded(input.size());
  for (std::size_t row = 0; row < input.size(); row += columns) {
    active();
    q8k->from_float(input.data() + row, encoded.data(), columns);
    for (std::size_t col = 0; col < columns; col += BLOCK_ELEMENTS) {
      const auto* block = encoded.data() + col / BLOCK_ELEMENTS * BLOCK_BYTES;
      float scale;
      std::memcpy(&scale, block, sizeof(scale));
      std::array<std::int8_t, BLOCK_ELEMENTS> codes;
      std::memcpy(codes.data(), block + sizeof(scale), codes.size());
      std::transform(codes.begin(), codes.end(), rounded.begin() + row + col,
                     [scale](auto code) { return scale * code; });
    }
  }
  return rounded;
}

ggml_type
matrixType(GgufTensorType type)
{
  switch (type) {
    case GgufTensorType::F32: return GGML_TYPE_F32;
    case GgufTensorType::Q4_K: return GGML_TYPE_Q4_K;
    case GgufTensorType::Q5_K: return GGML_TYPE_Q5_K;
    case GgufTensorType::Q6_K: return GGML_TYPE_Q6_K;
    case GgufTensorType::Q8_0: return GGML_TYPE_Q8_0;
    case GgufTensorType::IQ1_S: return GGML_TYPE_IQ1_S;
    case GgufTensorType::IQ1_M: return GGML_TYPE_IQ1_M;
    case GgufTensorType::IQ2_XXS: return GGML_TYPE_IQ2_XXS;
    case GgufTensorType::IQ2_XS: return GGML_TYPE_IQ2_XS;
    case GgufTensorType::IQ2_S: return GGML_TYPE_IQ2_S;
    default: throw std::invalid_argument("GGUF_CPU_EXPERT_TYPE");
  }
}

struct Weight
{
  const GgufShardIndex* shard = nullptr;
  const GgufTensorInfo* tensor = nullptr;
  std::uint64_t bytes = 0;
};

using Weights = std::array<Weight, 3>;
using ExpertKey = std::pair<std::uint64_t, std::optional<std::uint64_t>>;
using ExpertContext = std::unique_ptr<ggml_context, decltype(&ggml_free)>;
using ExpertBuffer = std::unique_ptr<ggml_backend_buffer, decltype(&ggml_backend_buffer_free)>;

struct BackendWeights
{
  ExpertKey key;
  ExpertContext context{nullptr, ggml_free};
  ExpertBuffer buffer{nullptr, ggml_backend_buffer_free};
  std::array<ggml_tensor*, 3> matrices{};
};

ggml_tensor*
makeExpertMatrix(ggml_context* context, const Weight& weight)
{
  return ggml_new_tensor_2d(context, matrixType(weight.tensor->type),
                           weight.tensor->shape[0], weight.tensor->shape[1]);
}

struct MoeWeights
{
  Weight router;
  Weight bias;
  Weights shared;
};

struct RoutedRow
{
  std::uint64_t expert;
  std::size_t token;
  std::size_t rank;
};

void
chargeWorkspace(std::uint64_t& workspace, std::uint64_t bytes)
{
  if (bytes > workspace)
    throw std::runtime_error("GGUF_CPU_EXPERT_WORKSPACE");
  workspace -= bytes;
}

GgufExpertBytes
readFixedWeight(const Weight& weight)
{
  return std::make_shared<const std::vector<std::uint8_t>>(nativeReadGgufTensorRange(
    weight.shard->path, *weight.shard, weight.tensor->name, 0, weight.bytes));
}

struct ShardSupply
{
  ShardSupply(const std::shared_ptr<const GgufShardIndex>& index, std::uint64_t capacity)
    : cache(index->path, index, capacity)
    , supply(index->path, index, cache)
  {
  }

  GgufExpertCache cache;
  GgufExpertSupply supply;
};

struct DeviceExpertWork
{
  std::uint64_t hits = 0;
  std::uint64_t misses = 0;
  std::uint64_t uploadBytes = 0;
  std::uint64_t downloadBytes = 0;
  std::uint64_t weightPeakBytes = 0;
  std::uint64_t graphPeakBytes = 0;
};

} // namespace

GgufExpertBackend
makeGgufCudaExpertBackend(std::uint32_t device, std::uint64_t weightBytes,
                         std::uint64_t graphBytes)
{
  if (weightBytes == 0 || graphBytes == 0)
    throw std::invalid_argument("GGUF_CUDA_EXPERT_BUDGET");
  const auto registry = ggml_backend_reg_by_name("CUDA");
  if (!registry || device >= ggml_backend_reg_dev_count(registry))
    throw std::runtime_error("GGUF_CUDA_EXPERT_DEVICE_UNAVAILABLE");
  const auto slot = ggml_backend_reg_dev_get(registry, device);
  const auto name = "CUDA" + std::to_string(device);
  if (!slot || ggml_backend_dev_type(slot) != GGML_BACKEND_DEVICE_TYPE_GPU ||
      name != ggml_backend_dev_name(slot))
    throw std::runtime_error("GGUF_CUDA_EXPERT_DEVICE_MISMATCH");
  std::shared_ptr<ggml_backend> backend(ggml_backend_dev_init(slot, nullptr), ggml_backend_free);
  if (!backend || ggml_backend_get_device(backend.get()) != slot ||
      ggml_backend_buft_is_host(ggml_backend_get_default_buffer_type(backend.get())))
    throw std::runtime_error("GGUF_CUDA_EXPERT_DEVICE_INIT");
  return {std::move(backend), weightBytes, graphBytes};
}

class GgufCpuExpert::Impl
{
public:
  Impl(std::shared_ptr<const GgufPipelineMaterials> materials, std::uint64_t maxHostCacheBytes,
       std::uint64_t maxWorkspaceBytes, int threads, GgufExpertBackend backend)
    : m_materials(std::move(materials))
    , m_workspaceLimit(maxWorkspaceBytes)
    , m_threads(threads)
    , m_backend(std::move(backend))
  {
    if (!m_materials || !m_materials->contract || m_threads < 1 ||
        m_threads > GGML_MAX_N_THREADS || m_workspaceLimit == 0) {
      throw std::invalid_argument("GGUF_CPU_EXPERT_CONFIGURATION");
    }
    const auto& contract = *m_materials->contract;
    if (m_backend.handle ? (m_backend.weightBytes == 0 || m_backend.graphBytes == 0) :
                           (m_backend.weightBytes != 0 || m_backend.graphBytes != 0))
      throw std::invalid_argument("GGUF_EXPERT_BACKEND_BUDGET");
    if (contract.ggufMaterialIndexDigest.empty() || contract.adapterId != "deepseek-v41")
      throw std::invalid_argument("GGUF_CPU_EXPERT_ROLE");
    const auto graph = nativeReadGgufPipelineGraph(*m_materials);
    if (graph.routedExpertClamps.size() != graph.layers.size())
      throw std::invalid_argument("GGUF_CPU_EXPERT_CLAMP_MISSING");
    m_clamps = graph.routedExpertClamps;
    m_sharedClamps = graph.sharedExpertClamps;
    m_routing = graph.moeRouting;
    m_firstLayer = contract.layerBegin;
    m_hidden = graph.hiddenSize;

    std::map<std::string, Weight> tensors;
    for (const auto& shard : m_materials->shards) {
      if (shard.blockDigests.empty())
        throw std::invalid_argument("GGUF_CPU_EXPERT_UNVERIFIED_SHARD");
      for (const auto& tensor : shard.tensors) {
        if (!tensors.emplace(tensor.name, Weight{&shard, &tensor, 0}).second)
          throw std::invalid_argument("GGUF_CPU_EXPERT_DUPLICATE_WEIGHT");
      }
    }
    const std::array<const char*, 3> names{
      "ffn_gate_exps.weight", "ffn_up_exps.weight", "ffn_down_exps.weight"};
    std::set<const GgufShardIndex*> expertShards;
    for (auto layer = m_firstLayer; layer < contract.layerEnd; ++layer) {
      Weights weights;
      const auto prefix = "blk." + std::to_string(layer) + ".";
      for (std::size_t step = 0; step < names.size(); ++step) {
        const auto found = tensors.find(prefix + names[step]);
        if (found == tensors.end())
          throw std::invalid_argument("GGUF_CPU_EXPERT_WEIGHT_MISSING: " + prefix + names[step]);
        auto weight = found->second;
        const auto& tensor = *weight.tensor;
        const auto type = matrixType(tensor.type);
        if (tensor.shape.size() != 3 || tensor.shape[0] > std::numeric_limits<int>::max() ||
            tensor.shape[1] > std::numeric_limits<int>::max() ||
            ggml_blck_size(type) !=
              static_cast<std::int64_t>(nativeGgufTypeBlockElements(tensor.type)) ||
            ggml_type_size(type) != nativeGgufTypeBlockBytes(tensor.type) ||
            tensor.shape[0] % ggml_blck_size(type) != 0) {
          throw std::invalid_argument("GGUF_CPU_EXPERT_WEIGHT_GEOMETRY: " + tensor.name);
        }
        weight.bytes = nativeGgufRoutedExpertSlice(*weight.shard, tensor.name, 0).bytes;
        weights[step] = weight;
        expertShards.insert(weight.shard);
      }
      const auto& gate = weights[GATE].tensor->shape;
      const auto& down = weights[DOWN].tensor->shape;
      if (gate != weights[UP].tensor->shape || gate[0] != m_hidden || down[0] != gate[1] ||
          down[1] != m_hidden || down[2] != gate[2]) {
        throw std::invalid_argument("GGUF_CPU_EXPERT_WEIGHT_GEOMETRY: " + prefix);
      }
      m_weights.push_back(weights);
      if (m_routing.expertCount != 0)
        m_moeWeights.push_back(bindMoeWeights(tensors, prefix, gate));
    }
    const auto capacity = maxHostCacheBytes / expertShards.size();
    for (const auto* shard : expertShards) {
      m_supply.try_emplace(shard, std::shared_ptr<const GgufShardIndex>(m_materials, shard),
                           capacity);
    }
  }

  std::vector<float>
  run(std::uint64_t layer, std::uint64_t expert, const std::vector<float>& input,
      GgufExpertTier tier, const std::function<void()>& requireActive)
  {
    const auto active = [&] {
      if (requireActive)
        requireActive();
    };
    active();
    std::unique_lock<std::mutex> lock(m_compute, std::try_to_lock);
    if (!lock.owns_lock())
      throw std::runtime_error("GGUF_CPU_EXPERT_BUSY");
    if (layer < m_firstLayer || layer - m_firstLayer >= m_weights.size())
      throw std::invalid_argument("GGUF_CPU_EXPERT_LAYER");
    const auto& weights = m_weights[layer - m_firstLayer];
    if (expert >= weights[GATE].tensor->shape[2] ||
        (tier != GgufExpertTier::NVME && tier != GgufExpertTier::HOST)) {
      throw std::invalid_argument("GGUF_CPU_EXPERT_SELECTION");
    }
    requireValidInput(input);
    return runTriplet({layer, expert}, weights, input, m_clamps[layer], m_workspaceLimit,
      tier == GgufExpertTier::NVME, requireActive, [&](const Weight& weight) {
        return m_supply.at(weight.shard).supply.acquire(weight.tensor->name, expert, tier);
      });
  }

  GgufCpuMoeResult
  runMoe(std::uint64_t layer, const std::vector<float>& input, GgufExpertTier tier,
         const std::function<void()>& requireActive, const NativeTensorObserver& observeTensor,
         NativeWorkStatistics* statistics)
  {
    if (requireActive)
      requireActive();
    std::unique_lock<std::mutex> lock(m_compute, std::try_to_lock);
    if (!lock.owns_lock())
      throw std::runtime_error("GGUF_CPU_EXPERT_BUSY");
    if (layer < m_firstLayer || layer - m_firstLayer >= m_moeWeights.size() ||
        (tier != GgufExpertTier::NVME && tier != GgufExpertTier::HOST)) {
      throw std::invalid_argument("GGUF_CPU_MOE_LAYER");
    }
    requireValidInput(input);
    const auto hostBefore = statistics ? hostCacheWork() : GgufExpertCache::Stats{};
    const auto deviceBefore = m_deviceWork;
    std::uint64_t directPayloadBytes = 0;
    const auto idx = layer - m_firstLayer;
    const auto& weights = m_moeWeights[idx];
    const auto tokens = input.size() / m_hidden;
    const auto topK = m_routing.topK;
    auto workspace = m_workspaceLimit;
    // Account output, grouped inputs, per-token route vectors and rank-ordered results.
    constexpr auto ROUTE_BYTES = sizeof(RoutedRow) + sizeof(std::uint64_t) + sizeof(float);
    const auto perToken = (std::uint64_t{2} + topK) * m_hidden * sizeof(float) +
                          topK * ROUTE_BYTES + sizeof(DeepSeekV41MoeRoute);
    if (tokens > std::numeric_limits<int>::max() || tokens > workspace / perToken ||
        tokens > std::numeric_limits<std::size_t>::max() / perToken) {
      throw std::runtime_error("GGUF_CPU_EXPERT_WORKSPACE");
    }
    chargeWorkspace(workspace, tokens * perToken);
    GgufCpuMoeResult result;
    result.routes = route(weights, input, workspace, requireActive);
    std::vector<RoutedRow> groups;
    groups.reserve(tokens * topK);
    for (std::size_t token = 0; token < tokens; ++token) {
      for (std::size_t rank = 0; rank < topK; ++rank)
        groups.push_back({result.routes[token].expertIds[rank], token, rank});
    }
    std::sort(groups.begin(), groups.end(), [](const auto& lhs, const auto& rhs) {
      return std::tie(lhs.expert, lhs.token) < std::tie(rhs.expert, rhs.token);
    });
    std::vector<float> weighted(input.size() * topK);
    std::vector<float> grouped;
    grouped.reserve(input.size());
    for (auto first = groups.begin(); first != groups.end();) {
      const auto id = first->expert;
      const auto last = std::find_if(first, groups.end(), [id](const auto& row) {
        return row.expert != id;
      });
      grouped.clear();
      for (auto row = first; row != last; ++row) {
        const auto* start = input.data() + row->token * m_hidden;
        grouped.insert(grouped.end(), start, start + m_hidden);
      }
      const auto contribution = runTriplet({layer, id}, m_weights[idx], grouped, m_clamps[layer],
        workspace, tier == GgufExpertTier::NVME, requireActive, [&](const Weight& weight) {
          auto data = m_supply.at(weight.shard).supply.acquire(weight.tensor->name, id, tier);
          if (tier == GgufExpertTier::NVME)
            directPayloadBytes += data->size();
          return data;
        });
      for (auto row = first; row != last; ++row) {
        const auto* source = contribution.data() + (row - first) * m_hidden;
        auto* destination = weighted.data() + (row->token * topK + row->rank) * m_hidden;
        const auto scale = result.routes[row->token].weights[row->rank];
        for (std::size_t col = 0; col < m_hidden; ++col)
          destination[col] = source[col] * scale;
      }
      first = last;
    }
    result.output = runTriplet({layer, std::nullopt}, weights.shared, input, m_sharedClamps[layer],
                               workspace, true, requireActive, readFixedWeight);
    if (observeTensor) {
      std::vector<std::int32_t> ids;
      std::vector<float> scaledWeights;
      ids.reserve(tokens * topK);
      scaledWeights.reserve(tokens * topK);
      for (const auto& route : result.routes) {
        // The admitted routing policy limits expert IDs to at most 4096.
        ids.insert(ids.end(), route.expertIds.begin(), route.expertIds.end());
        scaledWeights.insert(scaledWeights.end(), route.weights.begin(), route.weights.end());
      }
      const auto suffix = "-" + std::to_string(layer);
      const auto rows = static_cast<std::int64_t>(tokens);
      observeGgufTensor(observeTensor, "ffn_moe_topk" + suffix, {rows, topK}, ids);
      observeGgufTensor(observeTensor, "ffn_moe_weights_scaled" + suffix, {rows, topK}, scaledWeights);
      observeGgufTensor(observeTensor, "ffn_shexp" + suffix, {rows, m_hidden}, result.output);
    }
    for (std::size_t token = 0; token < tokens; ++token) {
      if (requireActive)
        requireActive();
      for (std::size_t col = 0; col < m_hidden; ++col) {
        const auto* first = weighted.data() + token * topK * m_hidden + col;
        auto sum = *first;
        for (std::size_t rank = 1; rank < topK; ++rank)
          sum += first[rank * m_hidden];
        auto& value = result.output[token * m_hidden + col];
        value += sum;
        if (!std::isfinite(value))
          throw std::runtime_error("GGUF_CPU_MOE_OUTPUT");
      }
    }
    if (requireActive)
      requireActive();
    if (statistics) {
      const auto hostAfter = hostCacheWork();
      const auto name = "gguf.layer." + std::to_string(layer);
      statistics->addCount(name + ".hostSliceHits", hostAfter.hits - hostBefore.hits);
      statistics->addCount(name + ".hostSliceMisses", hostAfter.misses - hostBefore.misses);
      statistics->addCount(name + ".deviceTripletHits", m_deviceWork.hits - deviceBefore.hits);
      statistics->addCount(name + ".deviceTripletMisses",
                           m_deviceWork.misses - deviceBefore.misses);
      const auto hostPayloadBytes = hostAfter.filePayloadBytes - hostBefore.filePayloadBytes;
      statistics->addCount("gguf.routedWeightFilePayloadBytes",
                           directPayloadBytes + hostPayloadBytes);
      statistics->addCount("gguf.hostToDeviceBytes",
                           m_deviceWork.uploadBytes - deviceBefore.uploadBytes);
      statistics->addCount("gguf.deviceToHostBytes",
                           m_deviceWork.downloadBytes - deviceBefore.downloadBytes);
      statistics->observeMaximum("gguf.managedDeviceWeightPeakBytes", m_deviceWork.weightPeakBytes);
      statistics->observeMaximum("gguf.managedDeviceGraphPeakBytes", m_deviceWork.graphPeakBytes);
    }
    return result;
  }

private:
  GgufExpertCache::Stats
  hostCacheWork() const
  {
    GgufExpertCache::Stats work;
    for (const auto& [shard, supply] : m_supply) {
      const auto current = supply.cache.stats();
      work.hits += current.hits;
      work.misses += current.misses;
      work.filePayloadBytes += current.filePayloadBytes;
    }
    return work;
  }

  MoeWeights
  bindMoeWeights(const std::map<std::string, Weight>& tensors, const std::string& prefix,
                 const std::vector<std::uint64_t>& routedShape) const
  {
    constexpr std::uint32_t SQRT_SOFTPLUS = 4;
    if (m_routing.gatingFunction != SQRT_SOFTPLUS || m_routing.expertCount > 4096 ||
        m_routing.topK == 0 || m_routing.topK > m_routing.expertCount ||
        m_routing.groupCount > 1 || m_routing.usedGroupCount > 1 ||
        m_routing.sharedExpertCount != 1 || !m_routing.normalizeWeights ||
        !m_routing.weightScale || routedShape[1] != m_routing.intermediateSize ||
        routedShape[2] != m_routing.expertCount) {
      throw std::invalid_argument("GGUF_CPU_MOE_ROUTING_POLICY");
    }
    const auto get = [&](const char* name, const std::vector<std::uint64_t>& shape) {
      const auto found = tensors.find(prefix + name);
      if (found == tensors.end() || found->second.tensor->shape != shape)
        throw std::invalid_argument("GGUF_CPU_MOE_WEIGHT_GEOMETRY: " + prefix + name);
      auto weight = found->second;
      weight.bytes = weight.tensor->dataBytes;
      return weight;
    };
    const auto router = get("ffn_gate_inp.weight", {m_hidden, m_routing.expertCount});
    const auto bias = get("exp_probs_b.bias", {m_routing.expertCount});
    if ((router.tensor->type != GgufTensorType::BF16 && router.tensor->type != GgufTensorType::F32) ||
        bias.tensor->type != GgufTensorType::F32) {
      throw std::invalid_argument("GGUF_CPU_MOE_ROUTER_TYPE");
    }
    const auto width = m_routing.intermediateSize;
    Weights shared{get("ffn_gate_shexp.weight", {m_hidden, width}),
                   get("ffn_up_shexp.weight", {m_hidden, width}),
                   get("ffn_down_shexp.weight", {width, m_hidden})};
    for (const auto& weight : shared) {
      const auto type = matrixType(weight.tensor->type);
      if (weight.tensor->shape[0] % ggml_blck_size(type) != 0 ||
          ggml_type_size(type) != nativeGgufTypeBlockBytes(weight.tensor->type)) {
        throw std::invalid_argument("GGUF_CPU_MOE_SHARED_TYPE");
      }
    }
    return {router, bias, std::move(shared)};
  }

  std::vector<DeepSeekV41MoeRoute>
  route(const MoeWeights& weights, const std::vector<float>& input, std::uint64_t workspace,
        const std::function<void()>& requireActive) const
  {
    const auto tokens = input.size() / m_hidden;
    const auto count = m_routing.expertCount;
    chargeWorkspace(workspace, weights.router.bytes);
    chargeWorkspace(workspace, weights.bias.bytes);
    chargeWorkspace(workspace, 1U << 20);
    chargeWorkspace(workspace, std::uint64_t{m_hidden} * sizeof(float) +
                    std::uint64_t{count} * sizeof(std::uint64_t));
    if (tokens > workspace / (std::uint64_t{count} * sizeof(float)) ||
        tokens > std::numeric_limits<std::size_t>::max() / count) {
      throw std::runtime_error("GGUF_CPU_EXPERT_WORKSPACE");
    }
    if (requireActive)
      requireActive();
    const auto router = readFixedWeight(weights.router);
    const auto bias = readFixedWeight(weights.bias);
    const auto* correction = reinterpret_cast<const float*>(bias->data());
    std::vector<float> logits(tokens * count);
    if (weights.router.tensor->type == GgufTensorType::F32) {
      // Reference computes the router logits with ggml_mul_mat over the F32
      // gate weight and F32 input, accumulating in F32.
      constexpr int GRAPH_NODES = 8;
      const auto graphBytes = ggml_tensor_overhead() * GRAPH_NODES +
                              ggml_graph_overhead_custom(GRAPH_NODES, false);
      std::unique_ptr<ggml_context, decltype(&ggml_free)> context(
        ggml_init({graphBytes, nullptr, true}), ggml_free);
      if (!context)
        throw std::runtime_error("GGUF_CPU_MOE_ROUTER_GRAPH");
      auto* matrix = ggml_new_tensor_2d(context.get(), GGML_TYPE_F32, m_hidden, count);
      auto* sourceT = ggml_new_tensor_2d(context.get(), GGML_TYPE_F32, m_hidden, tokens);
      auto* logitsT = ggml_new_tensor_2d(context.get(), GGML_TYPE_F32, count, tokens);
      matrix->data = const_cast<std::uint8_t*>(router->data());
      sourceT->data = const_cast<float*>(input.data());
      logitsT->data = logits.data();
      auto* node = ggml_mul_mat(context.get(), matrix, sourceT);
      node->data = logits.data();
      auto* graph = ggml_new_graph_custom(context.get(), GRAPH_NODES, false);
      ggml_build_forward_expand(graph, node);
      auto plan = ggml_graph_plan(graph, m_threads, nullptr);
      if (computeGgufCpuGraph(graph, plan, requireActive) != GGML_STATUS_SUCCESS)
        throw std::runtime_error("GGUF_CPU_MOE_ROUTER_COMPUTE");
    }
    else {
      // The upstream BF16 gate path requests F32 source precision for a
      // non-quantized gate weight and accumulates in F32.  Convert the BF16
      // weight rows to F32 and keep the activation in F32; use float (not double)
      // accumulation to match the reference kernel.
      std::vector<float> decoded(m_hidden);
      for (std::size_t id = 0; id < count; ++id) {
        if (requireActive)
          requireActive();
        const auto offset = id * m_hidden;
        ggml_cpu_bf16_to_fp32(reinterpret_cast<const ggml_bf16_t*>(router->data()) + offset,
                              decoded.data(), m_hidden);
        for (std::size_t token = 0; token < tokens; ++token) {
          const auto* source = input.data() + token * m_hidden;
          float dot = 0.0f;
          for (std::size_t col = 0; col < m_hidden; ++col)
            dot += decoded[col] * source[col];
          logits[token * count + id] = dot;
        }
      }
    }
    std::vector<float> affinities(tokens * count);
    for (std::size_t token = 0; token < tokens; ++token) {
      for (std::size_t id = 0; id < count; ++id) {
        const auto logit = logits[token * count + id];
        const auto probability = std::sqrt(logit > 20.f ? logit : std::log1p(std::exp(logit)));
        if (!std::isfinite(logit) || !std::isfinite(probability + correction[id]))
          throw std::runtime_error("GGUF_CPU_MOE_ROUTER_NUMERICS");
        affinities[token * count + id] = probability;
      }
    }

    std::vector<DeepSeekV41MoeRoute> routes(tokens);
    std::vector<std::uint64_t> ids(count);
    for (std::size_t token = 0; token < tokens; ++token) {
      const auto* row = affinities.data() + token * count;
      std::iota(ids.begin(), ids.end(), 0);
      std::partial_sort(ids.begin(), ids.begin() + m_routing.topK, ids.end(),
        [&](auto lhs, auto rhs) {
          const auto a = row[lhs] + correction[lhs];
          const auto b = row[rhs] + correction[rhs];
          return a != b ? a > b : lhs < rhs;
        });
      auto& route = routes[token];
      route.expertIds.assign(ids.begin(), ids.begin() + m_routing.topK);
      route.weights.reserve(m_routing.topK);
      double total = 0;
      for (const auto id : route.expertIds)
        total += row[id];
      const auto denominator = static_cast<float>(total) + 1e-20f;
      for (const auto id : route.expertIds) {
        auto weight = row[id];
        if (*m_routing.normalizeWeights && m_routing.topK > 1)
          weight /= denominator;
        if (*m_routing.weightScale != 0.0f)
          weight *= *m_routing.weightScale;
        if (!std::isfinite(weight))
          throw std::runtime_error("GGUF_CPU_MOE_ROUTER_NUMERICS");
        route.weights.push_back(weight);
      }
    }
    return routes;
  }

  void
  requireValidInput(const std::vector<float>& input) const
  {
    if (input.empty() || input.size() % m_hidden != 0 ||
        !std::all_of(input.begin(), input.end(), [](float x) { return std::isfinite(x); })) {
      throw std::invalid_argument("GGUF_CPU_EXPERT_INPUT");
    }
  }

  const std::array<ggml_tensor*, 3>&
  backendWeights(const ExpertKey& key, const Weights& weights,
                 const std::function<void()>& active,
                 const std::function<GgufExpertBytes(const Weight&)>& acquire)
  {
    const auto found = std::find_if(m_backendWeights.begin(), m_backendWeights.end(),
      [&](const auto& item) { return item.key == key; });
    if (found != m_backendWeights.end()) {
      ++m_deviceWork.hits;
      m_backendWeights.splice(m_backendWeights.begin(), m_backendWeights, found);
      return m_backendWeights.front().matrices;
    }
    BackendWeights entry;
    entry.key = key;
    entry.context.reset(ggml_init({weights.size() * ggml_tensor_overhead(), nullptr, true}));
    if (!entry.context)
      throw std::runtime_error("GGUF_EXPERT_BACKEND_WEIGHT_CONTEXT");
    for (std::size_t i = 0; i < weights.size(); ++i)
      entry.matrices[i] = makeExpertMatrix(entry.context.get(), weights[i]);
    auto* backend = m_backend.handle.get();
    const auto type = ggml_backend_get_default_buffer_type(backend);
    const auto bytes = ggml_backend_alloc_ctx_tensors_from_buft_size(entry.context.get(), type);
    if (!bytes || bytes > m_backend.weightBytes)
      throw std::runtime_error("GGUF_EXPERT_BACKEND_WEIGHT_BUDGET");
    while (m_residentWeightBytes > m_backend.weightBytes - bytes) {
      m_residentWeightBytes -= ggml_backend_buffer_get_size(m_backendWeights.back().buffer.get());
      m_backendWeights.pop_back();
    }
    active();
    entry.buffer.reset(ggml_backend_alloc_ctx_tensors_from_buft(entry.context.get(), type));
    if (!entry.buffer || ggml_backend_buffer_get_size(entry.buffer.get()) != bytes)
      throw std::runtime_error("GGUF_EXPERT_BACKEND_WEIGHT_ALLOC");
    ggml_backend_buffer_set_usage(entry.buffer.get(), GGML_BACKEND_BUFFER_USAGE_WEIGHTS);
    for (std::size_t i = 0; i < weights.size(); ++i) {
      active();
      const auto lease = acquire(weights[i]);
      if (lease->size() != ggml_nbytes(entry.matrices[i]))
        throw std::runtime_error("GGUF_CPU_EXPERT_WEIGHT_BYTES");
      ggml_backend_tensor_set(entry.matrices[i], lease->data(), 0, lease->size());
      m_deviceWork.uploadBytes += lease->size();
    }
    active();
    m_backendWeights.push_front(std::move(entry));
    m_residentWeightBytes += bytes;
    ++m_deviceWork.misses;
    m_deviceWork.weightPeakBytes = std::max(m_deviceWork.weightPeakBytes, m_residentWeightBytes);
    return m_backendWeights.front().matrices;
  }

  std::vector<float>
  projectBackend(ggml_tensor* weight, const std::vector<float>& input, std::size_t tokens,
                 const std::function<void()>& active)
  {
    if (weight->ne[1] > std::numeric_limits<std::int32_t>::max())
      throw std::runtime_error("GGUF_EXPERT_BACKEND_ROW_RANGE");
    const auto graphBytes = ggml_tensor_overhead() * GRAPH_NODES +
                            ggml_graph_overhead_custom(GRAPH_NODES, false);
    ExpertContext context(ggml_init({graphBytes, nullptr, true}), ggml_free);
    if (!context)
      throw std::runtime_error("GGUF_EXPERT_BACKEND_GRAPH_ALLOC");
    auto* matrix = weight;
    ggml_tensor* rowIds = nullptr;
    if (ggml_is_quantized(weight->type)) {
      rowIds = ggml_new_tensor_1d(context.get(), GGML_TYPE_I32, weight->ne[1]);
      matrix = ggml_get_rows(context.get(), weight, rowIds);
    }
    auto* source = ggml_new_tensor_2d(context.get(), GGML_TYPE_F32, weight->ne[0], tokens);
    auto* output = ggml_mul_mat(context.get(), matrix, source);
    if (!ggml_prec_set_acc(output, GGML_PREC_F32))
      throw std::runtime_error("GGUF_EXPERT_BACKEND_ACCUMULATION");
    auto* graph = ggml_new_graph_custom(context.get(), GRAPH_NODES, false);
    ggml_build_forward_expand(graph, output);
    const auto backend = m_backend.handle.get();
    const auto type = ggml_backend_get_default_buffer_type(backend);
    const std::uint64_t bytes = ggml_backend_alloc_ctx_tensors_from_buft_size(context.get(), type);
    if (!bytes || bytes > m_backend.graphBytes)
      throw std::runtime_error("GGUF_EXPERT_BACKEND_GRAPH_BUDGET");
    ExpertBuffer buffer(ggml_backend_alloc_ctx_tensors_from_buft(context.get(), type),
                        ggml_backend_buffer_free);
    if (!buffer || ggml_backend_buffer_get_size(buffer.get()) != bytes)
      throw std::runtime_error("GGUF_EXPERT_BACKEND_GRAPH_ALLOC");
    m_deviceWork.graphPeakBytes = std::max(m_deviceWork.graphPeakBytes, bytes);
    for (int i = 0; i < ggml_graph_n_nodes(graph); ++i) {
      if (!ggml_backend_supports_op(backend, ggml_graph_node(graph, i)))
        throw std::runtime_error("GGUF_EXPERT_BACKEND_OPERATOR");
    }
    active();
    if (rowIds) {
      std::vector<std::int32_t> ids(weight->ne[1]);
      std::iota(ids.begin(), ids.end(), 0);
      ggml_backend_tensor_set(rowIds, ids.data(), 0, ggml_nbytes(rowIds));
      m_deviceWork.uploadBytes += ggml_nbytes(rowIds);
      const auto rounded = roundQ8kInput(input, weight->type, weight->ne[0], active);
      ggml_backend_tensor_set(source, rounded.data(), 0, ggml_nbytes(source));
    }
    else {
      ggml_backend_tensor_set(source, input.data(), 0, ggml_nbytes(source));
    }
    m_deviceWork.uploadBytes += ggml_nbytes(source);
    // The synchronous entry drains queued work before graph and cache leases release.
    if (ggml_backend_graph_compute(backend, graph) != GGML_STATUS_SUCCESS)
      throw std::runtime_error("GGUF_EXPERT_BACKEND_EXECUTION");
    active();
    std::vector<float> result(ggml_nelements(output));
    ggml_backend_tensor_get(output, result.data(), 0, ggml_nbytes(output));
    m_deviceWork.downloadBytes += ggml_nbytes(output);
    if (!std::all_of(result.begin(), result.end(), [](float x) { return std::isfinite(x); }))
      throw std::runtime_error("GGUF_EXPERT_BACKEND_EXECUTION");
    return result;
  }

  std::vector<float>
  runBackendTriplet(const std::array<ggml_tensor*, 3>& weights, const std::vector<float>& input,
                    std::size_t tokens, float clamp, std::uint64_t workspace,
                    const std::function<void()>& active,
                    const std::function<void()>& requireActive)
  {
    const auto graphBytes = ggml_tensor_overhead() * GRAPH_NODES +
                            ggml_graph_overhead_custom(GRAPH_NODES, false);
    // Graph phases are sequential. Host row IDs and one quantized activation
    // row are needed in addition to the charged FP32 token-row buffers.
    const auto maxWidth = std::max<std::uint64_t>(m_hidden, weights[GATE]->ne[1]);
    chargeWorkspace(workspace, graphBytes + maxWidth * sizeof(std::int32_t) +
                    ggml_row_size(GGML_TYPE_Q8_K, ((maxWidth + 255) / 256) * 256));
    const auto width = weights[GATE]->ne[1];
    std::vector<float> activated(tokens * width);
    {
      auto gate = projectBackend(weights[GATE], input, tokens, active);
      auto up = projectBackend(weights[UP], input, tokens, active);
      ExpertContext context(ggml_init({graphBytes, nullptr, true}), ggml_free);
      if (!context)
        throw std::runtime_error("GGUF_EXPERT_BACKEND_ACTIVATION_ALLOC");
      auto* gateTensor = ggml_new_tensor_2d(context.get(), GGML_TYPE_F32, width, tokens);
      auto* upTensor = ggml_new_tensor_2d(context.get(), GGML_TYPE_F32, width, tokens);
      auto* output = makeExpertActivation(context.get(), gateTensor, upTensor, clamp);
      auto* graph = ggml_new_graph_custom(context.get(), GRAPH_NODES, false);
      ggml_build_forward_expand(graph, output);
      auto plan = ggml_graph_plan(graph, m_threads, nullptr);
      chargeWorkspace(workspace, plan.work_size);
      gateTensor->data = gate.data();
      upTensor->data = up.data();
      output->data = activated.data();
      if (computeGgufCpuGraph(graph, plan, requireActive) != GGML_STATUS_SUCCESS ||
          !std::all_of(activated.begin(), activated.end(), [](float x) { return std::isfinite(x); })) {
        throw std::runtime_error("GGUF_EXPERT_BACKEND_ACTIVATION");
      }
    }
    return projectBackend(weights[DOWN], activated, tokens, active);
  }

  std::vector<float>
  runTriplet(const ExpertKey& key, const Weights& weights, const std::vector<float>& input,
             float clamp,
             std::uint64_t workspace, bool usesDirectReads,
             const std::function<void()>& requireActive,
             const std::function<GgufExpertBytes(const Weight&)>& acquire)
  {
    const auto active = [&] {
      if (requireActive)
        requireActive();
    };
    const auto tokens = input.size() / m_hidden;
    const auto width = weights[GATE].tensor->shape[1];
    const auto charge = [&](std::uint64_t bytes) {
      chargeWorkspace(workspace, bytes);
    };
    // Gate, up, activation and output are the only mutable tensor buffers.
    const auto rowBytes = (3 * width + m_hidden) * sizeof(float);
    if (tokens > std::numeric_limits<int>::max() || tokens > workspace / rowBytes ||
        tokens > std::numeric_limits<std::size_t>::max() / rowBytes)
      throw std::runtime_error("GGUF_CPU_EXPERT_WORKSPACE");
    charge(tokens * rowBytes);
    // The range verifier also holds a single integrity block on each miss.
    charge(1U << 20);
    if (usesDirectReads) {
      for (const auto& weight : weights)
        charge(weight.bytes);
    }
    // Keep the shared expert's existing CPU contraction. Only routed triplets
    // use device storage and the Q8_K-compatible projection path.
    if (m_backend.handle && key.second) {
      const auto& matrices = backendWeights(key, weights, active, acquire);
      return runBackendTriplet(matrices, input, tokens, clamp, workspace, active, requireActive);
    }
    const auto graphBytes = ggml_tensor_overhead() * GRAPH_NODES +
                            ggml_graph_overhead_custom(GRAPH_NODES, false);
    charge(graphBytes);
    const ggml_init_params init{graphBytes, nullptr, true};
    ExpertContext context(ggml_init(init), ggml_free);
    if (!context)
      throw std::runtime_error("GGUF_CPU_EXPERT_GRAPH");
    std::array<ggml_tensor*, 3> matrices;
    for (std::size_t i = 0; i < weights.size(); ++i)
      matrices[i] = makeExpertMatrix(context.get(), weights[i]);
    auto* source = ggml_new_tensor_2d(context.get(), GGML_TYPE_F32, m_hidden, tokens);
    auto* gate = ggml_mul_mat(context.get(), matrices[GATE], source);
    auto* up = ggml_mul_mat(context.get(), matrices[UP], source);
    auto* activation = makeExpertActivation(context.get(), gate, up, clamp);
    auto* down = ggml_mul_mat(context.get(), matrices[DOWN], activation);
    auto* graph = ggml_new_graph_custom(context.get(), GRAPH_NODES, false);
    ggml_build_forward_expand(graph, down);
    auto plan = ggml_graph_plan(graph, m_threads, nullptr);
    charge(plan.work_size);

    std::array<GgufExpertBytes, 3> leases;
    for (std::size_t i = 0; i < weights.size(); ++i) {
      active();
      const auto& weight = weights[i];
      leases[i] = acquire(weight);
      if (leases[i]->size() != ggml_nbytes(matrices[i]))
        throw std::runtime_error("GGUF_CPU_EXPERT_WEIGHT_BYTES");
      // The CPU graph reads weight/source tensors. Their owners outlive compute.
      matrices[i]->data = const_cast<std::uint8_t*>(leases[i]->data());
    }
    active();
    std::vector<float> gateData(tokens * width), upData(tokens * width),
                       activationData(tokens * width), result(input.size());
    source->data = const_cast<float*>(input.data());
    gate->data = gateData.data();
    up->data = upData.data();
    activation->data = activationData.data();
    down->data = result.data();
    const auto status = computeGgufCpuGraph(graph, plan, requireActive);
    if (status != GGML_STATUS_SUCCESS ||
        !std::all_of(result.begin(), result.end(), [](float x) { return std::isfinite(x); })) {
      throw std::runtime_error("GGUF_CPU_EXPERT_EXECUTION");
    }
    active();
    return result;
  }

  std::shared_ptr<const GgufPipelineMaterials> m_materials;
  std::uint64_t m_workspaceLimit;
  int m_threads;
  std::uint64_t m_firstLayer = 0;
  std::uint32_t m_hidden = 0;
  std::vector<float> m_clamps;
  std::vector<float> m_sharedClamps;
  GgufMoeRouting m_routing;
  std::vector<Weights> m_weights;
  std::vector<MoeWeights> m_moeWeights;
  std::map<const GgufShardIndex*, ShardSupply> m_supply;
  GgufExpertBackend m_backend;
  std::list<BackendWeights> m_backendWeights;
  std::uint64_t m_residentWeightBytes = 0;
  DeviceExpertWork m_deviceWork;
  std::mutex m_compute;
};

GgufCpuExpert::GgufCpuExpert(std::shared_ptr<const GgufPipelineMaterials> materials,
                             std::uint64_t maxHostCacheBytes, std::uint64_t maxWorkspaceBytes,
                             int threads, GgufExpertBackend backend)
  : m_impl(std::make_unique<Impl>(std::move(materials), maxHostCacheBytes, maxWorkspaceBytes,
                                  threads, std::move(backend)))
{
}

GgufCpuExpert::~GgufCpuExpert() = default;

std::vector<float>
GgufCpuExpert::run(std::uint64_t layer, std::uint64_t expert, const std::vector<float>& input,
                   GgufExpertTier tier, const std::function<void()>& requireActive)
{
  return m_impl->run(layer, expert, input, tier, requireActive);
}

GgufCpuMoeResult
GgufCpuExpert::runMoe(std::uint64_t layer, const std::vector<float>& input, GgufExpertTier tier,
                       const std::function<void()>& requireActive,
                       const NativeTensorObserver& observeTensor, NativeWorkStatistics* statistics)
{
  return m_impl->runMoe(layer, input, tier, requireActive, observeTensor, statistics);
}

} // namespace ndnsf::di::deepseek
