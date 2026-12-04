#include "gguf-cpu-stage-runner.hpp"

#include "deepseek-v41-gguf-catalog.hpp"
#include "deepseek-v41-gguf.hpp"
#include "gguf-cpu-stage.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeModelRunner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-generation-feedback.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/request-work-statistics.hpp"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <iterator>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string_view>

namespace ndnsf::di::deepseek {
namespace {

constexpr const char* STATE_SCOPE = "__ndnsf_provider_decode_state";

GgufCpuStageLimits
readLimits(const NativeModelRunnerSpec& spec)
{
  const auto entry = spec.metadata.find(GGUF_CPU_LIMITS_METADATA);
  if (entry == spec.metadata.end() || entry->second.size() > 2048)
    throw std::invalid_argument("GGUF_CPU_RUNNER_LIMITS");
  const auto limits = nativeParseJson(entry->second, 2);
  if (!limits.is_object() || limits.size() != 11)
    throw std::invalid_argument("GGUF_CPU_RUNNER_LIMITS");
  const auto number = [&](const char* key) {
    const auto found = limits.find(key);
    if (found == limits.end() || !found->is_number_unsigned())
      throw std::invalid_argument(std::string("GGUF_CPU_RUNNER_LIMIT: ") + key);
    return found->get<std::uint64_t>();
  };
  const auto tokens = number("context_tokens");
  const auto threads = number("threads");
  const auto tier = limits.value("expert_tier", std::string{});
  if (tokens > std::numeric_limits<std::uint32_t>::max() ||
      threads > std::numeric_limits<int>::max() || (tier != "host" && tier != "nvme")) {
    throw std::invalid_argument("GGUF_CPU_RUNNER_LIMITS");
  }
  return {static_cast<std::uint32_t>(tokens), number("state_bytes"),
          number("host_expert_cache_bytes"), number("expert_workspace_bytes"),
          number("layer_workspace_bytes"), number("attention_workspace_bytes"),
          number("index_workspace_bytes"), number("compressor_workspace_bytes"),
          number("edge_workspace_bytes"), static_cast<int>(threads),
          tier == "host" ? GgufExpertTier::HOST : GgufExpertTier::NVME};
}

GgufExpertBackend
makeCudaExpertBackend(const NativeModelRunnerSpec& spec, const NativeSelectionRoleV3& role)
{
  if (role.deviceSet.size() != 1 || role.deviceSet.front().rfind("cuda:", 0) != 0)
    throw std::invalid_argument("GGUF_CUDA_RUNNER_DEVICE");
  const auto ordinal = std::string_view(role.deviceSet.front()).substr(5);
  std::uint32_t slot = 0;
  const auto [end, error] = std::from_chars(ordinal.data(), ordinal.data() + ordinal.size(), slot);
  if (error != std::errc{} || end != ordinal.data() + ordinal.size() ||
      ordinal != std::to_string(slot)) {
    throw std::invalid_argument("GGUF_CUDA_RUNNER_DEVICE");
  }

  const auto entry = spec.metadata.find(GGUF_CUDA_LIMITS_METADATA);
  if (entry == spec.metadata.end() || entry->second.size() > 256)
    throw std::invalid_argument("GGUF_CUDA_RUNNER_LIMITS");
  const auto limits = nativeParseJson(entry->second, 2);
  if (!limits.is_object() || limits.size() != 2 || !limits.contains("weight_bytes") ||
      !limits.contains("graph_bytes") || !limits.at("weight_bytes").is_number_unsigned() ||
      !limits.at("graph_bytes").is_number_unsigned()) {
    throw std::invalid_argument("GGUF_CUDA_RUNNER_LIMITS");
  }
  const auto weights = limits.at("weight_bytes").get<std::uint64_t>();
  const auto graph = limits.at("graph_bytes").get<std::uint64_t>();
  if (!weights || !graph || weights > std::numeric_limits<std::uint64_t>::max() - graph)
    throw std::invalid_argument("GGUF_CUDA_RUNNER_LIMITS");
  constexpr std::uint64_t MIB = 1U << 20;
  const auto total = weights + graph;
  if (total / MIB + (total % MIB != 0) > role.requiredDeviceMemoryMb)
    throw std::invalid_argument("GGUF_CUDA_RUNNER_DEVICE_BUDGET");
  return makeGgufCudaExpertBackend(slot, weights, graph);
}

template<typename T>
std::vector<T>
readValues(const NamedTensorView& tensor, TensorElementType type,
           const std::vector<std::int64_t>& shape)
{
  if (tensor.elementType != type || tensor.shape != shape)
    throw std::invalid_argument("GGUF_CPU_RUNNER_TENSOR: " + tensor.name);
  std::vector<T> values(tensor.payload.size() / sizeof(T));
  std::memcpy(values.data(), tensor.payload.data(), tensor.payload.size());
  return values;
}

template<typename T>
NamedTensorView
view(std::string name, TensorElementType type, std::vector<std::int64_t> shape,
     const std::vector<T>& values)
{
  return {std::move(name), type, std::move(shape),
          {reinterpret_cast<const std::uint8_t*>(values.data()), values.size() * sizeof(T)}};
}

class GgufStageRunner final : public NativeModelRunner
{
public:
  explicit
  GgufStageRunner(const NativeModelRunnerSpec& spec, bool cuda)
    : m_role(spec.ggufPipelineMaterials->contract)
    , m_lifetime(spec.lifetime)
    , m_protectedResidentUse(spec.protectedResidentUse)
    , m_limits(readLimits(spec))
    , m_stage(std::make_unique<GgufCpuStage>(spec.ggufPipelineMaterials, m_limits,
        cuda ? makeCudaExpertBackend(spec, *m_role) : GgufExpertBackend{}))
    , m_evidence(executionEvidenceFromRunnerSpec(spec,
        cuda ? RunnerKind::NativeGgufCuda : RunnerKind::NativeGgufCpu,
        m_role->backendAbi, cuda ? "cuda" : "cpu",
        cuda ? m_role->deviceSet.front().substr(5) : "0"))
    , m_statePort(ggufPipelineStatePorts(m_role->layerBegin).first.name)
    , m_final(std::any_of(m_role->expectedOutputs.begin(), m_role->expectedOutputs.end(),
                         [](const auto& port) { return port.name == "logits"; }))
  {
    if (m_evidence->modelDigest != m_role->modelManifestDigest ||
        m_evidence->artifactDigests.at(spec.role) != m_role->artifactDigest)
      throw std::invalid_argument("GGUF_CPU_RUNNER_EVIDENCE");
    m_evidence->loadCompleted = true;
    m_evidence->warmupDeferredDependencyInput = true;
    m_evidence->validate();
  }

  std::map<std::string, TensorBundle>
  run(const RoleExecutionContext& ctx) final
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (ctx.executionGuard)
      ctx.executionGuard();
    if (!m_stage || !ctx.streamingStateExecution || !ctx.generationLineage ||
        ctx.role != m_role->selectedRole || ctx.sessionId.empty() ||
        ctx.providerBootId != m_evidence->providerBootId) {
      throw std::invalid_argument("GGUF_CPU_RUNNER_CONTEXT");
    }
    const auto& lineage = *ctx.generationLineage;
    lineage.validateCore();
    const auto count = ctx.generationInputTokenCount;
    if (lineage.planDigest != m_evidence->planDigest || lineage.requestId != ctx.requestId ||
        lineage.attemptEpoch != ctx.attemptEpoch || lineage.inferenceEpoch != ctx.inferenceEpoch ||
        count == 0 || count > lineage.logicalPrefixTokenCount ||
        lineage.logicalPrefixTokenCount > m_limits.contextTokens) {
      throw std::invalid_argument("GGUF_CPU_RUNNER_LINEAGE");
    }
    const auto begin = lineage.logicalPrefixTokenCount - count;
    requireState(ctx, lineage, begin);

    const auto inputSuffix = m_role->layerBegin == 0 ? std::string{} :
                             "." + std::to_string(m_role->layerBegin);
    std::map<std::string, NamedTensorView> inputs;
    for (const auto& [scope, bundle] : ctx.inputsByScope) {
      if (scope == STATE_SCOPE)
        continue;
      for (auto tensor : decodeTensorBundleViews(bundle, ctx.workStatistics)) {
        if (tensor.name == NATIVE_TOKEN_FEEDBACK_TERMINAL) {
          const auto edge = ctx.inputEdgesByScope.find(scope);
          if (m_role->layerBegin != 0 || ctx.inferenceEpoch == 0 ||
              edge == ctx.inputEdgesByScope.end() || edge->second.operationKind != "TOKEN_FEEDBACK" ||
              tensor.elementType != TensorElementType::Bool ||
              tensor.shape != std::vector<std::int64_t>{1} || tensor.payload.size() != 1 ||
              tensor.payload.front() != 0) {
            throw std::invalid_argument("GGUF_CPU_RUNNER_FEEDBACK_CONTROL");
          }
          continue;
        }
        const auto name = tensor.name;
        if (!inputs.emplace(name, std::move(tensor)).second)
          throw std::invalid_argument("GGUF_CPU_RUNNER_DUPLICATE_INPUT: " + name);
      }
    }
    const auto need = [&](const std::string& name) -> const NamedTensorView& {
      const auto found = inputs.find(name);
      if (found == inputs.end())
        throw std::invalid_argument("GGUF_CPU_RUNNER_MISSING_INPUT: " + name);
      return found->second;
    };
    if (inputs.size() != (m_role->layerBegin == 0 ? 1 : 4))
      throw std::invalid_argument("GGUF_CPU_RUNNER_INPUT_COUNT");

    const auto ids = readValues<std::int64_t>(need("input_ids" + inputSuffix),
      TensorElementType::Int64, {1, count});
    std::vector<std::uint32_t> tokens;
    tokens.reserve(count);
    for (const auto id : ids) {
      if (id < 0 || id > std::numeric_limits<std::uint32_t>::max())
        throw std::invalid_argument("GGUF_CPU_RUNNER_TOKEN");
      tokens.push_back(static_cast<std::uint32_t>(id));
    }
    GgufDecoderLayerState boundary;
    if (m_role->layerBegin != 0) {
      const auto positions = readValues<std::int64_t>(need("position_ids" + inputSuffix),
                                                      TensorElementType::Int64, {count});
      for (std::size_t i = 0; i < positions.size(); ++i) {
        if (positions[i] != static_cast<std::int64_t>(begin) + static_cast<std::int64_t>(i))
          throw std::invalid_argument("GGUF_CPU_RUNNER_POSITION");
      }
      const auto hiddenName = "h." + std::to_string(m_role->layerBegin);
      boundary.hidden = readValues<float>(need(hiddenName), TensorElementType::Float32,
        {count, 4, fixedWidth(m_role->expectedInputs, hiddenName)});
      boundary.preMix = readValues<float>(need("pre_mix" + inputSuffix),
                                          TensorElementType::Float32, {count, 4});
    }

    auto next = std::make_unique<GenerationState>();
    next->lineage = lineage;
    next->handle = {m_evidence->providerName, ctx.providerBootId, ctx.sessionId, ctx.role,
      std::string(GGUF_STATE_HANDLE_PREFIX) + nativePlanningDigest(
        std::to_string(cacheIdentity()) + ":" + std::to_string(ctx.inferenceEpoch)).substr(7),
      ctx.inferenceEpoch};
    auto evidence = m_evidence;
    evidence->requestId = ctx.requestId;
    evidence->attemptEpoch = ctx.attemptEpoch;
    evidence->executionCompleted = true;
    evidence->validate();

    std::map<std::string, TensorBundle> outputs;
    NativeWorkScope work(ctx.workStatistics, "gguf-stage", NativeWorkKind::BACKEND,
                         ctx.inferenceEpoch);
    m_stage->run(begin, tokens, std::move(boundary), ctx.executionGuard,
      [&](const GgufCpuStageResult& result) {
        auto output = packOutput(result, ids, begin);
        const auto scope = output.name;
        outputs.emplace(scope, std::move(output));
      }, ctx.observeBackendTensor, ctx.workStatistics.get());
    work.finish();
    m_state = std::move(next);
    m_lastExecution.swap(evidence);
    return outputs;
  }

  const std::optional<ExecutionEvidence>&
  executionEvidence() const final
  {
    return m_evidence;
  }

  std::optional<ExecutionEvidence>
  executionEvidenceSnapshot() const final
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_lastExecution ? m_lastExecution : m_evidence;
  }

  bool
  supportsOpaqueStateHandles() const final
  {
    return true;
  }

  std::optional<NativeOpaqueStateHandleV1>
  stateHandleSnapshot(const std::string& sessionId) const final
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_state && m_state->handle.sessionId == sessionId)
      return m_state->handle;
    return std::nullopt;
  }

  void
  releaseSessionState(const std::string& sessionId) final
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_state && m_state->handle.sessionId == sessionId) {
      m_state.reset();
      m_stage.reset();
      m_lastExecution.reset();
    }
  }

private:
  struct GenerationState
  {
    GenerationEpochLineageV1 lineage;
    NativeOpaqueStateHandleV1 handle;
  };

  void
  requireState(const RoleExecutionContext& ctx, const GenerationEpochLineageV1& lineage,
               std::uint32_t begin) const
  {
    const auto previous = ctx.inputsByScope.find(STATE_SCOPE);
    if (!m_state) {
      if (ctx.inferenceEpoch != 0 || begin != 0 ||
          lineage.transitionKind != GenerationEpochLineageV1::PREFILL ||
          previous != ctx.inputsByScope.end()) {
        throw std::invalid_argument("GGUF_CPU_RUNNER_PREFILL_STATE");
      }
      return;
    }
    const auto& prior = m_state->lineage;
    if (previous == ctx.inputsByScope.end() || m_state->handle.sessionId != ctx.sessionId ||
        prior.requestId != ctx.requestId || prior.attemptEpoch != ctx.attemptEpoch ||
        prior.generationId != lineage.generationId || prior.streamEpoch != lineage.streamEpoch ||
        prior.inferenceEpoch + 1 != ctx.inferenceEpoch || prior.logicalPrefixTokenCount != begin ||
        ctx.generationInputTokenCount != 1 ||
        lineage.transitionKind != GenerationEpochLineageV1::DECODE) {
      throw std::invalid_argument("GGUF_CPU_RUNNER_PREDECESSOR");
    }
    const auto tensors = decodeTensorBundleViews(previous->second, ctx.workStatistics);
    const auto& token = m_state->handle.token;
    if (tensors.size() != 1 ||
        tensors.front().name != m_statePort ||
        tensors.front().elementType != TensorElementType::UInt8 ||
        tensors.front().shape != std::vector<std::int64_t>{static_cast<std::int64_t>(token.size())} ||
        !std::equal(token.begin(), token.end(), tensors.front().payload.begin(),
                    tensors.front().payload.end())) {
      throw std::invalid_argument("GGUF_CPU_RUNNER_STATE_HANDLE");
    }
  }

  static std::int64_t
  fixedWidth(const std::vector<NativeAssemblyTensorContractV3>& ports, const std::string& name)
  {
    const auto port = std::find_if(ports.begin(), ports.end(),
                                   [&](const auto& value) { return value.name == name; });
    if (port == ports.end() || port->dtype != "float32" || port->shape.size() != 3 ||
        !std::holds_alternative<std::int64_t>(port->shape.back()) ||
        std::get<std::int64_t>(port->shape.back()) <= 0) {
      throw std::invalid_argument("GGUF_CPU_RUNNER_PORT: " + name);
    }
    return std::get<std::int64_t>(port->shape.back());
  }

  TensorBundle
  packOutput(const GgufCpuStageResult& result, const std::vector<std::int64_t>& ids,
             std::uint32_t begin) const
  {
    const auto count = static_cast<std::int64_t>(ids.size());
    if (m_final) {
      const auto width = fixedWidth(m_role->expectedOutputs, "logits");
      return makeEncodedTensorBundleViews("logits",
        {view("logits", TensorElementType::Float32, {1, count, width}, result.logits)});
    }
    const auto cut = std::to_string(m_role->layerEnd);
    const auto hiddenName = "h." + cut;
    const auto width = fixedWidth(m_role->expectedOutputs, hiddenName);
    std::vector<std::int64_t> positions(ids.size());
    for (std::size_t i = 0; i < positions.size(); ++i)
      positions[i] = static_cast<std::int64_t>(begin) + static_cast<std::int64_t>(i);
    return makeEncodedTensorBundleViews("gguf-stage-" + cut, {
      view(hiddenName, TensorElementType::Float32, {count, 4, width}, result.boundary.hidden),
      view("pre_mix." + cut, TensorElementType::Float32, {count, 4}, result.boundary.preMix),
      view("position_ids." + cut, TensorElementType::Int64, {count}, positions),
      view("input_ids." + cut, TensorElementType::Int64, {1, count}, ids)});
  }

  std::shared_ptr<const NativeSelectionRoleV3> m_role;
  std::shared_ptr<const void> m_lifetime;
  std::shared_ptr<const void> m_protectedResidentUse;
  GgufCpuStageLimits m_limits;
  std::unique_ptr<GgufCpuStage> m_stage;
  std::optional<ExecutionEvidence> m_evidence;
  std::string m_statePort;
  bool m_final;
  std::unique_ptr<GenerationState> m_state;
  std::optional<ExecutionEvidence> m_lastExecution;
  mutable std::mutex m_mutex;
};

std::shared_ptr<NativeModelRunner>
makeStageRunner(const NativeModelRunnerSpec& spec, bool cuda)
{
  const auto& materials = spec.ggufPipelineMaterials;
  const auto* backend = cuda ? GGUF_CUDA_STAGE_BACKEND : GGUF_CPU_STAGE_BACKEND;
  const auto* abi = cuda ? GGUF_CUDA_STAGE_ABI : GGUF_CPU_STAGE_ABI;
  if (spec.kind != "gguf" || !spec.path.empty() || !materials || !materials->contract ||
      materials->contract->selectedRole != spec.role || materials->contract->backend != backend ||
      materials->contract->backendAbi != abi || (!cuda && !materials->contract->deviceSet.empty())) {
    throw std::invalid_argument(cuda ? "GGUF_CUDA_RUNNER_MATERIAL" : "GGUF_CPU_RUNNER_MATERIAL");
  }
  const auto& role = *materials->contract;
  const auto [input, output] = ggufPipelineStatePorts(role.layerBegin);
  const auto hasPort = [](const auto& ports, const auto& wanted) {
    const auto found = std::find_if(ports.begin(), ports.end(), [&](const auto& port) {
      return port.name == wanted.name;
    });
    return found != ports.end() && found->dtype == wanted.dtype && found->shape == wanted.shape &&
      std::none_of(std::next(found), ports.end(),
                   [&](const auto& port) { return port.name == wanted.name; });
  };
  if (!hasPort(role.expectedInputs, input) || !hasPort(role.expectedOutputs, output))
    throw std::invalid_argument("GGUF_CPU_RUNNER_STATE_PORTS");
  return std::make_shared<GgufStageRunner>(spec, cuda);
}

} // namespace

void
registerGgufStageBackends(RegistryNativeModelRunnerFactory& factory)
{
  factory.registerBackend(GGUF_CPU_STAGE_BACKEND, [](const NativeModelRunnerSpec& spec) {
    return makeStageRunner(spec, false);
  });
  factory.registerBackend(GGUF_CUDA_STAGE_BACKEND, [](const NativeModelRunnerSpec& spec) {
    return makeStageRunner(spec, true);
  });
}

} // namespace ndnsf::di::deepseek
