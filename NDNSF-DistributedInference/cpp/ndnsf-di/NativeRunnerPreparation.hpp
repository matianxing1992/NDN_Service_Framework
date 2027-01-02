#ifndef NDNSF_DI_NATIVE_RUNNER_PREPARATION_HPP
#define NDNSF_DI_NATIVE_RUNNER_PREPARATION_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeModelRunner.hpp"

#include <filesystem>

namespace ndnsf::di {

class OnnxKvStateObserver;
class OnnxRuntimeSessionCache;
class LlamaChatResponseCache;

namespace deepseek { class GgufResidentSlot; }

void registerMaintainedNativeProviderBackends(RegistryNativeModelRunnerFactory& factory,
  std::shared_ptr<OnnxRuntimeSessionCache> sessionCache,
  std::shared_ptr<OnnxKvStateObserver> stateObserver = {},
  std::string wanDenoiseLoop = {});

/** For a standalone Provider owning the first ORT environment in its process. */
void registerMaintainedNativeProviderBackends(RegistryNativeModelRunnerFactory& factory,
  std::shared_ptr<OnnxRuntimeSessionCache> sessionCache,
  std::shared_ptr<OnnxKvStateObserver> stateObserver,
  std::string wanDenoiseLoop, std::uint32_t processCpuThreads);

/** Local manifest entries for file-backed GGUF roles, independent of Selection. */
struct NativeGgufPipelineDeployment
{
  std::string backend;
  std::string backendAbi;
  std::string modelManifestDigest;
  std::string materialIndexDigest;
  std::filesystem::path materialIndex;
  std::filesystem::path roleIndex;
  std::filesystem::path shardDirectory;
  std::string cpuLimits;
  std::string cudaLimits;
  std::map<std::string, std::string> runnerOptions;
  /** Opt-in local manifest flag for a folder role. */
  bool keepModelResident = false;
  bool reportResidentDeviceMemory = false;
  /** Provider-owned single child slot when `keepModelResident` is set. */
  std::shared_ptr<deepseek::GgufResidentSlot> residentSlot;
};

std::map<std::string, NativeGgufPipelineDeployment>
nativeGgufPipelineDeployments(const std::map<std::string, NativeModelRunnerSpec>& specs);

/** Read-only material root and a single resident process shared across admitted roles. */
struct NativeStrataCache
{
  explicit NativeStrataCache(std::filesystem::path directory);

  NativeGgufPipelineDeployment
  resolve(const NativeSelectionRoleV3& role) const;

  std::filesystem::path root;
  std::shared_ptr<deepseek::GgufResidentSlot> residentSlot;
};

/** Provider-local GGUF cache and CPU chat backend. No model is bound at startup. */
struct NativeGgufChatDeployment
{
  std::filesystem::path cacheRoot;
  std::filesystem::path executable;
  std::string executableDigest;
  std::uint32_t contextTokens = 0;
  std::shared_ptr<LlamaChatResponseCache> responseCache;
};

NativeGgufChatDeployment
loadNativeGgufChatDeployment(const std::filesystem::path& path);

/** Worker-side read of an exact stored model object under the current Selection key lease. */
using NativeStoredObjectReader = std::function<std::optional<ndn::Buffer>(const ndn::Name&)>;

/** Dispatch after authorization. The Provider owns local paths and pins. */
NativeModelRunnerSpec prepareMaintainedNativeRole(const NativeSelectionProjectionV3& projection,
  const std::function<NativeModelRunnerSpec()>& prepareOnnxRole,
  const std::map<std::string, NativeGgufPipelineDeployment>& ggufDeployments = {},
  const std::function<void()>& requireActive = {},
  const std::optional<NativeGgufChatDeployment>& ggufChat = {},
  const std::string& verifiedModelName = {},
  const std::string& verifiedRequester = {},
  const NativeStoredObjectReader& readStoredObject = {});

/** Decode the explicit input=successor map, rejecting malformed or duplicate bindings. */
std::vector<std::pair<std::string, std::string>>
parseNativeStateSuccessorMap(const std::string& encoded);

/** Provider-owned observations shared by all post-Selection model adapters. */
struct NativeRunnerPreparationContext
{
  std::string providerName;
  std::string providerBootId;
  std::uint64_t providerStartedAtMs = 0;
  std::string cacheDirectory;
};

/** Bind trusted observations after the adapter constructs its runner spec.
 * Adapter metadata cannot override this context. Authorization, leases and
 * cancellation remain owned by ProtectedRuntime and ProviderRoleWorker.
 */
void
bindNativeRunnerPreparationContext(NativeModelRunnerSpec& spec,
                                   const NativeSelectionProjectionV3& projection,
                                   const NativeRunnerPreparationContext& context);

} // namespace ndnsf::di

#endif
