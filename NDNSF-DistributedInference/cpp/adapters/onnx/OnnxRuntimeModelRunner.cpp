#include "NDNSF-DistributedInference/cpp/adapters/onnx/OnnxRuntimeModelRunner.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/automatic-onnx-split.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/OnnxRuntimeSessionCache.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/CudaDeviceIdentity.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/cuda-device-memory.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/onnx-runtime-graph-metadata.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/onnx-tensor-exchange.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/onnx-tensor-type.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/automatic-onnx-io.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/automatic-onnx-admission.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderHandler.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestPreparation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativePhaseTiming.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/placement-host-memory.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/RuntimeTiming.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/request-work-statistics.hpp"

#include <stdexcept>
#include <utility>

#include <algorithm>
#include <atomic>
#include <array>
#include <cmath>
#include <cctype>
#include <chrono>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string_view>

namespace ndnsf::di {

std::string
normalizeCudaWorkspaceSwitch(const std::string& value)
{
  auto lowered = value;
  std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                 [] (unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
  if (lowered == "1" || lowered == "true" || lowered == "yes" || lowered == "on") return "1";
  if (lowered == "0" || lowered == "false" || lowered == "no" || lowered == "off") return "0";
  return lowered;
}

namespace {

class ScopedBackendExecutionTiming
{
public:
  ScopedBackendExecutionTiming(NativeRuntimeMetrics& metrics,
                               const RoleExecutionContext& context, bool enabled) noexcept
  {
    if (!enabled) {
      metrics.lastBackendExecution.reset();
      return;
    }
    try {
      if (!metrics.lastBackendExecution) metrics.lastBackendExecution.emplace();
      auto& timing = *metrics.lastBackendExecution;
      if (!timing.identity || !timing.identity->matches(context)) {
        auto identity = std::make_shared<NativeBackendExecutionIdentity>();
        identity->requestId = context.requestId;
        identity->sessionId = context.sessionId;
        identity->role = context.role;
        identity->providerBootId = context.providerBootId;
        identity->attemptEpoch = context.attemptEpoch;
        timing.identity = std::move(identity);
      }
      timing.inferenceEpoch = context.inferenceEpoch;
      timing.completed = false;
      timing.finishedSteadyNs = 0;
      timing.finishedProcessCpuNs = -1;
      timing.finishedThreadCpuNs = -1;
      timing.startedProcessCpuNs = detail::nativeProcessCpuTimeNs();
      timing.startedThreadCpuNs = detail::nativeThreadCpuTimeNs();
      timing.startedSteadyNs = steadyTimeNs();
      m_timing = &timing;
    }
    catch (...) {
      // A diagnostic identity allocation must not replace backend execution.
      metrics.lastBackendExecution.reset();
    }
  }

  ~ScopedBackendExecutionTiming()
  {
    if (m_timing == nullptr) return;
    m_timing->finishedSteadyNs = steadyTimeNs();
    m_timing->finishedThreadCpuNs = detail::nativeThreadCpuTimeNs();
    m_timing->finishedProcessCpuNs = detail::nativeProcessCpuTimeNs();
  }

  void
  complete() noexcept
  {
    if (m_timing != nullptr) m_timing->completed = true;
  }

  ScopedBackendExecutionTiming(const ScopedBackendExecutionTiming&) = delete;
  ScopedBackendExecutionTiming& operator=(const ScopedBackendExecutionTiming&) = delete;

private:
  static std::int64_t
  steadyTimeNs() noexcept
  {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
  }

  NativeBackendExecutionTiming* m_timing = nullptr;
};

/** Profile files ORT already wrote for one run-scoped prefix.
 *
 * Profiling is enabled per execution epoch through RunOptions, so every sampled
 * run produces its own `[prefix]_[timestamp].json`. The returned paths let the
 * caller identify exactly the file this run produced even when a reused cache
 * directory still holds a file from an earlier Provider boot.
 */
std::vector<std::string>
listProviderProfileCaptures(const std::string& prefix)
{
  const std::filesystem::path path(prefix);
  const auto directory = path.has_parent_path()
    ? path.parent_path() : std::filesystem::path(".");
  const auto base = path.filename().string() + "_";
  std::vector<std::string> captures;
  std::error_code error;
  for (std::filesystem::directory_iterator it(directory, error), end;
       !error && it != end; it.increment(error)) {
    const auto name = it->path().filename().string();
    if (name.size() <= base.size() || name.compare(0, base.size(), base) != 0 ||
        it->path().extension() != ".json") {
      continue;
    }
    captures.push_back(it->path().string());
  }
  if (error) {
    throw std::runtime_error(
      "cannot inspect the ONNX Runtime provider profile directory: " + directory.string());
  }
  return captures;
}

std::string
findProviderProfileCapture(const std::string& prefix,
                           const std::vector<std::string>& previous)
{
  std::vector<std::string> produced;
  for (auto& capture : listProviderProfileCaptures(prefix)) {
    if (std::find(previous.begin(), previous.end(), capture) == previous.end()) {
      produced.push_back(std::move(capture));
    }
  }
  if (produced.empty()) {
    throw std::runtime_error(
      "ONNX Runtime provider profile was not produced for this epoch: " + prefix);
  }
  if (produced.size() != 1) {
    throw std::runtime_error(
      "ONNX Runtime provider profile capture is ambiguous: " + prefix);
  }
  return produced.front();
}

std::string
runnerMetadataValue(const NativeModelRunnerSpec& spec,
                    std::initializer_list<const char*> keys)
{
  for (const auto* key : keys) {
    const auto found = spec.metadata.find(key);
    if (found != spec.metadata.end() && !found->second.empty()) {
      return found->second;
    }
  }
  return "";
}

bool
runnerMetadataBool(const NativeModelRunnerSpec& spec,
                   std::initializer_list<const char*> keys)
{
  auto value = runnerMetadataValue(spec, keys);
  std::transform(value.begin(), value.end(), value.begin(), [] (unsigned char ch) {
    return static_cast<char>(std::tolower(ch));
  });
  return value == "1" || value == "true" || value == "yes" || value == "on";
}

bool
isControlInputName(const std::string& name)
{
  return name == "input_ids" || name == "token_ids" || name == "token_id" ||
         name == "attention_mask" || name == "position_ids" ||
         name == "cache_position";
}

bool
hasProvider(const std::vector<std::string>& providers, const std::string& name)
{
  return std::find(providers.begin(), providers.end(), name) != providers.end();
}

void
logOnnxSessionLoad(const NativeModelRunnerSpec& spec,
                   const OnnxRuntimeProviderSelection& selection,
                   bool resident,
                   bool cacheHit,
                   std::uint64_t loads,
                   std::uint64_t hits,
                   std::uint64_t residentEntries,
                   double loadMs)
{
  std::ostringstream record;
  record << "NDNSF_DI_ONNX_SESSION_LOAD"
         << " role=" << spec.role
         << " provider=" << selection.selectedProvider
         << " intraOpThreads=" << (selection.selectedProvider == "cpu" ? spec.onnxCpuThreads : 1)
         << " resident=" << (resident ? "true" : "false")
         << " cacheHit=" << (cacheHit ? "true" : "false")
         << " loads=" << loads
         << " hits=" << hits
         << " residentEntries=" << residentEntries
         // Measured wall time of this load; a resident hit reports zero.
         << " loadMs=" << std::fixed << std::setprecision(3) << loadMs;
  logRuntimeEvidence(record.str());
}

} // namespace

OnnxRuntimeProviderSelection
resolveOnnxRuntimeProviderSelection(const NativeModelRunnerSpec& spec,
                                    const std::vector<std::string>& availableProviders)
{
  auto requested = runnerMetadataValue(
    spec, {"executionProvider", "execution_provider", "device.kind", "deviceKind"});
  const std::string backendProvider = spec.backend == "onnxruntime-cuda" ? "cuda" :
    spec.backend == "onnxruntime-cpu" ? "cpu" : "";
  if (requested.empty()) {
    requested = backendProvider.empty() ? "cpu" : backendProvider;
  }
  std::transform(requested.begin(), requested.end(), requested.begin(), [] (unsigned char ch) {
    return static_cast<char>(std::tolower(ch));
  });
  if (requested == "cudaexecutionprovider") requested = "cuda";
  if (requested == "cpuexecutionprovider") requested = "cpu";
  if (requested != "cuda" && requested != "cpu") {
    throw std::invalid_argument("unsupported ONNX Runtime execution provider: " + requested);
  }
  if (!backendProvider.empty() && requested != backendProvider) {
    throw std::invalid_argument("ONNX Runtime execution provider conflicts with backend: " +
                                spec.backend);
  }

  OnnxRuntimeProviderSelection result;
  result.requestedProvider = requested;
  result.deviceId = runnerMetadataValue(
    spec, {"deviceId", "device_id", "device.id", "cudaDeviceId", "cuda_device_id"});
  if (result.deviceId.empty()) {
    result.deviceId = requested == "cuda" ? "0" : "cpu0";
  }
  if (requested == "cpu") {
    if (!hasProvider(availableProviders, "CPUExecutionProvider")) {
      throw std::runtime_error("required ONNX Runtime CPUExecutionProvider is unavailable");
    }
    result.selectedProvider = "cpu";
    result.deviceId = "cpu0";
    return result;
  }
  if (hasProvider(availableProviders, "CUDAExecutionProvider")) {
    result.selectedProvider = "cuda";
    return result;
  }
  if (!runnerMetadataBool(spec, {"allowCpuFallback", "allow_cpu_fallback"})) {
    throw std::runtime_error(
      "required ONNX Runtime CUDAExecutionProvider is unavailable; CPU fallback is disabled");
  }
  if (!hasProvider(availableProviders, "CPUExecutionProvider")) {
    throw std::runtime_error("CUDA provider unavailable and CPU fallback provider is unavailable");
  }
  result.selectedProvider = "cpu";
  result.deviceId = "cpu0";
  result.usedCpuFallback = true;
  return result;
}

void
CausalPositionInputContractV1::validate(const StatefulOnnxIoContractV1& io) const
{
  if ((policy != "qwen-causal-position-v1" &&
       policy != "llama-causal-position-v1") ||
      attentionMaskInputName.empty() || positionIdsInputName.empty()) {
    throw std::invalid_argument(
      "stateful ONNX causal position policy is incomplete");
  }
  const auto contains = [&io] (const std::string& name) {
    return std::find(io.inputNames.begin(), io.inputNames.end(), name) !=
           io.inputNames.end();
  };
  if (!contains(attentionMaskInputName) || !contains(positionIdsInputName) ||
      (!cachePositionInputName.empty() && !contains(cachePositionInputName))) {
    throw std::invalid_argument(
      "stateful ONNX causal position inputs do not match the graph signature");
  }
}

std::map<std::string, TensorBundle>
materializeCausalPositionInputsV1(
  const CausalPositionInputContractV1& contract,
  const StatefulOnnxIoContractV1& io,
  const GenerationEpochLineageV1& lineage,
  std::uint32_t newTokenCount)
{
  contract.validate(io);
  // The initial input lineage is core-authenticated before this Provider has
  // bound the output edge's producer/consumer roles.  Full validation remains
  // mandatory when lineage is encoded or published on the wire.
  lineage.validateCore();
  if (newTokenCount == 0 ||
      lineage.logicalPrefixTokenCount < newTokenCount) {
    throw std::invalid_argument(
      "causal position materialization has invalid logical token extent");
  }
  const auto current = static_cast<std::int64_t>(
    lineage.logicalPrefixTokenCount);
  const auto first = current - static_cast<std::int64_t>(newTokenCount);
  const auto makeInt64 = [] (const std::string& name,
                             std::vector<std::int64_t> shape,
                             const std::vector<std::int64_t>& values) {
    NamedTensor tensor;
    tensor.name = name;
    tensor.elementType = TensorElementType::Int64;
    tensor.shape = std::move(shape);
    tensor.payload.resize(values.size() * sizeof(std::int64_t));
    std::memcpy(tensor.payload.data(), values.data(), tensor.payload.size());
    return makeEncodedTensorBundle(name, {std::move(tensor)});
  };
  std::vector<std::int64_t> positions(newTokenCount);
  for (std::uint32_t index = 0; index < newTokenCount; ++index) {
    positions[index] = first + static_cast<std::int64_t>(index);
  }
  std::vector<std::int64_t> attention(
    lineage.logicalPrefixTokenCount, 1);
  std::map<std::string, TensorBundle> result;
  result.emplace(
    contract.attentionMaskInputName,
    makeInt64(contract.attentionMaskInputName,
              {1, current}, attention));
  result.emplace(
    contract.positionIdsInputName,
    makeInt64(contract.positionIdsInputName,
              {1, static_cast<std::int64_t>(newTokenCount)}, positions));
  if (!contract.cachePositionInputName.empty()) {
    result.emplace(
      contract.cachePositionInputName,
      makeInt64(contract.cachePositionInputName,
                {static_cast<std::int64_t>(newTokenCount)}, positions));
  }
  return result;
}

} // namespace ndnsf

#ifdef NDNSF_DI_ENABLE_ONNXRUNTIME_CPP

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wextra-semi"
#pragma GCC diagnostic ignored "-Wpedantic"
#include <onnxruntime_cxx_api.h>
#pragma GCC diagnostic pop

#include <ndn-cxx/util/sha256.hpp>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <sys/stat.h>
#include <thread>
#include <tuple>

namespace ndnsf::di {
namespace {

std::string
sessionIdentity(const NativeModelRunnerSpec& spec,
                const OnnxRuntimeProviderSelection& selection)
{
  const auto metadata = [&spec] (std::initializer_list<const char*> keys) {
    return runnerMetadataValue(spec, keys);
  };
  const auto automaticIo = spec.metadata.find("automaticIoContract");
  const auto automaticSource = spec.metadata.find("automaticSourceBinding");
  if (automaticSource != spec.metadata.end() &&
      (automaticSource->second.empty() ||
       automaticSource->second.size() > NativeCanonicalMaterialPublicationMaxBytes))
    throw std::invalid_argument("AUTOMATIC_SOURCE_BINDING_LIMIT");
  if (automaticSource != spec.metadata.end() && automaticIo == spec.metadata.end())
    throw std::invalid_argument("AUTOMATIC_SOURCE_IO_REQUIRED");
  if (automaticIo != spec.metadata.end() &&
      automaticIo->second.size() > NATIVE_AUTOMATIC_ONNX_IO_MAX_BYTES)
    throw std::invalid_argument("AUTOMATIC_IO_LIMIT");
  const auto cudnnWorkspace = normalizeCudaWorkspaceSwitch(metadata(
    {"cudnnConvUseMaxWorkspace", "cudnn_conv_use_max_workspace"}));
  const auto arenaStrategy = metadata({"arenaExtendStrategy", "arena_extend_strategy"});
  const auto customOpsIdentity = [&spec] {
    if (spec.customOpsLibraryPath.empty() && spec.customOpsLibraryDigest.empty() &&
        spec.requiredCustomOpDomains.empty() && spec.requiredCustomOpTypes.empty()) {
      return std::string{};
    }
    std::ostringstream identity;
    const auto frame = [&identity] (const std::string& value) {
      identity << value.size() << ':' << value;
    };
    frame("customOpsLibrary");
    frame(spec.customOpsLibraryPath);
    frame(spec.customOpsLibraryDigest);
    frame(std::to_string(spec.requiredCustomOpDomains.size()));
    for (const auto& domain : spec.requiredCustomOpDomains) frame(domain);
    frame(std::to_string(spec.requiredCustomOpTypes.size()));
    for (const auto& type : spec.requiredCustomOpTypes) frame(type);
    return identity.str();
  }();
  const auto protectedIdentity = metadata({"protectedResidentIdentity"});
  if (!protectedIdentity.empty()) {
    if (automaticIo == spec.metadata.end()) {
      // The resident identity is reused only when the CUDA allocator/workspace
      // switches are identical too.
      auto base = protectedIdentity;
      if (!cudnnWorkspace.empty() || !arenaStrategy.empty()) {
        base += ":cuda:" + std::to_string(cudnnWorkspace.size()) + ":" + cudnnWorkspace +
                ":" + std::to_string(arenaStrategy.size()) + ":" + arenaStrategy;
      }
      base += customOpsIdentity;
      if (!spec.deferDependencyInputWarmup) return base;
      const auto framed = "ndnsf-di-deferred-dependency-warmup:" + base;
      return sha256TensorBytes(std::vector<std::uint8_t>(framed.begin(), framed.end()));
    }
    auto framed = std::string(automaticSource == spec.metadata.end()
      ? "ndnsf-di-protected-session-io-v1:" : "ndnsf-di-protected-session-source-v1:") +
      std::to_string(protectedIdentity.size()) + ":" + protectedIdentity +
      std::to_string(automaticIo->second.size()) + ":" + automaticIo->second;
    if (automaticSource != spec.metadata.end())
      framed += std::to_string(automaticSource->second.size()) + ":" + automaticSource->second;
    if (spec.deferDependencyInputWarmup) framed += ":deferred-dependency-warmup";
    // CUDA allocator/workspace switches change the resident session identity.
    framed += ":" + std::to_string(cudnnWorkspace.size()) + ":" + cudnnWorkspace;
    framed += ":" + std::to_string(arenaStrategy.size()) + ":" + arenaStrategy;
    framed += customOpsIdentity;
    return sha256TensorBytes(std::vector<std::uint8_t>(framed.begin(), framed.end()));
  }
  const auto modelDigest = metadata({"assembledModelDigest", "artifactDigest",
                                     "evidence.artifactDigest", "digest", "sha256"});
  const auto graphDigest = metadata({"graphDigest", "graph_digest"});
  const auto initializerDigest = metadata({
    "canonicalInitializerDigest", "initializerDigest", "initializer_digest"});
  const auto recipeDigest = metadata({"recipeDigest", "recipe_digest"});
  const auto backendAbi = metadata({"backendAbi", "backend_abi"});
  if (spec.role.empty() || modelDigest.empty() || graphDigest.empty() ||
      initializerDigest.empty() || recipeDigest.empty() || backendAbi.empty()) {
    return {};
  }
  std::ostringstream canonical;
  const auto frame = [&canonical] (const std::string& value) {
    canonical << value.size() << ':' << value;
  };
  frame("ndnsf-di-onnx-resident-session-v1");
  if (spec.deferDependencyInputWarmup) frame("deferred-dependency-warmup");
  for (const auto* value : {&modelDigest, &graphDigest, &initializerDigest,
                            &recipeDigest, &backendAbi}) {
    frame(*value);
  }
  frame(spec.role);
  frame(spec.kind);
  frame(spec.backend);
  frame(selection.selectedProvider);
  frame(selection.deviceId);
  frame(Ort::GetVersionString());
  for (const auto* key : {"artifactProfileDigest", "adapterDescriptorDigest",
                          "assemblerDescriptorDigest", "precision", "quantization",
                          "layout", "statefulModel", "inputNames", "outputNames",
                          "passthroughTensors", "outputAlias", "outputScope",
                          "outputBundleScope", "forceOutputBundle", "final",
                          "stateInputNames", "stateOutputNames",
                          "stateSuccessorMap", "positionInputPolicy",
                          "attentionMaskInputName", "positionIdsInputName",
                          "cachePositionInputName", "securityDomain",
                          "protectionEpoch"}) {
    frame(key);
    frame(metadata({key}));
  }
  if (!cudnnWorkspace.empty() || !arenaStrategy.empty()) {
    frame("cudaWorkspaceOptions");
    frame(cudnnWorkspace);
    frame(arenaStrategy);
  }
  canonical << customOpsIdentity;
  if (selection.selectedProvider == "cpu" && runnerMetadataBool(spec, {"disableCpuMemArena"})) {
    frame("disableCpuMemArena");
  }
  if (automaticIo != spec.metadata.end()) {
    frame("automaticIoContract");
    frame(automaticIo->second);
  }
  if (automaticSource != spec.metadata.end()) {
    frame("automaticSourceBinding");
    frame(automaticSource->second);
  }
  if (!metadata({"assembledFileSetDigest"}).empty()) {
    frame("assembledArtifactSchema");
    frame(metadata({"assembledArtifactSchema"}));
    frame("assembledFileSetDigest");
    frame(metadata({"assembledFileSetDigest"}));
  }
  const auto bytes = canonical.str();
  return sha256TensorBytes(std::vector<std::uint8_t>(bytes.begin(), bytes.end()));
}

} // namespace

std::string
nativeSessionIdentity(const NativeModelRunnerSpec& spec,
                      const OnnxRuntimeProviderSelection& selection)
{
  auto identity = sessionIdentity(spec, selection);
  if (!identity.empty() && selection.selectedProvider == "cpu" && spec.onnxCpuThreads != 1) {
    identity += ":cpu-threads:" + std::to_string(spec.onnxCpuThreads);
    return sha256TensorBytes(std::vector<std::uint8_t>(identity.begin(), identity.end()));
  }
  return identity;
}

namespace {

/**
 * Dynamically loaded CUDA runtime used only for conversation-state transfers.
 * The ONNX adapter is linked against ORT rather than the CUDA toolkit, so a
 * CPU build remains independent of CUDA while a missing runtime makes a
 * transfer fail closed.  ORT does not own raw device memory passed to
 * CreateTensor; the adapter therefore tracks those allocations explicitly.
 */
class CudaRuntimeApi
{
public:
  static constexpr unsigned int STREAM_NON_BLOCKING = 0x01;

  using CudaMalloc = int (*)(void**, std::size_t);
  using CudaMemcpy = int (*)(void*, const void*, std::size_t, int);
  using CudaFree = int (*)(void*);
  using CudaGetDevice = int (*)(int*);
  using CudaSetDevice = int (*)(int);
  using CudaStreamCreateWithFlags = int (*)(void**, unsigned int);
  using CudaStreamDestroy = int (*)(void*);

  CudaRuntimeApi()
  {
    for (const char* library : {"libcudart.so.12", "libcudart.so"}) {
      m_handle = dlopen(library, RTLD_NOW | RTLD_LOCAL);
      if (m_handle != nullptr) {
        break;
      }
    }
    if (m_handle == nullptr) {
      return;
    }
    m_malloc = reinterpret_cast<CudaMalloc>(dlsym(m_handle, "cudaMalloc"));
    m_memcpy = reinterpret_cast<CudaMemcpy>(dlsym(m_handle, "cudaMemcpy"));
    m_free = reinterpret_cast<CudaFree>(dlsym(m_handle, "cudaFree"));
    m_getDevice = reinterpret_cast<CudaGetDevice>(dlsym(m_handle, "cudaGetDevice"));
    m_setDevice = reinterpret_cast<CudaSetDevice>(dlsym(m_handle, "cudaSetDevice"));
    m_streamCreate = reinterpret_cast<CudaStreamCreateWithFlags>(
      dlsym(m_handle, "cudaStreamCreateWithFlags"));
    m_streamDestroy = reinterpret_cast<CudaStreamDestroy>(dlsym(m_handle, "cudaStreamDestroy"));
    if (m_malloc == nullptr || m_memcpy == nullptr || m_free == nullptr) {
      dlclose(m_handle);
      m_handle = nullptr;
      m_malloc = nullptr;
      m_memcpy = nullptr;
      m_free = nullptr;
      m_getDevice = nullptr;
      m_setDevice = nullptr;
      m_streamCreate = nullptr;
      m_streamDestroy = nullptr;
    }
  }

  CudaRuntimeApi(const CudaRuntimeApi&) = delete;
  CudaRuntimeApi& operator=(const CudaRuntimeApi&) = delete;

  ~CudaRuntimeApi()
  {
    if (m_handle != nullptr) {
      dlclose(m_handle);
    }
  }

  bool available() const { return m_handle != nullptr; }

  bool
  canSelectDevice() const
  {
    return available() && m_getDevice != nullptr && m_setDevice != nullptr;
  }

  int
  getDevice(int* device) const
  {
    return canSelectDevice() ? m_getDevice(device) : -1;
  }

  int
  setDevice(int device) const
  {
    return canSelectDevice() ? m_setDevice(device) : -1;
  }

  int malloc(void** pointer, std::size_t bytes) const
  {
    return m_malloc(pointer, bytes);
  }

  int memcpy(void* destination, const void* source,
             std::size_t bytes, int kind) const
  {
    return m_memcpy(destination, source, bytes, kind);
  }

  int free(void* pointer) const
  {
    return m_free(pointer);
  }

  bool
  canManageStreams() const
  {
    return canSelectDevice() && m_streamCreate != nullptr && m_streamDestroy != nullptr;
  }

  int
  streamCreateNonBlocking(void** stream) const
  {
    // cudaStreamNonBlocking does not implicitly synchronize with the legacy
    // default stream, so independent Provider streams cannot serialize.
    return canManageStreams() ? m_streamCreate(stream, STREAM_NON_BLOCKING) : -1;
  }

  int
  streamDestroy(void* stream) const
  {
    return canManageStreams() ? m_streamDestroy(stream) : -1;
  }

private:
  void* m_handle = nullptr;
  CudaMalloc m_malloc = nullptr;
  CudaMemcpy m_memcpy = nullptr;
  CudaFree m_free = nullptr;
  CudaGetDevice m_getDevice = nullptr;
  CudaSetDevice m_setDevice = nullptr;
  CudaStreamCreateWithFlags m_streamCreate = nullptr;
  CudaStreamDestroy m_streamDestroy = nullptr;
};

constexpr int cudaMemcpyHostToDevice = 1;
constexpr int cudaMemcpyDeviceToHost = 2;

void
freeCudaPointers(CudaRuntimeApi& cuda,
                 std::map<std::string, void*>& pointers)
{
  if (!cuda.available()) {
    return;
  }
  for (auto& item : pointers) {
    if (item.second != nullptr) {
      (void)cuda.free(item.second);
      item.second = nullptr;
    }
  }
  pointers.clear();
}

class SharedCudaDeviceContext;

/**
 * RAII-owned read-only GPU tensor shared across ONNX Runtime sessions via
 * SessionOptions::AddInitializer. Freed immediately when the last referencing
 * SharedSession closes.
 */
struct SharedGpuInitializer
{
  std::shared_ptr<SharedCudaDeviceContext> owner;
  int deviceId = 0;
  void* devicePtr = nullptr;
  std::size_t bytes = 0;
  std::vector<std::int64_t> dims;
  ONNXTensorElementDataType elementType = ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED;
  Ort::Value ortValue{nullptr};

  ~SharedGpuInitializer() noexcept;
};

/**
 * Process-local shared CUDA allocator registration and per-Provider compute
 * streams owned through live SharedSession references.
 *
 * Tensor-parallel and layer-split plans load dozens of ORT sessions per
 * Provider. Without a shared env CUDA BFC arena and compute stream, each
 * session allocates its own private arena and cuBLAS/stream workspaces,
 * multiplying runtime VRAM by the subgraph count. The env allocator and GPU
 * initializers remain shared per env/device, while each live Provider instance
 * receives one non-blocking compute stream that its role and subgraph sessions
 * reuse. Stream tokens are weakly registered here so their strong context
 * reference cannot form a cycle; pruning expired entries keeps the registry
 * bounded by the number of live Provider instances.
 */
class SharedCudaDeviceContext : public std::enable_shared_from_this<SharedCudaDeviceContext>
{
private:
  using ProviderStreamKey = std::pair<std::string, std::string>;

public:
  static std::shared_ptr<SharedCudaDeviceContext>
  acquire(Ort::Env& env,
          const OnnxRuntimeProviderSelection& selection,
          const NativeModelRunnerSpec& spec)
  {
    int deviceId = 0;
    try {
      deviceId = std::stoi(selection.deviceId);
    }
    catch (const std::exception&) {
      throw std::invalid_argument("invalid ONNX Runtime CUDA device ID: " + selection.deviceId);
    }
    if (deviceId < 0) {
      throw std::invalid_argument("invalid ONNX Runtime CUDA device ID: " + selection.deviceId);
    }

    static std::mutex registryMutex;
    static std::map<int, std::weak_ptr<SharedCudaDeviceContext>> registry;
    std::lock_guard<std::mutex> lock(registryMutex);
    const OrtEnv* envHandle = static_cast<const OrtEnv*>(env);
    if (auto existing = registry[deviceId].lock()) {
      if (existing->m_envHandle == envHandle) {
        return existing;
      }
    }
    auto created = std::shared_ptr<SharedCudaDeviceContext>(
      new SharedCudaDeviceContext(env, deviceId, spec));
    registry[deviceId] = created;
    return created;
  }

  SharedCudaDeviceContext(const SharedCudaDeviceContext&) = delete;
  SharedCudaDeviceContext& operator=(const SharedCudaDeviceContext&) = delete;

  /**
   * Return the RAII compute stream for the Provider instance bound in spec.
   * The token holds this context and destroys the stream on the owning device
   * after the last referencing session closes. An absent Provider name keeps
   * the legacy per-env/device shared stream and ignores boot-only metadata.
   */
  std::shared_ptr<void>
  acquireComputeStream(const NativeModelRunnerSpec& spec)
  {
    if (!m_cuda.canManageStreams()) return nullptr;

    auto providerName = runnerMetadataValue(spec, {"evidence.providerName"});
    auto providerBootId = providerName.empty()
      ? std::string{} : runnerMetadataValue(spec, {"evidence.providerBootId"});
    // Exact native-bound evidence fields are the only Provider instance key.
    // Generic identity aliases are deliberately ignored, and the (name, boot)
    // tuple prevents aliases from joining unrelated Provider instances.
    const ProviderStreamKey key{providerName, providerBootId};

    std::lock_guard<std::mutex> lock(m_streamMutex);
    for (auto it = m_providerStreams.begin(); it != m_providerStreams.end();) {
      if (it->second.expired())
        it = m_providerStreams.erase(it);
      else
        ++it;
    }
    if (auto found = m_providerStreams.find(key); found != m_providerStreams.end()) {
      if (auto existing = found->second.lock()) return existing;
    }

    auto owner = shared_from_this();
    int previousDevice = -1;
    const bool hadPrevious = m_cuda.getDevice(&previousDevice) == 0;
    void* stream = nullptr;
    if (m_cuda.setDevice(m_deviceId) == 0) {
      if (m_cuda.streamCreateNonBlocking(&stream) != 0) stream = nullptr;
    }
    if (hadPrevious && previousDevice != m_deviceId) {
      (void)m_cuda.setDevice(previousDevice);
    }
    if (stream == nullptr) return nullptr;

    std::shared_ptr<void> token(stream, [owner = std::move(owner)] (void* value) mutable noexcept {
      // Weak registry entries can outlive the last stream owner.
      auto context = std::move(owner);
      int previous = -1;
      const bool hadPreviousDevice = context->m_cuda.getDevice(&previous) == 0;
      if (context->m_cuda.setDevice(context->m_deviceId) == 0) {
        (void)context->m_cuda.streamDestroy(value);
      }
      if (hadPreviousDevice && previous != context->m_deviceId) {
        (void)context->m_cuda.setDevice(previous);
      }
    });
    m_providerStreams.insert_or_assign(key, token);
    return token;
  }

  bool hasSharedEnvAllocator() const noexcept { return m_hasSharedEnvAllocator; }
  int deviceId() const noexcept { return m_deviceId; }

  void
  freeDeviceBuffer(void* pointer) const noexcept
  {
    if (pointer == nullptr || !m_cuda.available()) return;
    int previousDevice = -1;
    const bool hadPrevious = m_cuda.getDevice(&previousDevice) == 0;
    if (!m_cuda.canSelectDevice() || m_cuda.setDevice(m_deviceId) == 0) {
      (void)m_cuda.free(pointer);
    }
    if (hadPrevious && previousDevice != m_deviceId) {
      (void)m_cuda.setDevice(previousDevice);
    }
  }

  /**
   * Acquire zero-copy read-only GPU buffers for large floating-point external
   * initializers (such as RoPE cos/sin caches and tied embedding/LM-head tables)
   * keyed by canonical external file identity, offset, length, dtype and shape.
   */
  std::vector<std::pair<std::string, std::shared_ptr<SharedGpuInitializer>>>
  acquireSharedInitializers(const std::string& modelPath,
                            const detail::OnnxRuntimeGraphMetadata& metadata,
                            const std::string& role)
  {
    std::vector<std::pair<std::string, std::shared_ptr<SharedGpuInitializer>>> bound;
    if (!m_cuda.available() || metadata.externalInitializers.empty()) {
      return bound;
    }
    constexpr std::uint64_t kMinSharedInitializerBytes = 1024ULL * 1024ULL;
    constexpr std::size_t kInitializerUploadChunkBytes = 8 * 1024 * 1024;
    std::error_code ec;
    const auto baseDir = std::filesystem::weakly_canonical(
      std::filesystem::path(modelPath).parent_path(), ec);
    if (ec || baseDir.empty()) {
      return bound;
    }
    Ort::MemoryInfo cudaDeviceMemInfo(
      "Cuda", OrtAllocatorType::OrtDeviceAllocator, m_deviceId, OrtMemTypeDefault);

    std::size_t uploadedBytes = 0;
    std::size_t reusedBytes = 0;
    // Serialize cold initializer loads on this device. Concurrent sessions can
    // share the result before a second upload consumes device memory.
    std::lock_guard<std::mutex> lock(m_initializerMutex);
    for (auto it = m_sharedInitializers.begin(); it != m_sharedInitializers.end();) {
      if (it->second.expired()) {
        it = m_sharedInitializers.erase(it);
      }
      else {
        ++it;
      }
    }
    for (const auto& entry : metadata.externalInitializers) {
      if (entry.length < kMinSharedInitializerBytes) continue;
      std::size_t elemBytes = 0;
      ONNXTensorElementDataType ortType = ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED;
      // Only share floating-point read-only tables (RoPE caches, tied embeddings);
      // integer metadata and packed quantized weights remain on ORT's default path.
      if (entry.dataType == 1) { // FLOAT
        elemBytes = 4;
        ortType = ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
      }
      else if (entry.dataType == 10) { // FLOAT16
        elemBytes = 2;
        ortType = ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16;
      }
      else if (entry.dataType == 16) { // BFLOAT16
        elemBytes = 2;
        ortType = ONNX_TENSOR_ELEMENT_DATA_TYPE_BFLOAT16;
      }
      else {
        continue;
      }

      std::uint64_t expectedElements = 1;
      bool shapeValid = !entry.dims.empty();
      for (const auto dim : entry.dims) {
        if (dim <= 0 ||
            expectedElements > std::numeric_limits<std::uint64_t>::max() /
                                 static_cast<std::uint64_t>(dim)) {
          shapeValid = false;
          break;
        }
        expectedElements *= static_cast<std::uint64_t>(dim);
      }
      if (!shapeValid || expectedElements > entry.length / elemBytes ||
          expectedElements * elemBytes != entry.length) {
        continue;
      }

      std::error_code locEc;
      const auto resolved = std::filesystem::canonical(baseDir / entry.location, locEc);
      if (locEc) continue;
      // Keep external data resolution strictly inside the model artifact directory.
      const auto rel = std::filesystem::relative(resolved, baseDir, locEc);
      if (locEc || rel.empty() || rel.native().rfind("..", 0) == 0) continue;

      struct stat st{};
      if (stat(resolved.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
      const auto fileSize = static_cast<std::uint64_t>(st.st_size);
      if (entry.offset > fileSize || entry.length > fileSize - entry.offset) continue;

      const InitializerKey key{
        resolved.string(),
        static_cast<std::uint64_t>(st.st_dev),
        static_cast<std::uint64_t>(st.st_ino),
        fileSize,
        static_cast<std::uint64_t>(st.st_mtim.tv_sec),
        static_cast<std::uint64_t>(st.st_mtim.tv_nsec),
        entry.offset,
        entry.length,
        entry.dataType,
        entry.dims};

      std::shared_ptr<SharedGpuInitializer> shared;
      const auto found = m_sharedInitializers.find(key);
      if (found != m_sharedInitializers.end()) {
        shared = found->second.lock();
      }
      if (!shared) {
        if (entry.length > std::numeric_limits<std::size_t>::max()) continue;
        std::ifstream input(resolved, std::ios::binary);
        if (!input) continue;
        input.seekg(static_cast<std::streamoff>(entry.offset));
        if (!input) continue;

        auto created = std::make_shared<SharedGpuInitializer>();
        created->owner = shared_from_this();
        created->deviceId = m_deviceId;
        created->bytes = static_cast<std::size_t>(entry.length);
        created->dims = entry.dims;
        created->elementType = ortType;
        std::vector<char> hostBytes(std::min(created->bytes, kInitializerUploadChunkBytes));

        int previousDevice = -1;
        const bool hadPrevious = m_cuda.getDevice(&previousDevice) == 0;
        bool copied = false;
        if (!m_cuda.canSelectDevice() || m_cuda.setDevice(m_deviceId) == 0) {
          if (m_cuda.malloc(&created->devicePtr, created->bytes) == 0 &&
              created->devicePtr != nullptr) {
            // Bound temporary host memory independently of the initializer size.
            auto* destination = static_cast<char*>(created->devicePtr);
            std::size_t offset = 0;
            while (offset < created->bytes) {
              const auto count = std::min(hostBytes.size(), created->bytes - offset);
              input.read(hostBytes.data(), static_cast<std::streamsize>(count));
              if (!input || m_cuda.memcpy(destination + offset, hostBytes.data(), count,
                                          cudaMemcpyHostToDevice) != 0) {
                break;
              }
              offset += count;
            }
            copied = offset == created->bytes;
          }
        }
        if (hadPrevious && previousDevice != m_deviceId) {
          (void)m_cuda.setDevice(previousDevice);
        }
        if (!copied) {
          continue;
        }
        created->ortValue = Ort::Value::CreateTensor(
          cudaDeviceMemInfo,
          created->devicePtr,
          created->bytes,
          created->dims.data(),
          created->dims.size(),
          created->elementType);

        m_sharedInitializers.insert_or_assign(key, created);
        uploadedBytes += created->bytes;
        shared = std::move(created);
      }
      else {
        reusedBytes += shared->bytes;
      }
      bound.emplace_back(entry.name, std::move(shared));
    }
    if (!bound.empty() && isRuntimeEvidenceEnabled()) {
      std::ostringstream record;
      record << "NDNSF_DI_CUDA_INITIALIZERS role=" << role
             << " device=" << m_deviceId
             << " uploadedBytes=" << uploadedBytes
             << " reusedBytes=" << reusedBytes;
      logRuntimeEvidence(record.str());
    }
    return bound;
  }

private:
  using InitializerKey = std::tuple<std::string, std::uint64_t, std::uint64_t, std::uint64_t,
                                    std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t,
                                    std::int32_t, std::vector<std::int64_t>>;
  SharedCudaDeviceContext(Ort::Env& env, int deviceId, const NativeModelRunnerSpec& spec)
    : m_envHandle(static_cast<const OrtEnv*>(env))
    , m_deviceId(deviceId)
  {
    const auto& api = Ort::GetApi();
    if (api.CreateAndRegisterAllocatorV2 != nullptr && api.CreateArenaCfgV2 != nullptr) {
      std::vector<const char*> arenaKeys;
      std::vector<std::size_t> arenaValues;
      const auto gpuMemLimit = runnerMetadataValue(spec, {"gpuMemLimitMb", "gpu_mem_limit_mb"});
      if (!gpuMemLimit.empty()) {
        arenaKeys.push_back("max_mem");
        arenaValues.push_back(parseCudaMemoryLimitBytes(gpuMemLimit));
      }
      const auto arenaSetting = runnerMetadataValue(
        spec, {"arenaExtendStrategy", "arena_extend_strategy"});
      if (!arenaSetting.empty()) {
        if (arenaSetting != "kSameAsRequested" && arenaSetting != "kNextPowerOfTwo") {
          throw std::invalid_argument("invalid arenaExtendStrategy runner metadata");
        }
        arenaKeys.push_back("arena_extend_strategy");
        arenaValues.push_back(arenaSetting == "kSameAsRequested" ? 1U : 0U);
      }

      OrtArenaCfg* rawArenaCfg = nullptr;
      // Allocator registration requires an arena config even with all defaults.
      Ort::ThrowOnError(api.CreateArenaCfgV2(
        arenaKeys.data(), arenaValues.data(), arenaKeys.size(), &rawArenaCfg));
      std::unique_ptr<OrtArenaCfg, decltype(api.ReleaseArenaCfg)> arenaCfg(
        rawArenaCfg, api.ReleaseArenaCfg);

      Ort::MemoryInfo cudaMemInfo(
        "Cuda", OrtAllocatorType::OrtArenaAllocator, deviceId, OrtMemTypeDefault);
      const std::string deviceStr = std::to_string(deviceId);
      const char* optKeys[] = {"device_id"};
      const char* optVals[] = {deviceStr.c_str()};
      OrtStatus* status = api.CreateAndRegisterAllocatorV2(
        static_cast<OrtEnv*>(env), "CUDAExecutionProvider", cudaMemInfo,
        arenaCfg.get(), optKeys, optVals, 1);
      if (status == nullptr) {
        m_hasSharedEnvAllocator = true;
        if (isRuntimeEvidenceEnabled()) {
          std::ostringstream record;
          record << "NDNSF_DI_CUDA_ARENA device=" << deviceId
                 << " extendStrategy=" << (arenaSetting.empty() ? "default" : arenaSetting)
                 << " memoryLimitMiB=" << (gpuMemLimit.empty() ? "default" : gpuMemLimit);
          logRuntimeEvidence(record.str());
        }
      }
      else {
        const std::string message = api.GetErrorMessage(status);
        api.ReleaseStatus(status);
        // ORT keeps the underlying Env singleton alive across overlapping
        // Ort::Env wrappers; reusing an already-registered CUDA allocator is safe.
        if (message.find("already") != std::string::npos) {
          m_hasSharedEnvAllocator = true;
        }
        else {
          logRuntimeWarn(
            "NDNSF_DI_CUDA_ENV_ALLOCATOR_UNAVAILABLE device=" + deviceStr +
            " detail=" + message);
        }
      }
    }
  }

  const OrtEnv* m_envHandle = nullptr;
  int m_deviceId = 0;
  CudaRuntimeApi m_cuda;
  bool m_hasSharedEnvAllocator = false;
  mutable std::mutex m_initializerMutex;
  std::map<InitializerKey, std::weak_ptr<SharedGpuInitializer>> m_sharedInitializers;
  std::mutex m_streamMutex;
  std::map<ProviderStreamKey, std::weak_ptr<void>> m_providerStreams;
};

SharedGpuInitializer::~SharedGpuInitializer() noexcept
{
  ortValue = Ort::Value{nullptr};
  if (devicePtr != nullptr && owner) {
    owner->freeDeviceBuffer(devicePtr);
    devicePtr = nullptr;
  }
}

namespace {

/** Quantized graphs carry DequantizeLinear nodes whose int8 weights the ORT
 * optimizer would rewrite into a QDQ pattern the runtime cannot type-check.
 * Keep such graphs literal; non-quantized graphs keep the existing tuning.
 */
bool
graphCarriesDequantizeLinear(const std::string& path)
{
  if (path.empty())
    return false;
  std::ifstream in(path, std::ios::binary);
  if (!in)
    return false;
  std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  return data.find("DequantizeLinear") != std::string::npos;
}

} // namespace

Ort::SessionOptions
makeSessionOptions(
  const OnnxRuntimeProviderSelection& selection,
  const NativeModelRunnerSpec& spec,
  const detail::OnnxRuntimeGraphMetadata& graphMetadata,
  const SharedCudaDeviceContext* cudaContext,
  void* cudaComputeStream,
  OnnxTensorExchange* tensorExchange,
  const std::vector<std::pair<std::string, std::shared_ptr<SharedGpuInitializer>>>&
    sharedInitializers, bool pooledCpu, bool benchmark)
{
  Ort::SessionOptions options;
  if (benchmark)
    options.AddConfigEntry("session.record_ep_graph_assignment_info", "1");
  const bool cpu = selection.selectedProvider == "cpu";
  const auto threads = cpu ? spec.onnxCpuThreads : detail::ONNX_RUNTIME_ROLE_THREADS;
  if (!threads || threads > 4096)
    throw std::invalid_argument("invalid ONNX CPU thread budget");
  if (pooledCpu)
    options.DisablePerSessionThreads();
  else
    options.SetIntraOpNumThreads(static_cast<int>(threads));
  if (cpu) {
    options.SetExecutionMode(ExecutionMode::ORT_SEQUENTIAL);
    options.SetInterOpNumThreads(1);
    if (threads > 1) options.AddConfigEntry("session.intra_op.allow_spinning", "0");
  }
  // CPU kernels prepare constant weights once instead of converting them on
  // every token. Keep the bounded CUDA session policy separate from CPU tuning.
  if (selection.selectedProvider == "cpu") {
    // A sealed dependency entry may be entirely shape arithmetic. Preserve
    // its executable nodes so the request's device profile can attest it.
    // A fused interval needs the ordinary CPU constant folding, including the head weights.
    const bool quantized = graphCarriesDequantizeLinear(spec.path);
    options.SetGraphOptimizationLevel(
      (spec.deferDependencyInputWarmup && tensorExchange == nullptr) || quantized
        ? GraphOptimizationLevel::ORT_DISABLE_ALL : GraphOptimizationLevel::ORT_ENABLE_BASIC);
    if (runnerMetadataBool(spec, {"disableCpuMemArena"}))
      options.DisableCpuMemArena();
  }
  else {
    options.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_DISABLE_ALL);
    options.AddConfigEntry("session.disable_prepacking", "1");
  }
  // Qwen's KV/state dimensions change between prefill and decode.  A session
  // memory pattern learned from the warmup shape can retain a larger plan
  // than the next token needs while both role sessions remain resident.
  options.DisableMemPattern();
  // The profile is enabled per execution epoch through Ort::RunOptions below.
  // Enabling it on the session would make EndProfiling terminal and freeze the
  // audit at the first epoch it happened to see.
  if (selection.selectedProvider == "cuda") {
    int deviceId;
    try {
      deviceId = std::stoi(selection.deviceId);
    }
    catch (const std::exception&) {
      throw std::invalid_argument("invalid ONNX Runtime CUDA device ID: " + selection.deviceId);
    }
    // Match the portable FP32 graph's qualified numerical mode on CPU and CUDA.
    // Use the stable V2 C API; older supported SDKs lack its C++ owner wrapper.
    const auto& api = Ort::GetApi();
    OrtCUDAProviderOptionsV2* rawOptions = nullptr;
    Ort::ThrowOnError(api.CreateCUDAProviderOptions(&rawOptions));
    std::unique_ptr<OrtCUDAProviderOptionsV2, decltype(api.ReleaseCUDAProviderOptions)>
      cudaOptions(rawOptions, api.ReleaseCUDAProviderOptions);
    const auto device = std::to_string(deviceId);
    // The cuDNN Frontend heuristic can retry a spatial video Conv in TF32
    // after rejecting its FP32 plans. The DEFAULT search qualified this case.
    std::array<std::string, 5> optionStorage{"device_id", device, "use_tf32", "0",
                                             "cudnn_conv_algo_search"};
    std::vector<const char*> keys;
    std::vector<const char*> values;
    for (std::size_t index = 0; index < 2; ++index) {
      keys.push_back(optionStorage[index * 2].c_str());
      values.push_back(optionStorage[index * 2 + 1].c_str());
    }
    if (graphMetadata.hasFp32SpatialVideoConvolution) {
      keys.push_back(optionStorage[4].c_str());
      values.push_back("DEFAULT");
    }
    // The VAE workspace probe toggles these two CUDA provider options through
    // catalog runner metadata. Absent metadata keeps the qualified defaults.
    const auto workspaceSetting = runnerMetadataValue(
      spec, {"cudnnConvUseMaxWorkspace", "cudnn_conv_use_max_workspace"});
    if (!workspaceSetting.empty()) {
      auto normalized = workspaceSetting;
      std::transform(normalized.begin(), normalized.end(), normalized.begin(),
                     [] (unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
      if (normalized == "1" || normalized == "true" || normalized == "yes" ||
          normalized == "on") {
        keys.push_back("cudnn_conv_use_max_workspace");
        values.push_back("1");
      }
      else if (normalized == "0" || normalized == "false" || normalized == "no" ||
               normalized == "off") {
        keys.push_back("cudnn_conv_use_max_workspace");
        values.push_back("0");
      }
      else {
        throw std::invalid_argument("invalid cudnnConvUseMaxWorkspace runner metadata");
      }
    }
    const auto arenaSetting = runnerMetadataValue(
      spec, {"arenaExtendStrategy", "arena_extend_strategy"});
    if (!arenaSetting.empty()) {
      if (arenaSetting != "kSameAsRequested" && arenaSetting != "kNextPowerOfTwo") {
        throw std::invalid_argument("invalid arenaExtendStrategy runner metadata");
      }
      keys.push_back("arena_extend_strategy");
      values.push_back(arenaSetting.c_str());
    }
    const auto gpuMemLimit = runnerMetadataValue(spec, {"gpuMemLimitMb", "gpu_mem_limit_mb"});
    std::string gpuMemLimitBytes;
    if (!gpuMemLimit.empty()) {
      gpuMemLimitBytes = std::to_string(parseCudaMemoryLimitBytes(gpuMemLimit));
      keys.push_back("gpu_mem_limit");
      values.push_back(gpuMemLimitBytes.c_str());
    }
    // A weight-only quantized graph dequantizes each layer to F32 at run
    // time. Bound the arena and request exact blocks so the transient F32
    // weights do not fragment the device memory used by the resident package.
    std::string quantizedArenaStrategy = "kSameAsRequested";
    std::string quantizedMemLimit = std::to_string(20ULL * 1024ULL * 1024ULL * 1024ULL);
    if (graphCarriesDequantizeLinear(spec.path)) {
      if (arenaSetting.empty()) {
        keys.push_back("arena_extend_strategy");
        values.push_back(quantizedArenaStrategy.c_str());
      }
      if (gpuMemLimit.empty()) {
        keys.push_back("gpu_mem_limit");
        values.push_back(quantizedMemLimit.c_str());
      }
    }
    std::string sharedStreamValue;
    if (cudaComputeStream != nullptr) {
      sharedStreamValue = std::to_string(
        reinterpret_cast<std::uintptr_t>(cudaComputeStream));
      keys.push_back("has_user_compute_stream");
      values.push_back("1");
      keys.push_back("user_compute_stream");
      values.push_back(sharedStreamValue.c_str());
    }
    // A quantized graph dequantizes weights per layer; a process-wide shared
    // CUDA arena would keep those transient blocks after the session ends and
    // starve the next role of device memory. Keep such sessions on their own
    // arena so it is returned when the runner is released.
    if (cudaContext != nullptr && cudaContext->hasSharedEnvAllocator() &&
        !graphCarriesDequantizeLinear(spec.path)) {
      options.AddConfigEntry("session.use_env_allocators", "1");
    }
    for (const auto& [name, initializer] : sharedInitializers) {
      if (initializer && initializer->ortValue) {
        options.AddInitializer(name.c_str(), static_cast<const OrtValue*>(initializer->ortValue));
      }
    }
    Ort::ThrowOnError(api.UpdateCUDAProviderOptions(cudaOptions.get(), keys.data(),
                                                    values.data(), keys.size()));
    options.AppendExecutionProvider_CUDA_V2(*cudaOptions);
    // A deployment/catalog identity may declare bounded operators that have no
    // CUDA kernel on this device (for example GroupQueryAttention on sm75).
    // ORT must then be allowed to place exactly those nodes on the CPU EP; the
    // evidence gate below still rejects any undeclared CPU model node.
    const auto declaredCpuOps = runnerMetadataValue(
      spec, {"declaredCpuOps", "declared_cpu_ops"});
    if (declaredCpuOps.empty() &&
        !runnerMetadataBool(spec, {"allowCpuFallback", "allow_cpu_fallback"}) &&
        !graphCarriesDequantizeLinear(spec.path) &&
        graphMetadata.hostMetadataNodes.empty() && graphMetadata.hostExchangeNodes.empty()) {
      // Quantized weight-only graphs may contain bounded shape/quantize ops
      // without a CUDA kernel on older devices; keep CPU fallback available so
      // the declared backend can still execute the role.
      options.AddConfigEntry("session.disable_cpu_ep_fallback", "1");
    }
  }
  // C15: a plan that names custom kernel domains must have its custom-op library
  // registered before the session is created; a missing library fails here.
  const auto customOpsLibrary = nativeRunnerCustomOpsLibrary(spec);
  if (!customOpsLibrary.empty())
    options.RegisterCustomOpsLibrary(customOpsLibrary.c_str());
  if (tensorExchange != nullptr) {
    if (!spec.deferDependencyInputWarmup ||
        spec.metadata.count("automaticIoContract") != 0 || !customOpsLibrary.empty())
      throw std::invalid_argument("invalid ONNX session options for a sealed exchange interval");
    if (selection.selectedProvider == "cuda" &&
        graphMetadata.hostExchangeNodes.size() != spec.onnxExchangeSteps.size())
      throw std::invalid_argument("CUDA interval lacks its sealed exchange node inventory");
    tensorExchange->addTo(options);
  }
  return options;
}

void
requireCudaDevice(const OnnxRuntimeProviderSelection& selection)
{
  int requestedDevice = 0;
  try {
    requestedDevice = std::stoi(selection.deviceId);
  }
  catch (const std::exception&) {
    throw std::invalid_argument(
      "invalid ONNX Runtime CUDA device ID: " + selection.deviceId);
  }
  if (requestedDevice < 0) {
    throw std::invalid_argument(
      "invalid ONNX Runtime CUDA device ID: " + selection.deviceId);
  }

  void* runtime = nullptr;
  for (const char* library : {"libcudart.so.12", "libcudart.so"}) {
    runtime = dlopen(library, RTLD_NOW | RTLD_LOCAL);
    if (runtime != nullptr) {
      break;
    }
  }
  if (runtime == nullptr) {
    throw std::runtime_error(
      "required ONNX Runtime CUDA device unavailable: CUDA runtime could not be loaded");
  }

  using CudaGetDeviceCount = int (*)(int*);
  auto* getDeviceCount = reinterpret_cast<CudaGetDeviceCount>(
    dlsym(runtime, "cudaGetDeviceCount"));
  if (getDeviceCount == nullptr) {
    dlclose(runtime);
    throw std::runtime_error(
      "required ONNX Runtime CUDA device unavailable: cudaGetDeviceCount is unavailable");
  }

  int deviceCount = 0;
  const int status = getDeviceCount(&deviceCount);
  dlclose(runtime);
  if (status != 0 || deviceCount <= requestedDevice) {
    std::ostringstream message;
    message << "required ONNX Runtime CUDA device unavailable: requested device "
            << requestedDevice << ", visible device count " << deviceCount
            << ", cuda status " << status;
    throw std::runtime_error(message.str());
  }
}

/**
 * Copy an ORT tensor into a host-owned buffer without depending on the
 * post-1.20 Ort::Env::CopyTensor wrapper.  The exact SIF currently carries
 * ONNX Runtime 1.20, whose C++ API exposes tensor memory information but not
 * Env::CopyTensor.  Keeping the CUDA call dynamically loaded preserves the
 * CPU-only build and avoids adding a hard CUDA toolkit link dependency.
 */
void
copyOrtTensorToHost(const Ort::Value& source, void* destination, std::size_t bytes,
                    std::size_t byteOffset = 0)
{
  if (bytes == 0) {
    return;
  }
  if (destination == nullptr || source.GetTensorRawData() == nullptr) {
    throw std::runtime_error("cannot copy an empty ONNX Runtime tensor buffer");
  }

  // A range copy is allowed only after the caller has checked the tensor extent.
  const auto* sourceData = static_cast<const std::uint8_t*>(source.GetTensorRawData()) + byteOffset;
  const auto memoryInfo = source.GetTensorMemoryInfo();
  if (memoryInfo.GetDeviceType() == OrtMemoryInfoDeviceType_CPU) {
    std::memcpy(destination, sourceData, bytes);
    return;
  }
  if (memoryInfo.GetDeviceType() != OrtMemoryInfoDeviceType_GPU) {
    throw std::runtime_error(
      "unsupported ONNX Runtime tensor device for host export");
  }

  CudaRuntimeApi cuda;
  if (!cuda.available()) {
    throw std::runtime_error(
      "CUDA tensor export requires a loadable CUDA runtime");
  }
  // cudaMemcpyDeviceToHost from cuda_runtime_api.h.  Do not include the CUDA
  // toolkit header here: CPU-only builds must remain independent of it.
  const int status = cuda.memcpy(
    destination, sourceData, bytes, cudaMemcpyDeviceToHost);
  if (status != 0) {
    throw std::runtime_error(
      "failed to copy CUDA ONNX tensor to host (cudaMemcpy status " +
      std::to_string(status) + ")");
  }
}

namespace {

/** A bounded device selection for explicit feedback transfers. */
class ScopedFeedbackCudaDevice
{
public:
  ScopedFeedbackCudaDevice(CudaRuntimeApi& api, int device)
    : m_api(api)
  {
    if (!api.available() || !api.canSelectDevice() || api.getDevice(&m_previous) != 0)
      throw std::runtime_error("CUDA state feedback device unavailable");
    if (api.setDevice(device) != 0) {
      api.setDevice(m_previous);
      m_previous = -1;
      throw std::runtime_error("CUDA state feedback device selection failed");
    }
  }

  ScopedFeedbackCudaDevice(const ScopedFeedbackCudaDevice&) = delete;
  ScopedFeedbackCudaDevice& operator=(const ScopedFeedbackCudaDevice&) = delete;

  ~ScopedFeedbackCudaDevice()
  {
    if (m_previous >= 0) m_api.setDevice(m_previous);
  }

  void
  restore()
  {
    if (m_previous >= 0 && m_api.setDevice(m_previous) != 0)
      throw std::runtime_error("CUDA state feedback device restore failed");
    m_previous = -1;
  }

private:
  CudaRuntimeApi& m_api;
  int m_previous = -1;
};

OnnxKvStateSample
sampleKvState(const Ort::Value& value, const std::string& inputName, bool completeSmallState)
{
  const auto info = value.GetTensorTypeAndShapeInfo();
  const auto count = info.GetElementCount();
  OnnxKvStateSample sample;
  sample.inputName = inputName;
  sample.shape = info.GetShape();
  std::size_t width = 0;
  switch (info.GetElementType()) {
    case ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT: sample.elementType = "float32"; width = 4; break;
    case ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16: sample.elementType = "float16"; width = 2; break;
    case ONNX_TENSOR_ELEMENT_DATA_TYPE_BFLOAT16: sample.elementType = "bfloat16"; width = 2; break;
    case ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64: sample.elementType = "int64"; width = 8; break;
    case ONNX_TENSOR_ELEMENT_DATA_TYPE_INT32: sample.elementType = "int32"; width = 4; break;
    case ONNX_TENSOR_ELEMENT_DATA_TYPE_INT8: sample.elementType = "int8"; width = 1; break;
    case ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT8: sample.elementType = "uint8"; width = 1; break;
    case ONNX_TENSOR_ELEMENT_DATA_TYPE_BOOL: sample.elementType = "bool"; width = 1; break;
    default: throw std::runtime_error("unsupported qualification KV scalar type");
  }
  if (!count || count > std::numeric_limits<std::size_t>::max() / width)
    throw std::runtime_error("invalid qualification KV extent");
  const auto device = value.GetTensorMemoryInfo().GetDeviceType();
  std::optional<CudaRuntimeApi> cuda;
  if (device == OrtMemoryInfoDeviceType_GPU) {
    cuda.emplace();
    if (!cuda->available())
      throw std::runtime_error("qualification KV copy requires CUDA runtime");
  }
  else if (device != OrtMemoryInfoDeviceType_CPU)
    throw std::runtime_error("unsupported qualification KV device");
  const auto* source = static_cast<const std::uint8_t*>(value.GetTensorRawData());
  if (!source)
    throw std::runtime_error("missing qualification KV allocation");
  if (completeSmallState && count > MAX_COMPLETE_ONNX_KV_ELEMENTS)
    throw std::runtime_error("complete qualification tensor exceeds element bound");
  std::vector<std::uint8_t> hostCopy;
  if (cuda && completeSmallState) {
    hostCopy.resize(count * width);
    if (cuda->memcpy(hostCopy.data(), source, hostCopy.size(), cudaMemcpyDeviceToHost) != 0)
      throw std::runtime_error("qualification KV tensor CUDA copy failed");
    source = hostCopy.data();
  }
  const auto points = completeSmallState ? count : std::min<std::size_t>(16, count);
  sample.indices.reserve(points);
  sample.values.reserve(points);
  for (std::size_t i = 0; i < points; ++i) {
    const auto index = points == 1 ? 0 :
      ((count - 1) / (points - 1)) * i + ((count - 1) % (points - 1)) * i / (points - 1);
    std::array<std::uint8_t, 8> bytes{};
    if (cuda && !completeSmallState) {
      if (cuda->memcpy(bytes.data(), source + index * width, width, cudaMemcpyDeviceToHost) != 0)
        throw std::runtime_error("qualification KV scalar CUDA copy failed");
    }
    else
      std::memcpy(bytes.data(), source + index * width, width);
    double number = 0;
    if (sample.elementType == "float32") {
      float scalar;
      std::memcpy(&scalar, bytes.data(), sizeof(scalar));
      number = scalar;
    }
    else if (sample.elementType == "float16") {
      Ort::Float16_t scalar;
      std::memcpy(&scalar, bytes.data(), sizeof(scalar));
      number = scalar.ToFloat();
    }
    else if (sample.elementType == "bfloat16") {
      Ort::BFloat16_t scalar;
      std::memcpy(&scalar, bytes.data(), sizeof(scalar));
      number = scalar.ToFloat();
    }
    else if (sample.elementType == "int64") {
      std::int64_t scalar;
      std::memcpy(&scalar, bytes.data(), sizeof(scalar));
      if (scalar < -(INT64_C(1) << 53) || scalar > (INT64_C(1) << 53))
        throw std::runtime_error("qualification KV integer exceeds exact scalar range");
      number = static_cast<double>(scalar);
    }
    else if (sample.elementType == "int32") {
      std::int32_t scalar;
      std::memcpy(&scalar, bytes.data(), sizeof(scalar));
      number = scalar;
    }
    else if (sample.elementType == "int8") {
      std::int8_t scalar;
      std::memcpy(&scalar, bytes.data(), sizeof(scalar));
      number = scalar;
    }
    else if (sample.elementType == "uint8") {
      number = bytes.front();
    }
    else {
      if (bytes.front() > 1)
        throw std::runtime_error("invalid qualification boolean scalar");
      number = bytes.front();
    }
    if (!std::isfinite(number))
      throw std::runtime_error("nonfinite qualification KV scalar");
    sample.indices.push_back(index);
    sample.values.push_back(number);
  }
  return sample;
}

} // namespace

OnnxRuntimeProviderSelection
resolveRuntimeProviderSelection(const NativeModelRunnerSpec& spec)
{
  auto selection = resolveOnnxRuntimeProviderSelection(spec, Ort::GetAvailableProviders());
  if (selection.selectedProvider == "cuda") {
    // Ort reports CUDAExecutionProvider when its shared libraries are present,
    // even on a CPU-only node.  Probe the actual visible CUDA device before
    // constructing an Ort::Session; otherwise ORT may terminate the process
    // while initializing the CUDA provider instead of returning an admission
    // error to the native Provider.
    requireCudaDevice(selection);
  }
  return selection;
}

std::vector<int64_t>
parseShape(const std::string& value)
{
  std::vector<int64_t> shape;
  std::string current;
  for (const auto ch : value) {
    if (std::isdigit(static_cast<unsigned char>(ch)) || ch == '-') {
      current.push_back(ch);
      continue;
    }
    if (!current.empty()) {
      shape.push_back(std::stoll(current));
      current.clear();
    }
  }
  if (!current.empty()) {
    shape.push_back(std::stoll(current));
  }
  return shape;
}

std::vector<std::string>
splitNames(const std::string& value)
{
  std::vector<std::string> names;
  std::string current;
  std::stringstream input(value);
  while (std::getline(input, current, ',')) {
    current.erase(current.begin(),
                  std::find_if(current.begin(), current.end(), [] (unsigned char ch) {
                    return !std::isspace(ch);
                  }));
    current.erase(std::find_if(current.rbegin(), current.rend(), [] (unsigned char ch) {
                    return !std::isspace(ch);
                  }).base(),
                  current.end());
    if (!current.empty()) {
      names.push_back(current);
    }
  }
  return names;
}

double
elapsedMs(std::chrono::steady_clock::time_point start,
          std::chrono::steady_clock::time_point end)
{
  return std::chrono::duration<double, std::milli>(end - start).count();
}

bool
runtimeTimingEnabled()
{
  const char* value = std::getenv("NDNSF_DI_RUNTIME_TIMING");
  if (value == nullptr) {
    return false;
  }
  const std::string text(value);
  return !(text.empty() || text == "0" || text == "false" || text == "FALSE" ||
           text == "off" || text == "OFF");
}

std::string
metadataValue(const NativeModelRunnerSpec& spec,
              const std::vector<std::string>& keys)
{
  for (const auto& key : keys) {
    const auto found = spec.metadata.find(key);
    if (found != spec.metadata.end() && !found->second.empty()) {
      return found->second;
    }
  }
  return "";
}

std::size_t
metadataSizeValue(const NativeModelRunnerSpec& spec,
                  const std::vector<std::string>& keys,
                  std::size_t fallback = 0)
{
  const auto value = metadataValue(spec, keys);
  if (value.empty()) {
    return fallback;
  }
  try {
    return static_cast<std::size_t>(std::stoull(value));
  }
  catch (const std::exception&) {
    throw std::invalid_argument("invalid ONNX Runtime runner size metadata: " + value);
  }
}

bool
isSha256Digest(const std::string& value)
{
  return value.size() == 71 && value.compare(0, 7, "sha256:") == 0 &&
         std::all_of(value.begin() + 7, value.end(), [] (unsigned char ch) {
           return std::isxdigit(ch) != 0;
         });
}

double
metadataDoubleValue(const NativeModelRunnerSpec& spec,
                    const std::vector<std::string>& keys,
                    double fallback = 0.0)
{
  const auto value = metadataValue(spec, keys);
  if (value.empty()) {
    return fallback;
  }
  try {
    return std::stod(value);
  }
  catch (const std::exception&) {
    throw std::invalid_argument("invalid ONNX Runtime runner double metadata: " + value);
  }
}

std::vector<std::string>
metadataNames(const NativeModelRunnerSpec& spec,
              const std::vector<std::string>& keys)
{
  const auto value = metadataValue(spec, keys);
  if (value.empty()) {
    return {};
  }
  return splitNames(value);
}

/** Declared epoch-zero state values carried by this runner's durable metadata.
 *
 * These declarations come from the authenticated plan through the adapter's
 * ``initialState.<tensor>`` metadata.  They are only consulted when the caller
 * supplied no state tensor for the first epoch.
 */
std::map<std::string, NativeStateInitialValue>
declaredStateInitialValues(const NativeModelRunnerSpec& spec)
{
  constexpr const char* prefix = "initialState.";
  const auto prefixLength = std::char_traits<char>::length(prefix);
  std::map<std::string, NativeStateInitialValue> result;
  for (const auto& [key, text] : spec.metadata) {
    if (key.compare(0, prefixLength, prefix) != 0) continue;
    const auto name = key.substr(prefixLength);
    if (name.empty())
      throw std::invalid_argument(
        "ONNX Runtime state initial value has an empty tensor name");
    result.emplace(name, nativeStateInitialValueFromSpelling(text));
  }
  return result;
}

/** Fill one state tensor's payload with its declared epoch-zero value. */
void
applyStateInitialValue(const NativeStateInitialValue& value,
                       TensorElementType elementType,
                       std::vector<std::uint8_t>& payload)
{
  const auto elementBytes = tensorElementByteSize(elementType);
  if (elementBytes == 0 || payload.size() % elementBytes != 0)
    throw std::invalid_argument("ONNX Runtime state initial value tensor has invalid bytes");
  const auto elements = payload.size() / elementBytes;
  const auto requireInteger = [] (TensorElementType type) {
    return type == TensorElementType::Int64 || type == TensorElementType::Int32 ||
           type == TensorElementType::INT8 || type == TensorElementType::UInt8;
  };
  switch (value.kind) {
  case NativeStateInitialValue::Kind::Zeros:
    // The caller already zero-initialized the payload.
    return;
  case NativeStateInitialValue::Kind::Value: {
    if (!requireInteger(elementType))
      throw std::invalid_argument(
        "ONNX Runtime integer state initial value targets a non-integer tensor");
    switch (elementType) {
    case TensorElementType::Int64:
      for (std::size_t index = 0; index < elements; ++index)
        std::memcpy(payload.data() + index * elementBytes, &value.value, elementBytes);
      return;
    case TensorElementType::Int32: {
      if (value.value < std::numeric_limits<std::int32_t>::min() ||
          value.value > std::numeric_limits<std::int32_t>::max())
        throw std::invalid_argument("ONNX Runtime state initial value does not fit int32");
      const auto narrowed = static_cast<std::int32_t>(value.value);
      for (std::size_t index = 0; index < elements; ++index)
        std::memcpy(payload.data() + index * elementBytes, &narrowed, elementBytes);
      return;
    }
    case TensorElementType::INT8: {
      if (value.value < -128 || value.value > 127)
        throw std::invalid_argument("ONNX Runtime state initial value does not fit int8");
      const auto narrowed = static_cast<std::int8_t>(value.value);
      for (std::size_t index = 0; index < elements; ++index)
        std::memcpy(payload.data() + index * elementBytes, &narrowed, elementBytes);
      return;
    }
    case TensorElementType::UInt8: {
      if (value.value < 0 || value.value > 255)
        throw std::invalid_argument("ONNX Runtime state initial value does not fit uint8");
      const auto narrowed = static_cast<std::uint8_t>(value.value);
      for (std::size_t index = 0; index < elements; ++index)
        std::memcpy(payload.data() + index * elementBytes, &narrowed, elementBytes);
      return;
    }
    default:
      break;
    }
    throw std::invalid_argument(
      "ONNX Runtime integer state initial value targets an unsupported tensor dtype");
  }
  case NativeStateInitialValue::Kind::NegInf:
    switch (elementType) {
    case TensorElementType::Float32: {
      const std::uint32_t negativeInfinity = 0xFF800000U;
      for (std::size_t index = 0; index < elements; ++index)
        std::memcpy(payload.data() + index * elementBytes, &negativeInfinity,
                    elementBytes);
      return;
    }
    case TensorElementType::Float16: {
      const std::uint16_t negativeInfinity = 0xFC00U;
      for (std::size_t index = 0; index < elements; ++index)
        std::memcpy(payload.data() + index * elementBytes, &negativeInfinity,
                    elementBytes);
      return;
    }
    case TensorElementType::BFLOAT16: {
      const std::uint16_t negativeInfinity = 0xFF80U;
      for (std::size_t index = 0; index < elements; ++index)
        std::memcpy(payload.data() + index * elementBytes, &negativeInfinity,
                    elementBytes);
      return;
    }
    default:
      break;
    }
    throw std::invalid_argument(
      "ONNX Runtime negative-infinity state initial value targets a non-floating tensor");
  }
  throw std::invalid_argument("ONNX Runtime state initial value kind is unsupported");
}

std::size_t
elementCount(const std::vector<int64_t>& shape)
{
  std::size_t count = 1;
  for (const auto dim : shape) {
    if (dim < 0) {
      throw std::invalid_argument("ONNX Runtime runner requires resolved non-negative tensor shapes");
    }
    count *= static_cast<std::size_t>(dim);
  }
  return count;
}

ONNXTensorElementDataType
toOnnxElementType(TensorElementType type)
{
  return static_cast<ONNXTensorElementDataType>(onnxTensorScalarType(type));
}

TensorElementType
fromOnnxElementType(ONNXTensorElementDataType type)
{
  const auto wire = onnxTensorWireType(static_cast<std::int32_t>(type));
  if (!wire) {
    throw std::runtime_error("ONNX Runtime tensor dtype is not supported by the codec: " +
                             std::to_string(static_cast<int>(type)));
  }
  return *wire;
}

AutomaticOnnxTensorObservation
observeOrtTensor(const std::string& name, const Ort::Value& value)
{
  if (!value.IsTensor()) throw std::invalid_argument("AUTOMATIC_EXECUTION_TENSOR_REQUIRED");
  const auto info = value.GetTensorTypeAndShapeInfo();
  const auto type = fromOnnxElementType(info.GetElementType());
  auto shape = info.GetShape();
  const auto bytes = tensorStorageByteSize(type, shape);
  if (info.GetElementCount() != bytes / tensorElementByteSize(type))
    throw std::invalid_argument("AUTOMATIC_EXECUTION_TENSOR_BYTES");
  return {name, type, std::move(shape), bytes};
}

NamedTensor
takeOwnedInputTensor(std::vector<NamedTensor> tensors,
                     const std::string& inputName)
{
  auto selected = std::find_if(tensors.begin(), tensors.end(),
    [&inputName](const NamedTensor& tensor) { return tensor.name == inputName; });
  if (selected == tensors.end()) {
    throw std::out_of_range("tensor bundle has no tensor: " + inputName);
  }
  // The decoded vector owns its payloads; transfer the selected allocation
  // instead of copying it before inputBuffers takes ownership for Ort::Value.
  return std::move(*selected);
}

NamedTensor
tensorForInput(const TensorBundle& bundle,
               const std::string& inputName,
               const std::vector<int64_t>& fallbackShape)
{
  const auto select = [&inputName] (auto& tensors) {
    const auto find = [&tensors] (const std::string& name) {
      return std::find_if(tensors.begin(), tensors.end(),
        [&name] (const auto& tensor) { return tensor.name == name; });
    };
    auto selected = find(inputName);
    if (selected == tensors.end()) selected = find("graph/" + inputName);
    if (selected == tensors.end()) selected = find("graph" + inputName);
    if (selected == tensors.end()) {
      throw std::out_of_range("tensor bundle has no tensor: " + inputName);
    }
    return selected;
  };
  if (bundle.localTensors) {
    const auto views = decodeTensorBundleViews(bundle);
    const auto& view = *select(views);
    NamedTensor tensor;
    tensor.name = view.name;
    tensor.elementType = view.elementType;
    tensor.shape = view.shape;
    tensor.payload.assign(view.payload.begin(), view.payload.end());
    return tensor;
  }
  if (isEncodedTensorBundle(bundle.payload)) {
    auto tensors = decodeTensorBundle(bundle.payload);
    return std::move(*select(tensors));
  }
  return makeFloat32Tensor(inputName, fallbackShape, bundle.payload);
}

std::vector<int64_t>
shapeForInput(const NativeModelRunnerSpec& spec,
              const std::string& inputName,
              std::size_t index,
              const std::vector<int64_t>& modelShape,
              bool preserveZeroDynamicDimensions = false,
              const std::vector<std::string>& symbolicDimensions = {})
{
  auto shape = parseShape(metadataValue(
    spec,
    {
      "inputShape." + inputName,
      "input_shape." + inputName,
      "inputShape." + std::to_string(index),
      "input_shape." + std::to_string(index),
      index == 0 ? "inputShape" : "",
      index == 0 ? "input_shape" : "",
    }));
  if (!shape.empty()) {
    return shape;
  }
  shape = modelShape;
  for (std::size_t dimensionIndex = 0;
       dimensionIndex < shape.size(); ++dimensionIndex) {
    auto& dim = shape[dimensionIndex];
    if (dim <= 0) {
      std::string symbolic;
      if (dimensionIndex < symbolicDimensions.size()) {
        symbolic = symbolicDimensions[dimensionIndex];
        std::transform(symbolic.begin(), symbolic.end(), symbolic.begin(),
                       [] (unsigned char ch) {
                         return static_cast<char>(std::tolower(ch));
                       });
      }
      const bool isSequenceDimension =
        symbolic.find("past") != std::string::npos ||
        symbolic.find("cache") != std::string::npos ||
        symbolic.find("sequence") != std::string::npos ||
        symbolic.find("seq") != std::string::npos;
      // A dynamic KV/past dimension is a real zero-length tensor at the
      // beginning of a Qwen prefill.  The historical Python pipeline creates
      // exactly that state; replacing it with one makes the causal mask one
      // token longer than the input and fails in the first Add node.  Keep
      // the old conservative fallback for ordinary inputs and warm-up, but
      // let the caller opt into the initial-state contract explicitly for
      // sequence-like symbolic dimensions.
      dim = preserveZeroDynamicDimensions && isSequenceDimension ? 0 : 1;
    }
  }
  return shape;
}

const TensorBundle&
inputBundleFor(const RoleExecutionContext& ctx,
               const NativeModelRunnerSpec& spec,
               const std::string& inputName,
               std::size_t index)
{
  const auto exact = ctx.inputsByScope.find(inputName);
  if (exact != ctx.inputsByScope.end()) {
    return exact->second;
  }

  const auto configuredScope = metadataValue(
    spec,
    {
      "inputScope." + inputName,
      "input_scope." + inputName,
      "inputScope." + std::to_string(index),
      "input_scope." + std::to_string(index),
    });
  if (!configuredScope.empty()) {
    const auto configured = ctx.inputsByScope.find(configuredScope);
    if (configured != ctx.inputsByScope.end()) {
      return configured->second;
    }
  }

  if (ctx.inputsByScope.size() == 1) {
    const auto& only = ctx.inputsByScope.begin()->second;
    // A single transport scope is not necessarily a bundle for every model
    // input.  In particular, a request-input bundle may contain only
    // input_ids while state inputs are intentionally omitted on the first
    // epoch.  Do not return that bundle and defer the name error to
    // tensorForInput(), otherwise the state-zero fallback below cannot run.
    if (!isEncodedTensorBundle(only.payload) ||
        only.name == inputName) {
      return only;
    }
    const auto tensors = decodeTensorBundleViews(only.payload);
    if (std::any_of(tensors.begin(), tensors.end(), [&] (const auto& value) {
          return value.name == inputName;
        }))
      return only;
  }

  for (const auto& item : ctx.inputsByScope) {
    if (!item.second.name.empty() && item.second.name == inputName) {
      return item.second;
    }
    if (!isEncodedTensorBundle(item.second.payload)) {
      continue;
    }
    const auto tensors = decodeTensorBundleViews(item.second.payload);
    if (std::any_of(tensors.begin(), tensors.end(), [&] (const auto& value) {
          return value.name == inputName;
        }))
      return item.second;
  }

  throw std::out_of_range("missing ONNX Runtime input bundle for input: " + inputName);
}

NamedTensor
passthroughTensorFor(const RoleExecutionContext& ctx, const std::string& name)
{
  for (const auto& item : ctx.inputsByScope) {
    if (!isEncodedTensorBundle(item.second.payload)) {
      continue;
    }
    auto tensors = decodeTensorBundle(item.second.payload);
    try {
      return takeOwnedInputTensor(std::move(tensors), name);
    }
    catch (const std::out_of_range&) {
    }
  }
  throw std::out_of_range("missing ONNX Runtime passthrough tensor: " + name);
}

std::string
outputScopeFor(const NativeModelRunnerSpec& spec,
               const std::string& outputName,
               std::size_t index)
{
  const auto scope = metadataValue(
    spec,
    {
      "outputScope." + outputName,
      "output_scope." + outputName,
      "outputScope." + std::to_string(index),
      "output_scope." + std::to_string(index),
      index == 0 ? "outputScope" : "",
      index == 0 ? "output_scope" : "",
    });
  return scope.empty() ? outputName : scope;
}

NativeAssemblyControl
automaticModelControl()
{
  // Model-only construction is synchronous and has no current request authority.
  return {std::chrono::steady_clock::time_point::max(), [] {},
    NativeCanonicalMaterialPublicationMaxBytes, NativeCanonicalMaterialPublicationMaxBytes};
}

void
validateAutomaticOutputAliases(const NativeModelRunnerSpec& spec)
{
  if (spec.metadata.count("automaticSourceBinding") == 0) return;
  for (const auto& [name, value] : spec.metadata) {
    if (!value.empty() && (name.compare(0, 12, "outputAlias.") == 0 ||
                           name.compare(0, 13, "output_alias.") == 0))
      throw std::invalid_argument("AUTOMATIC_OUTPUT_ALIAS_UNSUPPORTED");
  }
}

std::optional<AutomaticOnnxSourceBinding>
readAutomaticSourceBinding(const NativeModelRunnerSpec& spec)
{
  const auto source = spec.metadata.find("automaticSourceBinding");
  if (source == spec.metadata.end()) return std::nullopt;
  if (spec.metadata.count("automaticIoContract") == 0)
    throw std::invalid_argument("AUTOMATIC_SOURCE_IO_REQUIRED");
  validateAutomaticOutputAliases(spec);
  // Load-time parsing owns only immutable bounded metadata. Current request
  // authority is checked separately at admission and is never retained here.
  return AutomaticOnnxSourceBinding::fromCanonicalJson(source->second, automaticModelControl());
}

} // namespace

// ORT uses the first environment in a process. Only the standalone Provider
// requests a global pool. Embedded factories retain their own session budgets.
struct OnnxProviderCpuPool
{
  explicit OnnxProviderCpuPool(std::uint32_t count)
    : threads(count)
  {
    if (count < 2 || count > 4096)
      throw std::invalid_argument("invalid Provider CPU pool size");
    Ort::ThreadingOptions threading;
    threading.SetGlobalIntraOpNumThreads(static_cast<int>(count))
      .SetGlobalInterOpNumThreads(1)
      .SetGlobalSpinControl(0);
    environment = std::make_shared<Ort::Env>(threading, ORT_LOGGING_LEVEL_WARNING, "ndnsf-di");
  }

  const std::uint32_t threads;
  std::shared_ptr<Ort::Env> environment;
};

class OnnxRuntimeModelRunner::SharedSession
{
public:
  struct CachedInputMeta
  {
    std::string name;
    ONNXTensorElementDataType elementType = ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED;
    std::vector<std::int64_t> shape;
    std::vector<std::string> symbolicDimensions;
  };

  explicit SharedSession(const NativeModelRunnerSpec& spec,
                         const std::shared_ptr<OnnxProviderCpuPool>& pool = {},
                         bool benchmark = false)
    : automaticIo(readAutomaticOnnxRunnerIo(spec))
    , automaticSource(readAutomaticSourceBinding(spec))
    , environment(pool ? pool->environment
                       : std::make_shared<Ort::Env>(ORT_LOGGING_LEVEL_WARNING, "ndnsf-di"))
    , selection(resolveRuntimeProviderSelection(spec))
    , graphMetadata(detail::inspectOnnxRuntimeGraphMetadata(spec.path,
                    selection.selectedProvider == "cuda" &&
                    spec.metadata.count("evidence.providerBootId") != 0 &&
                    !runnerMetadataBool(spec, {"allowCpuFallback", "allow_cpu_fallback"}) &&
                    !runnerMetadataValue(
                      spec, {"providerProfilePrefix", "provider_profile_prefix"}).empty(),
                    selection.selectedProvider == "cuda" ? spec.onnxExchangeSteps :
                                                          std::vector<std::string>{}))
    , cudaDeviceContext(selection.selectedProvider == "cuda"
        ? SharedCudaDeviceContext::acquire(*environment, selection, spec)
        : nullptr)
    , cudaComputeStream(cudaDeviceContext
        ? cudaDeviceContext->acquireComputeStream(spec)
        : std::shared_ptr<void>{})
    , sharedGpuInitializers(cudaDeviceContext
        ? cudaDeviceContext->acquireSharedInitializers(spec.path, graphMetadata, spec.role)
        : std::vector<std::pair<std::string, std::shared_ptr<SharedGpuInitializer>>>{})
    , tensorExchange(spec.onnxExchangeSteps.empty() ? nullptr :
                     std::make_unique<OnnxTensorExchange>())
    , sessionOptions(makeSessionOptions(selection, spec, graphMetadata, cudaDeviceContext.get(),
                                        cudaComputeStream.get(), tensorExchange.get(),
                                        sharedGpuInitializers, pool != nullptr, benchmark))
    , session(*environment, spec.path.c_str(), sessionOptions)
  {
    detail::verifyOnnxRuntimeGraphMetadataSource(spec.path, graphMetadata);
    Ort::AllocatorWithDefaultOptions allocator;
    const auto inputCount = session.GetInputCount();
    defaultInputNames.reserve(inputCount);
    cachedInputs.reserve(inputCount);
    for (std::size_t index = 0; index < inputCount; ++index) {
      auto name = session.GetInputNameAllocated(index, allocator);
      defaultInputNames.emplace_back(name.get());
      CachedInputMeta meta;
      meta.name = defaultInputNames.back();
      auto typeInfo = session.GetInputTypeInfo(index);
      auto tensorInfo = typeInfo.GetTensorTypeAndShapeInfo();
      meta.elementType = tensorInfo.GetElementType();
      meta.shape = tensorInfo.GetShape();
      std::vector<const char*> symbolicPtrs(tensorInfo.GetDimensionsCount());
      if (!symbolicPtrs.empty()) {
        tensorInfo.GetSymbolicDimensions(symbolicPtrs.data(), symbolicPtrs.size());
      }
      meta.symbolicDimensions.reserve(symbolicPtrs.size());
      for (const auto* symbolic : symbolicPtrs) {
        meta.symbolicDimensions.emplace_back(symbolic == nullptr ? "" : symbolic);
      }
      cachedInputs.push_back(std::move(meta));
    }
    const auto outputCount = session.GetOutputCount();
    defaultOutputNames.reserve(outputCount);
    for (std::size_t index = 0; index < outputCount; ++index) {
      auto name = session.GetOutputNameAllocated(index, allocator);
      defaultOutputNames.emplace_back(name.get());
    }
    if (automaticIo) {
      if (defaultInputNames != automaticIo->io.inputNames ||
          defaultOutputNames != automaticIo->io.outputNames)
        throw std::invalid_argument("AUTOMATIC_IO_SESSION_SIGNATURE");
    }
  }

  const std::optional<AutomaticOnnxIoContract> automaticIo;
  const std::optional<AutomaticOnnxSourceBinding> automaticSource;
  // ORT shares the native environment. Own its reference through session teardown,
  // then release it here rather than during process-wide static destruction.
  std::shared_ptr<Ort::Env> environment;
  OnnxRuntimeProviderSelection selection;
  detail::OnnxRuntimeGraphMetadata graphMetadata;
  std::shared_ptr<SharedCudaDeviceContext> cudaDeviceContext;
  // Owned per-Provider compute stream. Declared before SessionOptions and the
  // Ort::Session so it outlives both; the token holds cudaDeviceContext.
  std::shared_ptr<void> cudaComputeStream;
  // Outlives session so AddInitializer Ort::Value views stay valid through teardown.
  std::vector<std::pair<std::string, std::shared_ptr<SharedGpuInitializer>>> sharedGpuInitializers;
  std::unique_ptr<OnnxTensorExchange> tensorExchange;
  Ort::SessionOptions sessionOptions;
  Ort::Session session;
  std::vector<std::string> defaultInputNames;
  std::vector<std::string> defaultOutputNames;
  std::vector<CachedInputMeta> cachedInputs;

  // Shared by the load owner and every cache-hit wrapper so a skipped
  // unranked-input warm-up is not reported as a completed warm-up.
  bool warmupSkippedUnrankedInput = false;
  bool warmupDeferredDependencyInput = false;
};

NativeJson
OnnxRuntimeModelRunner::benchmark(const NativeModelRunnerSpec& config,
                                  const std::string& suiteDigest)
{
#if ORT_API_VERSION >= 24
  using Clock = std::chrono::steady_clock;
  using Milliseconds = std::chrono::duration<double, std::milli>;
  const auto started = Clock::now();
  const bool gpu = config.backend == "onnxruntime-cuda";
  if ((!gpu && config.backend != "onnxruntime-cpu") || !config.onnxCpuThreads ||
      config.onnxCpuThreads > 4096 || suiteDigest.size() != 71)
    throw std::invalid_argument("invalid benchmark configuration");
  const std::filesystem::path root(config.path);
  const auto read = [&] (const std::string& name, const std::string& digest, size_t limit) {
    const auto path = root / name;
    const auto size = std::filesystem::file_size(path);
    if (!size || size > limit)
      throw std::invalid_argument("benchmark size: " + name);
    std::ifstream file(path, std::ios::binary);
    std::string bytes(size, '\0');
    if (!file.read(bytes.data(), size) || nativePlanningDigest(bytes) != digest)
      throw std::invalid_argument("benchmark digest: " + name);
    return bytes;
  };
  const auto suite = nativeParseJson(read("suite.json", suiteDigest, 8192), 5);
  const auto& cases = suite.at("cases");
  constexpr std::array names{"dense-row", "dense-batch", "prefill", "decode", "denoise"};
  if (suite.at("version") != 1 || suite.at("precision") != "FP32" ||
      suite.at("warmup") != 1 || suite.at("atol") != 0.0002 || suite.at("rtol") != 0.0005 ||
      !cases.is_array() || cases.size() != names.size())
    throw std::invalid_argument("unsupported compute suite");

  auto pool = !gpu && config.onnxCpuThreads > 1
    ? std::make_shared<OnnxProviderCpuPool>(config.onnxCpuThreads) : nullptr;
  std::optional<CudaRuntimeApi> cuda;
  std::optional<ScopedFeedbackCudaDevice> device;
  auto memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
  std::string uuid;
  if (gpu) {
    const int ordinal = std::stoi(config.metadata.at("deviceId"));
    cuda.emplace();
    device.emplace(*cuda, ordinal);
    uuid = queryCudaDeviceUuid(ordinal);
    memory = Ort::MemoryInfo("Cuda", OrtArenaAllocator, ordinal, OrtMemTypeDefault);
  }
  struct Work
  {
    std::shared_ptr<SharedSession> owner;
    Ort::Allocator allocator{nullptr};
    Ort::Value input{nullptr};
    Ort::Value output{nullptr};
    Ort::IoBinding binding{nullptr};
    std::vector<float> expected;
    unsigned repeats = 0;
    size_t nodes = 0;
    double ms = 0;
  };
  std::array<Work, names.size()> work;
  Ort::RunOptions options;
  const std::string ep = gpu ? "CUDAExecutionProvider" : "CPUExecutionProvider";
  for (size_t i = 0; i < work.size(); ++i) {
    const auto& entry = cases.at(i);
    const std::string name = names[i];
    auto& w = work[i];
    if (entry.at("name") != name || !entry.at("repeats").is_number_unsigned() ||
        entry.at("repeats") < 1 || entry.at("repeats") > 100000)
      throw std::invalid_argument("invalid compute work: " + name);
    w.repeats = entry.at("repeats").get<unsigned>();
    auto spec = config;
    spec.path = (root / (name + ".onnx")).string();
    read(name + ".onnx", entry.at("onnx"), 40 * 1024 * 1024);
    w.owner = std::make_shared<SharedSession>(spec, pool, true);
    auto& session = w.owner->session;
    if (w.owner->selection.usedCpuFallback || session.GetInputCount() != 1 ||
        session.GetOutputCount() != 1)
      throw std::invalid_argument("unexpected benchmark execution: " + name);
    for (const auto& part : session.GetEpGraphAssignmentInfo()) {
      if (part.GetEpName() != ep)
        throw std::runtime_error("benchmark fallback: " + name + " " + part.GetEpName());
      w.nodes += part.GetNodes().size();
    }
    if (!w.nodes)
      throw std::runtime_error("missing benchmark execution provider: " + name);

    w.allocator = Ort::Allocator(session, memory);
    auto tensor = [&] (const Ort::TypeInfo& type, const char* key) {
      auto info = type.GetTensorTypeAndShapeInfo();
      const auto shape = info.GetShape();
      if (info.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT ||
          shape.size() != 2 || shape[0] < 1 || shape[0] > 512 || shape[1] < 1 ||
          shape[1] > 1024 || entry.at(key) != shape)
        throw std::invalid_argument("invalid benchmark tensor: " + name);
      return Ort::Value::CreateTensor<float>(w.allocator, shape.data(), shape.size());
    };
    w.input = tensor(session.GetInputTypeInfo(0), "input_shape");
    w.output = tensor(session.GetOutputTypeInfo(0), "output_shape");
    const auto inputSize = w.input.GetTensorTypeAndShapeInfo().GetElementCount() * sizeof(float);
    const auto x = read(name + ".input", entry.at("input"), inputSize);
    w.expected.resize(w.output.GetTensorTypeAndShapeInfo().GetElementCount());
    const auto y = read(name + ".output", entry.at("output"), w.expected.size() * sizeof(float));
    if (x.size() != inputSize || y.size() != w.expected.size() * sizeof(float))
      throw std::invalid_argument("truncated benchmark tensor: " + name);
    std::memcpy(w.expected.data(), y.data(), y.size());
    if (gpu) {
      if (cuda->memcpy(w.input.GetTensorMutableRawData(), x.data(), x.size(),
                       cudaMemcpyHostToDevice) != 0)
        throw std::runtime_error("benchmark upload failed");
    }
    else {
      std::memcpy(w.input.GetTensorMutableRawData(), x.data(), x.size());
    }
    w.binding = Ort::IoBinding(session);
    w.binding.BindInput(w.owner->defaultInputNames.front().c_str(), w.input);
    w.binding.BindOutput(w.owner->defaultOutputNames.front().c_str(), w.output);
    w.binding.SynchronizeInputs();
    session.Run(options, w.binding);
    w.binding.SynchronizeOutputs();
  }
  const auto start = Clock::now();
  auto last = start;
  for (auto& w : work) {
    for (unsigned j = 0; j < w.repeats; ++j)
      w.owner->session.Run(options, w.binding);
    w.binding.SynchronizeOutputs();
    const auto now = Clock::now();
    w.ms = Milliseconds(now - last).count();
    last = now;
  }
  NativeJson timings = NativeJson::array();
  for (size_t i = 0; i < work.size(); ++i) {
    const auto& w = work[i];
    std::vector<float> result(w.expected.size());
    copyOrtTensorToHost(w.output, result.data(), result.size() * sizeof(float));
    double maxError = 0;
    for (size_t j = 0; j < result.size(); ++j) {
      const double error = std::abs(static_cast<double>(result[j]) - w.expected[j]);
      if (!std::isfinite(error) || error > 0.0002 + 0.0005 * std::abs(w.expected[j]))
        throw std::runtime_error("benchmark mismatch: " + std::string(names[i]));
      maxError = std::max(maxError, error);
    }
    timings.push_back({{"name", names[i]}, {"repeats", w.repeats}, {"nodes", w.nodes},
                       {"elapsed_ms", w.ms}, {"max_abs_error", maxError}});
  }
  return {{"suite_digest", suiteDigest}, {"ort", Ort::GetVersionString()}, {"ep", ep},
          {"uuid", uuid}, {"cases", timings}, {"score_ms", Milliseconds(last - start).count()},
          {"prepare_ms", Milliseconds(start - started).count()}};
#else
  throw std::runtime_error("benchmark requires ORT graph assignment evidence");
#endif
}

class OnnxRuntimeModelRunner::Impl
{
public:
  explicit Impl(const NativeModelRunnerSpec& spec)
    : Impl(spec, std::make_shared<SharedSession>(spec), {})
  {
  }

  Impl(const NativeModelRunnerSpec& spec,
       std::shared_ptr<SharedSession> shared,
       OnnxRuntimeSessionCache::Lease sessionLease)
    : sharedSession(std::move(shared))
    , selection(sharedSession->selection)
    , session(sharedSession->session)
    , sessionLease(std::move(sessionLease))
    , stateInitialValues(declaredStateInitialValues(spec))
    , profilingEnabled(!runnerMetadataValue(
        spec, {"providerProfilePrefix", "provider_profile_prefix"}).empty())
    , cpuMemoryInfo(Ort::MemoryInfo::CreateCpu(OrtAllocatorType::OrtArenaAllocator,
                                               OrtMemTypeDefault))
  {
    if (selection.selectedProvider == "cuda" && sharedSession->cudaDeviceContext) {
      cudaMemoryInfo.emplace(
        "Cuda", OrtAllocatorType::OrtArenaAllocator,
        sharedSession->cudaDeviceContext->deviceId(), OrtMemTypeDefault);
    }
    if (sharedSession->automaticIo) {
      if (!sharedSession->automaticIo->io.stateInputNames.empty()) {
        statefulIo = std::shared_ptr<const StatefulOnnxIoContractV1>(
          sharedSession, &sharedSession->automaticIo->io);
      }
      initializeCachedIoLayout(spec);
      validateDeclaredStateInitialValues();
      return;
    }
    const auto statefulInputMetadata = metadataNames(
      spec, {"stateInputNames", "state_input_names",
             "stateInputTensors", "state_input_tensors"});
    const auto statefulOutputMetadata = metadataNames(
      spec, {"stateOutputNames", "state_output_names",
             "stateOutputTensors", "state_output_tensors"});
    const bool statefulDeclared = runnerMetadataBool(
      spec, {"statefulModel", "stateful_model", "stateful"}) ||
      !statefulInputMetadata.empty() || !statefulOutputMetadata.empty();
    if (!statefulDeclared) {
      initializeCachedIoLayout(spec);
      validateDeclaredStateInitialValues();
      return;
    }

    StatefulOnnxIoContractV1 contract;
    contract.inputNames = metadataNames(
      spec, {"inputNames", "input_names", "input_tensors", "input_tensor"});
    contract.outputNames = metadataNames(
      spec, {"outputNames", "output_names", "output_tensors", "output_tensor"});
    if (contract.inputNames.empty()) {
      Ort::AllocatorWithDefaultOptions allocator;
      for (std::size_t i = 0; i < session.GetInputCount(); ++i) {
        auto name = session.GetInputNameAllocated(i, allocator);
        contract.inputNames.emplace_back(name.get());
      }
    }
    if (contract.outputNames.empty()) {
      Ort::AllocatorWithDefaultOptions allocator;
      for (std::size_t i = 0; i < session.GetOutputCount(); ++i) {
        auto name = session.GetOutputNameAllocated(i, allocator);
        contract.outputNames.emplace_back(name.get());
      }
    }
    contract.stateInputNames = statefulInputMetadata;
    contract.stateOutputNames = statefulOutputMetadata;
    if (contract.stateInputNames.empty()) {
      for (const auto& name : contract.inputNames) {
        if (name.size() > 3 && name.compare(name.size() - 3, 3, "_in") == 0) {
          contract.stateInputNames.push_back(name);
        }
      }
    }
    if (contract.stateOutputNames.empty()) {
      for (const auto& name : contract.outputNames) {
        if (name.size() > 4 && name.compare(name.size() - 4, 4, "_out") == 0) {
          contract.stateOutputNames.push_back(name);
        }
      }
    }
    const auto stateMap = runnerMetadataValue(
      spec, {"stateSuccessorMap", "state_successor_map", "kvTensorMap",
             "kv_tensor_map"});
    if (!stateMap.empty()) {
      for (const auto& entry : splitNames(stateMap)) {
        const auto separator = entry.find('=');
        if (separator == std::string::npos || separator == 0 ||
            separator + 1 >= entry.size()) {
          throw std::invalid_argument(
            "stateful ONNX successor map contains an invalid pair");
        }
        const auto inputName = entry.substr(0, separator);
        const auto outputName = entry.substr(separator + 1);
        contract.successorInputByOutput[outputName] = inputName;
      }
      if (!contract.successorInputByOutput.empty()) {
        contract.stateFamilies.clear();
      }
    }
    contract.validate();
    const auto sessionNames = [this] (bool inputs) {
      Ort::AllocatorWithDefaultOptions allocator;
      std::vector<std::string> names;
      const auto count = inputs ? session.GetInputCount() : session.GetOutputCount();
      names.reserve(count);
      for (std::size_t i = 0; i < count; ++i) {
        auto name = inputs ? session.GetInputNameAllocated(i, allocator) :
                             session.GetOutputNameAllocated(i, allocator);
        names.emplace_back(name.get());
      }
      return names;
    };
    if (sessionNames(true) != contract.inputNames ||
        sessionNames(false) != contract.outputNames) {
      throw std::invalid_argument(
        "stateful ONNX I/O manifest does not match the graph signature");
    }
    const auto positionPolicy = metadataValue(
      spec, {"positionInputPolicy", "position_input_policy"});
    const bool graphDeclaresCausalPositions = std::any_of(
      contract.inputNames.begin(), contract.inputNames.end(),
      [] (const std::string& name) {
        return name == "attention_mask" || name == "position_ids" ||
               name == "cache_position";
      });
    if (graphDeclaresCausalPositions && positionPolicy.empty()) {
      throw std::invalid_argument(
        "stateful ONNX graph requires an adapter-certified position input policy");
    }
    if (!positionPolicy.empty()) {
      CausalPositionInputContractV1 positions;
      positions.policy = positionPolicy;
      positions.attentionMaskInputName = metadataValue(
        spec, {"attentionMaskInputName", "attention_mask_input_name"});
      positions.positionIdsInputName = metadataValue(
        spec, {"positionIdsInputName", "position_ids_input_name"});
      positions.cachePositionInputName = metadataValue(
        spec, {"cachePositionInputName", "cache_position_input_name"});
      positions.validate(contract);
      causalPositionInputs = std::move(positions);
    }
    statefulIo = std::make_shared<const StatefulOnnxIoContractV1>(std::move(contract));
    initializeCachedIoLayout(spec);
    validateDeclaredStateInitialValues();
  }

  ~Impl()
  {
    std::lock_guard<std::mutex> lock(executionMutex);
    std::set<std::string> conversationKeys;
    for (const auto& item : deviceStateByConversation) {
      conversationKeys.insert(item.first);
    }
    for (const auto& item : hostStateByConversation) {
      conversationKeys.insert(item.first);
    }
    for (const auto& item : externalDeviceAllocationsByConversation) {
      conversationKeys.insert(item.first);
    }
    for (const auto& key : conversationKeys) {
      releaseConversationLocked(key);
    }
  }

  /** Reject declarations that do not name a state input of this exact contract.
   *
   * The plan declares values for every state input, so an unknown name is a
   * contract error rather than an ignored hint.  A non-stateful model cannot
   * carry any declaration at all.
   */
  void
  initializeCachedIoLayout(const NativeModelRunnerSpec& spec)
  {
    if (sharedSession->automaticIo) {
      resolvedInputNames = sharedSession->automaticIo->io.inputNames;
      resolvedOutputNames = sharedSession->automaticIo->io.outputNames;
    }
    else {
      resolvedInputNames = metadataNames(
        spec, {"inputNames", "input_names", "input_tensors", "input_tensor"});
      if (resolvedInputNames.empty()) {
        resolvedInputNames = sharedSession->defaultInputNames;
      }
      if (statefulIo) {
        resolvedInputNames = statefulIo->inputNames;
      }
      resolvedOutputNames = metadataNames(
        spec, {"outputNames", "output_names", "output_tensors", "output_tensor"});
      if (resolvedOutputNames.empty()) {
        resolvedOutputNames = sharedSession->defaultOutputNames;
      }
      if (statefulIo) {
        resolvedOutputNames = statefulIo->outputNames;
      }
    }
    inputIsState.resize(resolvedInputNames.size(), false);
    outputIsState.resize(resolvedOutputNames.size(), false);
    if (statefulIo) {
      for (std::size_t i = 0; i < resolvedInputNames.size(); ++i) {
        inputIsState[i] = std::find(statefulIo->stateInputNames.begin(),
                                    statefulIo->stateInputNames.end(),
                                    resolvedInputNames[i]) != statefulIo->stateInputNames.end();
      }
      for (std::size_t i = 0; i < resolvedOutputNames.size(); ++i) {
        outputIsState[i] = std::find(statefulIo->stateOutputNames.begin(),
                                     statefulIo->stateOutputNames.end(),
                                     resolvedOutputNames[i]) != statefulIo->stateOutputNames.end();
      }
    }
  }

  void
  validateDeclaredStateInitialValues() const
  {
    if (stateInitialValues.empty()) return;
    if (!statefulIo) {
      throw std::invalid_argument(
        "ONNX Runtime state initial values require a stateful model I/O contract");
    }
    for (const auto& [name, value] : stateInitialValues) {
      (void)value;
      if (std::find(statefulIo->stateInputNames.begin(),
                    statefulIo->stateInputNames.end(), name) ==
          statefulIo->stateInputNames.end()) {
        throw std::invalid_argument(
          "ONNX Runtime state initial value names an undeclared state input: " + name);
      }
    }
  }

  std::shared_ptr<SharedSession> sharedSession;
  OnnxRuntimeProviderSelection selection;
  Ort::Session& session;
  OnnxRuntimeSessionCache::Lease sessionLease;
  std::shared_ptr<const StatefulOnnxIoContractV1> statefulIo;
  // Declared epoch-zero value of each state input, from the authenticated plan.
  std::map<std::string, NativeStateInitialValue> stateInitialValues;
  std::optional<CausalPositionInputContractV1> causalPositionInputs;
  bool profilingEnabled = false;
  bool profilingFailed = false;
  Ort::MemoryInfo cpuMemoryInfo;
  std::optional<Ort::MemoryInfo> cudaMemoryInfo;
  std::vector<std::string> resolvedInputNames;
  std::vector<std::string> resolvedOutputNames;
  std::vector<bool> inputIsState;
  std::vector<bool> outputIsState;
  // Monotonic per-session capture index. Each sampled execution epoch gets its
  // own run-scoped profile prefix so later epochs extend the audit.
  std::uint64_t profileSampleCount = 0;
  mutable std::mutex profileMutex;
  // A stateful session keeps the state tensors in ORT-managed memory between
  // request-scoped epochs.  CUDA and CPU use separate maps because their
  // Ort::Value memory domains are different.  The maps are keyed by the
  // request/session identity, so concurrent generations cannot accidentally
  // consume one another's recurrent state.  Host TensorBundle bytes remain a
  // diagnostic/transport representation only; they are not used when a
  // resident predecessor is available.
  mutable std::mutex executionMutex;
  // Allocator outlives every feedback Ort::Value, including retained conversations.
  std::optional<Ort::Allocator> feedbackAllocator;
  std::map<std::string, std::map<std::string, Ort::Value>> deviceStateBySession;
  std::map<std::string, std::map<std::string, Ort::Value>> hostStateBySession;
  struct HostStateTensor
  {
    TensorElementType elementType = TensorElementType::Float32;
    std::vector<std::int64_t> shape;
    std::vector<std::uint8_t> payload;
  };
  using HostStateMap = std::map<std::string, HostStateTensor>;
  // Conversation state is retained by the adapter, not by the coordinator.
  // Host tensors are a bounded pause tier; device tensors stay in ORT/CUDA
  // memory until a terminal release or a host pause.
  std::map<std::string, std::map<std::string, Ort::Value>> deviceStateByConversation;
  // CPU conversation state remains in host ORT memory and can be rebound
  // directly on the next turn.  Keep it separate from hostStateByConversation,
  // whose HostStateTensor values are serialized pause snapshots for CUDA.
  std::map<std::string, std::map<std::string, Ort::Value>> residentHostStateByConversation;
  std::map<std::string, HostStateMap> hostStateByConversation;
  std::map<std::string, std::map<std::string, void*>> externalDeviceAllocationsByConversation;
  std::map<std::string, std::string> conversationBindingBySession;
  std::map<std::string, NativeConversationStateHandleV1> stateHandleByConversation;
  // The coordinator receives only this authenticated opaque reference.  The
  // actual Ort::Value allocations remain owned by deviceStateBySession and
  // never cross ProviderRoleWorker, the state store, or an NDN bundle.
  std::map<std::string, NativeOpaqueStateHandleV1> stateHandleBySession;
  NativeRuntimeMetrics runtimeMetrics;
  std::shared_ptr<OnnxKvStateObserver> stateObserver;

  void
  releaseConversationLocked(const std::string& conversationKey)
  {
    deviceStateByConversation.erase(conversationKey);
    residentHostStateByConversation.erase(conversationKey);
    hostStateByConversation.erase(conversationKey);
    stateHandleByConversation.erase(conversationKey);
    auto allocations = externalDeviceAllocationsByConversation.find(conversationKey);
    if (allocations != externalDeviceAllocationsByConversation.end()) {
      CudaRuntimeApi cuda;
      freeCudaPointers(cuda, allocations->second);
      externalDeviceAllocationsByConversation.erase(allocations);
    }
    for (auto it = conversationBindingBySession.begin();
         it != conversationBindingBySession.end();) {
      if (it->second == conversationKey) {
        it = conversationBindingBySession.erase(it);
      }
      else {
        ++it;
      }
    }
  }

  std::size_t
  eraseSessionStateLocked(const std::string& sessionId)
  {
    const auto found = deviceStateBySession.find(sessionId);
    const auto hostFound = hostStateBySession.find(sessionId);
    const auto handle = stateHandleBySession.find(sessionId);
    if (found == deviceStateBySession.end() &&
        hostFound == hostStateBySession.end() &&
        handle == stateHandleBySession.end()) {
      return 0;
    }
    if (found != deviceStateBySession.end()) {
      deviceStateBySession.erase(found);
    }
    if (hostFound != hostStateBySession.end()) {
      hostStateBySession.erase(hostFound);
    }
    if (handle != stateHandleBySession.end()) {
      stateHandleBySession.erase(handle);
    }
    conversationBindingBySession.erase(sessionId);
    ++runtimeMetrics.stateReleases;
    return 1;
  }
};

namespace {

void
validateAutomaticStagePorts(const NativeModelRunnerSpec& spec,
                            const StatefulOnnxIoContractV1* io)
{
  const auto stage = spec.metadata.find("automaticStageBinding");
  if (stage == spec.metadata.end()) return;
  // Without an automatic IO contract there is no IO to cross-check; the stage
  // binding is validated when the automatic IO is present.
  if (!io) return;
  const auto contract = AutomaticOnnxStageRunnerContract::fromJson(stage->second);
  const std::set<std::string> inputs(io->inputNames.begin(), io->inputNames.end());
  const std::set<std::string> outputs(io->outputNames.begin(), io->outputNames.end());
  if (inputs != std::set<std::string>(contract.inputs.begin(), contract.inputs.end()) ||
      outputs != std::set<std::string>(contract.outputs.begin(), contract.outputs.end()))
    throw std::invalid_argument("AUTOMATIC_STAGE_RUNNER_MODEL_PORTS");
}

} // namespace

OnnxRuntimeModelRunner::OnnxRuntimeModelRunner(
  NativeModelRunnerSpec spec,
  std::shared_ptr<SharedSession> sharedSession,
  bool runWarmup)
  : m_spec(std::move(spec))
{
  if (m_spec.path.empty()) {
    throw std::invalid_argument("ONNX Runtime runner requires model path");
  }
  m_impl = sharedSession
    ? std::make_unique<Impl>(m_spec, std::move(sharedSession),
                             OnnxRuntimeSessionCache::Lease{})
    : std::make_unique<Impl>(m_spec);
  const auto* stageIo = m_impl->statefulIo ? m_impl->statefulIo.get() :
    (m_impl->sharedSession->automaticIo ? &m_impl->sharedSession->automaticIo->io : nullptr);
  validateAutomaticStagePorts(m_spec, stageIo);
  initializeEvidence();
  if (runWarmup) {
    warmup();
  }
}

OnnxRuntimeModelRunner::OnnxRuntimeModelRunner(NativeModelRunnerSpec spec)
  : OnnxRuntimeModelRunner(std::move(spec), nullptr, true)
{
}

OnnxRuntimeModelRunner::OnnxRuntimeModelRunner(
  NativeModelRunnerSpec spec,
  std::shared_ptr<OnnxRuntimeSessionCache> sessionCache)
  : OnnxRuntimeModelRunner(std::move(spec), std::move(sessionCache), nullptr)
{
}

OnnxRuntimeModelRunner::OnnxRuntimeModelRunner(
  NativeModelRunnerSpec spec,
  std::shared_ptr<OnnxRuntimeSessionCache> sessionCache,
  std::shared_ptr<OnnxKvStateObserver> stateObserver)
  : OnnxRuntimeModelRunner(std::move(spec), std::move(sessionCache), std::move(stateObserver),
                           nullptr)
{
}

OnnxRuntimeModelRunner::OnnxRuntimeModelRunner(
  NativeModelRunnerSpec spec, std::shared_ptr<OnnxRuntimeSessionCache> sessionCache,
  std::shared_ptr<OnnxKvStateObserver> stateObserver, std::shared_ptr<OnnxProviderCpuPool> pool)
  : m_spec(std::move(spec))
{
  if (m_spec.path.empty()) {
    throw std::invalid_argument("ONNX Runtime runner requires model path");
  }
  // A cache hit must reject mixed metadata just like an independent load.
  // The load owner separately retains its parsed immutable contract.
  (void)readAutomaticOnnxRunnerIo(m_spec);
  validateAutomaticOutputAliases(m_spec);
  const auto selection = resolveRuntimeProviderSelection(m_spec);
  // Preparation cost is only observable while it happens: a later request that
  // finds the artifact assembled but no resident session has no estimate unless
  // this load was measured.
  const auto loadStarted = std::chrono::steady_clock::now();
  const auto loadElapsedMs = [&loadStarted] {
    return std::chrono::duration<double, std::milli>(
      std::chrono::steady_clock::now() - loadStarted).count();
  };
  const bool protectedBacking =
    m_spec.metadata.count("encryptedArtifactPath") != 0 ||
    runnerMetadataBool(m_spec, {"protectedRuntime", "protected_runtime"});
  const bool protectedResidentAdmitted =
    static_cast<bool>(m_spec.protectedResidentUse) &&
    !runnerMetadataValue(m_spec, {"protectedResidentIdentity"}).empty();
  const bool profilingRequested = !runnerMetadataValue(
    m_spec, {"providerProfilePrefix", "provider_profile_prefix"}).empty();
  const bool sessionEligible = !profilingRequested &&
    selection.selectedProvider == "cpu" &&
    m_spec.onnxExchangeSteps.empty() &&
    (!protectedBacking || protectedResidentAdmitted);
  // Session reuse is an immutable ONNX admission property, not a residency
  // hint. The identity includes the model, graph, backend, ORT, IO/KV and
  // protection contract; residentSession remains reserved for the separate
  // protected-residency authority path in Provider.
  if (selection.selectedProvider != "cpu") pool.reset();
  if (pool && pool->threads != m_spec.onnxCpuThreads)
    throw std::invalid_argument("ONNX session differs from Provider CPU thread budget");
  auto identity = sessionEligible ? nativeSessionIdentity(m_spec, selection) : std::string{};
  if (pool && !identity.empty()) identity += ":provider-pool";
  if (!sessionCache || identity.empty()) {
    m_impl = std::make_unique<Impl>(m_spec, std::make_shared<SharedSession>(m_spec, pool),
                                   OnnxRuntimeSessionCache::Lease{});
    const auto* stageIo = m_impl->statefulIo ? m_impl->statefulIo.get() :
    (m_impl->sharedSession->automaticIo ? &m_impl->sharedSession->automaticIo->io : nullptr);
  validateAutomaticStagePorts(m_spec, stageIo);
    m_impl->stateObserver = std::move(stateObserver);
    initializeEvidence();
    warmup();
    logOnnxSessionLoad(m_spec, selection, false, false, 1, 0, 0, loadElapsedMs());
    return;
  }
  std::vector<NativeProviderResidencyIdentityV4> residencyIdentities;
  if (m_spec.residencyIdentity)
    residencyIdentities.push_back(*m_spec.residencyIdentity);
  auto lease = sessionCache->acquire(identity, [spec = m_spec, pool] {
    return loadSharedSession(spec, pool);
  }, std::chrono::steady_clock::time_point::max(), {},
     std::move(residencyIdentities),
     protectedResidentAdmitted ? runnerMetadataValue(m_spec, {"protectedResidentIdentity"}) :
                                 std::string{});
  // Only the creating call loaded a session; a waiter or a hit loaded nothing.
  const double loadMs = lease.cacheHit() ? 0.0 : loadElapsedMs();
  const auto sharedValue = lease.value();
  auto sharedSession = std::static_pointer_cast<SharedSession>(sharedValue);
  if (!sharedSession) {
    throw std::runtime_error("DI_ONNX_SESSION_CACHE_VALUE_INVALID");
  }
  const bool cacheHit = lease.cacheHit();
  m_impl = std::make_unique<Impl>(m_spec, std::move(sharedSession),
                                  std::move(lease));
  const auto* stageIo = m_impl->statefulIo ? m_impl->statefulIo.get() :
    (m_impl->sharedSession->automaticIo ? &m_impl->sharedSession->automaticIo->io : nullptr);
  validateAutomaticStagePorts(m_spec, stageIo);
  m_impl->stateObserver = std::move(stateObserver);
  initializeEvidence();
  if (m_evidence) {
    // The load owner's warmup ran (or was skipped for an unranked input)
    // before acquire publishes the value; this wrapper has its own evidence
    // object but does not repeat warmup.
    if (m_impl->sharedSession->warmupSkippedUnrankedInput)
      m_evidence->warmupSkippedUnrankedInput = true;
    else if (m_impl->sharedSession->warmupDeferredDependencyInput)
      m_evidence->warmupDeferredDependencyInput = true;
    else
      m_evidence->warmupCompleted = true;
    m_evidence->validate();
  }
  const auto counters = sessionCache->counters();
  logOnnxSessionLoad(m_spec, selection, true, cacheHit,
                     counters.loads, counters.hits, counters.residentEntries, loadMs);
}

void
OnnxRuntimeModelRunner::initializeEvidence()
{
  if (m_spec.metadata.count("evidence.providerBootId") != 0) {
    const bool isCuda = m_impl->selection.selectedProvider == "cuda";
    m_evidence = executionEvidenceFromRunnerSpec(
      m_spec,
      isCuda ? RunnerKind::OnnxRuntimeCuda : RunnerKind::OnnxRuntimeCpu,
      Ort::GetVersionString(),
      isCuda ? "cuda" : "cpu",
      m_impl->selection.deviceId);
    m_evidence->loadCompleted = true;
    if (isCuda) {
      m_evidence->gpuUuid = queryCudaDeviceUuid(std::stoi(m_impl->selection.deviceId));
      m_evidence->gpuUuids = {m_evidence->gpuUuid};
      m_evidence->gpuIdentitySource = "cuda-runtime-pci+driver-uuid";
    }
  }
}

void
OnnxRuntimeModelRunner::warmup()
{
  // Session construction proves model load, but not executable readiness.
  // Execute one shape-valid zero input through the real selected provider so
  // DATA_DRIVEN_V2 cannot publish READY for an unavailable CUDA graph.
  RoleExecutionContext warmup;
  warmup.sessionId = "native-runtime-warmup";
  warmup.role = m_spec.role;
  const auto& source = m_impl->sharedSession->automaticSource;
  if (source && source->sourceContract().generation) {
    const auto& io = m_impl->sharedSession->automaticIo->io;
    const auto stageIt = m_spec.metadata.find("automaticStageBinding");
    std::optional<AutomaticOnnxStageRunnerContract> stage;
    if (stageIt != m_spec.metadata.end())
      stage = AutomaticOnnxStageRunnerContract::fromJson(stageIt->second);
    if (stage) {
      // A split stage admits only its projection's ports. Build the generation
      // probe for the whole model (it owns the envelope) and keep only the
      // tensors this stage owns.
      auto probe = makeAutomaticOnnxGenerationProbe(
        *source, io.inputNames, io.outputNames, automaticModelControl(), &*stage);
      std::vector<NamedTensor> stageInputs;
      for (auto& tensor : probe.inputs)
        if (std::find(stage->inputs.begin(), stage->inputs.end(), tensor.name) !=
            stage->inputs.end())
          stageInputs.push_back(std::move(tensor));
      probe.inputs = std::move(stageInputs);
      (void)runImpl(warmup, InvocationKind::MODEL_WARMUP, &probe);
    }
    else {
      auto probe = makeAutomaticOnnxGenerationProbe(
        *source, io.inputNames, io.outputNames, automaticModelControl(), nullptr);
      (void)runImpl(warmup, InvocationKind::MODEL_WARMUP, &probe);
    }
    releaseSessionState(warmup.sessionId);
    if (m_evidence) {
      m_evidence->warmupCompleted = true;
      m_evidence->validate();
    }
    return;
  }
  // A boundary input whose authenticated contract carries no rank (the
  // canonical source value_info has no usable shape) cannot be given a valid
  // synthetic value: structural consumers such as Reshape require a concrete
  // rank-1 shape vector, and no zero placeholder satisfies that.  The first
  // real request supplies the producer's actual tensors and is the executable
  // readiness evidence for this CPU session.  Record the skip explicitly
  // instead of feeding a rank-0 placeholder that fails the probe.
  const auto& automaticIo = m_impl->sharedSession->automaticIo;
  const auto legacyUnranked = automaticIo ? std::vector<std::string>{} : metadataNames(
    m_spec, {"unrankedInputNames", "unranked_input_names"});
  const auto& unrankedInputs = automaticIo ? automaticIo->unrankedInputNames : legacyUnranked;
  if (m_impl->selection.selectedProvider == "cpu" && !unrankedInputs.empty()) {
    m_impl->sharedSession->warmupSkippedUnrankedInput = true;
    if (m_evidence) {
      m_evidence->warmupSkippedUnrankedInput = true;
      m_evidence->validate();
    }
    return;
  }
  Ort::AllocatorWithDefaultOptions allocator;
  const auto inputCount = m_impl->session.GetInputCount();
  if (m_spec.deferDependencyInputWarmup) {
    // A sealed entry receives values from its admitted producer slots.
    // A valid static shape does not make a fabricated value admissible.
    m_impl->sharedSession->warmupDeferredDependencyInput = true;
    if (m_evidence) {
      m_evidence->warmupDeferredDependencyInput = true;
      m_evidence->validate();
    }
    return;
  }
  for (std::size_t index = 0; index < inputCount; ++index) {
    auto name = m_impl->session.GetInputNameAllocated(index, allocator);
    const std::string inputName(name.get());
    auto typeInfo = m_impl->session.GetInputTypeInfo(index);
    auto tensorInfo = typeInfo.GetTensorTypeAndShapeInfo();
    std::vector<const char*> symbolicDimensions(tensorInfo.GetDimensionsCount());
    if (!symbolicDimensions.empty()) {
      tensorInfo.GetSymbolicDimensions(symbolicDimensions.data(), symbolicDimensions.size());
    }
    std::vector<std::string> symbolicDimensionNames;
    symbolicDimensionNames.reserve(symbolicDimensions.size());
    for (const auto* symbolic : symbolicDimensions) {
      symbolicDimensionNames.emplace_back(symbolic == nullptr ? "" : symbolic);
    }
    const bool isStateInput = m_impl->statefulIo &&
      std::find(m_impl->statefulIo->stateInputNames.begin(),
                m_impl->statefulIo->stateInputNames.end(), inputName) !=
        m_impl->statefulIo->stateInputNames.end();
    NamedTensor tensor;
    tensor.name = inputName;
    tensor.elementType = fromOnnxElementType(tensorInfo.GetElementType());
    tensor.shape = shapeForInput(
      m_spec, inputName, index, tensorInfo.GetShape(), isStateInput,
      symbolicDimensionNames);
    tensor.payload.assign(
      elementCount(tensor.shape) * tensorElementByteSize(tensor.elementType),
      0);
    if (m_impl->sharedSession->graphMetadata.attentionWarmupLengthInputs.count(inputName)) {
      if (tensor.elementType != TensorElementType::Int32 || tensor.payload.size() != 4)
        throw std::invalid_argument("attention warmup length must be one Int32 scalar");
      const std::int32_t length = 1;
      std::memcpy(tensor.payload.data(), &length, sizeof(length));
    }
    warmup.inputsByScope.emplace(
      inputName, makeEncodedTensorBundle(inputName, {std::move(tensor)}));
  }
  if (m_impl->causalPositionInputs) {
    // A causal graph does not accept an all-zero attention mask as a
    // readiness probe: Qwen derives a gather index from that mask and can
    // reject the probe before any request lineage exists.  Keep warmup local
    // and unauthenticated, but use the smallest semantically valid prefill
    // values.  Real requests still materialize these inputs from authenticated
    // GenerationEpochLineageV1 below.
    const auto setWarmupInt64 = [&] (const std::string& name,
                                    std::int64_t value) {
      if (name.empty()) {
        return;
      }
      const auto found = warmup.inputsByScope.find(name);
      if (found == warmup.inputsByScope.end()) {
        throw std::invalid_argument(
          "causal ONNX warmup input is missing from the graph: " + name);
      }
      const auto templateTensor = tensorForInput(found->second, name, {});
      if (templateTensor.elementType != TensorElementType::Int64) {
        throw std::invalid_argument(
          "causal ONNX warmup input is not Int64: " + name);
      }
      const auto count = elementCount(templateTensor.shape);
      std::vector<std::int64_t> values(count, value);
      std::vector<std::uint8_t> payload(values.size() * sizeof(std::int64_t));
      std::memcpy(payload.data(), values.data(), payload.size());
      warmup.inputsByScope[name] = makeEncodedTensorBundle(
        name,
        {NamedTensor{name, TensorElementType::Int64,
                     templateTensor.shape, std::move(payload)}});
    };
    const auto& causal = *m_impl->causalPositionInputs;
    setWarmupInt64(causal.attentionMaskInputName, 1);
    setWarmupInt64(causal.positionIdsInputName, 0);
    setWarmupInt64(causal.cachePositionInputName, 0);
  }
  (void)runImpl(warmup, InvocationKind::MODEL_WARMUP);
  if (m_evidence) {
    m_evidence->warmupCompleted = true;
    m_evidence->validate();
  }
}

std::shared_ptr<void>
OnnxRuntimeModelRunner::loadSharedSession(const NativeModelRunnerSpec& spec,
                                          const std::shared_ptr<OnnxProviderCpuPool>& pool)
{
  auto sharedSession = std::make_shared<SharedSession>(spec, pool);
  OnnxRuntimeModelRunner warmupRunner(spec, sharedSession, false);
  warmupRunner.warmup();
  return sharedSession;
}

OnnxRuntimeModelRunner::~OnnxRuntimeModelRunner() = default;

void
OnnxRuntimeModelRunner::releaseSessionState(const std::string& sessionId)
{
  if (!m_impl || sessionId.empty()) {
    return;
  }
  std::lock_guard<std::mutex> lock(m_impl->executionMutex);
  m_impl->eraseSessionStateLocked(sessionId);
}

std::optional<std::map<std::string, TensorBundle>>
OnnxRuntimeModelRunner::runStreamed(const RoleExecutionContext& ctx)
{
  return runStreamedImpl(ctx);
}

std::map<std::string, TensorBundle>
OnnxRuntimeModelRunner::run(const RoleExecutionContext& ctx)
{
  return runImpl(ctx, InvocationKind::REQUEST);
}

std::map<std::string, TensorBundle>
OnnxRuntimeModelRunner::runImpl(const RoleExecutionContext& ctx, InvocationKind kind,
                              AutomaticOnnxGenerationProbe* modelProbe)
{
  if (modelProbe && kind != InvocationKind::MODEL_WARMUP)
    throw std::logic_error("model probe is not a request invocation");
  const auto binding = kind == InvocationKind::REQUEST ? ctx.automaticBinding : nullptr;
  auto* tensorExchange = m_impl->sharedSession->tensorExchange.get();
  if (static_cast<bool>(tensorExchange) != static_cast<bool>(ctx.exchangeTensor))
    throw std::invalid_argument("ONNX invocation does not match its sealed exchange binding");
  const auto runBackend = [&](const auto& run) {
    if (tensorExchange != nullptr)
      tensorExchange->runWithExchange(m_spec.onnxExchangeSteps, ctx.exchangeTensor, run);
    else
      run();
  };
  if (kind == InvocationKind::REQUEST) {
    if (static_cast<bool>(m_impl->sharedSession->automaticSource) != static_cast<bool>(binding))
      throw std::invalid_argument("AUTOMATIC_REQUEST_BINDING_REQUIRED");
    if (binding) {
      if (binding->envelope().maxNewTokens != 0) (void)binding->generation();
      binding->requireInvocation(ctx, m_spec,
        m_impl->sharedSession->automaticSource->sourceContract());
    }
  }

  NativeWorkScope adapterWork(ctx.workStatistics, "onnx-adapter", NativeWorkKind::UNCLASSIFIED);
  NativeWorkScope lockWork(ctx.workStatistics, "onnx-session-lock", NativeWorkKind::WAIT);
  // The CUDA state map below is part of the persistent session transaction.
  // Serialize transitions so concurrent requests cannot observe or replace
  // one another's recurrent state.
  std::unique_lock<std::mutex> executionLock(m_impl->executionMutex);
  if (m_impl->profilingFailed)
    throw std::runtime_error("ONNX Runtime provider profile was previously rejected");
  lockWork.finish();
  const auto* performanceOnly = std::getenv("NDNSF_DI_PERFORMANCE_ONLY");
  const bool collectBackendTiming =
    performanceOnly == nullptr || std::string_view(performanceOnly) != "1";
  const bool logBackendTiming = collectBackendTiming && runtimeTimingEnabled();
  const auto sampleLogTime = [logBackendTiming] {
    return logBackendTiming ? std::chrono::steady_clock::now() :
                             std::chrono::steady_clock::time_point{};
  };
  const auto collectStart = sampleLogTime();
  NativeWorkScope contextWork(ctx.workStatistics, "onnx-input-context", NativeWorkKind::LOCAL);
  std::optional<RoleExecutionContext> redistributedContext;
  if (std::any_of(ctx.inputEdgesByScope.begin(), ctx.inputEdgesByScope.end(),
                  [] (const auto& input) { return !input.second.redistributions.empty(); })) {
    redistributedContext.emplace(ctx);
    redistributedContext->inputsByScope = applyCertifiedTensorRedistributions(ctx);
  }
  const auto& effectiveContext = redistributedContext ? *redistributedContext : ctx;
  contextWork.finish();
  const auto& memoryInfo = m_impl->cpuMemoryInfo;

  const auto& automaticIo = m_impl->sharedSession->automaticIo;
  const auto& inputNames = m_impl->resolvedInputNames;
  std::map<std::string, TensorBundle> causalPositionInputs;
  if (m_impl->causalPositionInputs) {
    if (kind == InvocationKind::MODEL_WARMUP) {
      // Constructor warm-up supplies an explicit graph-shaped zero tensor for
      // every input and has no request token lineage.
    }
    else {
      if (!effectiveContext.generationLineage ||
          effectiveContext.generationInputTokenCount == 0) {
        throw std::invalid_argument(
          "stateful ONNX execution is missing authenticated generation lineage");
      }
      causalPositionInputs = materializeCausalPositionInputsV1(
        *m_impl->causalPositionInputs,
        *m_impl->statefulIo,
        *effectiveContext.generationLineage,
        effectiveContext.generationInputTokenCount);
    }
  }

  const bool deviceResidentState = static_cast<bool>(m_impl->statefulIo) &&
    m_impl->selection.selectedProvider == "cuda";
  // CPU state is request-resident only for the coordinator-owned streaming
  // path.  Keep ordinary run() callers on the explicit TensorBundle contract.
  const bool hostResidentState = static_cast<bool>(m_impl->statefulIo) &&
    m_impl->selection.selectedProvider != "cuda" &&
    effectiveContext.streamingStateExecution;
  const bool residentState = deviceResidentState || hostResidentState;
  const bool deltaState = binding && binding->envelope().maxNewTokens != 0 &&
    std::any_of(binding->generation().states.begin(), binding->generation().states.end(),
      [] (const auto& state) {
        return state.update == AutomaticAttentionState::Update::APPEND_DELTA;
      });
  // Explicit feedback must append to the same prefix that this invocation used.
  // Streamed execution continues to consume its Provider-owned resident state.
  const bool explicitDeltaState = deltaState && !effectiveContext.streamingStateExecution;
  const auto conversationBinding = m_impl->conversationBindingBySession.find(
    effectiveContext.sessionId);
  const bool restoringConversation = static_cast<bool>(m_impl->statefulIo) &&
    conversationBinding != m_impl->conversationBindingBySession.end();
  if (m_impl->statefulIo && kind == InvocationKind::REQUEST &&
      effectiveContext.inferenceEpoch == 0) {
    ++m_impl->runtimeMetrics.stateRecomputes;
  }
  const bool resetResidentState = residentState && effectiveContext.inferenceEpoch == 0 &&
    !restoringConversation;
  if (resetResidentState && !binding) {
    // Session reuse is allowed, but state is request-scoped and must not cross
    // a fresh generation boundary.
    m_impl->eraseSessionStateLocked(effectiveContext.sessionId);
  }
  std::map<std::string, const Ort::Value*> boundDeviceInputs;
  std::map<std::string, const Ort::Value*> boundHostInputs;
  std::map<std::string, std::size_t> cpuInputIndexes;

  std::vector<std::vector<std::uint8_t>> inputBuffers;
  std::vector<std::vector<int64_t>> inputShapes;
  std::uint64_t emptyInputStorage = 0;
  std::vector<Ort::Value> inputValues;
  std::vector<const char*> inputNamePtrs;
  inputBuffers.reserve(inputNames.size());
  inputShapes.reserve(inputNames.size());
  inputValues.reserve(inputNames.size());
  inputNamePtrs.reserve(inputNames.size());

  std::vector<AutomaticOnnxTensorObservation> observedInputs;
  std::vector<NamedTensorView> actualCpuControls;
  std::optional<std::map<std::string, NamedTensor>> derivedInputs;
  if (binding) observedInputs.reserve(inputNames.size());
  const auto& cachedInputs = m_impl->sharedSession->cachedInputs;
  for (std::size_t i = 0; i < inputNames.size(); ++i) {
    const auto& inputName = inputNames[i];
    const auto& inputMeta = cachedInputs.at(i);
    const bool isStateInput = m_impl->inputIsState[i];
    inputShapes.push_back(automaticIo ? inputMeta.shape : shapeForInput(
      m_spec, inputName, i, inputMeta.shape,
      isStateInput && effectiveContext.inferenceEpoch == 0,
      inputMeta.symbolicDimensions));
    if (residentState && isStateInput && !explicitDeltaState &&
        (effectiveContext.inferenceEpoch > 0 || restoringConversation)) {
      const std::map<std::string, Ort::Value>* stateMap = nullptr;
      if (deviceResidentState) {
        const auto sessionState = m_impl->deviceStateBySession.find(
          effectiveContext.sessionId);
        if (effectiveContext.inferenceEpoch > 0 &&
            sessionState != m_impl->deviceStateBySession.end()) {
          stateMap = &sessionState->second;
        }
        else if (restoringConversation) {
          const auto retained = m_impl->deviceStateByConversation.find(
            conversationBinding->second);
          if (retained != m_impl->deviceStateByConversation.end()) {
            stateMap = &retained->second;
          }
        }
      }
      else {
        const auto sessionState = m_impl->hostStateBySession.find(
          effectiveContext.sessionId);
        if (effectiveContext.inferenceEpoch > 0 &&
            sessionState != m_impl->hostStateBySession.end()) {
          stateMap = &sessionState->second;
        }
        else if (restoringConversation) {
          const auto retained = m_impl->residentHostStateByConversation.find(
            conversationBinding->second);
          if (retained != m_impl->residentHostStateByConversation.end()) {
            stateMap = &retained->second;
          }
        }
      }
      if (stateMap != nullptr) {
        const auto deviceState = stateMap->find(inputName);
        if (deviceState != stateMap->end()) {
          // Use the previous output directly in the same ORT memory domain.
          // The host state bundle is intentionally not materialized on this
          // request-resident path.
          if (deviceResidentState) {
            boundDeviceInputs.emplace(inputName, &deviceState->second);
          }
          else {
            boundHostInputs.emplace(inputName, &deviceState->second);
          }
          if (binding)
            observedInputs.push_back(observeOrtTensor(inputName, deviceState->second));
          inputShapes.back() = deviceState->second.GetTensorTypeAndShapeInfo().GetShape();
          ++m_impl->runtimeMetrics.stateInputHits;
          continue;
        }
      }
      // A streamed CUDA epoch must consume the exact device-resident
      // predecessor produced by the previous epoch.  ``runStreamedImpl``
      // seeds the first epoch's zero-state entries in the request context;
      // allowing those entries to satisfy a later lookup would silently
      // restart the recurrent/KV state after an eviction or failed transfer.
      // Fail closed before inputBundleFor() can see that bootstrap value.
      ++m_impl->runtimeMetrics.stateInputMisses;
      throw std::runtime_error(
        std::string("stateful ONNX decode is missing Provider-owned ") +
        (deviceResidentState ? "device" : "host") +
        " predecessor state: " + inputName);
    }
    TensorBundle zeroState;
    const TensorBundle* inputBundle = nullptr;
    std::optional<NamedTensor> generatedInput;
    if (modelProbe) {
      const auto found = std::find_if(modelProbe->inputs.begin(), modelProbe->inputs.end(),
        [&] (const auto& value) { return value.name == inputName; });
      if (found == modelProbe->inputs.end())
        throw std::invalid_argument("AUTOMATIC_MODEL_PROBE_INPUT_MISSING");
      generatedInput = std::move(*found);
    }
    const auto causalInput = causalPositionInputs.find(inputName);
    if (generatedInput) {
      // The private probe already owns typed, bound inputs; avoid a frame copy.
    }
    else if (causalInput != causalPositionInputs.end()) {
      inputBundle = &causalInput->second;
    }
    else {
      try {
        inputBundle = &inputBundleFor(effectiveContext, m_spec, inputName, i);
      }
      catch (const std::out_of_range&) {
        if (automaticIo) {
          if (binding && binding->envelope().maxNewTokens != 0) {
            if (!derivedInputs) derivedInputs = binding->materializeGenerationInputs(effectiveContext);
            const auto derived = derivedInputs->find(inputName);
            if (derived != derivedInputs->end()) generatedInput = std::move(derived->second);
          }
          if (!generatedInput)
            throw std::invalid_argument("AUTOMATIC_IO_EXPLICIT_INPUT_REQUIRED: " + inputName);
        }
        else {
          if (!isStateInput) {
            throw;
          }
          if (effectiveContext.inferenceEpoch > 0) {
            throw std::runtime_error(
              "stateful ONNX decode is missing Provider-owned predecessor state: " +
              inputName);
          }
          NamedTensor state;
          state.name = inputName;
          state.elementType = fromOnnxElementType(inputMeta.elementType);
          state.shape = inputShapes.back();
          state.payload.assign(
            elementCount(state.shape) * tensorElementByteSize(state.elementType), 0);
          // The model facts may declare a non-zero first-epoch value (an Engram
          // pad tail or a negative-infinity score buffer).  Applying it here is
          // the only place the epoch-zero default is constructed; a caller that
          // supplied this state never reaches this branch.
          if (const auto declared = m_impl->stateInitialValues.find(inputName);
              declared != m_impl->stateInitialValues.end()) {
            applyStateInitialValue(declared->second, state.elementType, state.payload);
          }
          zeroState = makeEncodedTensorBundle(inputName, {std::move(state)});
          inputBundle = &zeroState;
        }
      }
    }
    if (automaticIo && !generatedInput && !isEncodedTensorBundle(inputBundle->payload))
      throw std::invalid_argument("AUTOMATIC_IO_NAMED_INPUT_REQUIRED: " + inputName);
    const auto expectedType = inputMeta.elementType;
    NativeWorkScope tensorWork(ctx.workStatistics, "onnx-input-tensor", NativeWorkKind::LOCAL);
    auto tensor = generatedInput ? std::move(*generatedInput) :
      tensorForInput(*inputBundle, inputName, inputShapes.back());
    validateNamedTensor(tensor);
    const auto onnxType = toOnnxElementType(tensor.elementType);
    if (expectedType != onnxType) {
      throw std::invalid_argument("ONNX Runtime input dtype mismatch for " + inputName);
    }
    if (automaticIo || !tensor.shape.empty()) {
      inputShapes.back() = tensor.shape;
    }
    inputBuffers.push_back(std::move(tensor.payload));
    const auto expected = elementCount(inputShapes.back());
    if (inputBuffers.back().size() != expected * tensorElementByteSize(tensor.elementType)) {
      throw std::invalid_argument(
        "ONNX Runtime input byte count mismatch for " + inputName);
    }
    const auto inputBytes = static_cast<std::uint64_t>(inputBuffers.back().size());
    if (isStateInput) {
      if (deviceResidentState) {
        // Initial/host state is uploaded by ORT. Successor state bound directly
        // from deviceStateBySession is device-to-device and was counted above.
        m_impl->runtimeMetrics.stateHostToDeviceBytes += inputBytes;
      }
    }
    else {
      m_impl->runtimeMetrics.activationInputBytes += inputBytes;
      if (deviceResidentState) {
        m_impl->runtimeMetrics.activationHostToDeviceBytes += inputBytes;
      }
    }
    if (isControlInputName(inputName)) {
      m_impl->runtimeMetrics.controlBytes += inputBytes;
    }

    inputNamePtrs.push_back(inputName.c_str());
    tensorWork.finish();
    inputValues.push_back(Ort::Value::CreateTensor(
      memoryInfo,
      inputBuffers.back().empty() ? static_cast<void*>(&emptyInputStorage) : inputBuffers.back().data(),
      inputBuffers.back().size(),
      inputShapes.back().data(),
      inputShapes.back().size(),
      onnxType));
    cpuInputIndexes.emplace(inputName, inputValues.size() - 1);
    if (binding) {
      observedInputs.push_back(observeOrtTensor(inputName, inputValues.back()));
      const auto& controls = binding->controlInputs();
      if (std::find(controls.begin(), controls.end(), inputName) != controls.end()) {
        actualCpuControls.push_back({inputName, tensor.elementType, inputShapes.back(),
          ndn::span<const std::uint8_t>(inputBuffers.back().data(), inputBuffers.back().size())});
      }
    }
  }

  if (binding) {
    binding->validateInputs(observedInputs, actualCpuControls, effectiveContext);
    if (resetResidentState) m_impl->eraseSessionStateLocked(effectiveContext.sessionId);
  }

  const auto& outputNames = m_impl->resolvedOutputNames;

  if (logBackendTiming) {
    std::ostringstream record;
    record << "NDNSF_DI_NATIVE_OUTPUT_CONTRACT"
           << " role=" << m_spec.role
           << " outputs=";
    for (std::size_t index = 0; index < outputNames.size(); ++index) {
      if (index != 0) record << ',';
      const auto alias = metadataValue(
        m_spec,
        {"outputAlias." + outputNames[index],
         "output_alias." + outputNames[index]});
      record << outputNames[index] << "->" << (alias.empty() ? "<identity>" : alias);
    }
    logRuntimeInfo(record.str());
  }

  const auto runStart = sampleLogTime();
  // Sample one provider profile per execution epoch. Session-level profiling
  // only captured the first qualifying run because EndProfiling is terminal;
  // run-scoped profiling lets later epochs keep extending the C5 audit.
  const bool captureRequestProfile =
    !runnerMetadataBool(m_spec, {"profileAfterRequest"}) ||
    (!ctx.requestId.empty() && ctx.attemptEpoch != 0) ||
    (!m_impl->sharedSession->graphMetadata.hostMetadataNodes.empty() &&
     m_evidence && m_evidence->warmupCompleted);
  const bool sampleProviderProfile = m_impl->profilingEnabled && captureRequestProfile &&
    m_evidence && kind == InvocationKind::REQUEST;
  std::string profileCapturePrefix;
  std::vector<std::string> profileCapturesBefore;
  Ort::RunOptions runOptions(nullptr);
  if (sampleProviderProfile) {
    ++m_impl->profileSampleCount;
    profileCapturePrefix = runnerMetadataValue(
      m_spec, {"providerProfilePrefix", "provider_profile_prefix"}) +
      "-sample-" + std::to_string(m_impl->profileSampleCount) +
      "-epoch-" + std::to_string(effectiveContext.inferenceEpoch);
    profileCapturesBefore = listProviderProfileCaptures(profileCapturePrefix);
    runOptions = Ort::RunOptions{};
    runOptions.EnableProfiling(profileCapturePrefix.c_str());
  }
  std::vector<Ort::Value> outputs;
  std::optional<Ort::IoBinding> ioBinding;
  std::size_t deviceStateOutputsBound = 0;
  auto* outputObserver = dynamic_cast<OnnxOutputTensorObserver*>(m_impl->stateObserver.get());
  const bool exportPrefillLastLogits = deviceResidentState && !outputObserver &&
    effectiveContext.streamingStateExecution && effectiveContext.inferenceEpoch == 0 &&
    !m_spec.onnxLastSequenceRowOutput.empty();
  const bool logRunPhase = collectBackendTiming && isRuntimeEvidenceEnabled();
  std::string phaseAttempt;
  std::vector<std::pair<std::string, std::string>> phaseFields;
  if (logRunPhase) {
    phaseAttempt = effectiveContext.attemptEpoch == 0
      ? std::string("request") : std::to_string(effectiveContext.attemptEpoch);
    phaseFields = {
      {"executionRole", m_spec.role},
      {"providerBootId", effectiveContext.providerBootId.empty() ?
                           std::string("none") : effectiveContext.providerBootId},
      {"sessionId", effectiveContext.sessionId},
      {"inferenceEpoch", std::to_string(effectiveContext.inferenceEpoch)},
    };
  }
  const auto traceRunPhase = [&](const char* phase) {
    if (logRunPhase) {
      logRuntimePhase("di-provider", phase, effectiveContext.requestId, phaseAttempt, phaseFields);
    }
  };
  if (residentState) {
    ioBinding.emplace(m_impl->session);
    for (const auto& name : inputNames) {
      const auto deviceInput = boundDeviceInputs.find(name);
      if (deviceInput != boundDeviceInputs.end()) {
        ioBinding->BindInput(name.c_str(), *deviceInput->second);
        continue;
      }
      const auto hostInput = boundHostInputs.find(name);
      if (hostInput != boundHostInputs.end()) {
        ioBinding->BindInput(name.c_str(), *hostInput->second);
        continue;
      }
      const auto cpuInput = cpuInputIndexes.find(name);
      if (cpuInput == cpuInputIndexes.end()) {
        throw std::runtime_error("missing prepared ONNX Runtime input: " + name);
      }
      ioBinding->BindInput(name.c_str(), inputValues[cpuInput->second]);
    }
    for (std::size_t outIdx = 0; outIdx < outputNames.size(); ++outIdx) {
      const auto& name = outputNames[outIdx];
      const bool stateOutput = m_impl->outputIsState[outIdx];
      if (stateOutput && deviceResidentState) {
        // Let ORT allocate state outputs on CUDA.  The resulting Ort::Value is
        // retained in the session map and rebound on the next epoch.
        ioBinding->BindOutput(name.c_str(), m_impl->cudaMemoryInfo->GetConst());
        ++deviceStateOutputsBound;
      }
      else if (!stateOutput && exportPrefillLastLogits &&
               name == m_spec.onnxLastSequenceRowOutput) {
        ioBinding->BindOutput(name.c_str(), m_impl->cudaMemoryInfo->GetConst());
      }
      else {
        ioBinding->BindOutput(name.c_str(), memoryInfo.GetConst());
      }
    }
    traceRunPhase("ortRunBegin");
    {
      NativeWorkScope backendWork(ctx.workStatistics, "onnx-run-envelope", NativeWorkKind::BACKEND);
      ScopedBackendExecutionTiming timing(
        m_impl->runtimeMetrics, effectiveContext, collectBackendTiming);
      runBackend([&] { m_impl->session.Run(runOptions, *ioBinding); });
      // The engine interval ends only when device outputs are ready. Leaving
      // synchronization outside it misattributes inference wait to DI work.
      {
        NativeWorkScope syncWork(ctx.workStatistics, "onnx-output-sync",
                                 NativeWorkKind::BACKEND);
        ioBinding->SynchronizeOutputs();
      }
      timing.complete();
    }
    traceRunPhase("ortRunEnd");
    outputs = ioBinding->GetOutputValues();
  }
  else {
    std::vector<const char*> outputNamePtrs;
    outputNamePtrs.reserve(outputNames.size());
    for (const auto& name : outputNames) {
      outputNamePtrs.push_back(name.c_str());
    }
    traceRunPhase("ortRunBegin");
    {
      NativeWorkScope backendWork(ctx.workStatistics, "onnx-run-envelope", NativeWorkKind::BACKEND);
      ScopedBackendExecutionTiming timing(
        m_impl->runtimeMetrics, effectiveContext, collectBackendTiming);
      runBackend([&] {
        outputs = m_impl->session.Run(runOptions, inputNamePtrs.data(), inputValues.data(),
                                      inputValues.size(), outputNamePtrs.data(),
                                      outputNamePtrs.size());
      });
      timing.complete();
    }
    traceRunPhase("ortRunEnd");
  }
  const auto runDone = sampleLogTime();
  if (sampleProviderProfile) {
    // A rejected or unreadable capture must not let a later call execute again
    // without a usable admission record.
    m_impl->profilingFailed = true;
    const std::string profilePath =
      findProviderProfileCapture(profileCapturePrefix, profileCapturesBefore);
    std::set<std::string> declaredCpuOps;
    {
      std::string remaining = runnerMetadataValue(
        m_spec, {"declaredCpuOps", "declared_cpu_ops"});
      std::size_t begin = 0;
      while (begin <= remaining.size()) {
        const auto end = remaining.find(',', begin);
        const auto token = remaining.substr(
          begin, end == std::string::npos ? std::string::npos : end - begin);
        if (!token.empty()) declaredCpuOps.insert(token);
        if (end == std::string::npos) break;
        begin = end + 1;
      }
    }
    applyOnnxRuntimeProviderProfile(
      *m_evidence,
      profilePath,
      m_spec.role,
      m_impl->selection.usedCpuFallback,
      m_evidence->gpuUuid,
      m_impl->sharedSession->graphMetadata.hostMetadataNodes,
      m_impl->sharedSession->graphMetadata.modelNodes,
      m_impl->sharedSession->graphMetadata.optionalModelNodes,
      m_impl->sharedSession->graphMetadata.modelNodeAliases,
      {effectiveContext.inferenceEpoch, ctx.requestId, ctx.attemptEpoch},
      declaredCpuOps, m_impl->sharedSession->graphMetadata.hostExchangeNodes);
    m_evidence->profileRequestId = ctx.requestId;
    m_evidence->profileAttemptEpoch = ctx.attemptEpoch;
    m_impl->profilingFailed = false;
  }
  const auto executionDelayMs = metadataDoubleValue(
    m_spec,
    {"executionDelayMs", "execution_delay_ms", "roleExecutionDelayMs",
     "role_execution_delay_ms"});
  if (executionDelayMs > 0.0) {
    NativeWorkScope delayWork(ctx.workStatistics, "onnx-configured-delay", NativeWorkKind::WAIT);
    std::this_thread::sleep_for(
      std::chrono::duration<double, std::milli>(executionDelayMs));
  }
  const auto delayDone = sampleLogTime();

  if (binding || modelProbe) {
    if (outputs.size() != outputNames.size())
      throw std::invalid_argument("AUTOMATIC_EXECUTION_OUTPUT_SET");
    std::vector<AutomaticOnnxTensorObservation> observedOutputs;
    observedOutputs.reserve(outputs.size());
    for (std::size_t index = 0; index < outputs.size(); ++index)
      observedOutputs.push_back(observeOrtTensor(outputNames[index], outputs[index]));
    if (binding)
      binding->validateOutputs(observedOutputs, effectiveContext);
    else
      m_impl->sharedSession->automaticSource->validateModelProbeOutputs(
        modelProbe->envelope, observedOutputs, automaticModelControl());
  }

  NativeWorkScope outputWork(ctx.workStatistics, "onnx-output-convert", NativeWorkKind::LOCAL);
  // Host buffers (including completed device downloads) and passthrough
  // tensors can be moved into the local result without moving their bytes.
  const bool allowLocal = effectiveContext.preferLocalTensorOutputs &&
    !deviceResidentState && !effectiveContext.streamingStateExecution;
  struct LocalOutputOwner
  {
    std::vector<std::vector<std::uint8_t>> hostBuffers;
    std::vector<NamedTensor> auxiliary;
  };
  std::vector<NamedTensorView> namedOutputs;
  namedOutputs.reserve(outputs.size());
  std::vector<NamedTensor> auxiliaryOutputs;
  const auto appendOwnedOutput = [&] (NamedTensor tensor) {
    auxiliaryOutputs.push_back(std::move(tensor));
    const auto& owned = auxiliaryOutputs.back();
    namedOutputs.push_back({owned.name, owned.elementType, owned.shape,
      ndn::span<const std::uint8_t>(owned.payload.data(), owned.payload.size())});
  };
  std::vector<std::vector<std::uint8_t>> outputHostBuffers;
  outputHostBuffers.reserve(outputs.size());
  const bool relayoutState = residentState && binding && binding->envelope().maxNewTokens != 0 &&
    binding->requiresStateFeedbackNormalization();
  std::optional<CudaRuntimeApi> feedbackCuda;
  std::optional<ScopedFeedbackCudaDevice> feedbackDevice;
  std::map<std::string, Ort::Value> feedbackCandidate;
  std::map<std::string, NamedTensor> feedbackRawCopies;
  std::optional<NativeOpaqueStateHandleV1> feedbackHandle;
  if (relayoutState) {
    NativeWorkScope feedbackWork(ctx.workStatistics, "onnx-state-feedback-relayout",
                                  NativeWorkKind::LOCAL);
    if (deviceResidentState) {
      feedbackCuda.emplace();
      const auto deviceId = std::stoi(m_impl->selection.deviceId);
      feedbackDevice.emplace(*feedbackCuda, deviceId);
      if (!m_impl->feedbackAllocator) {
        Ort::MemoryInfo deviceInfo("Cuda", OrtAllocatorType::OrtDeviceAllocator,
                                    deviceId, OrtMemTypeDefault);
        m_impl->feedbackAllocator.emplace(m_impl->session, deviceInfo);
      }
    }
    std::vector<NamedTensorView> rawState;
    rawState.reserve(m_impl->statefulIo->stateOutputNames.size());
    for (const auto& name : m_impl->statefulIo->stateOutputNames) {
      if (effectiveContext.executionGuard) effectiveContext.executionGuard();
      const auto found = std::find(outputNames.begin(), outputNames.end(), name);
      if (found == outputNames.end())
        throw std::invalid_argument("AUTOMATIC_STATE_FEEDBACK_OUTPUT_MISSING");
      const auto index = static_cast<std::size_t>(found - outputNames.begin());
      const auto& value = outputs.at(index);
      const auto info = value.GetTensorTypeAndShapeInfo();
      const auto type = fromOnnxElementType(info.GetElementType());
      const auto bytes = info.GetElementCount() * tensorElementByteSize(type);
      const auto* data = static_cast<const std::uint8_t*>(value.GetTensorRawData());
      if (value.GetTensorMemoryInfo().GetDeviceType() != OrtMemoryInfoDeviceType_CPU) {
        NamedTensor host{name, type, info.GetShape(), std::vector<std::uint8_t>(bytes)};
        copyOrtTensorToHost(value, host.payload.data(), host.payload.size());
        m_impl->runtimeMetrics.stateDeviceToHostBytes += bytes;
        const auto stored = feedbackRawCopies.emplace(name, std::move(host));
        data = stored.first->second.payload.data();
      }
      rawState.push_back({name, type, info.GetShape(),
        ndn::span<const std::uint8_t>(data, bytes)});
    }
    std::vector<NamedTensorView> predecessors;
    for (const auto& state : binding->generation().states) {
      if (state.update != AutomaticAttentionState::Update::APPEND_DELTA) continue;
      const auto name = state.input.substr(6);
      const Ort::Value* value = nullptr;
      if (boundDeviceInputs.count(name)) value = boundDeviceInputs.at(name);
      else if (boundHostInputs.count(name)) value = boundHostInputs.at(name);
      else if (cpuInputIndexes.count(name)) value = &inputValues.at(cpuInputIndexes.at(name));
      if (!value) throw std::invalid_argument("AUTOMATIC_STATE_PREDECESSOR_REQUIRED");
      const auto info = value->GetTensorTypeAndShapeInfo();
      const auto type = fromOnnxElementType(info.GetElementType());
      const auto bytes = tensorStorageByteSize(type, info.GetShape());
      const auto* data = static_cast<const std::uint8_t*>(value->GetTensorRawData());
      if (value->GetTensorMemoryInfo().GetDeviceType() != OrtMemoryInfoDeviceType_CPU) {
        NamedTensor host{name, type, info.GetShape(), std::vector<std::uint8_t>(bytes)};
        copyOrtTensorToHost(*value, host.payload.data(), host.payload.size());
        m_impl->runtimeMetrics.stateDeviceToHostBytes += bytes;
        const auto stored = feedbackRawCopies.emplace(name, std::move(host));
        data = stored.first->second.payload.data();
      }
      predecessors.push_back({name, type, info.GetShape(),
        ndn::span<const std::uint8_t>(data, bytes)});
    }
    // Invocation and actual inputs/outputs were admitted above. Borrow the exact
    // bound prefix, including resident state, rather than reselecting ctx inputs.
    const auto normalized = binding->normalizeStateFeedback(rawState, effectiveContext, predecessors);
    Ort::AllocatorWithDefaultOptions allocator;
    for (const auto& tensor : normalized) {
      if (effectiveContext.executionGuard) effectiveContext.executionGuard();
      Ort::Value value = deviceResidentState ?
        Ort::Value::CreateTensor(*m_impl->feedbackAllocator, tensor.shape.data(), tensor.shape.size(),
                                toOnnxElementType(tensor.elementType)) :
        Ort::Value::CreateTensor(allocator, tensor.shape.data(), tensor.shape.size(),
                                toOnnxElementType(tensor.elementType));
      if (!tensor.payload.empty()) {
        if (deviceResidentState) {
          if (feedbackCuda->memcpy(value.GetTensorMutableRawData(), tensor.payload.data(),
                                   tensor.payload.size(), cudaMemcpyHostToDevice) != 0)
            throw std::runtime_error("CUDA state feedback upload failed");
          m_impl->runtimeMetrics.stateHostToDeviceBytes += tensor.payload.size();
        }
        else {
          std::memcpy(value.GetTensorMutableRawData(), tensor.payload.data(), tensor.payload.size());
        }
      }
      feedbackCandidate.emplace(tensor.name, std::move(value));
    }
  }
  std::uint64_t borrowedOutputBytes = 0;
  // A factory-level observer also sees stateless children; only an admitted stateful
  // contract owns KV to observe. A stateful child that omits its state still fails below.
  const bool observeState = m_impl->statefulIo && m_impl->stateObserver &&
    m_impl->stateObserver->wants(effectiveContext);
  const auto* completeObserver = observeState
    ? dynamic_cast<const OnnxCompleteKvStateObserver*>(m_impl->stateObserver.get()) : nullptr;
  const bool completeSmallState = completeObserver &&
    completeObserver->wantsCompleteSmallState(effectiveContext);
  const auto outputNameFor = [&](std::size_t index) {
    auto name = metadataValue(m_spec,
      {"outputAlias." + outputNames[index], "output_alias." + outputNames[index]});
    return name.empty() ? outputNames[index] : name;
  };
  std::vector<OnnxKvStateSample> stateSamples;
  for (std::size_t i = 0; i < outputs.size(); ++i) {
    auto& value = outputs[i];
    if (!value.IsTensor()) {
      throw std::runtime_error("ONNX Runtime output is not a tensor");
    }
    auto tensorInfo = value.GetTensorTypeAndShapeInfo();
    const auto elementType = fromOnnxElementType(tensorInfo.GetElementType());
    const auto count = tensorInfo.GetElementCount();
    const auto elementBytes = tensorElementByteSize(elementType);
    const auto outputBytes = count * elementBytes;
    const bool stateOutput = residentState &&
      std::find(m_impl->statefulIo->stateOutputNames.begin(),
                m_impl->statefulIo->stateOutputNames.end(), outputNames[i]) !=
        m_impl->statefulIo->stateOutputNames.end();
    const auto stagedBefore = outputHostBuffers.size();
    const void* hostData = value.GetTensorRawData();
    auto exportedBytes = outputBytes;
    std::vector<std::int64_t> shape;
    std::string outputName;
    bool observeOutput = false;
    if (stateOutput) {
      NativeWorkScope stateWork(ctx.workStatistics, "onnx-output-state",
                                NativeWorkKind::UNCLASSIFIED);
      // The next epoch asks for the corresponding *_in tensor.  Store the
      // device allocation under that successor input name; retaining it under
      // *_out makes every lookup miss and silently reintroduces a host upload.
      const auto successorInput =
        m_impl->statefulIo->stateInputForOutput(outputNames[i]);
      if (observeState) {
        if (stateSamples.size() >= 256)
          throw std::runtime_error("qualification KV component bound exceeded");
        NativeWorkScope sampleWork(ctx.workStatistics, "onnx-kv-sample", NativeWorkKind::LOCAL);
        stateSamples.push_back(sampleKvState(relayoutState ? feedbackCandidate.at(successorInput) :
                                              value, successorInput, completeSmallState));
      }
      if (relayoutState) {
        if (effectiveContext.streamingStateExecution) continue;
        const auto host = feedbackRawCopies.find(outputNames[i]);
        if (host != feedbackRawCopies.end()) hostData = host->second.payload.data();
      }
      else {
        auto& stateBySession = deviceResidentState
          ? m_impl->deviceStateBySession[effectiveContext.sessionId]
          : m_impl->hostStateBySession[effectiveContext.sessionId];
        stateBySession.insert_or_assign(successorInput, std::move(value));
        if (effectiveContext.streamingStateExecution) {
          // Keep the complete state resident between token epochs.
          continue;
        }
        outputHostBuffers.emplace_back(
          count * tensorElementByteSize(elementType), 0);
        copyOrtTensorToHost(
          stateBySession.at(successorInput), outputHostBuffers.back().data(),
          outputHostBuffers.back().size());
        if (deviceResidentState)
          m_impl->runtimeMetrics.stateDeviceToHostBytes += outputBytes;
        hostData = outputHostBuffers.back().data();
      }
    }
    else {
      outputName = outputNameFor(i);
      observeOutput = outputObserver && outputObserver->wantsOutput(effectiveContext, outputName);
      const auto deviceType = value.GetTensorMemoryInfo().GetDeviceType();
      if (deviceType != OrtMemoryInfoDeviceType_CPU) {
        NativeWorkScope copyWork(ctx.workStatistics, "onnx-output-device-copy",
                                 NativeWorkKind::UNCLASSIFIED);
        std::size_t offset = 0;
        if (exportPrefillLastLogits && deviceType == OrtMemoryInfoDeviceType_GPU &&
            outputNames[i] == m_spec.onnxLastSequenceRowOutput &&
            (elementType == TensorElementType::Float32 ||
             elementType == TensorElementType::Float16)) {
          shape = tensorInfo.GetShape();
          if (shape.size() == 3 && shape[0] == 1 && shape[1] > 1 && shape[2] > 0) {
            const auto sequence = static_cast<std::uint64_t>(shape[1]);
            if (count > std::numeric_limits<std::size_t>::max() / elementBytes ||
                count % sequence != 0 || count / sequence != static_cast<std::uint64_t>(shape[2]))
              throw std::runtime_error("ONNX terminal logits extent does not match its shape");
            exportedBytes = outputBytes / static_cast<std::size_t>(sequence);
            offset = outputBytes - exportedBytes;
            shape[1] = 1;
          }
        }
        outputHostBuffers.emplace_back(exportedBytes, 0);
        copyOrtTensorToHost(value, outputHostBuffers.back().data(), exportedBytes, offset);
        hostData = outputHostBuffers.back().data();
      }
      m_impl->runtimeMetrics.activationOutputBytes += exportedBytes;
      if (deviceResidentState) {
        m_impl->runtimeMetrics.activationDeviceToHostBytes += exportedBytes;
      }
    }
    const auto* data = static_cast<const std::uint8_t*>(hostData);
    NamedTensorView tensor;
    tensor.name = stateOutput ? outputNameFor(i) : std::move(outputName);
    if (observeOutput) {
      // The logits head may have no state inputs of its own. Query the shared
      // probe directly so it uses the same sampling policy on every child.
      const auto* probe = dynamic_cast<const OnnxCompleteKvStateObserver*>(outputObserver);
      const bool complete = !probe || probe->wantsCompleteSmallState(effectiveContext);
      outputObserver->recordOutput(effectiveContext, sampleKvState(value, tensor.name, complete));
    }
    tensor.elementType = elementType;
    tensor.shape = shape.empty() ? tensorInfo.GetShape() : std::move(shape);
    tensor.payload = ndn::span<const std::uint8_t>(data, exportedBytes);
    validateNamedTensorView(tensor);
    // Snapshot only borrowed ORT or state storage. A completed download
    // already has independent storage in the returned owner.
    if (allowLocal && exportedBytes != 0 && stagedBefore == outputHostBuffers.size()) {
      outputHostBuffers.emplace_back(data, data + exportedBytes);
      tensor.payload = {outputHostBuffers.back().data(), exportedBytes};
    }
    borrowedOutputBytes += tensor.payload.size();
    namedOutputs.push_back(std::move(tensor));
  }
  if (observeState) {
    if (stateSamples.empty())
      throw std::runtime_error("qualification requires resident KV state outputs");
    NativeWorkScope sampleWork(ctx.workStatistics, "onnx-kv-sample", NativeWorkKind::LOCAL);
    m_impl->stateObserver->record(effectiveContext, std::move(stateSamples));
  }
  const auto legacyPassthrough = automaticIo ? std::vector<std::string>{} : metadataNames(
    m_spec, {"passthroughTensors", "passthrough_tensors"});
  const auto& passthrough = automaticIo ? automaticIo->passthroughTensors : legacyPassthrough;
  for (const auto& name : passthrough) {
    const auto duplicate = std::find_if(
      namedOutputs.begin(), namedOutputs.end(), [&name] (const NamedTensorView& tensor) {
        return tensor.name == name;
      });
    if (duplicate == namedOutputs.end()) {
      try {
        appendOwnedOutput(passthroughTensorFor(effectiveContext, name));
      }
      catch (const std::out_of_range&) {
        const auto causal = causalPositionInputs.find(name);
        if (causal == causalPositionInputs.end())
          throw;
        appendOwnedOutput(tensorForInput(causal->second, name, {}));
      }
    }
  }

  std::uint64_t auxiliaryBytes = 0;
  if (ctx.workStatistics) {
    for (const auto& tensor : auxiliaryOutputs) auxiliaryBytes += tensor.payload.size();
  }
  std::map<std::string, TensorBundle> result;
  const bool localOutputs = allowLocal && !namedOutputs.empty();
  // A local value is always one named bundle, so a spec that asks for a bundle gets one either
  // way; only the representation differs. That is why the bundle request must not override the
  // preference -- it did, and the local path was unreachable through the parent runner even
  // though every reader understood it.
  const bool forceEncodedOutput = localOutputs ? false :
    (automaticIo.has_value() || effectiveContext.streamingStateExecution ||
     !metadataValue(m_spec, {"output_tensor", "outputTensor", "forceOutputBundle",
                             "force_output_bundle"}).empty() ||
     metadataValue(m_spec, {"final", "is_final"}) == "true");
  if (localOutputs && !forceEncodedOutput) {
    const auto localScope = [&] (const std::string& single) {
      return namedOutputs.size() == 1 ? outputScopeFor(m_spec, single, 0)
                                      : metadataValue(m_spec,
                                          {"outputBundleScope", "output_bundle_scope",
                                           "outputScope", "output_scope"});
    };
    TensorBundle bundle;
    bundle.name = namedOutputs.size() == 1 ? namedOutputs.front().name
                                           : std::string("onnx-output-bundle");
    auto local = std::make_shared<LocalTensorBundle>();
    local->tensors = namedOutputs;
    local->owner = std::make_shared<LocalOutputOwner>(
      LocalOutputOwner{std::move(outputHostBuffers), std::move(auxiliaryOutputs)});
    bundle.localTensors = std::move(local);
    // The wire size is what this value would cost if it crossed a boundary, so a budget that
    // reads it plans for the real object rather than for zero.
    std::vector<TensorBundleEncodingMember> members;
    members.reserve(namedOutputs.size());
    for (const auto& tensor : namedOutputs) {
      TensorBundleEncodingMember member;
      member.nameBytes = tensor.name.size();
      member.rank = tensor.shape.size();
      member.payloadBytes = tensor.payload.size();
      members.push_back(member);
    }
    bundle.expectedBytes = tensorBundleEncodedSize(members);
    auto scope = localScope(bundle.name);
    if (scope.empty()) scope = "onnx-output-bundle";
    result.emplace(std::move(scope), std::move(bundle));
  }
  else if (namedOutputs.size() == 1 && !forceEncodedOutput) {
    const auto scope = outputScopeFor(m_spec, namedOutputs.front().name, 0);
    TensorBundle bundle;
    bundle.name = namedOutputs.front().name;
    const auto payload = namedOutputs.front().payload;
    if (!outputHostBuffers.empty() && payload.data() == outputHostBuffers.back().data() &&
        payload.size() == outputHostBuffers.back().size()) {
      bundle.payload = std::move(outputHostBuffers.back());
    }
    else if (!payload.empty()) {
      bundle.payload.assign(payload.begin(), payload.end());
    }
    bundle.expectedBytes = bundle.payload.size();
    result.emplace(scope, std::move(bundle));
  }
  else {
    const auto padBytes = metadataSizeValue(
      m_spec,
      {"outputBundlePadBytes", "output_bundle_pad_bytes", "padOutputBytes",
       "pad_output_bytes"});
    if (padBytes > 0) {
      NamedTensor padding;
      padding.name = metadataValue(
        m_spec,
        {"outputBundlePadTensor", "output_bundle_pad_tensor",
         "padTensorName", "pad_tensor_name"});
      if (padding.name.empty()) {
        padding.name = "__ndnsf_padding";
      }
      padding.elementType = TensorElementType::Float32;
      padding.shape = {static_cast<std::int64_t>((padBytes + sizeof(float) - 1) /
                                                 sizeof(float))};
      padding.payload.assign(padding.shape.front() * sizeof(float), 0);
      appendOwnedOutput(std::move(padding));
    }
    NativeWorkScope packWork(ctx.workStatistics, "onnx-output-bundle-encode",
                             NativeWorkKind::LOCAL);
    TensorBundle bundle = makeEncodedTensorBundleViews("onnx-output-bundle", namedOutputs);
    packWork.finish();
    const auto bundleScope = metadataValue(
      m_spec,
      {"outputBundleScope", "output_bundle_scope", "outputScope", "output_scope"});
    result.emplace(bundleScope.empty() ? "onnx-output-bundle" : bundleScope,
                   std::move(bundle));
  }
  if (residentState && effectiveContext.streamingStateExecution) {
    // The Provider decode-state transaction still needs an exact predecessor
    // record, but the complete resident allocation must not cross the
    // host/NDN boundary. Return only a small opaque handle; the next epoch
    // ignores its bytes and rebinds the retained Ort::Value from the request
    // state map. Conversation promotion separately moves the typed state into
    // the adapter-owned conversation cache.
    NativeOpaqueStateHandleV1 stateHandle;
    stateHandle.providerIdentity = runnerMetadataValue(
      m_spec,
      {"providerIdentity", "provider_identity", "evidence.providerName",
       "providerName", "provider_name"});
    stateHandle.providerBootId = runnerMetadataValue(
      m_spec,
      {"providerBootId", "provider_boot_id", "evidence.providerBootId"});
    stateHandle.sessionId = effectiveContext.sessionId;
    stateHandle.role = effectiveContext.role.empty() ? m_spec.role : effectiveContext.role;
    stateHandle.token = std::string(deviceResidentState
      ? "ndnsf-device-state-v1:" : "ndnsf-resident-state-v1:") +
      effectiveContext.sessionId + ":" + stateHandle.role + ":" +
      std::to_string(effectiveContext.inferenceEpoch);
    stateHandle.stateInferenceEpoch = effectiveContext.inferenceEpoch;
    stateHandle.validate();
    if (relayoutState) feedbackHandle = stateHandle;
    else m_impl->stateHandleBySession[effectiveContext.sessionId] = stateHandle;

    std::vector<NamedTensor> handles;
    handles.reserve(m_impl->statefulIo->stateOutputNames.size());
    for (const auto& outputName : m_impl->statefulIo->stateOutputNames) {
      const auto successorInput =
        m_impl->statefulIo->stateInputForOutput(outputName);
      const auto handle = stateHandle.token + ":" + successorInput;
      handles.push_back(NamedTensor{
        outputName, TensorElementType::UInt8,
        {static_cast<std::int64_t>(handle.size())},
        std::vector<std::uint8_t>(handle.begin(), handle.end())});
      m_impl->runtimeMetrics.controlBytes += handle.size();
    }
    result.emplace(
      "__ndnsf_provider_decode_state",
      makeEncodedTensorBundle("__ndnsf_provider_decode_state", std::move(handles)));
  }
  const auto kvOutputNames = automaticIo ? std::vector<std::string>{} : metadataNames(
    m_spec, {"kvOutputTensors", "kv_output_tensors"});
  if (!kvOutputNames.empty()) {
    auto kvTensors = selectTensorViews(namedOutputs, kvOutputNames);
    const auto kvScope = metadataValue(
      m_spec, {"kvOutputScope", "kv_output_scope"});
    result.emplace(
      kvScope.empty() ? "kv-state" : kvScope,
      makeEncodedTensorBundleViews("kv-state", kvTensors));
  }
  outputWork.finish();
  if (ctx.workStatistics) {
    std::uint64_t finalBytes = 0;
    for (const auto& output : result) finalBytes += output.second.payload.size();
    ctx.workStatistics->addCount("onnx.outputBorrowedPayloadBytes", borrowedOutputBytes);
    ctx.workStatistics->addCount("onnx.outputOrtIntermediateCopyBytes", 0);
    ctx.workStatistics->addCount("onnx.outputAuxiliaryBytes", auxiliaryBytes);
    ctx.workStatistics->addCount("onnx.outputFinalBytes", finalBytes);
  }
  {
    // Ort input wrappers must release borrowed context buffers before host
    // cleanup. Their destruction may call the backend allocator.
    NativeWorkScope inputRelease(ctx.workStatistics, "onnx-input-release",
                                 NativeWorkKind::UNCLASSIFIED);
    ioBinding.reset();
    inputValues.clear();
  }
  {
    NativeWorkScope hostCleanup(ctx.workStatistics, "onnx-host-cleanup", NativeWorkKind::LOCAL);
    std::vector<NamedTensorView>{}.swap(namedOutputs);
    std::vector<NamedTensor>{}.swap(auxiliaryOutputs);
    std::vector<std::vector<std::uint8_t>>{}.swap(outputHostBuffers);
    std::vector<std::vector<std::uint8_t>>{}.swap(inputBuffers);
    redistributedContext.reset();
  }
  if (logBackendTiming) {
    const auto packageDone = sampleLogTime();
    std::ostringstream record;
    record << std::fixed << std::setprecision(3)
           << "NDNSF_DI_ONNX_TIMING"
           << " session=" << ctx.sessionId
           << " role=" << ctx.role
           << " collect_ms=" << elapsedMs(collectStart, runStart)
           << " session_ms=0"
           << " run_ms=" << elapsedMs(runStart, runDone)
           << " delay_ms=" << elapsedMs(runDone, delayDone)
           << " publish_ms=" << elapsedMs(delayDone, packageDone)
           << " session_cache=hit"
           << " state_io_binding=" << (deviceResidentState ? "cuda" : "host")
           << " state_device_inputs=" << boundDeviceInputs.size()
           << " state_device_outputs=" << deviceStateOutputsBound
           << " state_d2h_bytes=" << m_impl->runtimeMetrics.stateDeviceToHostBytes
           << " state_h2d_bytes=" << m_impl->runtimeMetrics.stateHostToDeviceBytes
           << " activation_input_bytes=" << m_impl->runtimeMetrics.activationInputBytes
           << " activation_output_bytes=" << m_impl->runtimeMetrics.activationOutputBytes
           << " activation_h2d_bytes=" << m_impl->runtimeMetrics.activationHostToDeviceBytes
           << " activation_d2h_bytes=" << m_impl->runtimeMetrics.activationDeviceToHostBytes
           << " control_bytes=" << m_impl->runtimeMetrics.controlBytes
           << " state_hits=" << m_impl->runtimeMetrics.stateInputHits
           << " state_misses=" << m_impl->runtimeMetrics.stateInputMisses
           << " state_recomputes=" << m_impl->runtimeMetrics.stateRecomputes
           << " state_releases=" << m_impl->runtimeMetrics.stateReleases;
    logRuntimeEvidence(record.str());
  }
  if (relayoutState) {
    // Allocate every map node before replacing either part of the resident successor.
    // Use ctx here: the redistributed input context has already been released.
    decltype(m_impl->hostStateBySession) stagedState;
    decltype(m_impl->stateHandleBySession) stagedHandle;
    stagedState.emplace(ctx.sessionId, std::move(feedbackCandidate));
    if (feedbackHandle) stagedHandle.emplace(ctx.sessionId, std::move(*feedbackHandle));
    if (feedbackDevice) feedbackDevice->restore();
    if (ctx.executionGuard) ctx.executionGuard();
    auto& resident = deviceResidentState ? m_impl->deviceStateBySession : m_impl->hostStateBySession;
    auto retiredState = resident.extract(ctx.sessionId);
    auto retiredHandle = m_impl->stateHandleBySession.extract(ctx.sessionId);
    resident.insert(stagedState.extract(ctx.sessionId));
    if (!stagedHandle.empty())
      m_impl->stateHandleBySession.insert(stagedHandle.extract(ctx.sessionId));
  }
  return result;
}

std::optional<std::map<std::string, TensorBundle>>
OnnxRuntimeModelRunner::runStreamedImpl(const RoleExecutionContext& ctx)
{
  if (!runnerMetadataBool(m_spec, {"streamingGeneration", "streaming_generation"}) ||
      !ctx.streamEventSink) {
    return std::nullopt;
  }
  if (m_impl->sharedSession->automaticSource || ctx.automaticBinding)
    throw std::invalid_argument("AUTOMATIC_GENERATION_RUNTIME_UNSUPPORTED");

  if (!m_impl->statefulIo) {
    throw std::invalid_argument(
      "streaming ONNX generation requires a declared stateful I/O contract");
  }
  if (ctx.generationLineage) {
    throw std::invalid_argument(
      "authenticated epoch lineage must be driven by NativeEpochCoordinator; "
      "runStreamed() cannot own a coordinator generation loop");
  }

  const auto tokenInputName = runnerMetadataValue(
    m_spec, {"streamTokenInput", "stream_token_input", "tokenInputName"}).empty()
    ? std::string("input_ids")
    : runnerMetadataValue(
        m_spec, {"streamTokenInput", "stream_token_input", "tokenInputName"});
  const auto maxTokens = metadataSizeValue(
    m_spec, {"maxGeneratedTokens", "max_generated_tokens"}, 64);
  if (maxTokens == 0) {
    throw std::invalid_argument("streaming ONNX generation token bound is zero");
  }
  const auto eosText = runnerMetadataValue(
    m_spec, {"eosTokenIds", "eos_token_ids"});
  std::set<std::int64_t> eosIds;
  if (!eosText.empty()) {
    std::stringstream eosStream(eosText);
    std::string item;
    while (std::getline(eosStream, item, ',')) {
      if (!item.empty()) {
        try {
          eosIds.insert(std::stoll(item));
        }
        catch (const std::exception&) {
          throw std::invalid_argument("invalid streaming ONNX EOS token ID: " + item);
        }
      }
    }
  }
  const auto samplingDigest = runnerMetadataValue(
    m_spec, {"samplingDigest", "sampling_digest"});
  if (samplingDigest.empty()) {
    throw std::invalid_argument(
      "streaming ONNX generation requires samplingDigest metadata");
  }
  if (!isSha256Digest(samplingDigest)) {
    throw std::invalid_argument(
      "streaming ONNX generation requires a canonical sha256 samplingDigest");
  }

  RoleExecutionContext epochContext = ctx;
  const bool deviceResidentState =
    m_impl->selection.selectedProvider == "cuda";
  const bool residentState = true;
  struct ResidentStateCleanup
  {
    Impl* impl = nullptr;
    std::string sessionId;

    ~ResidentStateCleanup()
    {
      if (impl == nullptr || sessionId.empty()) {
        return;
      }
      std::lock_guard<std::mutex> lock(impl->executionMutex);
      impl->eraseSessionStateLocked(sessionId);
    }
  } residentStateCleanup{
    residentState ? m_impl.get() : nullptr,
    residentState ? ctx.sessionId : std::string(),
  };
  epochContext.streamingStateExecution = residentState;
  const auto makeZeroState = [this] (const std::string& name) {
    Ort::AllocatorWithDefaultOptions allocator;
    std::size_t inputIndex = 0;
    for (; inputIndex < m_impl->session.GetInputCount(); ++inputIndex) {
      auto allocated = m_impl->session.GetInputNameAllocated(inputIndex, allocator);
      if (name == allocated.get()) {
        break;
      }
    }
    if (inputIndex == m_impl->session.GetInputCount()) {
      throw std::invalid_argument("streaming ONNX state input is not in graph: " + name);
    }
    auto typeInfo = m_impl->session.GetInputTypeInfo(inputIndex);
    auto tensorInfo = typeInfo.GetTensorTypeAndShapeInfo();
    const auto elementType = fromOnnxElementType(tensorInfo.GetElementType());
    std::vector<const char*> symbolicDimensions(tensorInfo.GetDimensionsCount());
    if (!symbolicDimensions.empty()) {
      tensorInfo.GetSymbolicDimensions(symbolicDimensions.data(), symbolicDimensions.size());
    }
    std::vector<std::string> symbolicDimensionNames;
    symbolicDimensionNames.reserve(symbolicDimensions.size());
    for (const auto* symbolic : symbolicDimensions) {
      symbolicDimensionNames.emplace_back(symbolic == nullptr ? "" : symbolic);
    }
    const auto shape = shapeForInput(
      m_spec, name, inputIndex, tensorInfo.GetShape(), true,
      symbolicDimensionNames);
    NamedTensor tensor;
    tensor.name = name;
    tensor.elementType = elementType;
    tensor.shape = shape;
    tensor.payload.assign(
      elementCount(shape) * tensorElementByteSize(elementType), 0);
    return makeEncodedTensorBundle(name, {std::move(tensor)});
  };
  for (const auto& stateInput : m_impl->statefulIo->stateInputNames) {
    if (epochContext.inputsByScope.find(stateInput) == epochContext.inputsByScope.end()) {
      epochContext.inputsByScope.emplace(stateInput, makeZeroState(stateInput));
    }
  }

  std::vector<std::int64_t> generated;
  std::map<std::string, TensorBundle> finalOutputs;
  std::string finishHint = "MAX_TOKENS";
  for (std::size_t tokenEpoch = 1; tokenEpoch <= maxTokens; ++tokenEpoch) {
    // The first iteration is prefill (state epoch 0); each subsequent
    // iteration is a one-token decode that must consume the preceding
    // Provider-owned state epoch.  Keeping this field explicit is what lets
    // the CUDA IoBinding path distinguish a fresh request from a continuation.
    epochContext.inferenceEpoch = tokenEpoch - 1;
    const auto outputs = run(epochContext);
    auto outputBundle = outputs.find("onnx-output-bundle");
    if (outputBundle == outputs.end()) {
      outputBundle = std::find_if(
        outputs.begin(), outputs.end(), [] (const auto& item) {
          return isEncodedTensorBundle(item.second.payload);
        });
    }
    if (outputBundle == outputs.end()) {
      throw std::runtime_error("streaming ONNX runner returned no encoded output bundle");
    }
    const auto tensors = decodeTensorBundle(outputBundle->second.payload);
    const auto& logits = findTensor(tensors, "logits");
    const auto type = logits.elementType;
    if ((type != TensorElementType::Float32 && type != TensorElementType::Float16 &&
         type != TensorElementType::BFLOAT16) || logits.shape.size() < 2) {
      throw std::invalid_argument(
        "streaming ONNX runner requires floating-point logits with a sequence dimension");
    }
    const auto width = tensorElementByteSize(type);
    const auto vocabulary = static_cast<std::size_t>(logits.shape.back());
    if (vocabulary == 0 || vocabulary > logits.payload.size() / width ||
        logits.payload.size() % (vocabulary * width) != 0) {
      throw std::invalid_argument("streaming ONNX logits shape is invalid");
    }
    // Read the last row without requiring the byte-vector payload to be scalar-aligned.
    const auto* row = logits.payload.data() + logits.payload.size() - vocabulary * width;
    const auto readLogit = [row, type, width] (std::size_t index) {
      const auto* bytes = row + index * width;
      if (type == TensorElementType::Float32) {
        float value;
        std::memcpy(&value, bytes, sizeof(value));
        return value;
      }
      std::uint16_t bits;
      std::memcpy(&bits, bytes, sizeof(bits));
      if (type == TensorElementType::Float16)
        return Ort::Float16_t::FromBits(bits).ToFloat();
      return Ort::BFloat16_t::FromBits(bits).ToFloat();
    };
    std::size_t bestIndex = 0;
    auto bestValue = readLogit(0);
    for (std::size_t index = 1; index < vocabulary; ++index) {
      const auto value = readLogit(index);
      if (value > bestValue) {
        bestValue = value;
        bestIndex = index;
      }
    }
    const auto tokenId = static_cast<std::int64_t>(bestIndex);
    generated.push_back(tokenId);

    std::ostringstream prefix;
    for (std::size_t index = 0; index < generated.size(); ++index) {
      if (index != 0) prefix << ',';
      prefix << generated[index];
    }
    ndn::util::Sha256 prefixDigest;
    prefixDigest << prefix.str();
    const bool eos = eosIds.count(tokenId) != 0;
    const bool atMax = tokenEpoch == maxTokens;
    finishHint = eos ? "EOS" : atMax ? "MAX_TOKENS" : "NONE";
    std::ostringstream event;
    event << "{\"schema\":\"GenerationTokenEventV1\","
          << "\"tokenId\":" << tokenId
          << ",\"tokenEpoch\":" << tokenEpoch
          << ",\"cumulativeTokenCount\":" << tokenEpoch
          << ",\"textDelta\":\"\","
          << "\"finishHint\":\"" << finishHint << "\","
          << "\"samplingDigest\":\"" << samplingDigest << "\","
          << "\"acceptedPrefixDigest\":\"sha256:" << prefixDigest.toString()
          << "\"}";
    const auto eventText = event.str();
    if (!ctx.streamEventSink(
          std::vector<std::uint8_t>(eventText.begin(), eventText.end()))) {
      throw std::runtime_error("streaming ONNX event admission was rejected");
    }

    if (eos || atMax) {
      break;
    }

    if (!residentState) {
      for (const auto& stateOutput : m_impl->statefulIo->stateOutputNames) {
        const auto& tensor = findTensor(tensors, stateOutput);
        const auto nextInput = m_impl->statefulIo->stateInputForOutput(stateOutput);
        epochContext.inputsByScope[nextInput] = makeEncodedTensorBundle(
          nextInput,
          {NamedTensor{nextInput, tensor.elementType, tensor.shape, tensor.payload}});
      }
    }
    std::vector<std::uint8_t> tokenBytes(sizeof(tokenId));
    std::memcpy(tokenBytes.data(), &tokenId, sizeof(tokenId));
    epochContext.inputsByScope[tokenInputName] = makeEncodedTensorBundle(
      tokenInputName,
      {NamedTensor{tokenInputName, TensorElementType::Int64, {1, 1},
                   std::move(tokenBytes)}});
  }

  if (residentState) {
    std::lock_guard<std::mutex> stateLock(m_impl->executionMutex);
    const auto deviceFound = m_impl->deviceStateBySession.find(ctx.sessionId);
    const auto hostFound = m_impl->hostStateBySession.find(ctx.sessionId);
    if (deviceFound == m_impl->deviceStateBySession.end() &&
        hostFound == m_impl->hostStateBySession.end()) {
      throw std::runtime_error(
        "streaming ONNX generation completed without resident state");
    }
    const auto& found = deviceResidentState ? deviceFound->second : hostFound->second;
    std::vector<NamedTensor> stateTensors;
    stateTensors.reserve(m_impl->statefulIo->stateOutputNames.size());
    for (const auto& outputName : m_impl->statefulIo->stateOutputNames) {
      const auto inputName = m_impl->statefulIo->stateInputForOutput(outputName);
      const auto state = found.find(inputName);
      if (state == found.end() || !state->second.IsTensor()) {
        throw std::runtime_error(
          "streaming ONNX generation completed without resident state: " +
          inputName);
      }
      const auto info = state->second.GetTensorTypeAndShapeInfo();
      const auto elementType = fromOnnxElementType(info.GetElementType());
      const auto count = info.GetElementCount();
      std::vector<std::uint8_t> host(count * tensorElementByteSize(elementType));
      const auto shape = info.GetShape();
      copyOrtTensorToHost(state->second, host.data(), host.size());
      if (deviceResidentState) {
        m_impl->runtimeMetrics.stateDeviceToHostBytes += host.size();
      }
      stateTensors.push_back(NamedTensor{
        outputName, elementType, shape, std::move(host)});
    }
    finalOutputs.emplace(
      "onnx-state-bundle",
      makeEncodedTensorBundle("onnx-state-bundle", std::move(stateTensors)));
  }

  const auto finalText = [&] {
    std::ostringstream text;
    text << "{\"schema\":\"NDNSF-DI-FINAL-V1\",\"finishHint\":\""
         << finishHint << "\",\"tokenIds\":[";
    for (std::size_t index = 0; index < generated.size(); ++index) {
      if (index != 0) text << ',';
      text << generated[index];
    }
    text << "]}";
    return text.str();
  }();
  const auto finalBytes = std::vector<std::uint8_t>(finalText.begin(), finalText.end());
  finalOutputs.emplace(
    "final-response",
    TensorBundle{"final-response", finalBytes, 1, finalBytes.size()});
  return finalOutputs;
}

void
registerOnnxRuntimeBackend(RegistryNativeModelRunnerFactory& factory)
{
  registerOnnxRuntimeBackend(factory, nullptr);
}

void
registerOnnxRuntimeBackend(
  RegistryNativeModelRunnerFactory& factory,
  std::shared_ptr<OnnxRuntimeSessionCache> sessionCache)
{
  registerOnnxRuntimeBackend(factory, std::move(sessionCache), nullptr);
}

void
registerOnnxRuntimeBackend(
  RegistryNativeModelRunnerFactory& factory,
  std::shared_ptr<OnnxRuntimeSessionCache> sessionCache,
  std::shared_ptr<OnnxKvStateObserver> stateObserver,
  std::function<std::shared_ptr<NativeModelRunner>(
    const NativeModelRunnerSpec&, std::shared_ptr<NativeModelRunner>)> decorate)
{
  registerOnnxRuntimeBackend(factory, std::move(sessionCache), std::move(stateObserver),
                             std::move(decorate), 1);
}

void
registerOnnxRuntimeBackend(
  RegistryNativeModelRunnerFactory& factory,
  std::shared_ptr<OnnxRuntimeSessionCache> sessionCache,
  std::shared_ptr<OnnxKvStateObserver> stateObserver,
  std::function<std::shared_ptr<NativeModelRunner>(
    const NativeModelRunnerSpec&, std::shared_ptr<NativeModelRunner>)> decorate,
  std::uint32_t processCpuThreads)
{
  const auto creator = [sessionCache = std::move(sessionCache),
                        stateObserver = std::move(stateObserver),
                        pool = processCpuThreads == 1 ? nullptr :
                          std::make_shared<OnnxProviderCpuPool>(processCpuThreads),
                        decorate = std::move(decorate)] (
                         const NativeModelRunnerSpec& spec) {
    if (sessionCache) {
      // Keep eviction owner-local and wakeable at the next runner admission;
      // no background thread is needed for the bounded one-slot cache.
      sessionCache->evictIdle();
    }
    auto runner = std::make_shared<OnnxRuntimeModelRunner>(spec, sessionCache, stateObserver, pool);
    if (decorate) return decorate(spec, std::move(runner));
    return std::shared_ptr<NativeModelRunner>(std::move(runner));
  };
  // Explicit CPU/CUDA backend names constrain provider selection. Generic
  // onnxruntime retains the metadata-selected provider and legacy CPU default.
  factory.registerBackend("onnxruntime", creator);
  factory.registerBackend("onnxruntime-cpu", creator);
  factory.registerBackend("onnxruntime-cuda", creator);
}

const std::optional<ExecutionEvidence>&
OnnxRuntimeModelRunner::executionEvidence() const
{
  return m_evidence;
}

std::shared_ptr<const AutomaticOnnxRequestBinding>
OnnxRuntimeModelRunner::validateAutomaticRequestBinding(
  const NativeSelectionProjectionV3& projection, const NativeRequestControl& control) const
{
  control.requireActive();
  if (const auto error = validateNativePreparedRunnerSpec(projection, m_spec))
    throw std::invalid_argument(*error);
  if (!m_impl->sharedSession->automaticSource)
    throw std::invalid_argument("AUTOMATIC_SOURCE_RUNNER_BINDING");
  return AutomaticOnnxRequestBinding::admit(*m_impl->sharedSession->automaticSource,
                                            projection, control);
}

std::vector<NamedTensor>
OnnxRuntimeModelRunner::makeStateFeedback(const std::vector<NamedTensorView>& raw,
                                         const std::vector<std::string>& inputNames,
                                         const std::vector<std::string>& outputNames,
                                         const RoleExecutionContext& ctx) const
{
  if (static_cast<bool>(m_impl->sharedSession->automaticSource) !=
      static_cast<bool>(ctx.automaticBinding))
    throw std::invalid_argument("AUTOMATIC_STATE_FEEDBACK_BINDING_REQUIRED");
  if (!ctx.automaticBinding)
    return NativeModelRunner::makeStateFeedback(raw, inputNames, outputNames, ctx);
  ctx.automaticBinding->requireInvocation(ctx, m_spec,
    m_impl->sharedSession->automaticSource->sourceContract());
  const auto& states = ctx.automaticBinding->generation().states;
  if (inputNames.size() != states.size() || outputNames.size() != states.size() ||
      raw.size() != states.size())
    throw std::invalid_argument("AUTOMATIC_STATE_FEEDBACK_ROLE_SET");
  std::set<std::string> selected;
  for (std::size_t index = 0; index < inputNames.size(); ++index) {
    const auto state = std::find_if(states.begin(), states.end(), [&] (const auto& value) {
      return value.input.substr(6) == inputNames[index] &&
             value.output.substr(6) == outputNames[index];
    });
    if (state == states.end() || raw[index].name != outputNames[index] ||
        !selected.insert(inputNames[index]).second)
      throw std::invalid_argument("AUTOMATIC_STATE_FEEDBACK_ROLE_PAIR");
  }
  std::vector<NamedTensorView> predecessors;
  const bool delta = std::any_of(states.begin(), states.end(), [] (const auto& state) {
    return state.update == AutomaticAttentionState::Update::APPEND_DELTA;
  });
  std::optional<RoleExecutionContext> redistributedContext;
  if (delta && std::any_of(ctx.inputEdgesByScope.begin(), ctx.inputEdgesByScope.end(),
                          [] (const auto& edge) { return !edge.second.redistributions.empty(); })) {
    redistributedContext.emplace(ctx);
    redistributedContext->inputsByScope = applyCertifiedTensorRedistributions(ctx);
  }
  const auto& effectiveContext = redistributedContext ? *redistributedContext : ctx;
  for (const auto& state : states) {
    if (state.update != AutomaticAttentionState::Update::APPEND_DELTA) continue;
    const auto name = state.input.substr(6);
    const auto input = std::find(m_impl->statefulIo->inputNames.begin(),
                                 m_impl->statefulIo->inputNames.end(), name);
    if (input == m_impl->statefulIo->inputNames.end())
      throw std::invalid_argument("AUTOMATIC_STATE_FEEDBACK_ROLE_PAIR");
    const TensorBundle* bundle = nullptr;
    try {
      bundle = &inputBundleFor(effectiveContext, m_spec, name,
        static_cast<std::size_t>(input - m_impl->statefulIo->inputNames.begin()));
    }
    catch (const std::out_of_range&) {
      // Only a proven empty prefix may be absent; the normalizer checks P.
      continue;
    }
    const auto tensors = decodeTensorBundleViews(*bundle, ctx.workStatistics);
    const auto found = std::find_if(tensors.begin(), tensors.end(), [&] (const auto& tensor) {
      return tensor.name == name;
    });
    if (found == tensors.end())
      throw std::invalid_argument("AUTOMATIC_STATE_PREDECESSOR_REQUIRED");
    predecessors.push_back(*found);
  }
  auto normalized = ctx.automaticBinding->normalizeStateFeedback(raw, ctx, predecessors);
  std::vector<NamedTensor> result;
  result.reserve(normalized.size());
  for (const auto& input : inputNames) {
    const auto tensor = std::find_if(normalized.begin(), normalized.end(),
      [&] (const auto& value) { return value.name == input; });
    if (tensor == normalized.end())
      throw std::invalid_argument("AUTOMATIC_STATE_FEEDBACK_ROLE_PAIR");
    result.push_back(std::move(*tensor));
  }
  return result;
}

std::optional<ExecutionEvidence>
OnnxRuntimeModelRunner::executionEvidenceSnapshot() const
{
  std::lock_guard<std::mutex> lock(m_impl->profileMutex);
  return m_evidence;
}

std::optional<NativeRuntimeMetrics>
OnnxRuntimeModelRunner::runtimeMetricsSnapshot() const
{
  std::lock_guard<std::mutex> lock(m_impl->executionMutex);
  return m_impl->runtimeMetrics;
}

bool
OnnxRuntimeModelRunner::supportsOpaqueStateHandles() const
{
  // Both CUDA and CPU retain the predecessor Ort::Value inside the Provider
  // for the duration of a streamed request.  The handle is only an internal
  // epoch/control reference; conversation promotion below moves the actual
  // typed state into the adapter-owned conversation cache.
  return m_impl != nullptr && static_cast<bool>(m_impl->statefulIo);
}

std::optional<NativeOpaqueStateHandleV1>
OnnxRuntimeModelRunner::stateHandleSnapshot(const std::string& sessionId) const
{
  if (!m_impl || sessionId.empty()) {
    return std::nullopt;
  }
  std::lock_guard<std::mutex> lock(m_impl->executionMutex);
  const auto found = m_impl->stateHandleBySession.find(sessionId);
  if (found == m_impl->stateHandleBySession.end()) {
    return std::nullopt;
  }
  return found->second;
}

bool
OnnxRuntimeModelRunner::supportsConversationStateTransfer() const
{
  return m_impl != nullptr && static_cast<bool>(m_impl->statefulIo);
}

namespace {

void
checkPortableOperation(const NativePortableKvLimitsV1& limits)
{
  if (limits.maxPayloadBytes == 0 || limits.maxEncodedBytes < limits.maxPayloadBytes)
    throw std::invalid_argument("portable-kv-invalid-limits");
  if (limits.cancelled && limits.cancelled())
    throw std::runtime_error("portable-kv-cancelled");
}

bool
sameConversationHandle(const NativeConversationStateHandleV1& a,
                       const NativeConversationStateHandleV1& b)
{
  return a.conversationKey == b.conversationKey && a.logicalBytes == b.logicalBytes &&
    a.opaque.providerIdentity == b.opaque.providerIdentity &&
    a.opaque.providerBootId == b.opaque.providerBootId &&
    a.opaque.sessionId == b.opaque.sessionId && a.opaque.role == b.opaque.role &&
    a.opaque.token == b.opaque.token &&
    a.opaque.stateInferenceEpoch == b.opaque.stateInferenceEpoch;
}

void
checkPortableRunnerIdentity(const NativeModelRunnerSpec& spec,
                            const DecodeStateIdentityV1& identity)
{
  identity.validate();
  if (identity.roleName != spec.role ||
      identity.providerIdentity != runnerMetadataValue(spec,
        {"providerIdentity", "provider_identity", "evidence.providerName", "providerName", "provider_name"}) ||
      identity.providerBootId != runnerMetadataValue(spec,
        {"providerBootId", "provider_boot_id", "evidence.providerBootId"}))
    throw std::invalid_argument("portable-kv-runner-identity-mismatch");
}

std::string
portableStateIoDigest(const StatefulOnnxIoContractV1& io)
{
  NativeJson pairs = NativeJson::array();
  for (const auto& output : io.stateOutputNames)
    pairs.push_back(NativeJson{{"input", io.stateInputForOutput(output)}, {"output", output}});
  auto families = io.stateFamilies;
  // An explicit map implementing the legacy pairs has the same semantics.
  const std::vector<std::string> legacy{"attention_kv", "recurrent_state", "convolution_state"};
  if (families.empty() && std::all_of(legacy.begin(), legacy.end(), [&](const auto& family) {
      const auto output = family + "_out";
      return std::find(io.stateOutputNames.begin(), io.stateOutputNames.end(), output) != io.stateOutputNames.end() &&
             io.stateInputForOutput(output) == family + "_in";
    })) families = legacy;
  return nativePlanningDigest(nativeCanonicalJson(NativeJson{
    {"schema", "ndnsf-di-portable-state-io-v1"}, {"version", 1},
    {"inputs", io.stateInputNames}, {"outputs", io.stateOutputNames},
    {"families", families}, {"successors", pairs}}));
}

std::uint64_t
portableTensorBytes(TensorElementType type, const std::vector<std::int64_t>& shape)
{
  if (shape.size() > 16) throw std::invalid_argument("portable-kv-rank-exceeded");
  std::uint64_t count = 1;
  for (const auto dim : shape) {
    if (dim < 0 || dim > (std::int64_t{1} << 31) ||
        (dim != 0 && count > std::numeric_limits<std::uint64_t>::max() / static_cast<std::uint64_t>(dim)))
      throw std::invalid_argument("portable-kv-shape-overflow");
    count *= static_cast<std::uint64_t>(dim);
  }
  const auto width = tensorElementByteSize(type);
  if (count > std::numeric_limits<std::uint64_t>::max() / width)
    throw std::invalid_argument("portable-kv-byte-overflow");
  return count * width;
}

} // namespace

bool
OnnxRuntimeModelRunner::supportsPortableConversationState() const
{
  if (!supportsConversationStateTransfer() || m_impl->statefulIo->stateInputNames.empty()) return false;
  try {
    const auto& io = *m_impl->statefulIo;
    for (const auto& name : io.stateInputNames) {
      const auto input = std::find(io.inputNames.begin(), io.inputNames.end(), name);
      if (input == io.inputNames.end()) return false;
      const auto type = m_impl->session.GetInputTypeInfo(static_cast<std::size_t>(input - io.inputNames.begin()));
      (void)fromOnnxElementType(type.GetTensorTypeAndShapeInfo().GetElementType());
    }
    if (m_impl->selection.selectedProvider == "cpu") return true;
    if (m_impl->selection.selectedProvider == "cuda") return CudaRuntimeApi{}.canSelectDevice();
  }
  catch (...) { }
  return false;
}

NativePortableKvSnapshotV1
OnnxRuntimeModelRunner::exportConversationState(
  const NativeConversationStateHandleV1& state,
  const DecodeStateIdentityV1& committedIdentity,
  const NativePortableKvLimitsV1& limits)
{
  checkPortableOperation(limits);
  state.validate();
  checkPortableRunnerIdentity(m_spec, committedIdentity);
  if (!supportsPortableConversationState()) throw std::runtime_error("portable-kv-unsupported");
  std::lock_guard<std::mutex> lock(m_impl->executionMutex);
  const auto handle = m_impl->stateHandleByConversation.find(state.conversationKey);
  if (handle == m_impl->stateHandleByConversation.end() || !sameConversationHandle(handle->second, state) ||
      state.opaque.providerIdentity != committedIdentity.providerIdentity ||
      state.opaque.providerBootId != committedIdentity.providerBootId ||
      state.opaque.role != committedIdentity.roleName ||
      state.opaque.stateInferenceEpoch != committedIdentity.stateInferenceEpoch)
    throw std::invalid_argument("portable-kv-origin-handle-mismatch");
  const auto device = m_impl->deviceStateByConversation.find(state.conversationKey);
  const auto cpu = m_impl->residentHostStateByConversation.find(state.conversationKey);
  const auto host = m_impl->hostStateByConversation.find(state.conversationKey);
  const unsigned tiers = (device != m_impl->deviceStateByConversation.end()) +
                         (cpu != m_impl->residentHostStateByConversation.end()) +
                         (host != m_impl->hostStateByConversation.end());
  if (tiers != 1) throw std::runtime_error("portable-kv-source-tier-invalid");
  const auto* ortState = device != m_impl->deviceStateByConversation.end() ? &device->second :
                        cpu != m_impl->residentHostStateByConversation.end() ? &cpu->second : nullptr;
  const auto& names = m_impl->statefulIo->stateInputNames;
  if (names.size() > 256) throw std::invalid_argument("portable-kv-component-count-exceeded");
  if ((ortState ? ortState->size() : host->second.size()) != names.size())
    throw std::runtime_error("portable-kv-source-component-set-invalid");
  NativePortableKvSnapshotV1 snapshot;
  snapshot.originIdentity = committedIdentity;
  snapshot.stateIoDigest = portableStateIoDigest(*m_impl->statefulIo);
  // Preflight every component before allocating any tensor payload.
  for (const auto& name : names) {
    checkPortableOperation(limits);
    NativePortableKvComponentV1 component;
    component.inputName = name;
    if (ortState) {
      const auto found = ortState->find(name);
      if (found == ortState->end() || !found->second.IsTensor())
        throw std::runtime_error("portable-kv-source-component-missing");
      const auto info = found->second.GetTensorTypeAndShapeInfo();
      component.elementType = fromOnnxElementType(info.GetElementType());
      component.shape = info.GetShape();
    }
    else {
      const auto found = host->second.find(name);
      if (found == host->second.end()) throw std::runtime_error("portable-kv-source-component-missing");
      component.elementType = found->second.elementType;
      component.shape = found->second.shape;
    }
    component.payloadBytes = portableTensorBytes(component.elementType, component.shape);
    if (!ortState && host->second.at(name).payload.size() != component.payloadBytes)
      throw std::runtime_error("portable-kv-source-byte-mismatch");
    const auto wireBytes = tensorBundleEncodedSize({{name.size(), component.shape.size(), component.payloadBytes}});
    if (component.payloadBytes > limits.maxPayloadBytes - snapshot.logicalBytes ||
        wireBytes > limits.maxEncodedBytes - snapshot.encodedBytes)
      throw std::invalid_argument("portable-kv-budget-exceeded");
    snapshot.logicalBytes += component.payloadBytes;
    snapshot.encodedBytes += wireBytes;
    snapshot.components.push_back(std::move(component));
  }
  if (snapshot.logicalBytes != state.logicalBytes) throw std::runtime_error("portable-kv-source-byte-mismatch");
  for (auto& component : snapshot.components) {
    checkPortableOperation(limits);
    NamedTensor tensor{component.inputName, component.elementType, component.shape, {}};
    tensor.payload.resize(static_cast<std::size_t>(component.payloadBytes));
    if (ortState) {
      if (!tensor.payload.empty()) {
        copyOrtTensorToHost(ortState->at(component.inputName), tensor.payload.data(), tensor.payload.size());
        if (device != m_impl->deviceStateByConversation.end())
          m_impl->runtimeMetrics.stateDeviceToHostBytes += tensor.payload.size();
      }
    }
    else tensor.payload = host->second.at(component.inputName).payload;
    std::vector<NamedTensor> scratch;
    scratch.emplace_back(std::move(tensor));
    component.tensorWire = encodeTensorBundle(scratch);
    component.contentDigest = sha256TensorBytes(component.tensorWire);
  }
  validateNativePortableKvSnapshot(snapshot, limits);
  return snapshot;
}

NativeConversationStateHandleV1
OnnxRuntimeModelRunner::importConversationState(
  const NativePortableKvSnapshotV1& snapshot,
  const DecodeStateIdentityV1& destinationIdentity,
  const std::string& destinationConversationKey,
  const NativePortableKvLimitsV1& limits)
{
  validateNativePortableKvSnapshot(snapshot, limits);
  checkPortableRunnerIdentity(m_spec, destinationIdentity);
  if (!supportsPortableConversationState()) throw std::runtime_error("portable-kv-unsupported");
  if (destinationConversationKey.empty() || !nativePortableKvIdentityCompatible(snapshot.originIdentity, destinationIdentity))
    throw std::invalid_argument("portable-kv-destination-incompatible");
  std::lock_guard<std::mutex> lock(m_impl->executionMutex);
  const auto& io = *m_impl->statefulIo;
  if (snapshot.stateIoDigest != portableStateIoDigest(io) || snapshot.components.size() != io.stateInputNames.size())
    throw std::invalid_argument("portable-kv-state-io-mismatch");
  for (std::size_t i = 0; i < snapshot.components.size(); ++i) {
    checkPortableOperation(limits);
    const auto& component = snapshot.components[i];
    if (component.inputName != io.stateInputNames[i]) throw std::invalid_argument("portable-kv-component-order-mismatch");
    const auto input = std::find(io.inputNames.begin(), io.inputNames.end(), component.inputName);
    if (input == io.inputNames.end()) throw std::invalid_argument("portable-kv-component-input-missing");
    const auto type = m_impl->session.GetInputTypeInfo(static_cast<std::size_t>(input - io.inputNames.begin()));
    const auto info = type.GetTensorTypeAndShapeInfo();
    const auto shape = info.GetShape();
    if (fromOnnxElementType(info.GetElementType()) != component.elementType || shape.size() != component.shape.size())
      throw std::invalid_argument("portable-kv-component-schema-mismatch");
    for (std::size_t axis = 0; axis < shape.size(); ++axis)
      if (shape[axis] >= 0 && shape[axis] != component.shape[axis])
        throw std::invalid_argument("portable-kv-component-shape-mismatch");
  }
  const auto& key = destinationConversationKey;
  const auto& session = destinationIdentity.requestId;
  if (m_impl->deviceStateByConversation.count(key) || m_impl->residentHostStateByConversation.count(key) ||
      m_impl->hostStateByConversation.count(key) || m_impl->externalDeviceAllocationsByConversation.count(key) ||
      m_impl->stateHandleByConversation.count(key) || m_impl->deviceStateBySession.count(session) ||
      m_impl->hostStateBySession.count(session) || m_impl->stateHandleBySession.count(session) ||
      m_impl->conversationBindingBySession.count(session))
    throw std::runtime_error("portable-kv-destination-collision");
  NativeConversationStateHandleV1 result;
  result.opaque.providerIdentity = destinationIdentity.providerIdentity;
  result.opaque.providerBootId = destinationIdentity.providerBootId;
  result.opaque.sessionId = session;
  result.opaque.role = destinationIdentity.roleName;
  result.opaque.stateInferenceEpoch = destinationIdentity.stateInferenceEpoch;
  const bool deviceResident = m_impl->selection.selectedProvider == "cuda";
  static std::atomic<std::uint64_t> importSequence{0};
  result.opaque.token = std::string(deviceResident ? "ndnsf-device-state-v1:" : "ndnsf-resident-state-v1:") +
                        "import:" + std::to_string(cacheIdentity()) + ":" +
                        std::to_string(++importSequence);
  result.conversationKey = key;
  result.logicalBytes = static_cast<std::size_t>(snapshot.logicalBytes);
  result.validate();
  CudaRuntimeApi cuda;
  Ort::AllocatorWithDefaultOptions allocator;
  std::map<std::string, Ort::Value> tensors;
  std::map<std::string, void*> allocations;
  struct Cleanup {
    CudaRuntimeApi& cuda;
    std::map<std::string, Ort::Value>& tensors;
    std::map<std::string, void*>& allocations;
    int priorDevice = 0;
    bool deviceSelected = false;
    ~Cleanup() {
      tensors.clear();
      freeCudaPointers(cuda, allocations);
      if (deviceSelected) (void)cuda.setDevice(priorDevice);
    }
  } cleanup{cuda, tensors, allocations};
  std::optional<Ort::MemoryInfo> deviceMemory;
  if (deviceResident) {
    const auto deviceId = std::stoi(m_impl->selection.deviceId);
    if (!cuda.canSelectDevice() || cuda.getDevice(&cleanup.priorDevice) != 0 ||
        cuda.setDevice(deviceId) != 0)
      throw std::runtime_error("portable-kv-cuda-unavailable");
    cleanup.deviceSelected = true;
    deviceMemory.emplace("Cuda", OrtAllocatorType::OrtDeviceAllocator, deviceId, OrtMemTypeDefault);
  }
  for (const auto& component : snapshot.components) {
    checkPortableOperation(limits);
    auto decoded = decodeTensorBundle(component.tensorWire);
    const auto& tensor = decoded.front();
    Ort::Value value{nullptr};
    if (deviceResident) {
      auto raw = allocations.emplace(component.inputName, nullptr).first;
      if (!tensor.payload.empty() &&
          (cuda.malloc(&raw->second, tensor.payload.size()) != 0 || raw->second == nullptr ||
           cuda.memcpy(raw->second, tensor.payload.data(), tensor.payload.size(), cudaMemcpyHostToDevice) != 0))
        throw std::runtime_error("portable-kv-cuda-copy-failed");
      value = Ort::Value::CreateTensor(*deviceMemory, raw->second, tensor.payload.size(),
        tensor.shape.data(), tensor.shape.size(), toOnnxElementType(tensor.elementType));
    }
    else {
      value = Ort::Value::CreateTensor(allocator, tensor.shape.data(), tensor.shape.size(), toOnnxElementType(tensor.elementType));
      if (!tensor.payload.empty()) std::memcpy(value.GetTensorMutableRawData(), tensor.payload.data(), tensor.payload.size());
    }
    tensors.emplace(component.inputName, std::move(value));
  }
  checkPortableOperation(limits);
  try {
    if (deviceResident) {
      m_impl->deviceStateByConversation.emplace(key, std::move(tensors));
      m_impl->externalDeviceAllocationsByConversation.emplace(key, std::move(allocations));
    }
    else m_impl->residentHostStateByConversation.emplace(key, std::move(tensors));
    m_impl->stateHandleByConversation.emplace(key, result);
  }
  catch (...) { m_impl->releaseConversationLocked(key); throw; }
  if (deviceResident) m_impl->runtimeMetrics.stateHostToDeviceBytes += snapshot.logicalBytes;
  return result;
}


std::optional<NativeConversationStateHandleV1>
OnnxRuntimeModelRunner::promoteSessionStateToConversation(
  const std::string& sessionId,
  const std::string& conversationKey)
{
  if (!supportsConversationStateTransfer() || sessionId.empty() ||
      conversationKey.empty()) {
    return std::nullopt;
  }
  std::lock_guard<std::mutex> lock(m_impl->executionMutex);
  const bool deviceResident = m_impl->selection.selectedProvider == "cuda";
  const auto deviceFound = m_impl->deviceStateBySession.find(sessionId);
  const auto hostFound = m_impl->hostStateBySession.find(sessionId);
  const bool hasDeviceState = deviceFound != m_impl->deviceStateBySession.end() &&
    !deviceFound->second.empty();
  const bool hasHostState = hostFound != m_impl->hostStateBySession.end() &&
    !hostFound->second.empty();
  if ((!hasDeviceState && !hasHostState) ||
      m_impl->deviceStateByConversation.count(conversationKey) != 0 ||
      m_impl->residentHostStateByConversation.count(conversationKey) != 0 ||
      m_impl->hostStateByConversation.count(conversationKey) != 0) {
    return std::nullopt;
  }

  const auto& sessionState = deviceResident ? deviceFound->second : hostFound->second;
  std::size_t logicalBytes = 0;
  for (const auto& item : sessionState) {
    if (!item.second.IsTensor()) {
      return std::nullopt;
    }
    const auto info = item.second.GetTensorTypeAndShapeInfo();
    const auto bytes = static_cast<std::size_t>(
      info.GetElementCount() *
      tensorElementByteSize(fromOnnxElementType(info.GetElementType())));
    if (bytes == 0 || logicalBytes > std::numeric_limits<std::size_t>::max() - bytes) {
      return std::nullopt;
    }
    logicalBytes += bytes;
  }

  NativeOpaqueStateHandleV1 opaque;
  const auto prior = m_impl->stateHandleBySession.find(sessionId);
  if (prior != m_impl->stateHandleBySession.end()) {
    opaque = prior->second;
  }
  else {
    opaque.providerIdentity = runnerMetadataValue(
      m_spec,
      {"providerIdentity", "provider_identity", "evidence.providerName",
       "providerName", "provider_name"});
    opaque.providerBootId = runnerMetadataValue(
      m_spec,
      {"providerBootId", "provider_boot_id", "evidence.providerBootId"});
    opaque.sessionId = sessionId;
    opaque.role = m_spec.role;
    opaque.token = std::string(deviceResident
      ? "ndnsf-device-state-v1:" : "ndnsf-resident-state-v1:") + sessionId + ":" +
      m_spec.role + ":conversation";
    opaque.stateInferenceEpoch = 0;
  }
  opaque.sessionId = sessionId;
  opaque.role = m_spec.role;
  try {
    opaque.validate();
  }
  catch (const std::exception&) {
    return std::nullopt;
  }

  NativeConversationStateHandleV1 result;
  result.opaque = opaque;
  result.conversationKey = conversationKey;
  result.logicalBytes = logicalBytes;
  try {
    result.validate();
  }
  catch (const std::exception&) {
    return std::nullopt;
  }
  if (deviceResident) {
    m_impl->deviceStateByConversation.emplace(
      conversationKey, std::move(deviceFound->second));
    m_impl->deviceStateBySession.erase(deviceFound);
  }
  else {
    m_impl->residentHostStateByConversation.emplace(
      conversationKey, std::move(hostFound->second));
    m_impl->hostStateBySession.erase(hostFound);
  }
  m_impl->stateHandleByConversation[conversationKey] = result;
  m_impl->stateHandleBySession.erase(sessionId);
  return result;
}

bool
OnnxRuntimeModelRunner::restoreConversationState(
  const NativeConversationStateHandleV1& state,
  const std::string& sessionId)
{
  if (!m_impl || sessionId.empty()) {
    return false;
  }
  try {
    state.validate();
  }
  catch (const std::exception&) {
    return false;
  }
  std::lock_guard<std::mutex> lock(m_impl->executionMutex);
  const bool deviceResident = m_impl->selection.selectedProvider == "cuda";
  const auto deviceRetained = m_impl->deviceStateByConversation.find(
    state.conversationKey);
  const bool retained = deviceResident
    ? deviceRetained != m_impl->deviceStateByConversation.end() &&
      !deviceRetained->second.empty()
    : m_impl->residentHostStateByConversation.count(state.conversationKey) != 0 &&
      !m_impl->residentHostStateByConversation.at(state.conversationKey).empty();
  if (!retained ||
      state.opaque.providerIdentity != runnerMetadataValue(
        m_spec, {"providerIdentity", "provider_identity", "evidence.providerName",
                 "providerName", "provider_name"}) ||
      state.opaque.providerBootId != runnerMetadataValue(
        m_spec, {"providerBootId", "provider_boot_id", "evidence.providerBootId"}) ||
      state.opaque.role != m_spec.role) {
    return false;
  }
  m_impl->conversationBindingBySession[sessionId] = state.conversationKey;
  auto sessionHandle = state.opaque;
  sessionHandle.sessionId = sessionId;
  m_impl->stateHandleBySession[sessionId] = std::move(sessionHandle);
  return true;
}

bool
OnnxRuntimeModelRunner::pauseConversationStateToHost(
  const NativeConversationStateHandleV1& state)
{
  if (!m_impl) {
    return false;
  }
  try {
    state.validate();
  }
  catch (const std::exception&) {
    return false;
  }
  std::lock_guard<std::mutex> lock(m_impl->executionMutex);
  if (m_impl->selection.selectedProvider != "cuda") {
    return m_impl->residentHostStateByConversation.count(state.conversationKey) != 0;
  }
  const auto found = m_impl->deviceStateByConversation.find(state.conversationKey);
  if (found == m_impl->deviceStateByConversation.end() || found->second.empty()) {
    return false;
  }
  Impl::HostStateMap host;
  std::size_t totalBytes = 0;
  try {
    for (const auto& item : found->second) {
      const auto info = item.second.GetTensorTypeAndShapeInfo();
      const auto elementType = fromOnnxElementType(info.GetElementType());
      const auto bytes = static_cast<std::size_t>(
        info.GetElementCount() * tensorElementByteSize(elementType));
      if (bytes == 0) {
        return false;
      }
      Impl::HostStateTensor tensor;
      tensor.elementType = elementType;
      tensor.shape = info.GetShape();
      tensor.payload.resize(bytes);
      copyOrtTensorToHost(item.second, tensor.payload.data(), bytes);
      totalBytes += bytes;
      host.emplace(item.first, std::move(tensor));
    }
  }
  catch (const std::exception&) {
    return false;
  }
  if (totalBytes != state.logicalBytes) {
    return false;
  }
  m_impl->deviceStateByConversation.erase(found);
  auto allocations = m_impl->externalDeviceAllocationsByConversation.find(
    state.conversationKey);
  if (allocations != m_impl->externalDeviceAllocationsByConversation.end()) {
    CudaRuntimeApi cuda;
    freeCudaPointers(cuda, allocations->second);
    m_impl->externalDeviceAllocationsByConversation.erase(allocations);
  }
  m_impl->hostStateByConversation[state.conversationKey] = std::move(host);
  m_impl->runtimeMetrics.stateDeviceToHostBytes += totalBytes;
  return true;
}

std::future<bool>
OnnxRuntimeModelRunner::prefetchConversationStateToGpu(
  const NativeConversationStateHandleV1& state)
{
  state.validate();
  if (!m_impl || m_impl->selection.selectedProvider != "cuda") {
    // CPU conversation state is already in the host ORT memory domain used
    // by the next request.  The store may still call this method after an
    // accounting-only host pause; no data movement is required.
    return std::async(std::launch::deferred, [] { return true; });
  }
  return std::async(
    std::launch::async,
    [this, state] {
      if (!m_impl || m_impl->selection.selectedProvider != "cuda") {
        return false;
      }
      std::lock_guard<std::mutex> lock(m_impl->executionMutex);
      if (m_impl->deviceStateByConversation.count(state.conversationKey) != 0) {
        return true;
      }
      const auto host = m_impl->hostStateByConversation.find(state.conversationKey);
      if (host == m_impl->hostStateByConversation.end() || host->second.empty()) {
        return false;
      }
      CudaRuntimeApi cuda;
      if (!cuda.available()) {
        return false;
      }
      int deviceId = 0;
      try {
        deviceId = std::stoi(m_impl->selection.deviceId);
      }
      catch (const std::exception&) {
        return false;
      }
      Ort::MemoryInfo memoryInfo(
        "Cuda", OrtAllocatorType::OrtDeviceAllocator,
        deviceId, OrtMemTypeDefault);
      std::map<std::string, Ort::Value> device;
      std::map<std::string, void*> allocations;
      std::size_t totalBytes = 0;
      try {
        for (const auto& item : host->second) {
          if (item.second.payload.empty() || item.second.shape.empty()) {
            throw std::runtime_error("empty conversation state tensor");
          }
          void* raw = nullptr;
          if (cuda.malloc(&raw, item.second.payload.size()) != 0 || raw == nullptr) {
            throw std::runtime_error("cudaMalloc failed for conversation state");
          }
          allocations.emplace(item.first, raw);
          if (cuda.memcpy(raw, item.second.payload.data(),
                          item.second.payload.size(), cudaMemcpyHostToDevice) != 0) {
            throw std::runtime_error("cudaMemcpy H2D failed for conversation state");
          }
          auto value = Ort::Value::CreateTensor(
            memoryInfo, raw, item.second.payload.size(),
            item.second.shape.data(), item.second.shape.size(),
            toOnnxElementType(item.second.elementType));
          device.emplace(item.first, std::move(value));
          totalBytes += item.second.payload.size();
        }
      }
      catch (const std::exception&) {
        device.clear();
        freeCudaPointers(cuda, allocations);
        return false;
      }
      if (totalBytes != state.logicalBytes) {
        device.clear();
        freeCudaPointers(cuda, allocations);
        return false;
      }
      m_impl->deviceStateByConversation[state.conversationKey] = std::move(device);
      m_impl->externalDeviceAllocationsByConversation[state.conversationKey] =
        std::move(allocations);
      m_impl->hostStateByConversation.erase(host);
      m_impl->runtimeMetrics.stateHostToDeviceBytes += totalBytes;
      return true;
    });
}

bool
OnnxRuntimeModelRunner::cancelConversationStatePrefetch(
  const NativeConversationStateHandleV1& state)
{
  try {
    state.validate();
  }
  catch (const std::exception&) {
    return false;
  }
  // The store's generation fence is the cancellation boundary.  A CUDA
  // memcpy in progress is allowed to finish, but a stale completion cannot
  // change residency or resurrect an evicted conversation entry.
  return false;
}

bool
OnnxRuntimeModelRunner::releaseConversationState(
  const NativeConversationStateHandleV1& state)
{
  if (!m_impl) {
    return false;
  }
  try {
    state.validate();
  }
  catch (const std::exception&) {
    return false;
  }
  std::lock_guard<std::mutex> lock(m_impl->executionMutex);
  const bool known = m_impl->deviceStateByConversation.count(state.conversationKey) != 0 ||
    m_impl->residentHostStateByConversation.count(state.conversationKey) != 0 ||
    m_impl->hostStateByConversation.count(state.conversationKey) != 0 ||
    m_impl->externalDeviceAllocationsByConversation.count(state.conversationKey) != 0;
  if (!known) {
    return false;
  }
  m_impl->releaseConversationLocked(state.conversationKey);
  ++m_impl->runtimeMetrics.stateReleases;
  return true;
}

} // namespace ndnsf::di

#else

namespace ndnsf::di {

std::shared_ptr<const AutomaticOnnxRequestBinding>
OnnxRuntimeModelRunner::validateAutomaticRequestBinding(
  const NativeSelectionProjectionV3& projection, const NativeRequestControl& control) const
{
  return NativeModelRunner::validateAutomaticRequestBinding(projection, control);
}

std::vector<NamedTensor>
OnnxRuntimeModelRunner::makeStateFeedback(const std::vector<NamedTensorView>& raw,
                                         const std::vector<std::string>& inputNames,
                                         const std::vector<std::string>& outputNames,
                                         const RoleExecutionContext& ctx) const
{
  return NativeModelRunner::makeStateFeedback(raw, inputNames, outputNames, ctx);
}

// Keep the ABI-stable PImpl complete in a build without the optional ONNX
// Runtime development package.  The public header therefore has the same
// layout in enabled and disabled builds; only construction/execution reports
// that the backend is unavailable.
NativeJson
OnnxRuntimeModelRunner::benchmark(const NativeModelRunnerSpec&, const std::string&)
{
  throw std::runtime_error("compute benchmark requires ONNX Runtime");
}

class OnnxRuntimeModelRunner::Impl
{
};

OnnxRuntimeModelRunner::OnnxRuntimeModelRunner(NativeModelRunnerSpec spec)
  : m_spec(std::move(spec))
{
  throw std::runtime_error(
    "C++ ONNX Runtime backend is not enabled; install the ONNX Runtime "
    "C++ development package and build with NDNSF_DI_ENABLE_ONNXRUNTIME_CPP");
}

OnnxRuntimeModelRunner::OnnxRuntimeModelRunner(
  NativeModelRunnerSpec spec,
  std::shared_ptr<OnnxRuntimeSessionCache>)
  : OnnxRuntimeModelRunner(std::move(spec))
{
}

OnnxRuntimeModelRunner::OnnxRuntimeModelRunner(
  NativeModelRunnerSpec spec, std::shared_ptr<OnnxRuntimeSessionCache> sessionCache,
  std::shared_ptr<OnnxKvStateObserver>)
  : OnnxRuntimeModelRunner(std::move(spec), std::move(sessionCache))
{
}

OnnxRuntimeModelRunner::OnnxRuntimeModelRunner(
  NativeModelRunnerSpec spec, std::shared_ptr<OnnxRuntimeSessionCache> sessionCache,
  std::shared_ptr<OnnxKvStateObserver> observer, std::shared_ptr<OnnxProviderCpuPool>)
  : OnnxRuntimeModelRunner(std::move(spec), std::move(sessionCache), std::move(observer))
{
}

OnnxRuntimeModelRunner::~OnnxRuntimeModelRunner() = default;

void
OnnxRuntimeModelRunner::releaseSessionState(const std::string&)
{
}

const std::optional<ExecutionEvidence>&
OnnxRuntimeModelRunner::executionEvidence() const
{
  return m_evidence;
}

std::optional<ExecutionEvidence>
OnnxRuntimeModelRunner::executionEvidenceSnapshot() const
{
  return m_evidence;
}

std::optional<NativeRuntimeMetrics>
OnnxRuntimeModelRunner::runtimeMetricsSnapshot() const
{
  return std::nullopt;
}

bool
OnnxRuntimeModelRunner::supportsOpaqueStateHandles() const
{
  return false;
}

std::optional<NativeOpaqueStateHandleV1>
OnnxRuntimeModelRunner::stateHandleSnapshot(const std::string&) const
{
  return std::nullopt;
}

bool
OnnxRuntimeModelRunner::supportsConversationStateTransfer() const
{
  return false;
}

bool
OnnxRuntimeModelRunner::supportsPortableConversationState() const
{
  return false;
}

NativePortableKvSnapshotV1
OnnxRuntimeModelRunner::exportConversationState(
  const NativeConversationStateHandleV1& state,
  const DecodeStateIdentityV1& identity,
  const NativePortableKvLimitsV1& limits)
{
  return NativeModelRunner::exportConversationState(state, identity, limits);
}

NativeConversationStateHandleV1
OnnxRuntimeModelRunner::importConversationState(
  const NativePortableKvSnapshotV1& snapshot,
  const DecodeStateIdentityV1& identity,
  const std::string& key,
  const NativePortableKvLimitsV1& limits)
{
  return NativeModelRunner::importConversationState(snapshot, identity, key, limits);
}


std::optional<NativeConversationStateHandleV1>
OnnxRuntimeModelRunner::promoteSessionStateToConversation(
  const std::string&, const std::string&)
{
  return std::nullopt;
}

bool
OnnxRuntimeModelRunner::restoreConversationState(
  const NativeConversationStateHandleV1&, const std::string&)
{
  return false;
}

bool
OnnxRuntimeModelRunner::pauseConversationStateToHost(
  const NativeConversationStateHandleV1&)
{
  return false;
}

std::future<bool>
OnnxRuntimeModelRunner::prefetchConversationStateToGpu(
  const NativeConversationStateHandleV1& state)
{
  state.validate();
  std::promise<bool> promise;
  promise.set_value(false);
  return promise.get_future();
}

bool
OnnxRuntimeModelRunner::cancelConversationStatePrefetch(
  const NativeConversationStateHandleV1&)
{
  return false;
}

bool
OnnxRuntimeModelRunner::releaseConversationState(
  const NativeConversationStateHandleV1&)
{
  return false;
}

std::map<std::string, TensorBundle>
OnnxRuntimeModelRunner::run(const RoleExecutionContext&)
{
  throw std::runtime_error("C++ ONNX Runtime backend is not enabled");
}

std::optional<std::map<std::string, TensorBundle>>
OnnxRuntimeModelRunner::runStreamed(const RoleExecutionContext&)
{
  return std::nullopt;
}

std::optional<std::map<std::string, TensorBundle>>
OnnxRuntimeModelRunner::runStreamedImpl(const RoleExecutionContext&)
{
  return std::nullopt;
}

void
registerOnnxRuntimeBackend(RegistryNativeModelRunnerFactory& factory)
{
  registerOnnxRuntimeBackend(factory, nullptr);
}

void
registerOnnxRuntimeBackend(
  RegistryNativeModelRunnerFactory& factory,
  std::shared_ptr<OnnxRuntimeSessionCache> sessionCache)
{
  registerOnnxRuntimeBackend(factory, std::move(sessionCache), nullptr);
}

void
registerOnnxRuntimeBackend(
  RegistryNativeModelRunnerFactory& factory,
  std::shared_ptr<OnnxRuntimeSessionCache> sessionCache,
  std::shared_ptr<OnnxKvStateObserver> stateObserver,
  std::function<std::shared_ptr<NativeModelRunner>(
    const NativeModelRunnerSpec&, std::shared_ptr<NativeModelRunner>)> decorate)
{
  registerOnnxRuntimeBackend(factory, std::move(sessionCache), std::move(stateObserver),
                             std::move(decorate), 1);
}

void
registerOnnxRuntimeBackend(
  RegistryNativeModelRunnerFactory& factory,
  std::shared_ptr<OnnxRuntimeSessionCache> sessionCache,
  std::shared_ptr<OnnxKvStateObserver> stateObserver,
  std::function<std::shared_ptr<NativeModelRunner>(
    const NativeModelRunnerSpec&, std::shared_ptr<NativeModelRunner>)>,
  std::uint32_t)
{
  const auto creator = [sessionCache = std::move(sessionCache),
                        stateObserver = std::move(stateObserver)] (
                         const NativeModelRunnerSpec& spec) {
    return std::make_shared<OnnxRuntimeModelRunner>(spec, sessionCache, stateObserver);
  };
  // Keep the public adapter backend names distinct from the internal
  // execution-provider selection stored in runner metadata.
  factory.registerBackend("onnxruntime", creator);
  factory.registerBackend("onnxruntime-cpu", creator);
  factory.registerBackend("onnxruntime-cuda", creator);
}

} // namespace ndnsf::di

#endif // NDNSF_DI_ENABLE_ONNXRUNTIME_CPP
