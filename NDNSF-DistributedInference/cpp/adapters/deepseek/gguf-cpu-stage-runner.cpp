#include "gguf-cpu-stage-runner.hpp"

#include "deepseek-v41-gguf-catalog.hpp"
#include "deepseek-v41-gguf-logits-runner.hpp"
#include "deepseek-v41-gguf.hpp"
#include "gguf-cpu-stage.hpp"
#include "gguf-strata-session.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/cuda-device-memory.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeModelRunner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ProviderResourceProbe.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativePhaseTiming.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-generation-feedback.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-gguf-folder.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/request-work-statistics.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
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

#ifdef NDNSF_DI_HAVE_GGUF_CPU_STAGE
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
#endif

void
requireTensor(const NamedTensorView& tensor, TensorElementType type,
              const std::vector<std::int64_t>& shape)
{
  if (tensor.elementType != type || tensor.shape != shape ||
      tensor.payload.size() != tensorStorageByteSize(type, shape))
    throw std::invalid_argument("GGUF_CPU_RUNNER_TENSOR: " + tensor.name);
}

template<typename T>
std::vector<T>
readValues(const NamedTensorView& tensor, TensorElementType type,
           const std::vector<std::int64_t>& shape)
{
  requireTensor(tensor, type, shape);
  std::vector<T> values(tensor.payload.size() / sizeof(T));
  std::memcpy(values.data(), tensor.payload.data(), tensor.payload.size());
  return values;
}

std::uint32_t
folderOption(const NativeModelRunnerSpec& spec, const char* field,
             std::uint32_t defaultValue, std::uint32_t maximum)
{
  const auto item = spec.metadata.find(field);
  if (item == spec.metadata.end())
    return defaultValue;
  const auto& text = item->second;
  std::uint32_t value = 0;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc{} || end != text.data() + text.size() || value > maximum)
    throw std::invalid_argument(std::string("DI_GGUF_FOLDER_RUNNER_OPTION: ") + field);
  return value;
}

struct FolderRunnerConfig
{
  std::string runner;
  std::string model;
  std::uint32_t contextTokens = 0;
  std::uint32_t threads = 0;
  std::int32_t gpuLayers = 0;
  std::uint32_t timeoutMs = 0;
  bool cpuMoe = false;
  bool reportResidentDeviceMemory = false;
  std::uint32_t moeCacheMib = 0;
  std::uint32_t moeCacheCpuSharePct = 0;
  std::int32_t cudaDevice = -1;
  std::optional<GgufServeStageRange> layers;
};

std::int32_t
folderCudaDevice(const std::string& name)
{
  if (name.rfind("cuda:", 0) != 0)
    throw std::invalid_argument("DI_GGUF_FOLDER_RUNNER_DEVICE");
  std::int32_t device;
  const auto [end, error] = std::from_chars(name.data() + 5, name.data() + name.size(), device);
  if (error != std::errc{} || end != name.data() + name.size() || device < 0 ||
      std::to_string(device) != name.substr(5)) {
    throw std::invalid_argument("DI_GGUF_FOLDER_RUNNER_DEVICE");
  }
  return device;
}

FolderRunnerConfig
readFolderRunnerConfig(const NativeModelRunnerSpec& spec, std::uint32_t contextTokens, bool cuda)
{
  const auto& role = *spec.ggufPipelineMaterials->contract;
  const auto& shards = spec.ggufPipelineMaterials->shards;
  if (shards.empty() || contextTokens == 0 ||
      (role.layerBegin != 0 && role.backendAbi != GGUF_FOLDER_RANGE_ABI) ||
      (cuda ? role.deviceSet.size() != 1 : !role.deviceSet.empty()))
    throw std::invalid_argument("DI_GGUF_FOLDER_RUNNER_MATERIAL");
  const auto device = cuda ? folderCudaDevice(role.deviceSet.front()) : -1;
  const auto defaultGpuLayers = role.backendAbi == GGUF_FOLDER_RANGE_ABI ? 4096 :
                                static_cast<std::uint32_t>(role.layerEnd);
  const auto layers = folderOption(spec, "gguf_gpu_layers", cuda ? defaultGpuLayers : 0, 4096);
  bool cpuMoe = cuda;
  if (const auto field = spec.metadata.find("gguf_cpu_moe"); field != spec.metadata.end()) {
    if (field->second != "true" && field->second != "false" &&
        field->second != "1" && field->second != "0")
      throw std::invalid_argument("DI_GGUF_FOLDER_RUNNER_OPTION: gguf_cpu_moe");
    cpuMoe = field->second == "true" || field->second == "1";
  }
  const auto cache = folderOption(spec, "gguf_moe_cache_mib", 0, 1024 * 1024);
  const auto cacheCpuSharePct = folderOption(
    spec, "gguf_moe_cache_cpu_share_pct", 0, GGUF_MOE_CACHE_CPU_SHARE_PCT_LIMIT);
  if ((layers > 0) != cuda || cache > role.requiredDeviceMemoryMb)
    throw std::invalid_argument("DI_GGUF_FOLDER_RUNNER_DEVICE_BUDGET");
  if (cacheCpuSharePct > 0 && (!cuda || !cpuMoe || cache == 0))
    throw std::invalid_argument(
      "DI_GGUF_FOLDER_RUNNER_OPTION: gguf_moe_cache_cpu_share_pct");
  FolderRunnerConfig config;
  config.runner = spec.metadata.at("gguf_runner");
  config.model = shards.front().path;
  config.contextTokens = contextTokens;
  config.threads = folderOption(spec, "gguf_threads", 4, 256);
  config.gpuLayers = static_cast<std::int32_t>(layers);
  config.timeoutMs = folderOption(spec, "gguf_timeout_ms", 180000, 1800000);
  config.cpuMoe = cpuMoe;
  config.reportResidentDeviceMemory = folderOption(
    spec, "gguf_report_resident_device_memory", 0, 1) != 0;
  if (config.reportResidentDeviceMemory && (!cuda || !spec.ggufPipelineMaterials->residentSlot))
    throw std::invalid_argument("DI_GGUF_FOLDER_RUNNER_RESIDENT_DEVICE_MEMORY");
  config.moeCacheMib = cache;
  config.moeCacheCpuSharePct = cacheCpuSharePct;
  config.cudaDevice = device;
  if (role.backendAbi == GGUF_FOLDER_RANGE_ABI)
    config.layers = GgufServeStageRange{static_cast<std::uint32_t>(role.layerBegin),
                                        static_cast<std::uint32_t>(role.layerEnd)};
  return config;
}

std::unique_ptr<GgufServeBackend>
makeFolderBackend(const FolderRunnerConfig& config)
{
  return std::make_unique<GgufServeBackend>(
    config.runner, config.model, config.threads, config.gpuLayers, config.contextTokens,
    config.timeoutMs, config.cpuMoe, config.moeCacheMib, config.moeCacheCpuSharePct,
    true, config.cudaDevice, config.layers, config.reportResidentDeviceMemory);
}

std::unique_ptr<GgufServeBackend>
makeFolderBackend(const NativeModelRunnerSpec& spec, std::uint32_t contextTokens, bool cuda)
{
  return makeFolderBackend(readFolderRunnerConfig(spec, contextTokens, cuda));
}

std::string
canonicalFolderRunnerOptions(const FolderRunnerConfig& config)
{
  std::string value = "context=" + std::to_string(config.contextTokens);
  value += ";threads=" + std::to_string(config.threads);
  value += ";gpu_layers=" + std::to_string(config.gpuLayers);
  value += ";cpu_moe=" + std::to_string(config.cpuMoe ? 1 : 0);
  value += ";moe_cache_mib=" + std::to_string(config.moeCacheMib);
  value += ";moe_cache_cpu_share_pct=" + std::to_string(config.moeCacheCpuSharePct);
  value += ";timeout_ms=" + std::to_string(config.timeoutMs);
  value += ";cuda_device=" + std::to_string(config.cudaDevice);
  value += ";report_resident_device_memory=" + std::to_string(config.reportResidentDeviceMemory);
  value += ";layers=";
  if (config.layers)
    value += std::to_string(config.layers->begin) + "-" + std::to_string(config.layers->end);
  else
    value += "whole";
  return value;
}

GgufResidentIdentity
makeResidentIdentity(const NativeModelRunnerSpec& spec, const std::string& runner,
                     std::string effectiveOptions)
{
  const auto& role = *spec.ggufPipelineMaterials->contract;
  const auto& materials = *spec.ggufPipelineMaterials;
  if (materials.shards.empty() || materials.shardIdentities.size() < materials.shards.size() ||
      (!materials.strata && materials.shardIdentities.size() != materials.shards.size()))
    throw std::invalid_argument("DI_GGUF_RESIDENT_MATERIAL_IDENTITY");
  GgufResidentIdentity identity;
  identity.role = role.role;
  identity.rank = role.rank;
  identity.backend = role.backend;
  identity.backendAbi = role.backendAbi;
  identity.layerBegin = role.layerBegin;
  identity.layerEnd = role.layerEnd;
  identity.devices = role.deviceSet;
  identity.artifactDigest = role.artifactDigest;
  identity.modelManifestDigest = role.modelManifestDigest;
  identity.recipeDigest = role.recipeDigest;
  identity.materialIndexDigest = role.ggufMaterialIndexDigest;
  identity.protectionEpoch = role.protectionEpoch;
  identity.artifactProfileDigest = role.artifactProfileDigest;
  identity.graphDigest = role.graphDigest;
  identity.effectiveOptions = std::move(effectiveOptions);
  identity.executable = nativeGgufFileIdentity(runner);
  identity.shards.reserve(materials.shardIdentities.size());
  for (std::size_t index = 0; index < materials.shardIdentities.size(); ++index) {
    const auto& verified = materials.shardIdentities[index];
    if ((index < materials.shards.size() && verified.path != materials.shards[index].path) ||
        nativeGgufFileIdentity(verified.path) != verified)
      throw std::invalid_argument("DI_GGUF_RESIDENT_FILE_IDENTITY");
    identity.shards.push_back(verified);
  }
  return identity;
}

template<typename T>
NamedTensorView
view(std::string name, TensorElementType type, std::vector<std::int64_t> shape,
     const std::vector<T>& values)
{
  return {std::move(name), type, std::move(shape),
          {reinterpret_cast<const std::uint8_t*>(values.data()), values.size() * sizeof(T)}};
}

void
observeFolderChild(const RoleExecutionContext& ctx, std::uint64_t instance, bool resident)
{
  if (!detail::nativePhaseStarted().enabled)
    return;
  try {
    logRuntimeEvidence("NDNSF_DI_GGUF_CHILD requestId=" + ctx.requestId +
      " role=" + ctx.role + " instance=" + std::to_string(instance) +
      " resident=" + (resident ? "true" : "false"));
  }
  catch (...) {
    // Diagnostics do not affect request execution.
  }
}

class GgufStageRunner final : public NativeModelRunner
{
public:
  explicit
  GgufStageRunner(const NativeModelRunnerSpec& spec, bool cuda)
    : m_role(spec.ggufPipelineMaterials->contract)
    , m_lifetime(spec.lifetime)
    , m_protectedResidentUse(spec.protectedResidentUse)
    , m_strata(spec.ggufPipelineMaterials->strata)
    , m_strataRange(m_role->backendAbi == GGUF_STRATA_RANGE_ABI)
    , m_limits(isGgufFolderBackend(spec.backend) ? GgufCpuStageLimits{} : readLimits(spec))
    , m_contextTokens(isGgufFolderBackend(spec.backend) ?
        folderOption(spec, "gguf_context_tokens", 0, 1 << 20) : m_limits.contextTokens)
    , m_folderBackend(isGgufFolderBackend(spec.backend))
    , m_residentSlot(m_folderBackend && spec.ggufPipelineMaterials ?
        spec.ggufPipelineMaterials->residentSlot : nullptr)
#ifdef NDNSF_DI_HAVE_GGUF_CPU_STAGE
    , m_stage(m_folderBackend ? nullptr :
        std::make_unique<GgufCpuStage>(spec.ggufPipelineMaterials, m_limits,
          cuda ? makeCudaExpertBackend(spec, *m_role) : GgufExpertBackend{}))
#endif
    , m_folder(m_folderBackend && !m_residentSlot && !m_strata ?
        makeFolderBackend(spec, m_contextTokens, cuda) : nullptr)
    , m_evidence(executionEvidenceFromRunnerSpec(spec,
        m_strata ? RunnerKind::GgufStrataCuda :
        m_folderBackend ? (cuda ? RunnerKind::GgufFolderCuda : RunnerKind::GgufFolderCpu) :
                   (cuda ? RunnerKind::NativeGgufCuda : RunnerKind::NativeGgufCpu),
        m_role->backendAbi, cuda ? "cuda" : "cpu",
        cuda ? m_role->deviceSet.front().substr(5) : "0"))
    , m_statePort(ggufPipelineStatePorts(m_role->layerBegin).first.name)
    , m_final(std::any_of(m_role->expectedOutputs.begin(), m_role->expectedOutputs.end(),
                         [](const auto& port) { return port.name == "logits"; }))
  {
    if (m_evidence->modelDigest != m_role->modelManifestDigest ||
        m_evidence->artifactDigests.at(spec.role) != m_role->artifactDigest)
      throw std::invalid_argument("GGUF_CPU_RUNNER_EVIDENCE");
    if (m_strata) {
      if (!m_residentSlot || (!m_strataRange && !m_final) || !cuda ||
          m_contextTokens != m_strata->contextTokens ||
          m_strata->arguments.empty() || m_role->deviceSet.size() != 1) {
        throw std::invalid_argument("DI_GGUF_STRATA_RUNNER_MATERIAL");
      }
      if (m_strataRange &&
          (m_strata->totalLayers == 0 || m_strata->prefillWidth == 0 ||
           m_strata->verifyWidth == 0 ||
           m_strata->prefillWidth % GGUF_STRATA_QWEN4_STREAMS != 0 ||
           m_strata->verifyWidth !=
             m_strata->prefillWidth + m_strata->prefillWidth / GGUF_STRATA_QWEN4_STREAMS +
               GGUF_STRATA_QWEN4_STREAMS ||
           m_role->layerBegin >= m_role->layerEnd ||
           m_role->layerEnd > m_strata->totalLayers ||
           (m_role->layerBegin == 0 && m_role->layerEnd == m_strata->totalLayers) ||
           (m_role->layerBegin != 0 &&
            nativeGgufStrataBoundaryWidth(m_role->expectedInputs,
              "h." + std::to_string(m_role->layerBegin)) != m_strata->verifyWidth) ||
           (m_final
              ? (m_role->layerEnd != m_strata->totalLayers ||
                 nativeGgufStrataBoundaryWidth(m_role->expectedOutputs, "logits") !=
                   m_strata->vocabularySize)
              : nativeGgufStrataBoundaryWidth(m_role->expectedOutputs,
                  "h." + std::to_string(m_role->layerEnd)) != m_strata->verifyWidth))) {
        throw std::invalid_argument("DI_GGUF_STRATA_RUNNER_GEOMETRY");
      }
      const auto& args = m_strata->arguments;
      const auto card = folderCudaDevice(m_role->deviceSet.front());
      const GgufStrataDeviceBudget budget(args);
      if (budget.reserveMiB > m_role->requiredDeviceMemoryMb || budget.device != card ||
          requireStrataOption(args, "--max-context") != std::to_string(m_contextTokens) ||
          requireStrataOption(args, "--pcie-frac") != "1" ||
          std::count(args.begin(), args.end(), "--serve") != 1 ||
          std::count(args.begin(), args.end(), "--deterministic") != 1) {
        throw std::invalid_argument("DI_GGUF_STRATA_RUNNER_OPTIONS");
      }
      const auto timeout = folderOption(spec, "gguf_timeout_ms", 180000, 1800000);
      auto identity = makeResidentIdentity(spec, args.front(),
        "context=" + std::to_string(m_contextTokens) + ";timeout_ms=" + std::to_string(timeout));
      if (!m_strataRange)
        identity.warmDeviceMemoryMb = budget.reserveMiB;
      if (std::find(identity.shards.begin(), identity.shards.end(), identity.executable) ==
          identity.shards.end())
        throw std::invalid_argument("DI_GGUF_STRATA_RUNNER_EXECUTABLE");
      const auto requireDeviceCapacity = [card](std::uint64_t memoryMb) {
        const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch()).count();
        if (queryCudaDeviceMemory(card, nowMs, 1, 0).freeMemoryMb < memoryMb)
          throw std::runtime_error("DI_GGUF_STRATA_DEVICE_CAPACITY");
      };
      if (m_strataRange) {
        if (requireStrataOption(args, "--prefill") !=
            std::to_string(NATIVE_PREFILL_CHUNK_TOKENS_V1))
          throw std::invalid_argument("DI_GGUF_STRATA_RANGE_CHUNK");
        m_residentLease = m_residentSlot->acquire(identity, [&] {
          requireDeviceCapacity(m_role->requiredDeviceMemoryMb);
          return std::make_unique<GgufServeBackend>(args, GgufStrataStageProtocol{
            m_contextTokens, timeout,
            {static_cast<std::uint32_t>(m_role->layerBegin),
             static_cast<std::uint32_t>(m_role->layerEnd)},
            m_strata->totalLayers, m_strata->vocabularySize,
            m_strata->prefillWidth, m_strata->verifyWidth,
            NATIVE_PREFILL_CHUNK_TOKENS_V1},
            std::vector<std::string>{"STRATA_NO_ARENA_THP=1", "STRATA_PREFILL_CPU_SHARE=0"});
        });
      }
      else {
        m_residentLease = m_residentSlot->acquireStrata(identity, [&] {
          // An ACK does not pin a child. If it vanished or the identity changed,
          // the slot discards it before this factory runs. Recheck the full cold
          // source against current host and cgroup headroom before launching.
          ProviderResourceProbeConfig probe;
          probe.providerName = spec.metadata.at("evidence.providerName");
          probe.providerBootId = spec.metadata.at("evidence.providerBootId");
          const auto host = LinuxProviderResourceProbe(probe).sample(probe.readTimeout);
          if (!host.isMeasured() || host.effectiveAvailableMemoryBytes() < m_role->maxSourceBytes)
            throw std::runtime_error("DI_GGUF_STRATA_HOST_CAPACITY");
          requireDeviceCapacity(m_role->requiredDeviceMemoryMb);
          return std::make_unique<GgufStrataSession>(args, m_contextTokens,
            m_strata->vocabularySize, std::chrono::milliseconds(timeout),
            std::vector<std::string>{"STRATA_NO_ARENA_THP=1", "STRATA_PREFILL_CPU_SHARE=0"});
        });
      }
      budget.requireHeadroom();
      m_evidence->gpuUuid = queryCudaDeviceUuid(card);
      m_evidence->gpuUuids = {m_evidence->gpuUuid};
      m_evidence->gpuIdentitySource = "cuda-runtime-pci+driver-uuid";
    }
    else if (m_residentSlot) {
      const auto config = readFolderRunnerConfig(spec, m_contextTokens, cuda);
      m_residentLease = m_residentSlot->acquire(
        makeResidentIdentity(spec, config.runner, canonicalFolderRunnerOptions(config)), [&] {
        if (config.reportResidentDeviceMemory) {
          const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
          const auto device = queryCudaDeviceMemory(config.cudaDevice, nowMs, 1, 0);
          if (device.freeMemoryMb < m_role->requiredDeviceMemoryMb)
            throw std::runtime_error("DI_GGUF_RESIDENT_COLD_DEVICE_CAPACITY");
        }
        return makeFolderBackend(config);
      });
    }
    m_evidence->loadCompleted = true;
    m_evidence->warmupDeferredDependencyInput = true;
    m_evidence->validate();
  }

  std::map<std::string, TensorBundle>
  run(const RoleExecutionContext& ctx) final
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    const bool chunked = ctx.prefillChunk.has_value();
    try {
      return runLocked(ctx);
    }
    catch (...) {
      // A chunk failure discards this attempt's partial child/KV and tentative
      // progress. A committed state owned by another request is never torn down
      // by a stale or replayed slice.
      if ((m_prefill && m_prefill->sessionId == ctx.sessionId) ||
          (chunked && !m_prefill && !m_state))
        discardPrefill();
      if (m_strata && m_residentLease &&
          (!m_state || m_state->handle.sessionId == ctx.sessionId)) {
        try {
          m_residentLease->releaseHealthy();
        }
        catch (...) {
          // A broken process is already evicted by the lease.
        }
        m_residentLease.reset();
        m_state.reset();
        m_greedyToken.reset();
      }
      throw;
    }
  }

private:
  std::map<std::string, TensorBundle>
  runLocked(const RoleExecutionContext& ctx)
  {
    if (ctx.executionGuard)
      ctx.executionGuard();
#ifdef NDNSF_DI_HAVE_GGUF_CPU_STAGE
    if (!m_stage && !m_folderBackend)
      throw std::invalid_argument("GGUF_CPU_RUNNER_CONTEXT");
#endif
    if (!ctx.streamingStateExecution || !ctx.generationLineage ||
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
        lineage.logicalPrefixTokenCount > m_contextTokens) {
      throw std::invalid_argument("GGUF_CPU_RUNNER_LINEAGE");
    }
    const auto begin = lineage.logicalPrefixTokenCount - count;
    const auto chunk = ctx.prefillChunk;
    const bool chunked = chunk.has_value();
    std::uint32_t sliceBegin = begin;
    std::uint32_t sliceCount = count;
    bool resetSequence = begin == 0;
    bool chunkTerminal = true;
    if (chunked) {
      // The slice is an adapter-local scheduling fact over an authenticated
      // epoch-zero prefill. It must not create, continue or replace any state
      // and it cannot carry a predecessor bundle.
      if (!m_folderBackend || !isGgufFolderRangeAbi(m_role->backendAbi) ||
          ctx.inferenceEpoch != 0 ||
          lineage.transitionKind != GenerationEpochLineageV1::PREFILL ||
          ctx.inputsByScope.find(STATE_SCOPE) != ctx.inputsByScope.end() ||
          count != lineage.logicalPrefixTokenCount || m_state) {
        throw std::invalid_argument("GGUF_CPU_RUNNER_PREFILL_CHUNK_CONTEXT");
      }
      if (chunk->count == 0 || chunk->count > NATIVE_PREFILL_CHUNK_TOKENS_V1 ||
          chunk->position > count || chunk->count > count - chunk->position) {
        throw std::invalid_argument("GGUF_CPU_RUNNER_PREFILL_CHUNK_RANGE");
      }
      if (!m_prefill) {
        if (chunk->position != 0)
          throw std::invalid_argument("GGUF_CPU_RUNNER_PREFILL_CHUNK_ORDER");
      }
      else {
        // Every slice must describe the same admitted request, session, plan
        // and full logical lineage, and continue exactly where the previous
        // successful slice stopped.
        if (m_prefill->sessionId != ctx.sessionId ||
            !(m_prefill->lineage == lineage) ||
            m_prefill->nextToken != chunk->position) {
          throw std::invalid_argument("GGUF_CPU_RUNNER_PREFILL_CHUNK_IDENTITY");
        }
      }
      sliceBegin = chunk->position;
      sliceCount = chunk->count;
      resetSequence = chunk->position == 0;
      chunkTerminal = chunk->position + chunk->count == count;
      if (chunk->position == 0)
        m_lastExecution.reset();
    }
    else {
      if (m_prefill)
        throw std::invalid_argument("GGUF_CPU_RUNNER_PREFILL_CHUNK_STATE");
      requireState(ctx, lineage, begin);
    }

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
    const std::size_t inputCount = m_role->layerBegin == 0 ? 1 : m_folderBackend ? 3 : 4;
    if (inputs.size() != inputCount)
      throw std::invalid_argument("GGUF_CPU_RUNNER_INPUT_COUNT");

    auto ids = readValues<std::int64_t>(need("input_ids" + inputSuffix),
      TensorElementType::Int64, {1, sliceCount});
    std::vector<std::uint32_t> tokens;
    tokens.reserve(sliceCount);
    for (const auto id : ids) {
      if (id < 0 || id > std::numeric_limits<std::uint32_t>::max())
        throw std::invalid_argument("GGUF_CPU_RUNNER_TOKEN");
      tokens.push_back(static_cast<std::uint32_t>(id));
    }
    GgufDecoderLayerState boundary;
    ndn::span<const std::uint8_t> folderResidual;
    if (m_role->layerBegin != 0) {
      const auto positions = readValues<std::int64_t>(need("position_ids" + inputSuffix),
                                                      TensorElementType::Int64, {sliceCount});
      for (std::size_t i = 0; i < positions.size(); ++i) {
        if (positions[i] != static_cast<std::int64_t>(sliceBegin) +
                            static_cast<std::int64_t>(i))
          throw std::invalid_argument("GGUF_CPU_RUNNER_POSITION");
      }
      const auto hiddenName = "h." + std::to_string(m_role->layerBegin);
      const auto& hidden = need(hiddenName);
      const std::vector<std::int64_t> shape{sliceCount, m_strataRange ? 1 : 4,
                                           fixedWidth(m_role->expectedInputs, hiddenName)};
      if (m_folderBackend) {
        requireTensor(hidden, TensorElementType::Float32, shape);
        folderResidual = hidden.payload;
      }
      else {
        boundary.hidden = readValues<float>(hidden, TensorElementType::Float32, shape);
        boundary.preMix = readValues<float>(need("pre_mix" + inputSuffix),
                                            TensorElementType::Float32, {sliceCount, 4});
      }
    }

    std::map<std::string, TensorBundle> outputs;
    NativeWorkScope work(ctx.workStatistics, "gguf-stage", NativeWorkKind::BACKEND,
                         ctx.inferenceEpoch);
    GgufServeBackend* folder = m_folder.get();
    if (m_residentLease && (!m_strata || m_strataRange))
      folder = &m_residentLease->backend();
    if (m_folderBackend && !folder && !m_strata)
      throw std::runtime_error("DI_GGUF_FOLDER_SESSION_CLOSED");
    std::optional<std::int64_t> greedyToken;
    if (m_strata && !m_strataRange) {
      if (!m_residentLease || chunked ||
          ctx.inferenceEpoch >= m_strata->maxNewTokens ||
          (!resetSequence && (ids.size() != 1 || !m_greedyToken || ids.front() != *m_greedyToken))) {
        throw std::invalid_argument("DI_GGUF_STRATA_RUNNER_SEQUENCE");
      }
      auto& child = m_residentLease->strataBackend();
      if (resetSequence) {
        observeFolderChild(ctx, child.instanceIdentity(), true);
        child.start(ids, m_strata->maxNewTokens);
      }
      greedyToken = child.next(ctx.executionGuard);
      if (!greedyToken)
        throw std::runtime_error("DI_GGUF_STRATA_UNEXPECTED_TERMINAL");
      if ((*greedyToken == m_strata->eosTokenId ||
           ctx.inferenceEpoch + 1 == m_strata->maxNewTokens) &&
          child.next(ctx.executionGuard)) {
        m_residentLease->poison();
        throw std::runtime_error("DI_GGUF_STRATA_MISSING_TERMINAL");
      }
    }
    else if (folder) {
      try {
        if (ctx.inferenceEpoch == 0 && resetSequence)
          observeFolderChild(ctx, folder->instanceIdentity(), m_residentLease != nullptr);
        auto values = m_strataRange ? advanceStrataRange(*folder, ids, folderResidual,
                        resetSequence, ctx.inferenceEpoch == 0, chunkTerminal, ctx.executionGuard) :
                        folder->advanceFromResidualWire(ids, resetSequence, folderResidual);
        if (ctx.executionGuard)
          ctx.executionGuard();
        if (m_final) {
          const auto width = fixedWidth(m_role->expectedOutputs, "logits");
          const auto expected = m_strataRange && !chunkTerminal ? 0 :
                                static_cast<std::size_t>(width);
          if (values.size() != expected)
            throw std::invalid_argument("DI_GGUF_FOLDER_LOGITS_SIZE");
          if (chunkTerminal) {
            outputs.emplace("logits", makeEncodedTensorBundleViews("logits",
              {view("logits", TensorElementType::Float32, {1, 1, width}, values)}));
          }
        }
        else if (!m_final) {
          // Every Stage0 slice advances its own KV and returns the boundary
          // for the matching Stage1 slice. Intermediate Stage1 slices only
          // advance state; their logits must never reach a sampler.
          auto output = packFolderBoundary(std::move(values), std::move(ids), sliceBegin);
          const auto scope = output.name;
          outputs.emplace(scope, std::move(output));
        }
      }
      catch (...) {
        if (m_residentLease) {
          m_residentLease->poison();
          m_residentLease.reset();
        }
        else {
          m_folder->cancel();
        }
        throw;
      }
    }
#ifdef NDNSF_DI_HAVE_GGUF_CPU_STAGE
    else {
      m_stage->run(sliceBegin, tokens, std::move(boundary), ctx.executionGuard,
        [&](const GgufCpuStageResult& result) {
          auto output = packOutput(result, ids, sliceBegin);
          const auto scope = output.name;
          outputs.emplace(scope, std::move(output));
        }, ctx.observeBackendTensor, ctx.workStatistics.get());
    }
#endif
    work.finish();
    if (chunked && !chunkTerminal) {
      m_prefill = PrefillProgression{lineage, ctx.sessionId, sliceBegin + sliceCount};
      m_lastExecution.reset();
      return outputs;
    }

    // Only the terminal slice publishes a committed state handle and completed
    // evidence. Earlier slices leave m_state null, so a terminal or canceled
    // request can release the child without exposing a partial epoch.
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
    m_state = std::move(next);
    m_greedyToken = greedyToken;
    m_lastExecution.swap(evidence);
    m_prefill.reset();
    return outputs;
  }

public:
  std::optional<std::int64_t>
  localGreedyToken(const std::string& session,
                   const GenerationEpochLineageV1& lineage) const final
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_strata && m_state && m_state->handle.sessionId == session && m_state->lineage == lineage)
      return m_greedyToken;
    return std::nullopt;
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
    const bool committed = m_state && m_state->handle.sessionId == sessionId;
    const bool tentative = m_prefill && m_prefill->sessionId == sessionId;
    if (!committed && !tentative)
      return;
    if (m_residentLease) {
      try {
        m_residentLease->releaseHealthy();
      }
      catch (...) {
        // The lease discards the child if clearing fails.
      }
      m_residentLease.reset();
    }
    else if (m_folder) {
      try {
        m_folder->clear();
      }
      catch (...) {
        m_folder->cancel();
        m_folder.reset();
      }
    }
    m_state.reset();
    m_greedyToken.reset();
#ifdef NDNSF_DI_HAVE_GGUF_CPU_STAGE
    m_stage.reset();
#endif
    m_lastExecution.reset();
    m_prefill.reset();
  }

private:
  struct GenerationState
  {
    GenerationEpochLineageV1 lineage;
    NativeOpaqueStateHandleV1 handle;
  };

  /** Local-only progress of one prefill split across adapter invocations. */
  struct PrefillProgression
  {
    GenerationEpochLineageV1 lineage;
    std::string sessionId;
    std::uint32_t nextToken = 0;
  };

  void
  discardPrefill() noexcept
  {
    if (m_residentLease) {
      m_residentLease->poison();
      m_residentLease.reset();
    }
    else if (m_folder) {
      m_folder->cancel();
      m_folder.reset();
    }
    m_prefill.reset();
    m_lastExecution.reset();
  }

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
    return packBoundary(result.boundary.hidden, result.boundary.preMix, ids, begin);
  }

  std::vector<float>
  advanceStrataRange(GgufServeBackend& backend, const std::vector<std::int64_t>& ids,
                     ndn::span<const std::uint8_t> residual, bool reset,
                     bool prefill, bool terminal, const std::function<void()>& requireActive) const
  {
    if (reset) {
      backend.clear();
      if (requireActive)
        requireActive();
    }
    if (!prefill)
      return backend.advanceStrataStageFromResidualWire(ids, false, residual);

    if (!m_strata)
      throw std::invalid_argument("DI_GGUF_STRATA_RUNNER_GEOMETRY");
    const auto promptWidth = static_cast<std::size_t>(m_strata->prefillWidth);
    const auto verifyWidth = static_cast<std::size_t>(m_strata->verifyWidth);
    const auto promptBytes = promptWidth * sizeof(float);
    const auto verifyBytes = verifyWidth * sizeof(float);
    const auto promptRows = ids.size() - (terminal ? 1 : 0);
    std::vector<float> boundary;
    if (promptRows > 0) {
      std::vector<std::uint8_t> promptResidual;
      if (!residual.empty()) {
        promptResidual.resize(promptRows * promptBytes);
        for (std::size_t row = 0; row < promptRows; ++row) {
          std::copy_n(residual.data() + row * verifyBytes, promptBytes,
                      promptResidual.data() + row * promptBytes);
        }
      }
      auto values = backend.advanceStrataStageFromResidualWire(
        std::vector<std::int64_t>(ids.begin(), ids.begin() + promptRows), true, promptResidual);
      if (requireActive)
        requireActive();
      if (!m_final) {
        boundary.resize(promptRows * verifyWidth);
        for (std::size_t row = 0; row < promptRows; ++row) {
          std::copy_n(values.data() + row * promptWidth, promptWidth,
                      boundary.data() + row * verifyWidth);
        }
      }
    }
    if (!terminal)
      return boundary;

    // The last prompt token stays on the decode path, as in Strata's whole-model
    // engine. Its hand-off includes the pending write and injection coefficients.
    auto values = backend.advanceStrataStageFromResidualWire({ids.back()}, false, residual.empty() ?
      ndn::span<const std::uint8_t>{} : residual.subspan(promptRows * verifyBytes, verifyBytes));
    if (m_final)
      return values;
    boundary.insert(boundary.end(), values.begin(), values.end());
    return boundary;
  }

  TensorBundle
  packFolderBoundary(std::vector<float> hidden, std::vector<std::int64_t> ids,
                     std::uint32_t begin) const
  {
    const auto count = static_cast<std::int64_t>(ids.size());
    const auto cut = std::to_string(m_role->layerEnd);
    const auto hiddenName = "h." + cut;
    const auto width = fixedWidth(m_role->expectedOutputs, hiddenName);
    const std::vector<std::int64_t> shape{count, m_strataRange ? 1 : 4, width};
    if (hidden.size() != tensorStorageByteSize(TensorElementType::Float32, shape) / sizeof(float))
      throw std::invalid_argument("DI_GGUF_FOLDER_RESIDUAL_SIZE");
    struct BoundaryStorage
    {
      std::vector<float> hidden;
      std::vector<std::int64_t> ids;
      std::vector<std::int64_t> positions;
    };
    auto storage = std::make_shared<const BoundaryStorage>(BoundaryStorage{
      std::move(hidden), std::move(ids), boundaryPositions(count, begin)});
    auto local = std::make_shared<LocalTensorBundle>();
    local->tensors = {
      view(hiddenName, TensorElementType::Float32, shape, storage->hidden),
      view("position_ids." + cut, TensorElementType::Int64, {count}, storage->positions),
      view("input_ids." + cut, TensorElementType::Int64, {1, count}, storage->ids)};
    local->owner = std::move(storage);
    TensorBundle bundle;
    bundle.name = "gguf-stage-" + cut;
    bundle.expectedBytes = tensorBundleWireSize(*local);
    bundle.localTensors = std::move(local);
    return bundle;
  }

  static std::vector<std::int64_t>
  boundaryPositions(std::size_t count, std::uint32_t begin)
  {
    std::vector<std::int64_t> positions(count);
    for (std::size_t i = 0; i < positions.size(); ++i)
      positions[i] = static_cast<std::int64_t>(begin) + static_cast<std::int64_t>(i);
    return positions;
  }

  TensorBundle
  packBoundary(const std::vector<float>& hidden, const std::vector<float>& preMix,
               const std::vector<std::int64_t>& ids, std::uint32_t begin) const
  {
    const auto count = static_cast<std::int64_t>(ids.size());
    const auto cut = std::to_string(m_role->layerEnd);
    const auto hiddenName = "h." + cut;
    const auto width = fixedWidth(m_role->expectedOutputs, hiddenName);
    const auto positions = boundaryPositions(ids.size(), begin);
    return makeEncodedTensorBundleViews("gguf-stage-" + cut, {
      view(hiddenName, TensorElementType::Float32, {count, 4, width}, hidden),
      view("pre_mix." + cut, TensorElementType::Float32, {count, 4}, preMix),
      view("position_ids." + cut, TensorElementType::Int64, {count}, positions),
      view("input_ids." + cut, TensorElementType::Int64, {1, count}, ids)});
  }

  std::shared_ptr<const NativeSelectionRoleV3> m_role;
  std::shared_ptr<const void> m_lifetime;
  std::shared_ptr<const void> m_protectedResidentUse;
  std::optional<GgufPipelineMaterials::StrataExecution> m_strata;
  bool m_strataRange;
  GgufCpuStageLimits m_limits;
  std::uint32_t m_contextTokens;
  bool m_folderBackend;
  std::shared_ptr<GgufResidentSlot> m_residentSlot;
#ifdef NDNSF_DI_HAVE_GGUF_CPU_STAGE
  std::unique_ptr<GgufCpuStage> m_stage;
#endif
  std::unique_ptr<GgufServeBackend> m_folder;
  std::unique_ptr<GgufResidentLease> m_residentLease;
  std::optional<ExecutionEvidence> m_evidence;
  std::string m_statePort;
  bool m_final;
  std::unique_ptr<GenerationState> m_state;
  std::optional<std::int64_t> m_greedyToken;
  std::optional<PrefillProgression> m_prefill;
  std::optional<ExecutionEvidence> m_lastExecution;
  mutable std::mutex m_mutex;
};

std::shared_ptr<NativeModelRunner>
makeStageRunner(const NativeModelRunnerSpec& spec, bool cuda, bool folder = false)
{
  const auto& materials = spec.ggufPipelineMaterials;
  const bool strata = spec.backend == GGUF_STRATA_CUDA_BACKEND;
  const auto* backend = strata ? GGUF_STRATA_CUDA_BACKEND :
    folder ? (cuda ? GGUF_FOLDER_CUDA_BACKEND : GGUF_FOLDER_CPU_BACKEND) :
    (cuda ? GGUF_CUDA_STAGE_BACKEND : GGUF_CPU_STAGE_BACKEND);
  const std::string_view abi = materials && materials->contract ?
    std::string_view(materials->contract->backendAbi) : std::string_view{};
  const bool supportedAbi = strata ? abi == GGUF_STRATA_WHOLE_ABI || abi == GGUF_STRATA_RANGE_ABI :
    folder ? abi == GGUF_FOLDER_WHOLE_ABI || abi == GGUF_FOLDER_RANGE_ABI :
    abi == (cuda ? GGUF_CUDA_STAGE_ABI : GGUF_CPU_STAGE_ABI);
  if (spec.kind != "gguf" || !spec.path.empty() || !materials || !materials->contract ||
      materials->contract->selectedRole != spec.role || materials->contract->backend != backend ||
      !supportedAbi || strata != materials->strata.has_value() ||
      (strata && (!folder || !cuda ||
                  (abi == GGUF_STRATA_WHOLE_ABI && materials->contract->layerBegin != 0) ||
                  materials->contract->deviceSet.size() != 1 ||
                  materials->contract->deviceSet.front().rfind("cuda:", 0) != 0)) ||
      (!cuda && !materials->contract->deviceSet.empty())) {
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
#ifdef NDNSF_DI_HAVE_GGUF_CPU_STAGE
  factory.registerBackend(GGUF_CPU_STAGE_BACKEND, [](const NativeModelRunnerSpec& spec) {
    return makeStageRunner(spec, false);
  });
  factory.registerBackend(GGUF_CUDA_STAGE_BACKEND, [](const NativeModelRunnerSpec& spec) {
    return makeStageRunner(spec, true);
  });
#endif
  factory.registerBackend(GGUF_FOLDER_CPU_BACKEND, [](const NativeModelRunnerSpec& spec) {
    return makeStageRunner(spec, false, true);
  });
  factory.registerBackend(GGUF_FOLDER_CUDA_BACKEND, [](const NativeModelRunnerSpec& spec) {
    return makeStageRunner(spec, true, true);
  });
  factory.registerBackend(GGUF_STRATA_CUDA_BACKEND, [](const NativeModelRunnerSpec& spec) {
    return makeStageRunner(spec, true, true);
  });
}

} // namespace ndnsf::di::deepseek
