#include "NDNSF-DistributedInference/cpp/adapters/deepseek/gguf-cpu-expert.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"

#include <ggml-cpu.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <exception>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>

namespace ndnsf::di::deepseek {
namespace {

constexpr std::size_t GATE = 0;
constexpr std::size_t UP = 1;
constexpr std::size_t DOWN = 2;
constexpr std::size_t GRAPH_NODES = 16;

ggml_type
matrixType(GgufTensorType type)
{
  switch (type) {
    case GgufTensorType::F32: return GGML_TYPE_F32;
    case GgufTensorType::IQ1_M: return GGML_TYPE_IQ1_M;
    case GgufTensorType::IQ2_XXS: return GGML_TYPE_IQ2_XXS;
    case GgufTensorType::IQ2_XS: return GGML_TYPE_IQ2_XS;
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

struct ComputeGuard
{
  const std::function<void()>& requireActive;
  std::exception_ptr stopped;

  static bool
  check(void* context) noexcept
  {
    auto& guard = *static_cast<ComputeGuard*>(context);
    try {
      guard.requireActive();
      return false;
    }
    catch (...) {
      guard.stopped = std::current_exception();
      return true;
    }
  }
};

} // namespace

class GgufCpuExpert::Impl
{
public:
  Impl(std::shared_ptr<const GgufPipelineMaterials> materials, std::uint64_t maxHostCacheBytes,
       std::uint64_t maxWorkspaceBytes, int threads)
    : m_materials(std::move(materials))
    , m_workspaceLimit(maxWorkspaceBytes)
    , m_threads(threads)
  {
    if (!m_materials || !m_materials->contract || m_threads < 1 ||
        m_threads > GGML_MAX_N_THREADS || m_workspaceLimit == 0) {
      throw std::invalid_argument("GGUF_CPU_EXPERT_CONFIGURATION");
    }
    const auto& contract = *m_materials->contract;
    if (contract.ggufMaterialIndexDigest.empty() || contract.adapterId != "deepseek-v41")
      throw std::invalid_argument("GGUF_CPU_EXPERT_ROLE");
    const auto graph = nativeReadGgufPipelineGraph(*m_materials);
    if (graph.routedExpertClamps.size() != graph.layers.size())
      throw std::invalid_argument("GGUF_CPU_EXPERT_CLAMP_MISSING");
    m_clamps = graph.routedExpertClamps;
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
    if (input.empty() || input.size() % m_hidden != 0 ||
        !std::all_of(input.begin(), input.end(), [](float x) { return std::isfinite(x); })) {
      throw std::invalid_argument("GGUF_CPU_EXPERT_INPUT");
    }
    const auto tokens = input.size() / m_hidden;
    const auto width = weights[GATE].tensor->shape[1];
    auto workspace = m_workspaceLimit;
    const auto charge = [&](std::uint64_t bytes) {
      if (bytes > workspace)
        throw std::runtime_error("GGUF_CPU_EXPERT_WORKSPACE");
      workspace -= bytes;
    };
    // Gate, up, activation and output are the only mutable tensor buffers.
    const auto rowBytes = (3 * width + m_hidden) * sizeof(float);
    if (tokens > std::numeric_limits<int>::max() || tokens > workspace / rowBytes ||
        tokens > std::numeric_limits<std::size_t>::max() / rowBytes)
      throw std::runtime_error("GGUF_CPU_EXPERT_WORKSPACE");
    charge(tokens * rowBytes);
    // The range verifier also holds a single integrity block on each miss.
    charge(1U << 20);
    if (tier == GgufExpertTier::NVME) {
      for (const auto& weight : weights)
        charge(weight.bytes);
    }
    const auto graphBytes = ggml_tensor_overhead() * GRAPH_NODES +
                            ggml_graph_overhead_custom(GRAPH_NODES, false);
    charge(graphBytes);
    const ggml_init_params init{graphBytes, nullptr, true};
    std::unique_ptr<ggml_context, decltype(&ggml_free)> context(ggml_init(init), ggml_free);
    if (!context)
      throw std::runtime_error("GGUF_CPU_EXPERT_GRAPH");
    std::array<ggml_tensor*, 3> matrices;
    for (std::size_t i = 0; i < weights.size(); ++i) {
      const auto& weight = *weights[i].tensor;
      matrices[i] = ggml_new_tensor_2d(context.get(), matrixType(weight.type),
                                       weight.shape[0], weight.shape[1]);
    }
    auto* source = ggml_new_tensor_2d(context.get(), GGML_TYPE_F32, m_hidden, tokens);
    auto* gate = ggml_mul_mat(context.get(), matrices[GATE], source);
    auto* up = ggml_mul_mat(context.get(), matrices[UP], source);
    const auto clamp = m_clamps[layer];
    auto* activation = clamp > 1e-6f ? ggml_swiglu_clamp(context.get(), gate, up, clamp)
                                     : ggml_swiglu_split(context.get(), gate, up);
    auto* down = ggml_mul_mat(context.get(), matrices[DOWN], activation);
    auto* graph = ggml_new_graph_custom(context.get(), GRAPH_NODES, false);
    ggml_build_forward_expand(graph, down);
    auto plan = ggml_graph_plan(graph, m_threads, nullptr);
    charge(plan.work_size);

    std::array<GgufExpertBytes, 3> leases;
    for (std::size_t i = 0; i < weights.size(); ++i) {
      active();
      const auto& weight = weights[i];
      leases[i] = m_supply.at(weight.shard).supply.acquire(weight.tensor->name, expert, tier);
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
    std::vector<std::uint8_t> scratch(plan.work_size);
    plan.work_data = scratch.data();
    ComputeGuard guard{requireActive, {}};
    if (requireActive) {
      plan.abort_callback = ComputeGuard::check;
      plan.abort_callback_data = &guard;
    }
    const auto status = ggml_graph_compute(graph, &plan);
    if (guard.stopped)
      std::rethrow_exception(guard.stopped);
    if (status != GGML_STATUS_SUCCESS ||
        !std::all_of(result.begin(), result.end(), [](float x) { return std::isfinite(x); })) {
      throw std::runtime_error("GGUF_CPU_EXPERT_EXECUTION");
    }
    active();
    return result;
  }

private:
  std::shared_ptr<const GgufPipelineMaterials> m_materials;
  std::uint64_t m_workspaceLimit;
  int m_threads;
  std::uint64_t m_firstLayer = 0;
  std::uint32_t m_hidden = 0;
  std::vector<float> m_clamps;
  std::vector<Weights> m_weights;
  std::map<const GgufShardIndex*, ShardSupply> m_supply;
  std::mutex m_compute;
};

GgufCpuExpert::GgufCpuExpert(std::shared_ptr<const GgufPipelineMaterials> materials,
                             std::uint64_t maxHostCacheBytes, std::uint64_t maxWorkspaceBytes,
                             int threads)
  : m_impl(std::make_unique<Impl>(std::move(materials), maxHostCacheBytes, maxWorkspaceBytes,
                                  threads))
{
}

GgufCpuExpert::~GgufCpuExpert() = default;

std::vector<float>
GgufCpuExpert::run(std::uint64_t layer, std::uint64_t expert, const std::vector<float>& input,
                   GgufExpertTier tier, const std::function<void()>& requireActive)
{
  return m_impl->run(layer, expert, input, tier, requireActive);
}

} // namespace ndnsf::di::deepseek
