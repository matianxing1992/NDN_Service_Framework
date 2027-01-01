#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRunnerPreparation.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-catalog.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-gguf-logits-runner.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-gguf.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/gguf-cpu-stage-runner.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/gguf-strata-session.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/llama/llama-server-runner.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/OnnxRuntimeModelRunner.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/automatic-onnx-io.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/cuda-device-memory.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/native-qwen-tensor-runner.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/wan/wan-loop-runner.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/yolo/NativeYoloMergeRunner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProtectedArtifactStore.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeSelectionJsonValues.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-whole-region-entry.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/model-object-keys.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-entry-runner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-gguf-folder.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <set>
#include <sstream>
#include <stdexcept>
#include <unistd.h>

namespace ndnsf::di {

void
registerMaintainedNativeProviderBackends(RegistryNativeModelRunnerFactory& factory,
  std::shared_ptr<OnnxRuntimeSessionCache> sessionCache,
  std::shared_ptr<OnnxKvStateObserver> stateObserver,
  std::string wanDenoiseLoop)
{
  registerMaintainedNativeProviderBackends(factory, std::move(sessionCache),
    std::move(stateObserver), std::move(wanDenoiseLoop), 1);
}

void
registerMaintainedNativeProviderBackends(RegistryNativeModelRunnerFactory& factory,
  std::shared_ptr<OnnxRuntimeSessionCache> sessionCache,
  std::shared_ptr<OnnxKvStateObserver> stateObserver,
  std::string wanDenoiseLoop, std::uint32_t processCpuThreads)
{
  registerOnnxRuntimeBackend(factory, std::move(sessionCache), std::move(stateObserver),
    [loop = std::move(wanDenoiseLoop)] (const NativeModelRunnerSpec& spec,
                                       std::shared_ptr<NativeModelRunner> runner) {
      return wan::decorateWanDenoiseLoop(spec, std::move(runner), loop);
    }, processCpuThreads);
  factory.registerBackend("native-yolo-postprocess", makeNativeYoloMergeRunner);
  factory.registerBackend("llama-server", makeLlamaServerRunner);
  factory.registerBackend(GGUF_CHAT_CPU_BACKEND, makeLlamaServerRunner);
  qwen::registerQwenTensorBackend(factory);
  deepseek::registerGgufProcessBackend(factory);
  deepseek::registerGgufServeBackend(factory);
  deepseek::registerGgufStageBackends(factory);
}

static bool
isDigest(const std::string& value)
{
  return value.size() == 71 && value.compare(0, 7, "sha256:") == 0 &&
    std::all_of(value.begin() + 7, value.end(), [](char ch) {
      return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
    });
}

NativeStrataCache::NativeStrataCache(std::filesystem::path directory)
  : root(std::move(directory))
  , residentSlot(std::make_shared<deepseek::GgufResidentSlot>())
{
  if (!root.is_absolute() || !std::filesystem::is_directory(root) ||
      std::filesystem::canonical(root) != root)
    throw std::invalid_argument("DI_GGUF_STRATA_CACHE_DIRECTORY");
}

NativeGgufPipelineDeployment
NativeStrataCache::resolve(const NativeSelectionRoleV3& role) const
{
  if (role.backend != GGUF_STRATA_CUDA_BACKEND ||
      (role.backendAbi != GGUF_STRATA_WHOLE_ABI && role.backendAbi != GGUF_STRATA_RANGE_ABI) ||
      !isDigest(role.modelManifestDigest) || role.ggufMaterialIndexDigest != role.modelManifestDigest ||
      !isDigest(role.artifactProfileDigest))
    throw std::invalid_argument("DI_GGUF_STRATA_CACHE_IDENTITY");

  // Both entries are provisioned by the operator. The request supplies no executable path.
  NativeGgufPipelineDeployment deployment;
  deployment.backend = role.backend;
  deployment.backendAbi = role.backendAbi;
  deployment.modelManifestDigest = role.modelManifestDigest;
  deployment.materialIndexDigest = role.ggufMaterialIndexDigest;
  deployment.shardDirectory = root / role.modelManifestDigest.substr(7);
  deployment.runnerOptions["gguf_strata_profile"] =
    (root / "profiles" / role.artifactProfileDigest.substr(7) / "profile.json").string();
  deployment.keepModelResident = true;
  deployment.reportResidentDeviceMemory = role.backendAbi == GGUF_STRATA_WHOLE_ABI;
  deployment.residentSlot = residentSlot;
  return deployment;
}

std::map<std::string, NativeGgufPipelineDeployment>
nativeGgufPipelineDeployments(const std::map<std::string, NativeModelRunnerSpec>& specs)
{
  std::map<std::string, NativeGgufPipelineDeployment> deployments;
  for (const auto& [role, spec] : specs) {
    const auto folder = isGgufFolderBackend(spec.backend);
    const bool strata = spec.backend == GGUF_STRATA_CUDA_BACKEND;
    if (spec.backend != deepseek::GGUF_CPU_STAGE_BACKEND &&
        spec.backend != deepseek::GGUF_CUDA_STAGE_BACKEND && !folder)
      continue;
    const auto field = [&](const char* key) -> const std::string& {
      const auto value = spec.metadata.find(key);
      if (value == spec.metadata.end() || value->second.empty())
        throw std::invalid_argument(std::string("DI_GGUF_DEPLOYMENT_FIELD_MISSING: ") + key);
      return value->second;
    };
    NativeGgufPipelineDeployment value{spec.backend, field("ggufBackendAbi"),
      field("ggufModelManifestDigest"), field("ggufMaterialIndexDigest"),
      folder ? std::string{} : field("ggufMaterialIndex"),
      folder ? std::string{} : field("ggufRoleIndex"), field("ggufShardDirectory"), {}, {}, {}};
    if (const auto keep = spec.metadata.find("gguf_keep_model_resident");
        keep != spec.metadata.end()) {
      if (keep->second == "true" || keep->second == "1")
        value.keepModelResident = true;
      else if (keep->second != "false" && keep->second != "0")
        throw std::invalid_argument("DI_GGUF_DEPLOYMENT_INVALID: " + role);
    }
    if (value.keepModelResident && !folder)
      throw std::invalid_argument("DI_GGUF_DEPLOYMENT_INVALID: " + role);
    if (strata && (!value.keepModelResident ||
                   (value.backendAbi != GGUF_STRATA_WHOLE_ABI &&
                    value.backendAbi != GGUF_STRATA_RANGE_ABI)))
      throw std::invalid_argument("DI_GGUF_STRATA_DEPLOYMENT_INVALID: " + role);
    value.reportResidentDeviceMemory = strata && value.backendAbi == GGUF_STRATA_WHOLE_ABI;
    if (const auto report = spec.metadata.find("gguf_report_resident_device_memory");
        report != spec.metadata.end()) {
      if (strata)
        throw std::invalid_argument("DI_GGUF_STRATA_DEPLOYMENT_INVALID: " + role);
      if (report->second == "1" && value.keepModelResident &&
          value.backend == GGUF_FOLDER_CUDA_BACKEND)
        value.reportResidentDeviceMemory = true;
      else if (report->second != "0")
        throw std::invalid_argument("DI_GGUF_DEPLOYMENT_INVALID: " + role);
    }
    if (folder) {
      const auto* executable = strata ? "gguf_strata_profile" : "gguf_runner";
      value.runnerOptions.emplace(executable, field(executable));
      value.runnerOptions.emplace("gguf_context_tokens", field("gguf_context_tokens"));
      for (const auto* key : {"gguf_threads", "gguf_gpu_layers", "gguf_cpu_moe",
                              "gguf_moe_cache_mib", "gguf_moe_cache_cpu_share_pct",
                              "gguf_timeout_ms", "gguf_report_resident_device_memory"}) {
        if (const auto actual = spec.metadata.find(key); actual != spec.metadata.end())
          value.runnerOptions.insert(*actual);
      }
    }
    if (spec.backend == deepseek::GGUF_CUDA_STAGE_BACKEND) {
      value.cpuLimits = field(deepseek::GGUF_CPU_LIMITS_METADATA);
      value.cudaLimits = field(deepseek::GGUF_CUDA_LIMITS_METADATA);
    }
    else if (const auto limits = spec.metadata.find(deepseek::GGUF_CPU_LIMITS_METADATA);
             limits != spec.metadata.end()) {
      value.cpuLimits = limits->second;
    }
    if (spec.kind != "gguf" || !spec.path.empty() || !isDigest(value.modelManifestDigest) ||
        !isDigest(value.materialIndexDigest) || !value.shardDirectory.is_absolute() ||
        (!folder && (!value.materialIndex.is_absolute() || !value.roleIndex.is_absolute())) ||
        (folder && !std::filesystem::path(value.runnerOptions.at(
          strata ? "gguf_strata_profile" : "gguf_runner")).is_absolute())) {
      throw std::invalid_argument("DI_GGUF_DEPLOYMENT_INVALID: " + role);
    }
    if (value.keepModelResident)
      value.residentSlot = std::make_shared<deepseek::GgufResidentSlot>();
    deployments.emplace(role, std::move(value));
  }
  return deployments;
}

NativeGgufChatDeployment
loadNativeGgufChatDeployment(const std::filesystem::path& path)
{
  constexpr auto MAX_CONFIG_BYTES = 4096;
  if (!std::filesystem::is_regular_file(path) || std::filesystem::file_size(path) > MAX_CONFIG_BYTES)
    throw std::invalid_argument("DI_GGUF_CHAT_RUNTIME_CONFIG_INVALID");
  std::ifstream input(path);
  const std::string bytes((std::istreambuf_iterator<char>(input)), {});
  if (bytes.size() > MAX_CONFIG_BYTES)
    throw std::invalid_argument("DI_GGUF_CHAT_RUNTIME_CONFIG_INVALID");
  const auto config = nativeParseJson(bytes, 8);
  if (!config.is_object() || config.size() != (config.contains("semantic_cache") ? 6 : 5) ||
      config.at("schema") != "ndnsf-di-gguf-chat-runtime-v1" ||
      !config.at("context_tokens").is_number_unsigned())
    throw std::invalid_argument("DI_GGUF_CHAT_RUNTIME_CONFIG_INVALID");
  const auto context = config.at("context_tokens").get<std::uint64_t>();
  NativeGgufChatDeployment deployment{config.at("cache_root").get<std::string>(),
    config.at("executable").get<std::string>(), config.at("executable_digest").get<std::string>(),
    static_cast<std::uint32_t>(context), {}};
  if (!deployment.cacheRoot.is_absolute() || !deployment.executable.is_absolute() ||
      deployment.executableDigest.size() != 71 ||
      deployment.executableDigest.compare(0, 7, "sha256:") != 0 ||
      !std::all_of(deployment.executableDigest.begin() + 7, deployment.executableDigest.end(),
        [] (char ch) { return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'); }) ||
      context == 0 || context > std::numeric_limits<std::int32_t>::max())
    throw std::invalid_argument("DI_GGUF_CHAT_RUNTIME_CONFIG_INVALID");
  if (config.contains("semantic_cache")) {
    const auto& cache = config.at("semantic_cache");
    if (!cache.is_object() || cache.size() != 2 || !cache.at("capacity_bytes").is_number_unsigned())
      throw std::invalid_argument("DI_GGUF_CHAT_CACHE_CONFIG_INVALID");
    const auto capacity = cache.at("capacity_bytes").get<std::uint64_t>();
    if (capacity > std::numeric_limits<std::size_t>::max())
      throw std::invalid_argument("DI_GGUF_CHAT_CACHE_CONFIG_INVALID");
    deployment.responseCache = makeLlamaChatResponseCache(static_cast<std::size_t>(capacity),
      cache.at("equivalent_prompts").get<std::vector<std::vector<std::string>>>());
  }
  return deployment;
}

namespace {

struct StoredGgufWorkspace
{
  std::filesystem::path directory;

  ~StoredGgufWorkspace()
  {
    if (!directory.empty())
      eraseNativePlaintextDirectory(directory);
  }
};

std::shared_ptr<StoredGgufWorkspace>
materializeStoredGgufChat(const NativeSelectionProjectionV3& projection,
                          const std::filesystem::path& cacheRoot,
                          const NativeStoredObjectReader& read,
                          const std::function<void()>& requireActive)
{
  namespace fs = std::filesystem;
  const auto& role = projection.assemblyContract();
  const auto& lease = *projection.storedModelObjectKeyLease;
  const ndn::Name indexName(projection.canonicalArtifactName);
  if (!read || !requireActive || !projection.hasGrantBinding || !lease.contains(indexName) ||
      lease.object(indexName).plaintextBytes > MAX_STORED_GGUF_INDEX_BYTES)
    throw std::invalid_argument("DI_GGUF_STORED_INDEX_NOT_ADMITTED");
  requireActive();
  const auto index = read(indexName);
  requireActive();
  const auto& indexObject = lease.object(indexName);
  if (!index || index->size() != indexObject.plaintextBytes ||
      nativePlanningDigest(index->data(), index->size()) != indexObject.plaintextDigest)
    throw std::runtime_error("DI_GGUF_STORED_INDEX_UNAVAILABLE");
  const auto description = parseNativeStoredGgufIndex(
    std::string(index->begin(), index->end()), indexName,
    [&] (const ndn::Name& name) -> std::optional<std::uint64_t> {
      if (!lease.contains(name))
        return std::nullopt;
      return lease.object(name).plaintextBytes;
    }, {role.ggufMaterialIndexDigest, role.maxSourceBytes, requireActive});

  requireActive();
  const auto base = cacheRoot.lexically_normal();
  fs::create_directories(base);
  if (fs::canonical(base) != base)
    throw std::invalid_argument("DI_GGUF_FOLDER_DIRECTORY");
  auto owner = std::make_shared<StoredGgufWorkspace>();
  auto pattern = (base / ".request-gguf-XXXXXX").string();
  if (::mkdtemp(pattern.data()) == nullptr)
    throw std::runtime_error("DI_GGUF_STORED_WORKSPACE");
  owner->directory = pattern;
  const auto incoming = owner->directory / "incoming";
  fs::create_directory(incoming);
  (void)stageNativeGgufFolder(description.manifest, owner->directory,
    [&] (const std::string&, const fs::path& destination, const std::string&, std::uint64_t) {
      const auto file = incoming / destination.filename();
      std::ofstream output(file, std::ios::binary);
      if (!output)
        throw std::runtime_error("DI_GGUF_STORED_SHARD_WRITE");
      for (const auto& name : description.chunksByFile.at(destination.filename().string())) {
        requireActive();
        auto plaintext = read(name);
        if (!plaintext)
          throw std::runtime_error("DI_GGUF_STORED_CHUNK_UNAVAILABLE");
        NativePlaintextBufferGuard guard{*plaintext};
        requireActive();
        const auto& object = lease.object(name);
        if (plaintext->size() != object.plaintextBytes ||
            nativePlanningDigest(plaintext->data(), plaintext->size()) != object.plaintextDigest)
          throw std::runtime_error("DI_GGUF_STORED_CHUNK_INTEGRITY");
        if (!output.write(reinterpret_cast<const char*>(plaintext->data()), plaintext->size()))
          throw std::runtime_error("DI_GGUF_STORED_SHARD_WRITE");
      }
      output.close();
      if (!output)
        throw std::runtime_error("DI_GGUF_STORED_SHARD_WRITE");
      // Preserve the workspace's link until validation, including on a staged rollback.
      fs::create_hard_link(file, destination);
    }, {role.ggufMaterialIndexDigest, role.maxSourceBytes, requireActive});
  fs::remove_all(incoming);
  return owner;
}

NativeModelRunnerSpec
prepareGgufChat(const NativeSelectionProjectionV3& projection,
                const NativeGgufChatDeployment& deployment,
                const std::string& verifiedModelName,
                const std::string& verifiedRequester,
                const std::function<void()>& requireActive,
                const NativeStoredObjectReader& readStoredObject)
{
  const auto& role = projection.assemblyContract();
  validateNativeAssembly(role);
  validateNativeOnnxEntrySelection(projection.plan, role);
  if (projection.canonicalArtifactName.empty() || projection.generationContract.enabled ||
      projection.conversationTurnBinding || verifiedModelName.empty() ||
      !projection.plan.steps.empty() || role.modelManifestDigest != role.ggufMaterialIndexDigest)
    throw std::invalid_argument("DI_GGUF_CHAT_SELECTION_MISMATCH");

  std::vector<deepseek::GgufFileIdentity> shardIdentities;
  const auto entry = role.ggufMaterialIndexDigest.substr(7);
  auto directory = deployment.cacheRoot / entry;
  std::shared_ptr<StoredGgufWorkspace> workspace;
  if (!std::filesystem::exists(std::filesystem::symlink_status(directory)) &&
      projection.storedModelObjectKeyLease) {
    workspace = materializeStoredGgufChat(projection, deployment.cacheRoot,
                                          readStoredObject, requireActive);
    directory = workspace->directory / entry;
  }
  auto folder = openNativeGgufFolder(directory, role.ggufMaterialIndexDigest, role.maxSourceBytes,
                                     true, requireActive, &shardIdentities);
  if (role.layerEnd != folder.layerCount || role.maxSourceBytes != folder.sourceBytes ||
      role.artifactDigest != nativeGgufFolderRangeDigest(folder, 0, folder.layerCount) ||
      deployment.contextTokens == 0 || deployment.contextTokens > folder.contextTokens)
    throw std::invalid_argument("DI_GGUF_CHAT_MODEL_BINDING_MISMATCH");
  std::string cacheScope;
  NativeJson hintScope;
  if (deployment.responseCache) {
    if (!projection.hasGrantBinding || verifiedRequester.empty() ||
        projection.plan.serviceName.empty() || projection.securityPolicySnapshotDigest.empty())
      throw std::invalid_argument("DI_GGUF_CHAT_CACHE_SCOPE_MISSING");
    cacheScope = nativePlanningDigest(nativeCanonicalJson(NativeJson::array({
      verifiedRequester, projection.plan.serviceName, projection.securityPolicySnapshotDigest,
      role.protectionEpoch, role.ggufMaterialIndexDigest, folder.tokenizerDigest,
      role.artifactProfileDigest, deployment.executableDigest, deployment.contextTokens})));
    hintScope = llamaChatHintScope(verifiedRequester, projection.plan.serviceName,
      projection.securityPolicySnapshotDigest, role.protectionEpoch,
      role.ggufMaterialIndexDigest, role.artifactProfileDigest);
  }

  const auto executableIdentity = deepseek::nativeGgufFileIdentity(deployment.executable);
  if (deepseek::nativeGgufShardSha256(deployment.executable, executableIdentity.size,
                                    requireActive) != deployment.executableDigest ||
      executableIdentity != deepseek::nativeGgufFileIdentity(deployment.executable))
    throw std::invalid_argument("DI_GGUF_CHAT_EXECUTABLE_MISMATCH");

  NativeModelRunnerSpec spec;
  spec.role = role.selectedRole;
  spec.kind = "llama-server";
  spec.backend = GGUF_CHAT_CPU_BACKEND;
  spec.path = folder.shards.front().path;
  spec.lifetime = std::move(workspace);
  spec.metadata = {{"chatExecutable", deployment.executable.string()},
                   {"chatModel", verifiedModelName},
                   {"chatContextTokens", std::to_string(deployment.contextTokens)}};
  deepseek::GgufPipelineMaterials materials;
  materials.contract = std::make_shared<const NativeSelectionRoleV3>(role);
  materials.shards = std::move(folder.shards);
  materials.shardIdentities = std::move(shardIdentities);
  spec.ggufPipelineMaterials = std::make_shared<const deepseek::GgufPipelineMaterials>(
    std::move(materials));
  prepareLlamaServerSidecar(spec, requireActive, deployment.responseCache,
                           std::move(cacheScope), std::move(hintScope));
  if (executableIdentity != deepseek::nativeGgufFileIdentity(deployment.executable) ||
      !std::all_of(spec.ggufPipelineMaterials->shardIdentities.begin(),
                   spec.ggufPipelineMaterials->shardIdentities.end(), [] (const auto& identity) {
        return deepseek::nativeGgufFileIdentity(identity.path) == identity;
      }))
    throw std::invalid_argument("DI_GGUF_CHAT_MATERIAL_CHANGED_DURING_LOAD");
  return spec;
}

} // namespace

NativeModelRunnerSpec
prepareMaintainedNativeRole(const NativeSelectionProjectionV3& projection,
  const std::function<NativeModelRunnerSpec()>& prepareOnnxRole,
  const std::map<std::string, NativeGgufPipelineDeployment>& ggufDeployments,
  const std::function<void()>& requireActive,
  const std::optional<NativeGgufChatDeployment>& ggufChat,
  const std::string& verifiedModelName,
  const std::string& verifiedRequester,
  const NativeStoredObjectReader& readStoredObject)
{
  const auto& role = projection.assemblyContract();
  if (role.backend == GGUF_CHAT_CPU_BACKEND) {
    if (!ggufChat)
      throw std::runtime_error("DI_GGUF_CHAT_RUNTIME_NOT_CONFIGURED");
    return prepareGgufChat(projection, *ggufChat, verifiedModelName, verifiedRequester,
                           requireActive, readStoredObject);
  }
  if (role.mergeKind == "NATIVE_POSTPROCESS")
    return nativeYoloMergeRunnerSpecFromProjection(projection);
  if (role.ggufMaterialIndexDigest.empty())
    return prepareOnnxRole();
  const auto configured = ggufDeployments.find(role.selectedRole);
  if (configured == ggufDeployments.end())
    throw std::runtime_error("DI_GGUF_PIPELINE_RUNNER_NOT_CONFIGURED");
  auto deployment = configured->second;
  validateNativeAssembly(role);
  validateNativeOnnxEntrySelection(projection.plan, role);
  // Selection carries the format through the sealed assembly, not the service
  // plan's descriptive modelFormat field.
  if (projection.canonicalArtifactName.empty() ||
      role.backend != deployment.backend || role.backendAbi != deployment.backendAbi ||
      role.modelManifestDigest != deployment.modelManifestDigest ||
      role.ggufMaterialIndexDigest != deployment.materialIndexDigest) {
    throw std::runtime_error("DI_GGUF_DEPLOYMENT_IDENTITY_MISMATCH");
  }
  if (requireActive)
    requireActive();
  std::vector<deepseek::GgufShardIndex> shards;
  std::vector<deepseek::GgufFileIdentity> shardIdentities;
  std::optional<deepseek::GgufPipelineMaterials::StrataExecution> strataExecution;
  if (isGgufFolderBackend(role.backend)) {
    auto folder = openNativeGgufFolder(deployment.shardDirectory, role.ggufMaterialIndexDigest,
                                      role.maxSourceBytes, true, requireActive,
                                      deployment.residentSlot ? &shardIdentities : nullptr);
    const bool whole = role.layerBegin == 0 && role.layerEnd == folder.layerCount;
    const bool strata = role.backend == GGUF_STRATA_CUDA_BACKEND;
    const auto expectedAbi = strata ? (whole ? GGUF_STRATA_WHOLE_ABI : GGUF_STRATA_RANGE_ABI) :
                                      (whole ? GGUF_FOLDER_WHOLE_ABI : GGUF_FOLDER_RANGE_ABI);
    if (role.backendAbi != expectedAbi ||
        role.artifactDigest != nativeGgufFolderRangeDigest(folder, role.layerBegin, role.layerEnd) ||
        role.maxSourceBytes != folder.sourceBytes ||
        !projection.generationContract.enabled ||
        projection.generationContract.tokenizerDigest != folder.tokenizerDigest)
      throw std::invalid_argument("DI_GGUF_FOLDER_ROLE_BINDING");
    if (strata) {
      const auto& generation = projection.generationContract;
      auto profile = openNativeGgufStrataProfile(
        deployment.runnerOptions.at("gguf_strata_profile"), role.artifactProfileDigest,
        folder.digest, role.maxSourceBytes, requireActive);
      const auto& text = deepseek::requireStrataOption(profile.arguments, "--max-context");
      const auto contextOption = deployment.runnerOptions.emplace("gguf_context_tokens", text);
      if (contextOption.first->second != text)
        throw std::invalid_argument("DI_GGUF_STRATA_GENERATION");
      std::uint32_t context = 0;
      const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), context);
      if (ec != std::errc{} || end != text.data() + text.size() ||
          context == 0 || context > folder.contextTokens || folder.vocabSize > UINT32_MAX ||
          generation.maxGeneratedTokens == 0 || generation.maxGeneratedTokens >= context ||
          generation.samplingMode != "Greedy" || generation.samplingTemperature != 0 ||
          generation.samplingRepetitionPenalty != 1 ||
          generation.eosTokenIds.size() != 1 ||
          generation.eosTokenIds.front() != folder.eosTokenId ||
          !generation.committedPrefixTokenIds.empty() || projection.conversationTurnBinding) {
        throw std::invalid_argument("DI_GGUF_STRATA_GENERATION");
      }
      const auto geometry = whole ? GgufStrataGeometry{} : nativeGgufStrataGeometry(folder);
      // The PLE table is already verified as part of the selected source.
      const auto pleOption = std::find(profile.arguments.begin(), profile.arguments.end(),
                                       "--ple-gguf");
      if (folder.architecture != "qwen4exp" ||
          pleOption == profile.arguments.end() ||
          std::next(pleOption) == profile.arguments.end() ||
          *std::next(pleOption) != "{ple}" ||
          std::find(std::next(pleOption), profile.arguments.end(), "--ple-gguf") !=
            profile.arguments.end()) {
        throw std::invalid_argument("DI_GGUF_STRATA_PLE_BINDING");
      }
      *std::next(pleOption) = nativeGgufFolderPlePath(folder);
      if (!whole) {
        const bool carriesLayerFlags = std::any_of(profile.arguments.begin(),
          profile.arguments.end(), [](std::string_view argument) {
            return argument == "--ndnsf-stage-begin" || argument == "--ndnsf-stage-end";
          });
        const auto matchesBoundary = [&](const auto& ports, const std::string& name,
                                         std::uint64_t width) {
          return nativeGgufStrataBoundaryWidth(ports, name) == width;
        };
        // The catalog seals this shape from the same folder facts, so a
        // mismatch here means the independently sealed role is not the range
        // this verified model can execute.
        if ((role.layerBegin == 0) == (role.layerEnd == folder.layerCount) ||
            carriesLayerFlags ||
            (role.layerBegin != 0 &&
             !matchesBoundary(role.expectedInputs,
                              "h." + std::to_string(role.layerBegin), geometry.verifyWidth)) ||
            (role.layerEnd == folder.layerCount
               ? !matchesBoundary(role.expectedOutputs, "logits", folder.vocabSize)
               : !matchesBoundary(role.expectedOutputs,
                                  "h." + std::to_string(role.layerEnd), geometry.verifyWidth)))
          throw std::invalid_argument("DI_GGUF_STRATA_RANGE_BINDING");
        profile.arguments.insert(profile.arguments.end(), {"--ndnsf-stage-begin",
          std::to_string(role.layerBegin), "--ndnsf-stage-end", std::to_string(role.layerEnd)});
      }
      shardIdentities.insert(shardIdentities.end(), profile.files.begin(), profile.files.end());
      strataExecution.emplace(deepseek::GgufPipelineMaterials::StrataExecution{
        std::move(profile.arguments), context, static_cast<std::uint32_t>(folder.vocabSize),
        static_cast<std::uint32_t>(generation.maxGeneratedTokens), folder.eosTokenId,
        static_cast<std::uint32_t>(folder.layerCount), geometry.prefillWidth,
        geometry.verifyWidth});
    }
    shards = std::move(folder.shards);
  }
  else {
    shards = deepseek::nativeOpenGgufPipelineRoleMaterial(deployment.materialIndex,
      deployment.roleIndex, deployment.materialIndexDigest, deployment.shardDirectory, role);
  }
  auto remaining = role.maxSourceBytes;
  for (const auto& shard : shards) {
    if (shard.fileSize > remaining)
      throw std::runtime_error("DI_GGUF_PIPELINE_SOURCE_BUDGET");
    remaining -= shard.fileSize;
  }
  if (requireActive)
    requireActive();
  NativeModelRunnerSpec spec;
  spec.role = role.selectedRole;
  spec.kind = "gguf";
  spec.backend = role.backend;
  spec.metadata = deployment.runnerOptions;
  if (!deployment.cpuLimits.empty())
    spec.metadata[deepseek::GGUF_CPU_LIMITS_METADATA] = deployment.cpuLimits;
  if (!deployment.cudaLimits.empty())
    spec.metadata[deepseek::GGUF_CUDA_LIMITS_METADATA] = deployment.cudaLimits;
  deepseek::GgufPipelineMaterials materials{
    std::make_shared<const NativeSelectionRoleV3>(role), std::move(shards)};
  materials.shardIdentities = std::move(shardIdentities);
  materials.residentSlot = deployment.residentSlot;
  materials.strata = std::move(strataExecution);
  spec.ggufPipelineMaterials = std::make_shared<const deepseek::GgufPipelineMaterials>(
    std::move(materials));
  return spec;
}

std::vector<std::pair<std::string, std::string>>
parseNativeStateSuccessorMap(const std::string& encoded)
{
  std::vector<std::pair<std::string, std::string>> result;
  std::size_t start = 0;
  while (start < encoded.size()) {
    const auto end = encoded.find(',', start);
    const auto item = encoded.substr(start, end == std::string::npos
      ? std::string::npos : end - start);
    const auto separator = item.find('=');
    if (separator == std::string::npos || separator == 0 ||
        separator + 1 >= item.size() || item.find('=', separator + 1) != std::string::npos) {
      throw std::invalid_argument("generation state successor map is malformed");
    }
    result.emplace_back(item.substr(0, separator), item.substr(separator + 1));
    start = end == std::string::npos ? encoded.size() : end + 1;
  }
  std::set<std::string> inputs;
  std::set<std::string> outputs;
  for (const auto& item : result) {
    if (!inputs.insert(item.first).second || !outputs.insert(item.second).second) {
      throw std::invalid_argument("generation state successor map contains duplicates");
    }
  }
  return result;
}

namespace {

bool containsName(const std::vector<std::string>& names, const std::string& value)
{
  return std::find(names.begin(), names.end(), value) != names.end();
}

std::vector<std::string>
splitMetadataNames(const std::string& encoded)
{
  std::vector<std::string> result;
  std::size_t start = 0;
  while (start < encoded.size()) {
    const auto end = encoded.find(',', start);
    const auto value = encoded.substr(
      start, end == std::string::npos ? std::string::npos : end - start);
    if (!value.empty())
      result.push_back(value);
    start = end == std::string::npos ? encoded.size() : end + 1;
  }
  return result;
}

} // namespace

void
bindNativeRunnerPreparationContext(NativeModelRunnerSpec& spec,
                                   const NativeSelectionProjectionV3& projection,
                                   const NativeRunnerPreparationContext& context)
{
  spec.metadata["evidence.providerName"] = context.providerName;
  spec.metadata["evidence.providerBootId"] = context.providerBootId;
  spec.metadata["evidence.epoch"] = "1";
  spec.metadata["evidence.createdAtMs"] = std::to_string(context.providerStartedAtMs);
  spec.metadata["evidence.planDigest"] = projection.planDigest;
  spec.metadata["evidence.modelDigest"] = projection.assemblyContract().modelManifestDigest.empty()
    ? projection.planDigest : projection.assemblyContract().modelManifestDigest;
  spec.metadata["evidence.artifactDigest"] = projection.assemblyContract().artifactDigest;
  if (spec.ggufPipelineMaterials)
    return;

  // Artifact templates may be reused by another admitted step plan. Rebind the immutable
  // entry view to this invocation rather than retaining a cached entry ID or state map.
  const bool sourceProgram = detail::bindNativeSourceProgramEntries(projection, spec);
  const bool canonicalEntries = spec.metadata.count(NATIVE_ONNX_ENTRY_TABLE) != 0;
  if (canonicalEntries) {
    if (sourceProgram)
      throw std::invalid_argument("runner has conflicting ONNX entry contracts");
    bindNativeOnnxEntryTable(projection, spec);
  }
  else if (!sourceProgram && !projection.plan.steps.empty() && spec.backend != "native-qwen-tensor") {
    spec.entryContract.reset();
    if (!detail::bindNativeWholeRegionEntry(projection, spec))
      throw std::invalid_argument("step runner has no supported current entry contract");
  }
  else if (spec.entryContract) {
    throw std::invalid_argument("whole-region runner requires its current sealed step plan");
  }
  if (projection.assemblyContract().adapterId == "deepseek-v41") {
    const auto& role = projection.assemblyContract();
    if (!role.quantization.empty() && role.quantization != "none") {
      // The candidate image owns the native library. A catalog or Selection
      // may choose the portable ABI but cannot choose local executable bytes.
      const auto* library = std::getenv("NDNSF_DI_CUSTOM_OPS_LIBRARY");
      const auto* digest = std::getenv("NDNSF_DI_CUSTOM_OPS_LIBRARY_SHA256");
      if (library == nullptr || !std::filesystem::path(library).is_absolute() ||
          digest == nullptr)
        throw std::invalid_argument("DI_DEEPSEEK_CUDA_LIBRARY_IDENTITY_REQUIRED");
      const std::string checksum(digest);
      if (checksum.size() != 71 || checksum.compare(0, 7, "sha256:") != 0 ||
          !std::all_of(checksum.begin() + 7, checksum.end(), [] (char ch) {
            return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
          }))
        throw std::invalid_argument("DI_DEEPSEEK_CUDA_LIBRARY_IDENTITY_INVALID");
      spec.customOpsLibraryPath = library;
      spec.customOpsLibraryDigest = checksum;
    }
    // C5: materialize the facts-derived state successor contract as explicit
    // runner metadata instead of letting the ONNX adapter infer state names from
    // the legacy *_in/*_out convention.  Fixed-shape cursors and window buffers
    // are declared by name so the dynamic-dimension heuristic is never consulted
    // for them; no position policy is added.
    for (const auto& [key, value] : deepseek::deepSeekV41RunnerStateMetadata(projection))
      spec.metadata[key] = value;
  }
  // A resident session owns one immutable load-time profile. A per-request
  // profile path would contaminate the load identity and disable the session
  // cache in the ORT adapter. Non-resident profiles keep the historical
  // request-observation behavior.
  const auto resident = spec.metadata.find("residentSession");
  const bool residentSession = resident != spec.metadata.end() &&
    (resident->second == "true" || resident->second == "1");
  spec.metadata.erase("providerProfilePrefix");
  spec.metadata.erase("provider_profile_prefix");
  spec.metadata.erase("profileAfterRequest");
  // Deployment-config identity may declare bounded operators that have no CUDA
  // kernel on the selected device (sm75 GroupQueryAttention). The provider
  // executable validates and exports the declaration; the runner admits only
  // these operators on the CPU EP and the evidence gate records each one.
  if (const auto* declaredCpuOps = std::getenv("NDNSF_DI_DECLARED_CPU_OPS");
      declaredCpuOps != nullptr && *declaredCpuOps != '\0') {
    const std::string value(declaredCpuOps);
    if (value.size() > 512)
      throw std::invalid_argument("declared CPU fallback op list is too long");
    bool valid = true;
    std::size_t start = 0;
    while (valid && start <= value.size()) {
      const auto end = value.find(',', start);
      const auto token = value.substr(start, end == std::string::npos
        ? std::string::npos : end - start);
      if (token.empty() ||
          token.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_")
            != std::string::npos)
        valid = false;
      if (end == std::string::npos) break;
      start = end + 1;
    }
    if (!valid)
      throw std::invalid_argument("invalid declared CPU fallback op list");
    spec.metadata["declaredCpuOps"] = value;
  }
  // Co-located CUDA Providers share one device. A bounded arena keeps the
  // resident footprint predictable so a later request can still satisfy the
  // placement memory admission. Both settings are opt-in deployment inputs.
  if (const auto* arena = std::getenv("NDNSF_DI_CUDA_ARENA_STRATEGY");
      arena != nullptr && *arena != '\0') {
    const std::string value(arena);
    if (value != "kSameAsRequested" && value != "kNextPowerOfTwo")
      throw std::invalid_argument("invalid CUDA arena extend strategy");
    spec.metadata["arenaExtendStrategy"] = value;
  }
  if (const auto* limit = std::getenv("NDNSF_DI_CUDA_GPU_MEM_LIMIT_MB");
      limit != nullptr && *limit != '\0') {
    const auto bytes = parseCudaMemoryLimitBytes(limit);
    spec.metadata["gpuMemLimitMb"] = std::to_string(bytes / (1024 * 1024));
  }
  const auto* profilePrefix = std::getenv("NDNSF_DI_ORT_PROFILE_PREFIX");
  if (!residentSession && profilePrefix != nullptr && *profilePrefix != '\0') {
    static std::atomic<std::uint64_t> profileSequence{0};
    const auto path = std::filesystem::path(context.cacheDirectory) / profilePrefix;
    spec.metadata["providerProfilePrefix"] = path.string() + "-" +
      std::to_string(getpid()) + "-" +
      std::to_string(profileSequence.fetch_add(1));
    spec.metadata["profileAfterRequest"] = "true";
  }

  // Generation state is part of the authenticated Selection projection, not
  // an adapter-local default.  Preserve it on the prepared runner spec so the
  // ORT runner can distinguish epoch-zero zero-state inputs from ordinary
  // application tensors and enforce predecessor state on later epochs.
  bindAutomaticOnnxRunnerIo(spec, projection);
  if (projection.generationContract.enabled && !projection.automaticShapeSeed) {
    // These fields are projection-owned.  Clear adapter-provided values before
    // applying the authenticated contract so an absent optional field cannot
    // leave a stale successor or position binding in the runner spec.
    spec.metadata.erase("stateSuccessorMap");
    spec.metadata.erase("kvTensorMap");
    spec.metadata.erase("positionInputPolicy");
    spec.metadata.erase("attentionMaskInputName");
    spec.metadata.erase("positionIdsInputName");
    spec.metadata.erase("cachePositionInputName");
    const auto localNames = [] (const auto& declared, const auto& boundary) {
      std::vector<std::string> result;
      for (const auto& name : declared) {
        if (std::any_of(boundary.begin(), boundary.end(),
                        [&name] (const auto& tensor) {
                          return tensor.name == name;
                        })) {
          result.push_back(name);
        }
      }
      return result;
    };
    const auto stateInputs = localNames(
      projection.generationContract.stateInputNames,
      projection.assemblyContract().expectedInputs);
    const auto stateOutputs = localNames(
      projection.generationContract.stateOutputNames,
      projection.assemblyContract().expectedOutputs);
    if (stateInputs.empty() && stateOutputs.empty() &&
        (canonicalEntries || (spec.entryContract &&
         spec.entryContract->stateSuccessorByInputGraphName.empty()))) {
      spec.metadata.erase("statefulModel");
      spec.metadata.erase("stateInputNames");
      spec.metadata.erase("stateOutputNames");
      return;
    }
    if (stateInputs.empty() || stateInputs.size() != stateOutputs.size()) {
      throw std::invalid_argument(
        "generation state contract does not match prepared role boundary");
    }
    const auto join = [] (const std::vector<std::string>& values) {
      std::ostringstream result;
      for (std::size_t index = 0; index < values.size(); ++index) {
        if (index != 0) result << ',';
        result << values[index];
      }
      return result.str();
    };
    spec.metadata["statefulModel"] = "true";
    spec.metadata["stateInputNames"] = join(stateInputs);
    spec.metadata["stateOutputNames"] = join(stateOutputs);
    std::vector<std::string> inputNames;
    inputNames.reserve(projection.assemblyContract().expectedInputs.size());
    for (const auto& tensor : projection.assemblyContract().expectedInputs)
      inputNames.push_back(tensor.name);

    const auto& successorMap = projection.generationContract.stateSuccessorMap;
    if (!successorMap.empty()) {
      const auto pairs = parseNativeStateSuccessorMap(successorMap);
      std::vector<std::pair<std::string, std::string>> localPairs;
      for (const auto& item : pairs) {
        const bool localInput = containsName(stateInputs, item.first);
        const bool localOutput = containsName(stateOutputs, item.second);
        if (localInput != localOutput) {
          throw std::invalid_argument(
            "generation state successor map crosses a prepared role boundary");
        }
        if (localInput) {
          localPairs.push_back(item);
        }
      }
      if (localPairs.size() != stateOutputs.size()) {
        throw std::invalid_argument(
          "generation state successor map does not cover prepared role state");
      }
      std::ostringstream encoded;
      for (std::size_t index = 0; index < localPairs.size(); ++index) {
        if (index != 0) encoded << ',';
        encoded << localPairs[index].first << '=' << localPairs[index].second;
      }
      spec.metadata["stateSuccessorMap"] = encoded.str();
      spec.metadata["kvTensorMap"] = encoded.str();
    }

    const auto& position = projection.generationContract;
    if (!position.positionInputPolicy.empty()) {
      if (position.attentionMaskInputName.empty() ||
          position.positionIdsInputName.empty()) {
        throw std::invalid_argument(
          "generation position input policy has missing input names");
      }
      // The authenticated contract is global; downstream subgraphs may
      // consume derived position tensors instead of the original inputs.
      // A partially present local position interface is still invalid.
      const bool hasLocalPositionInput =
        containsName(inputNames, position.attentionMaskInputName) ||
        containsName(inputNames, position.positionIdsInputName) ||
        (!position.cachePositionInputName.empty() &&
         containsName(inputNames, position.cachePositionInputName));
      if (!hasLocalPositionInput) {
        return;
      }
      if (!containsName(inputNames, position.attentionMaskInputName) ||
          !containsName(inputNames, position.positionIdsInputName) ||
          (!position.cachePositionInputName.empty() &&
           !containsName(inputNames, position.cachePositionInputName))) {
        throw std::invalid_argument(
          "generation position input policy does not match prepared role boundary");
      }
      spec.metadata["positionInputPolicy"] = position.positionInputPolicy;
      spec.metadata["attentionMaskInputName"] = position.attentionMaskInputName;
      spec.metadata["positionIdsInputName"] = position.positionIdsInputName;
      if (!position.cachePositionInputName.empty()) {
        spec.metadata["cachePositionInputName"] = position.cachePositionInputName;
      }
    }
  }

}

} // namespace ndnsf::di
