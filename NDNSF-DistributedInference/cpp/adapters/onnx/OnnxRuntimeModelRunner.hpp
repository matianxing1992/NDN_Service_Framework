#ifndef NDNSF_DISTRIBUTED_INFERENCE_ONNX_RUNTIME_MODEL_RUNNER_HPP
#define NDNSF_DISTRIBUTED_INFERENCE_ONNX_RUNTIME_MODEL_RUNNER_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeModelRunner.hpp"

#include <vector>
#include <string>
#include <stdexcept>
#include <algorithm>
#include <cstdint>
#include <future>
#include <map>
#include <memory>
#include <optional>

namespace ndnsf::di {

/** Normalize the controlled cudnn workspace switch to "1"/"0".
 *
 * The runner and its resident-session cache key must agree on one spelling so
 * equivalent metadata (true/yes/on, false/no/off) cannot split the cache.
 */
std::string normalizeCudaWorkspaceSwitch(const std::string& value);

struct OnnxRuntimeProviderSelection;

/** Stable resident-session identity used as the cache key.
 *
 * Exposed so the cache-key contract (including the controlled CUDA switches)
 * can be asserted without constructing a runner. */
std::string nativeSessionIdentity(const NativeModelRunnerSpec& spec,
                                  const OnnxRuntimeProviderSelection& selection);

class OnnxRuntimeSessionCache;
struct OnnxProviderCpuPool;
struct AutomaticOnnxGenerationProbe;

/** Bounded scalar observations of one actual resident KV tensor, for qualification only. */
struct OnnxKvStateSample
{
  std::string inputName;
  std::string elementType;
  std::vector<std::int64_t> shape;
  std::vector<std::uint64_t> indices;
  std::vector<double> values;
};

/** Provider-owned synchronous probe. Implementations must not retain borrowed context. */
class OnnxKvStateObserver
{
public:
  virtual ~OnnxKvStateObserver() = default;
  virtual bool wants(const RoleExecutionContext& context) const = 0;
  virtual void record(const RoleExecutionContext& context,
                      std::vector<OnnxKvStateSample> samples) = 0;
};

inline constexpr std::size_t MAX_COMPLETE_ONNX_KV_ELEMENTS = 128U * 1024U;

/** Optional diagnostic capability. Ordinary observers retain their 16-point contract.
 * Complete observation rejects tensors beyond the configured element bound.
 * A separate interface preserves the existing observer vtable.
 */
class OnnxCompleteKvStateObserver
{
public:
  virtual ~OnnxCompleteKvStateObserver() = default;
  virtual bool wantsCompleteSmallState(const RoleExecutionContext& context) const = 0;
};

/** Optional synchronous observer of one named ONNX output for qualification. */
class OnnxOutputTensorObserver
{
public:
  virtual ~OnnxOutputTensorObserver() = default;
  virtual bool wantsOutput(const RoleExecutionContext& context, const std::string& name) const = 0;
  virtual void recordOutput(const RoleExecutionContext& context, OnnxKvStateSample tensor) = 0;
};

struct OnnxRuntimeProviderSelection
{
  std::string requestedProvider;
  std::string selectedProvider;
  std::string deviceId;
  bool usedCpuFallback = false;
};

/** Adapter-certified stateful I/O names for one persistent ORT session. */
struct StatefulOnnxIoContractV1
{
  std::vector<std::string> inputNames;
  std::vector<std::string> outputNames;
  std::vector<std::string> stateInputNames;
  std::vector<std::string> stateOutputNames;
  std::vector<std::string> stateFamilies{
    "attention_kv", "recurrent_state", "convolution_state"};
  // Dynamic-past models may use names that do not follow the legacy *_in /
  // *_out convention.  The adapter supplies an explicit output-to-input map
  // for those contracts; an empty map retains the legacy family rules.
  std::map<std::string, std::string> successorInputByOutput;

  std::string stateInputForOutput(const std::string& outputName) const
  {
    if (std::find(stateOutputNames.begin(), stateOutputNames.end(), outputName) ==
        stateOutputNames.end()) {
      throw std::invalid_argument(
        "stateful ONNX output has no declared successor input: " + outputName);
    }
    const auto mapped = successorInputByOutput.find(outputName);
    const auto inputName = mapped != successorInputByOutput.end()
      ? mapped->second
      : (outputName.size() > 4 &&
         outputName.compare(outputName.size() - 4, 4, "_out") == 0
           ? outputName.substr(0, outputName.size() - 4) + "_in"
           : std::string{});
    if (std::find(stateInputNames.begin(), stateInputNames.end(), inputName) ==
        stateInputNames.end()) {
      throw std::invalid_argument(
        "stateful ONNX output is missing its successor input: " + outputName);
    }
    return inputName;
  }

  void validate() const
  {
    if (inputNames.empty() || outputNames.empty()) {
      throw std::invalid_argument("stateful ONNX I/O contract is empty");
    }
    const auto uniqueNonEmpty = [] (const std::vector<std::string>& values,
                                    const char* label) {
      const auto duplicate = std::any_of(
        values.begin(), values.end(), [&values] (const std::string& value) {
          return value.empty() ||
                 std::count(values.begin(), values.end(), value) != 1;
        });
      if (duplicate) {
        throw std::invalid_argument(std::string("stateful ONNX I/O ") + label +
                                    " contains an empty or duplicate name");
      }
    };
    uniqueNonEmpty(inputNames, "inputs");
    uniqueNonEmpty(outputNames, "outputs");
    uniqueNonEmpty(stateInputNames, "state inputs");
    uniqueNonEmpty(stateOutputNames, "state outputs");
    if (stateInputNames.size() != stateOutputNames.size()) {
      throw std::invalid_argument(
        "stateful ONNX state input/output counts differ");
    }
    if (!stateFamilies.empty() && stateFamilies != std::vector<std::string>{
          "attention_kv", "recurrent_state", "convolution_state"}) {
      throw std::invalid_argument("stateful ONNX I/O state families are not canonical");
    }
    const auto contains = [] (const std::vector<std::string>& values,
                              const std::string& name) {
      return std::find(values.begin(), values.end(), name) != values.end();
    };
    for (const auto& family : stateFamilies) {
      if (!contains(stateInputNames, family + "_in") ||
          !contains(stateOutputNames, family + "_out") ||
          !contains(inputNames, family + "_in") ||
          !contains(outputNames, family + "_out")) {
        throw std::invalid_argument(
          "stateful ONNX I/O family is incomplete: " + family);
      }
    }
    if (stateFamilies.empty() && successorInputByOutput.size() != stateOutputNames.size()) {
      throw std::invalid_argument(
        "dynamic stateful ONNX I/O successor map is incomplete");
    }
    for (const auto& outputName : stateOutputNames) {
      stateInputForOutput(outputName);
    }
    for (const auto& inputName : stateInputNames) {
      if (successorInputByOutput.empty() &&
          (inputName.size() <= 3 ||
           inputName.compare(inputName.size() - 3, 3, "_in") != 0)) {
        throw std::invalid_argument(
          "stateful ONNX input has no declared predecessor output: " + inputName);
      }
      if (successorInputByOutput.empty()) {
        const auto outputName = inputName.substr(0, inputName.size() - 3) + "_out";
        if (!contains(stateOutputNames, outputName)) {
          throw std::invalid_argument(
            "stateful ONNX input is missing its predecessor output: " + inputName);
        }
      }
      else if (std::none_of(successorInputByOutput.begin(), successorInputByOutput.end(),
                            [&inputName] (const auto& item) {
                              return item.second == inputName;
                            })) {
        throw std::invalid_argument(
          "stateful ONNX input is missing its predecessor output: " + inputName);
      }
    }
  }
};

/** Adapter-certified graph inputs derived from authenticated token lineage. */
struct CausalPositionInputContractV1
{
  std::string policy;
  std::string attentionMaskInputName;
  std::string positionIdsInputName;
  std::string cachePositionInputName;

  void
  validate(const StatefulOnnxIoContractV1& io) const;
};

std::map<std::string, TensorBundle>
materializeCausalPositionInputsV1(
  const CausalPositionInputContractV1& contract,
  const StatefulOnnxIoContractV1& io,
  const GenerationEpochLineageV1& lineage,
  std::uint32_t newTokenCount);

OnnxRuntimeProviderSelection
resolveOnnxRuntimeProviderSelection(const NativeModelRunnerSpec& spec,
                                    const std::vector<std::string>& availableProviders);

class OnnxRuntimeModelRunner final : public NativeModelRunner
{
public:
  /** Execute a local immutable FP32 suite in an isolated, deadline-bound process. */
  static NativeJson benchmark(const NativeModelRunnerSpec& config,
                              const std::string& suiteDigest);

  explicit OnnxRuntimeModelRunner(NativeModelRunnerSpec spec);
  explicit OnnxRuntimeModelRunner(
    NativeModelRunnerSpec spec,
    std::shared_ptr<OnnxRuntimeSessionCache> sessionCache);
  OnnxRuntimeModelRunner(NativeModelRunnerSpec spec,
                         std::shared_ptr<OnnxRuntimeSessionCache> sessionCache,
                         std::shared_ptr<OnnxKvStateObserver> stateObserver);
  OnnxRuntimeModelRunner(NativeModelRunnerSpec spec,
                         std::shared_ptr<OnnxRuntimeSessionCache> sessionCache,
                         std::shared_ptr<OnnxKvStateObserver> stateObserver,
                         std::shared_ptr<OnnxProviderCpuPool> pool);
  ~OnnxRuntimeModelRunner() final;

  std::shared_ptr<const AutomaticOnnxRequestBinding>
  validateAutomaticRequestBinding(const NativeSelectionProjectionV3& projection,
                                  const NativeRequestControl& control) const final;

  std::vector<NamedTensor>
  makeStateFeedback(const std::vector<NamedTensorView>& raw,
                    const std::vector<std::string>& inputNames,
                    const std::vector<std::string>& outputNames,
                    const RoleExecutionContext& ctx) const final;

  std::map<std::string, TensorBundle>
  run(const RoleExecutionContext& ctx) final;

  void
  releaseSessionState(const std::string& sessionId) final;

  std::optional<std::map<std::string, TensorBundle>>
  runStreamed(const RoleExecutionContext& ctx) final;

  const std::optional<ExecutionEvidence>&
  executionEvidence() const final;

  std::optional<ExecutionEvidence>
  executionEvidenceSnapshot() const final;

  std::optional<NativeRuntimeMetrics>
  runtimeMetricsSnapshot() const final;

  bool
  supportsOpaqueStateHandles() const final;

  std::optional<NativeOpaqueStateHandleV1>
  stateHandleSnapshot(const std::string& sessionId) const final;

  bool
  supportsConversationStateTransfer() const final;

  bool
  supportsPortableConversationState() const final;

  NativePortableKvSnapshotV1
  exportConversationState(const NativeConversationStateHandleV1& state,
                          const DecodeStateIdentityV1& committedIdentity,
                          const NativePortableKvLimitsV1& limits) final;

  NativeConversationStateHandleV1
  importConversationState(const NativePortableKvSnapshotV1& snapshot,
                          const DecodeStateIdentityV1& destinationIdentity,
                          const std::string& destinationConversationKey,
                          const NativePortableKvLimitsV1& limits) final;

  std::optional<NativeConversationStateHandleV1>
  promoteSessionStateToConversation(const std::string& sessionId,
                                    const std::string& conversationKey) final;

  bool
  restoreConversationState(const NativeConversationStateHandleV1& state,
                           const std::string& sessionId) final;

  bool
  pauseConversationStateToHost(const NativeConversationStateHandleV1& state) final;

  std::future<bool>
  prefetchConversationStateToGpu(const NativeConversationStateHandleV1& state) final;

  bool
  cancelConversationStatePrefetch(const NativeConversationStateHandleV1& state) final;

  bool
  releaseConversationState(const NativeConversationStateHandleV1& state) final;

private:
  enum class InvocationKind { REQUEST, MODEL_WARMUP };
  class SharedSession;
  class Impl;
  std::map<std::string, TensorBundle>
  runImpl(const RoleExecutionContext& ctx, InvocationKind kind,
          AutomaticOnnxGenerationProbe* modelProbe = nullptr);
  std::optional<std::map<std::string, TensorBundle>>
  runStreamedImpl(const RoleExecutionContext& ctx);
  void initializeEvidence();
  void warmup();
  static std::shared_ptr<void>
  loadSharedSession(const NativeModelRunnerSpec& spec,
                    const std::shared_ptr<OnnxProviderCpuPool>& pool);
  OnnxRuntimeModelRunner(NativeModelRunnerSpec spec,
                         std::shared_ptr<SharedSession> sharedSession,
                         bool runWarmup);
  NativeModelRunnerSpec m_spec;
  std::optional<ExecutionEvidence> m_evidence;
  std::unique_ptr<Impl> m_impl;
};

void
registerOnnxRuntimeBackend(RegistryNativeModelRunnerFactory& factory);

void
registerOnnxRuntimeBackend(
  RegistryNativeModelRunnerFactory& factory,
  std::shared_ptr<OnnxRuntimeSessionCache> sessionCache);

void
registerOnnxRuntimeBackend(RegistryNativeModelRunnerFactory& factory,
                           std::shared_ptr<OnnxRuntimeSessionCache> sessionCache,
                           std::shared_ptr<OnnxKvStateObserver> stateObserver,
                           std::function<std::shared_ptr<NativeModelRunner>(
                             const NativeModelRunnerSpec&,
                             std::shared_ptr<NativeModelRunner>)> decorate = {});

/** Use a single pool only when this factory owns the Provider process. */
void
registerOnnxRuntimeBackend(RegistryNativeModelRunnerFactory& factory,
                           std::shared_ptr<OnnxRuntimeSessionCache> sessionCache,
                           std::shared_ptr<OnnxKvStateObserver> stateObserver,
                           std::function<std::shared_ptr<NativeModelRunner>(
                             const NativeModelRunnerSpec&,
                             std::shared_ptr<NativeModelRunner>)> decorate,
                           std::uint32_t processCpuThreads);

} // namespace ndnsf::di

#endif // NDNSF_DISTRIBUTED_INFERENCE_ONNX_RUNTIME_MODEL_RUNNER_HPP
