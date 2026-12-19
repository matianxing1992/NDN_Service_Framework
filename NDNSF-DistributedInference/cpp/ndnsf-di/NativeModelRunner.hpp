#ifndef NDNSF_DISTRIBUTED_INFERENCE_NATIVE_MODEL_RUNNER_HPP
#define NDNSF_DISTRIBUTED_INFERENCE_NATIVE_MODEL_RUNNER_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/dataflow-types.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ExecutionEvidence.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePortableKv.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderResidencyV4.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"

#include <cstdint>
#include <cstddef>
#include <future>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace ndnsf::di {

struct NativeRequestControl;
struct NativeSubgraphEntryContract;
struct NativeSelectionProjectionV3;
class AutomaticOnnxRequestBinding;
class ManagedLlamaSidecar;
namespace deepseek { struct GgufPipelineMaterials; }

struct NativeModelRunnerSpec
{
  std::string role;
  std::string kind;
  std::string backend;
  std::string path;
  std::map<std::string, std::string> metadata;
  // Optional owner kept by a runner while it opens/uses request-backed
  // material.  Cache publication clears this field from the immutable
  // metadata template so an entry cannot pin its own lease indefinitely.
  std::shared_ptr<const void> lifetime;
  // Provider-owned authorization lease for a protected resident session.  It
  // is deliberately separate from lifetime: the session cache may retain an
  // opaque ORT session, but this lease is acquired per request and never
  // carries a ProtectedRuntime or content key into the cache.
  std::shared_ptr<const void> protectedResidentUse;
  // Exact request-independent placement identity retained by cache owners.
  // It contains no path, grant, request id, plaintext, or model bytes.
  std::optional<NativeProviderResidencyIdentityV4> residencyIdentity;
  // Verified single-CALL boundary of an ordinary whole-region artifact. Reconstructed by
  // assembly/preparation; stripped from artifact-cache templates and rebound to each plan.
  // Immutable values only, without a request or authorization owner.
  std::shared_ptr<const NativeSubgraphEntryContract> entryContract;
  // Rebound from the authenticated CALLs when the multi-entry runner is prepared.
  std::vector<std::string> dependencyInputWarmupEntries{};
  bool deferDependencyInputWarmup = false;
  // C15: a plan whose kernel ABI names custom ONNX domains must be executed by a
  // session that registered the matching custom-op library. The library path is
  // explicit or comes from NDNSF_DI_CUSTOM_OPS_LIBRARY; a required domain without
  // a library fails before the session is created.
  std::string customOpsLibraryPath;
  /** When set, the library file must hash to this canonical sha256 digest. */
  std::string customOpsLibraryDigest;
  std::vector<std::string> requiredCustomOpDomains;
  /** Custom op type names the sealed kernel ABI binds; recorded for admission. */
  std::vector<std::string> requiredCustomOpTypes;
  std::shared_ptr<const deepseek::GgufPipelineMaterials> ggufPipelineMaterials;
  /** Live sidecar started for this authorized whole-model role. */
  std::shared_ptr<ManagedLlamaSidecar> preparedLlamaSidecar;
  // Ordered SUM sites of a Provider-compiled ONNX interval. Set by the native assembler.
  std::vector<std::string> onnxExchangeSteps{};
  // Provider-owned terminal sampling output. Only the last sequence row is consumed.
  std::string onnxLastSequenceRowOutput{};
  /** CPU intra-op budget including the calling thread. */
  std::uint32_t onnxCpuThreads = 1;
};

/** Resolve the custom-op library for one runner and fail closed when a required
 *  domain has no library. Returns an empty string when no custom ops are needed.
 */
std::string
nativeRunnerCustomOpsLibrary(const NativeModelRunnerSpec& spec);

/** Immutable binding shared by observations from the same request and role. */
struct NativeBackendExecutionIdentity
{
  std::string requestId;
  std::string sessionId;
  std::string role;
  std::string providerBootId;
  std::uint64_t attemptEpoch = 0;

  bool
  matches(const RoleExecutionContext& context) const noexcept
  {
    return requestId == context.requestId && sessionId == context.sessionId &&
           role == context.role && providerBootId == context.providerBootId &&
           attemptEpoch == context.attemptEpoch;
  }
};

/** One backend call; negative CPU counters mean that clock is unavailable. */
struct NativeBackendExecutionTiming
{
  // Snapshot copies share immutable identity without allocating new strings.
  std::shared_ptr<const NativeBackendExecutionIdentity> identity;
  std::uint64_t inferenceEpoch = 0;
  std::int64_t startedSteadyNs = 0;
  std::int64_t finishedSteadyNs = 0;
  std::int64_t startedProcessCpuNs = -1;
  std::int64_t finishedProcessCpuNs = -1;
  std::int64_t startedThreadCpuNs = -1;
  std::int64_t finishedThreadCpuNs = -1;
  // Run and any required output synchronization completed, not the request.
  bool completed = false;

  bool
  matches(const RoleExecutionContext& context) const noexcept
  {
    return identity && identity->matches(context) && inferenceEpoch == context.inferenceEpoch;
  }
};

/**
 * Runtime transfer/state counters and latest backend call owned by an adapter.
 *
 * The counters deliberately distinguish model state movement from ordinary
 * activation/control I/O.  They are metadata-only evidence; no tensor bytes
 * or opaque state contents are exposed through this structure.
 */
struct NativeRuntimeMetrics
{
  std::uint64_t stateDeviceToHostBytes = 0;
  std::uint64_t stateHostToDeviceBytes = 0;
  std::uint64_t activationInputBytes = 0;
  std::uint64_t activationOutputBytes = 0;
  std::uint64_t activationHostToDeviceBytes = 0;
  std::uint64_t activationDeviceToHostBytes = 0;
  std::uint64_t controlBytes = 0;
  std::uint64_t stateInputHits = 0;
  std::uint64_t stateInputMisses = 0;
  std::uint64_t stateRecomputes = 0;
  std::uint64_t stateReleases = 0;
  // Unlike the counters above, this is one call rather than a cumulative total.
  // Consumers must check its context: a shared runner may have advanced between
  // run() returning and runtimeMetricsSnapshot(). It is not a streamed-loop sum.
  std::optional<NativeBackendExecutionTiming> lastBackendExecution;
};

/**
 * A reference to adapter-owned request state.  The token is deliberately
 * opaque to the coordinator and ProviderRoleWorker: it identifies a
 * Provider-local transaction, but never contains tensor bytes or a device
 * pointer.  An adapter may retain the state in either device or host ORT
 * memory; the handle remains the same small control-plane reference.
 */
struct NativeOpaqueStateHandleV1
{
  std::string providerIdentity;
  std::string providerBootId;
  std::string sessionId;
  std::string role;
  std::string token;
  std::uint64_t stateInferenceEpoch = 0;

  void
  validate() const;
};

/**
 * Provider-owned conversation state reference.  The coordinator may carry
 * this value across the store boundary, but it never contains tensor bytes or
 * a device address.  The adapter owns the state named by conversationKey.
 */
struct NativeConversationStateHandleV1
{
  NativeOpaqueStateHandleV1 opaque;
  std::string conversationKey;
  std::size_t logicalBytes = 0;

  void
  validate() const;
};

/** Port bindings of a prepared suffix of a sealed execution template. */
struct NativeStepInterval
{
  using Port = std::pair<std::string, std::string>;

  std::string firstStep;
  std::map<Port, std::string> inputs;
  std::map<Port, std::string> outputs;
};

class NativeModelRunner
{
public:
  NativeModelRunner();
  virtual ~NativeModelRunner() noexcept;

  /**
   * Stable identity for this runner instance.  ProviderRoleWorker uses this
   * value when it keys its exact-forward output cache; object addresses are
   * unsuitable because a newly-created runner may reuse a retired address.
   */
  std::uint64_t
  cacheIdentity() const;

  virtual std::map<std::string, TensorBundle>
  run(const RoleExecutionContext& ctx) = 0;

  /** The worker owns admission and exchange for a compiled suffix. */
  virtual const NativeStepInterval*
  stepInterval() const noexcept { return nullptr; }

  /**
   * Execute one request-scoped incremental generation on the same native
   * runner/session.  The default is deliberately unsupported: ordinary role
   * runners remain one-shot and ProviderRoleWorker falls back to run().  A
   * streaming adapter must return the final role outputs only after every
   * externally visible event has been accepted by ctx.streamEventSink.
   */
  virtual std::optional<std::map<std::string, TensorBundle>>
  runStreamed(const RoleExecutionContext& ctx);

  /**
   * Return a Provider-local token preselected by the adapter for the exact
   * terminal epoch named by sessionId/lineage, or nullopt when unsupported.
   * The default keeps the ordinary logits path; this is not a wire contract
   * and does not create a second sampling port.
   */
  virtual std::optional<std::int64_t>
  localGreedyToken(const std::string&, const GenerationEpochLineageV1&) const
  {
    return std::nullopt;
  }

  virtual const std::optional<ExecutionEvidence>&
  executionEvidence() const;

  virtual std::optional<ExecutionEvidence>
  executionEvidenceSnapshot() const;

  /** Return adapter-owned metadata counters for the current Provider. */
  virtual std::optional<NativeRuntimeMetrics>
  runtimeMetricsSnapshot() const;

  /** Return only the most recent backend execution timing when available. */
  virtual std::optional<NativeBackendExecutionTiming>
  lastBackendExecution() const;

  /** Whether this adapter owns streamed state behind an opaque handle. */
  virtual bool
  supportsOpaqueStateHandles() const;

  /** Return the current Provider-local state transaction handle, if any. */
  virtual std::optional<NativeOpaqueStateHandleV1>
  stateHandleSnapshot(const std::string& sessionId) const;

  /** Release request-scoped opaque adapter state after terminal cleanup. */
  virtual void
  releaseSessionState(const std::string& sessionId);

  /** Whether this runner can retain conversation state without a bundle. */
  virtual bool
  supportsConversationStateTransfer() const;

  /** Whether complete typed conversation tensors can be transferred. */
  virtual bool
  supportsPortableConversationState() const;

  /** Export committed state under mandatory allocation/cancellation bounds.
   * Returned process-local plaintext must be protected before publication.
   * The caller retains the runner and its state owner throughout this call.
   */
  virtual NativePortableKvSnapshotV1
  exportConversationState(const NativeConversationStateHandleV1& state,
                          const DecodeStateIdentityV1& committedIdentity,
                          const NativePortableKvLimitsV1& limits);

  /** Atomically install state under a fresh, locally authorized identity.
   * Unsupported adapters reject; failure must not publish a partial handle.
   */
  virtual NativeConversationStateHandleV1
  importConversationState(const NativePortableKvSnapshotV1& snapshot,
                          const DecodeStateIdentityV1& destinationIdentity,
                          const std::string& destinationConversationKey,
                          const NativePortableKvLimitsV1& limits);

  /** Move request-local adapter state into a Provider-owned conversation key. */
  virtual std::optional<NativeConversationStateHandleV1>
  promoteSessionStateToConversation(const std::string& sessionId,
                                    const std::string& conversationKey);

  /** Bind a retained conversation state as the initial state for a new session. */
  virtual bool
  restoreConversationState(const NativeConversationStateHandleV1& state,
                           const std::string& sessionId);

  /** Perform real adapter-owned GPU-to-host movement for one conversation. */
  virtual bool
  pauseConversationStateToHost(const NativeConversationStateHandleV1& state);

  /** Perform real adapter-owned host-to-GPU movement for one conversation. */
  virtual std::future<bool>
  prefetchConversationStateToGpu(const NativeConversationStateHandleV1& state);

  /** Cancel an in-flight adapter prefetch, if supported. */
  virtual bool
  cancelConversationStatePrefetch(const NativeConversationStateHandleV1& state);

  /** Release all adapter-owned buffers for one conversation state. */
  virtual bool
  releaseConversationState(const NativeConversationStateHandleV1& state);

  /** Check current automatic source/shape binding before executable readiness.
   * Default runners do not support automatic models. Never retain the current
   * projection, authorization callback or request control in a shared runner.
   */
  virtual std::shared_ptr<const AutomaticOnnxRequestBinding>
  validateAutomaticRequestBinding(const NativeSelectionProjectionV3& projection,
                                  const NativeRequestControl& control) const;

  /** Build an owned successor in input layout. Default supports legacy rename only.
   * Automatic adapters validate their actual binding and source-specific geometry.
   */
  virtual std::vector<NamedTensor>
  makeStateFeedback(const std::vector<NamedTensorView>& raw,
                    const std::vector<std::string>& inputNames,
                    const std::vector<std::string>& outputNames,
                    const RoleExecutionContext& ctx) const;
};

/** Select raw state views and dispatch backend feedback before encoding a candidate.
 * All borrowed payloads remain owned by outputs until this synchronous call returns.
 */
TensorBundle
makeNativeProviderDecodeState(const NativeModelRunner* runner,
                              const std::map<std::string, TensorBundle>& outputs,
                              const std::vector<std::string>& inputNames,
                              const std::vector<std::string>& outputNames,
                              const RoleExecutionContext& ctx);

/** One result of the existing bounded preparation operation.
 * Reusable runners never retain the invocation's immutable binding.
 */
struct NativePreparedRunner
{
  NativePreparedRunner() = default;

  NativePreparedRunner(std::nullptr_t)
  {
  }

  template<typename T,
           std::enable_if_t<std::is_convertible_v<std::shared_ptr<T>,
                                                 std::shared_ptr<NativeModelRunner>>, int> = 0>
  NativePreparedRunner(std::shared_ptr<T> value)
    : runner(std::move(value))
  {
  }

  NativePreparedRunner(std::shared_ptr<NativeModelRunner> value,
                       std::shared_ptr<const AutomaticOnnxRequestBinding> binding)
    : runner(std::move(value))
    , automaticBinding(std::move(binding))
  {
  }

  std::shared_ptr<NativeModelRunner> runner;
  std::shared_ptr<const AutomaticOnnxRequestBinding> automaticBinding;
};

class LambdaModelRunner final : public NativeModelRunner
{
public:
  explicit LambdaModelRunner(RoleRunner runner,
                             std::optional<ExecutionEvidence> evidence = std::nullopt);

  std::map<std::string, TensorBundle>
  run(const RoleExecutionContext& ctx) final;

  const std::optional<ExecutionEvidence>&
  executionEvidence() const final;

private:
  RoleRunner m_runner;
  std::optional<ExecutionEvidence> m_evidence;
};

std::shared_ptr<NativeModelRunner>
makeNativeModelRunner(RoleRunner runner);

std::shared_ptr<NativeModelRunner>
makeNativeModelRunner(RoleRunner runner, ExecutionEvidence evidence);

class NativeModelRunnerFactory
{
public:
  virtual ~NativeModelRunnerFactory() = default;

  virtual std::shared_ptr<NativeModelRunner>
  create(const NativeModelRunnerSpec& spec) const = 0;
};

class RegistryNativeModelRunnerFactory final : public NativeModelRunnerFactory
{
public:
  using Creator = std::function<std::shared_ptr<NativeModelRunner>(
    const NativeModelRunnerSpec&)>;

  void
  registerBackend(std::string backend, Creator creator);

  void
  replaceBackend(std::string backend, Creator creator);

  void
  freeze();

  bool
  frozen() const noexcept { return m_frozen; }

  bool
  hasBackend(const std::string& backend) const;

  std::shared_ptr<NativeModelRunner>
  create(const NativeModelRunnerSpec& spec) const final;

private:
  std::map<std::string, Creator> m_creators;
  bool m_frozen = false;
};

} // namespace ndnsf::di

#endif // NDNSF_DISTRIBUTED_INFERENCE_NATIVE_MODEL_RUNNER_HPP
