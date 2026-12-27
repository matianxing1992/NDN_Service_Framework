#ifndef NDNSF_DISTRIBUTED_INFERENCE_DATAFLOW_TYPES_HPP
#define NDNSF_DISTRIBUTED_INFERENCE_DATAFLOW_TYPES_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/ConversationStateBinding.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/DecodeStateIdentity.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/GenerationEpochLineage.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/RuntimeTiming.hpp"

#include <ndn-cxx/util/span.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace ndnsf::di {

// Sealed step template types live in NativeExecutionPlan.hpp. A role only needs
// to carry a borrowed view of them, so they are declared here rather than
// including the planner from this shared value header.
struct NativeExecutionStepSpec;
struct NativeTrainingPlanV1;
struct NamedTensorView;
struct RoleExecutionContext;
class AutomaticOnnxRequestBinding;
class LocalDependencyDelivery;
struct TensorReadCredit;
class LocalPipelineDependencyIo;
class ProjectedTensorName;

// A value held in this process as typed host tensors rather than as an encoded
// bundle. It is defined beside the codec because it borrows `NamedTensorView`;
// only a forward declaration is needed here, and it must never enter a wire,
// plan or cache digest.
struct LocalTensorBundle;

struct TensorBundle
{
  std::string name;
  // Empty when `localTensors` carries the value. A wire bundle has one or the
  // other, never both: two valid representations of one value would make every
  // reader guess which is current.
  std::vector<uint8_t> payload;
  std::size_t expectedSegments = 0;
  std::size_t expectedBytes = 0;
  // Process-local typed value. Present only between hops that both accept it;
  // every network, checkpoint, Repo and Python boundary materializes `payload`
  // first. See C10/D7 in the 224 design.
  std::shared_ptr<const LocalTensorBundle> localTensors;
  // Runtime-only observation shared between the worker result and the
  // dependency transport. It is never serialized into the tensor bundle.
  mutable std::shared_ptr<StageTransferObservation> transferObservation;
  // In-process admission of this value for one sealed consumer edge.
  std::shared_ptr<const LocalDependencyDelivery> localDelivery = {};
  // Keep a completed network read charged while its consumer retains the value.
  std::shared_ptr<const TensorReadCredit> readCredit = {};
};

/** Optional synchronous observation of an actual sealed SUM output. */
using NativeReductionObserver =
  std::function<void(const RoleExecutionContext&, const TensorBundle&)>;

/** Consume a borrowed tensor synchronously during an opt-in backend observation. */
using NativeTensorObserver = std::function<void(const NamedTensorView&)>;

/** Synchronously resolve one sealed exchange into backend-owned host storage. */
using NativeTensorExchange = std::function<void(const std::string&, const NamedTensorView&,
                                                ndn::span<std::uint8_t>)>;

/** Adapter-certified tensor-layout transition at one pipeline boundary. */
struct RedistributionSpec
{
  std::vector<std::uint64_t> producerRanks;
  std::vector<std::uint64_t> consumerRanks;
  std::string tensor;
  std::string operation;
  std::string epoch;
  std::string integrityDigest;
  std::string sourceLayoutDigest;
  std::string targetLayoutDigest;
  std::int64_t axis = -1;
  std::size_t temporaryMemoryBytes = 0;
  bool completeOutput = false;
};

/** Geometry sealed into the name and endpoint digest of a manifest-authenticated tensor.
 *
 * In fixed mode `sourceSegments` is the exact source count. In discovery mode it
 * is the signed upper bound and the authenticated root supplies the actual
 * count. `segmentPayloadBytes` always remains the exact chunk size.
 */
struct TensorSegmentManifestGeometry
{
  uint32_t sourceSegments = 0;
  uint32_t segmentPayloadBytes = 0;
  bool discoverSourceSegments = false;
  // A nonzero exact byte count selects two-party direction authentication.
  uint64_t memberBytes = 0;

  bool operator==(const TensorSegmentManifestGeometry& other) const noexcept
  {
    return sourceSegments == other.sourceSegments &&
           segmentPayloadBytes == other.segmentPayloadBytes &&
           discoverSourceSegments == other.discoverSourceSegments &&
           memberBytes == other.memberBytes;
  }
};

/** One independently admitted slice of a bounded epoch-zero prefill.
 *
 * `position` is the absolute token offset from the start of the authenticated
 * prefill prefix and `count` is the number of tokens in this slice, bounded to
 * 1..512 for the initially qualified slice size. Each slice has its own
 * admitted `inputsByScope`, while `generationInputTokenCount` and
 * `generationLineage` still describe the complete logical epoch. The offsets
 * are private Provider scheduling facts: they are not part of the plan,
 * lineage, cache key or any wire identity.
 */
struct PrefillChunkContext
{
  std::uint32_t position = 0;
  std::uint32_t count = 0;
};

struct DependencyEdge
{
  DependencyEdge() = default;

  DependencyEdge(std::string scope,
                 std::string producerRole,
                 std::string consumerRole,
                 std::string plannedDataName,
                 std::size_t expectedSegments = 0,
                 std::size_t expectedBytes = 0,
                 std::vector<std::string> tensors = {});

  std::string scope;
  std::string producerRole;
  std::string consumerRole;
  std::vector<std::string> consumerRoles;
  std::string plannedDataName;
  // Compact sealed Name TLV retained by a V3 role projection. It accelerates
  // presentation and fetch only: validation falls back to plannedDataName
  // unless this sidecar's canonical URI matches it exactly. Shared ownership
  // keeps ordinary edge copies from copying the payload.
  std::shared_ptr<const ProjectedTensorName> projectedTensorName;
  std::size_t expectedSegments = 0;
  std::size_t expectedBytes = 0;
  std::vector<std::string> tensors;
  // Concrete names selected from one logical transport bundle.  Empty keeps
  // the legacy one-name selection contract.
  std::vector<std::string> bundleTensorNames;
  std::string requestId;
  std::uint64_t attemptEpoch = 0;
  // Cross-Provider edges opt into the authenticated NDNSF_DATA_V1 profile.
  // Ordinary pipeline dependencies remain on the existing COLLAB-LARGE path.
  bool useNdnsfDataV1 = false;
  std::uint64_t collectiveOperationIndex = 0;
  std::string collectiveProducerRank;
  std::string collectiveSourceLayoutDigest;
  std::string collectiveTargetLayoutDigest;
  std::string collectiveTensorDigest;
  std::vector<RedistributionSpec> redistributions;
  // Rank identifiers from the adapter-certified redistribution edge for this
  // exact producer/consumer role projection.
  std::optional<std::uint64_t> redistributionProducerRank;
  std::optional<std::uint64_t> redistributionConsumerRank;
  // Request-scoped V3 projections use the ordinary Collaboration naming
  // contract when no explicit plannedDataName is sealed.
  std::string transportScope;
  std::string producerProvider;
  std::string topicPrefix;
  // A sealed pair or verified manifest supplies exact counts within maxSegments.
  bool declaredByV3 = false;
  // Advisory early transport sizing, separate from expected byte/count checks.
  std::uint64_t prefetchBundleBytes = 0;
  std::uint64_t prefetchSegmentBytes = 0;
  bool inlineFirstSegment = false;
  std::optional<TensorSegmentManifestGeometry> segmentManifest;
  // Exact geometry is sealed in the endpoint or derived from an expert dispatch.
  bool memberOnlyDataPlane = false;
  std::string manifestDataName;
  std::size_t maxSegments = 0;
  std::string endpointDigest;
  std::string executionObjectDigest;
  std::string planDigest;
  std::string manifestContractDigest;
  std::string tensorDigest;
  std::string layoutDigest;
  std::string securityProfile;
  std::string operationKind;
  std::uint64_t round = 0;
  std::uint64_t namingOperationStride = 0;
  std::uint64_t microbatch = 0;
  // Bounded epoch-zero prefill scheduling facts. `prefillTokenCount` is the
  // complete admitted prompt length; `prefillChunk` is this ordered slice.
  // Both are derived from the signed base endpoint and never serialized.
  std::uint32_t prefillTokenCount = 0;
  std::optional<PrefillChunkContext> prefillChunk;
  std::uint64_t noProgressDeadlineMs = 0;
  std::uint64_t hardDeadlineMs = 0;
  // Step binding for a sealed tensor-parallel edge. The worker matches a step's
  // remote input to exactly this edge through these fields; matching on
  // tensors[0] or a shared slot name would be the guess C4 forbids. All four
  // stay empty for an ordinary pipeline edge, so its behaviour is unchanged.
  std::string producerStepId;
  std::string producerSlotId;
  std::string consumerStepId;
  std::string consumerSlotId;
  // N5 naming coordinates copied from the sealed endpoint. Empty means the endpoint was produced before the row
  // existed and the edge keeps the legacy name schema. The phase is not stored: it is derivable from the round and
  // the operation stride, and deriving it keeps a cached projection identical to a fresh one.
  std::string namingStepId;
  std::uint64_t namingLayerBegin = 0;
  std::uint64_t namingLayerEnd = 0;
  std::string namingPortId;
  std::string namingCapabilityDigest;
  std::string publicRequestId;
};

/** Evidence of one local delivery admitted by both endpoints of a pipeline edge. */
class LocalDependencyDelivery final
{
  friend class LocalPipelineDependencyIo;
  friend void validateAdmittedTensorBundleForEdge(const DependencyEdge&, const TensorBundle&);

  explicit LocalDependencyDelivery(const DependencyEdge& edge);
  LocalDependencyDelivery(const LocalDependencyDelivery&) = delete;

  bool matches(const DependencyEdge& edge) const noexcept;

  const std::string m_requestId;
  const std::uint64_t m_attempt;
  const std::string m_planDigest;
  const std::string m_scope;
  const std::string m_producerRole;
  const std::string m_consumerRole;
  const std::string m_plannedDataName;
  const std::string m_endpointDigest;
  const std::string m_executionObjectDigest;
  const std::uint64_t m_round;
};

/** Fail closed unless a dependency bundle is complete for its sealed edge.
 * V3 uses the runtime manifest's concrete segment/byte counts, while legacy
 * edges may retain zero as an unspecified count. */
void
validateTensorBundleForEdge(const DependencyEdge& edge,
                            const TensorBundle& bundle,
                            bool requireReconstructed = true);

/** Adopt a verified wire bundle or a local delivery for this exact consumer edge. */
void
validateAdmittedTensorBundleForEdge(const DependencyEdge& edge, const TensorBundle& bundle);

/** Transport identity for one consumer edge, taken from a certified projection.
 *
 * The sealed plan says who produces what; a certified projection says how the value
 * crosses the network. A networked run needs both on the same runtime edge, so this is
 * the join between them.
 */
struct NativeEdgeEndpointBinding
{
  std::string producerRole;
  std::string consumerRole;
  // Discriminators. A role pair is not unique: one layer produces both an attention
  // and an MLP partial for the same peer, and every layer does it again. The binding
  // therefore names the dependency it belongs to and the step/slot pair on each side,
  // and every field present must match the runtime edge exactly.
  std::string dependencyId;
  std::string operationKind;
  std::string producerStepId;
  std::string producerSlotId;
  std::string consumerStepId;
  std::string consumerSlotId;
  std::string endpointDigest;
  std::string manifestDataName;
  std::string plannedDataName;
  std::string tensorDigest;
  std::string layoutDigest;
  std::string targetLayoutDigest;
  std::string securityProfile;
  std::string groupId;
  std::size_t maxSegments = 0;
  std::uint64_t noProgressDeadlineMs = 0;
  std::uint64_t hardDeadlineMs = 0;
};

struct RoleSpec
{
  RoleSpec() = default;

  RoleSpec(std::string role,
           std::vector<DependencyEdge> inputs,
           std::vector<DependencyEdge> outputs,
           std::string requestId = {},
           std::uint64_t attemptEpoch = 0)
    : role(std::move(role))
    , inputs(std::move(inputs))
    , outputs(std::move(outputs))
    , requestId(std::move(requestId))
    , attemptEpoch(attemptEpoch)
  {
  }

  std::string role;
  std::vector<DependencyEdge> inputs;
  std::vector<DependencyEdge> outputs;
  // Ordered prefill-only slices after the normal initial edge. The first slice
  // stays in `inputs`/`outputs` so its lineage and ordinary readiness path are
  // unchanged; these vectors are consumed one slice at a time in microbatch
  // order and are deliberately not a wait-all readiness set.
  std::vector<DependencyEdge> prefillInputs;
  std::vector<DependencyEdge> prefillOutputs;
  std::string requestId;
  std::uint64_t attemptEpoch = 0;
  // Request-scoped inference epoch. Epoch zero is prefill; every later epoch
  // must consume the Provider-owned state committed by its direct predecessor.
  std::uint64_t inferenceEpoch = 0;
  // Local monotonic deadline admitted by the invocation owner. Never serialized
  // or included in plan/cache identity; unchanged across token epochs/resumes.
  std::optional<std::chrono::steady_clock::time_point> executionDeadline;
  // Observation owner only; never serialized or included in execution/cache identity.
  std::shared_ptr<class NativeWorkStatistics> workStatistics;
  bool collectWorkerDiagnostics = true;
  // Canonical model-token lineage shared by every role in this inference
  // epoch. The worker binds edge-local producer/consumer fields before
  // publishing it inside the encrypted dependency payload.
  std::optional<GenerationEpochLineageV1> generationLineage;
  std::vector<std::string> stateInputNames;
  std::vector<std::string> stateOutputNames;
  // Exact adapter-certified state identities for this transition. Prefill has
  // no predecessor; every decode epoch carries both values. The Provider
  // runtime compares the predecessor before invoking the runner and stages the
  // candidate only after execution succeeds.
  std::optional<DecodeStateIdentityV1> predecessorDecodeStateIdentity;
  std::optional<DecodeStateIdentityV1> candidateDecodeStateIdentity;
  // A resumed conversation Request may explicitly restore one exact
  // Provider-local state entry.  This is separate from the request-local
  // predecessor/candidate transition above: the binding names the retained
  // prior state, while the candidate identity must belong to this fresh
  // request/generation.  The runtime injects the restored bundle only after
  // exact lookup succeeds; callers may not provide the internal scope.
  std::optional<ConversationStateBinding> conversationStateBinding;
  std::uint64_t conversationStateLookupNowMs = 0;
  // The ordinary role path commits state after worker publication.  The epoch
  // coordinator defers this commit until its token/feedback publication has
  // also been accepted.
  bool deferStateCommit = false;
  // Request-scoped native streamed execution. CUDA adapters retain state in
  // their own device bindings and expose only an opaque Provider-local handle;
  // CPU adapters continue to use the ordinary host-tensor representation.
  bool streamingStateExecution = false;
  // Sealed token-local step template this role must execute. Empty keeps the
  // legacy whole-role path, which is why every existing role is unaffected.
  // A role that carries steps cannot be executed by a runner that only knows
  // how to run a whole role, so the worker must not silently fall back.
  //
  // Per C4 the worker matches a step's remote input to exactly one declared
  // role input by consumer step and slot; the sealed dependency records that
  // binding, which is what the worker reads at readiness instead of matching
  // tensors or slot names.
  std::shared_ptr<const std::vector<NativeExecutionStepSpec>> steps;
  std::string stepPlanVersion;
  // Sealed bounded training template this role executes. Present only for a
  // training role, which carries no step template; the immutable template
  // travels with the role so the Provider can reconstruct the training
  // computation from the admitted role alone.
  std::shared_ptr<const NativeTrainingPlanV1> training;
  // Provider-local qualification, never part of a plan or artifact cache key.
  NativeReductionObserver observeReduction;
  bool captureBackendTensors = false;
  // Nonzero selects bounded, private GGUF observation files for this provider.
  std::uint64_t ggufBlockCaptureBytes = 0;
  std::string providerBootId;
  // Process-local scheduling policy for ordinary sealed roles.
  bool stepScopedDependencyReads = false;
  std::size_t dependencyReadWidth() const;
  std::uint64_t tensorDegree = 1;
  // Process-local immutable admission, retained independently of runner reuse.
  std::shared_ptr<const AutomaticOnnxRequestBinding> automaticBinding;
  // The stateless Selection handler consumes terminal slots and this response
  // scope. With no scope policy, preserve the full public worker result.
  std::optional<std::string> publishedStepResponseScope;
  // The Provider has assigned fetch completions to an executor independent of this role.
  bool independentStepCompletions = false;
};

/** Attach certified endpoints to a role spec's edges.
 *
 * Each binding is matched to exactly one input or output edge by producer and consumer
 * role. An edge that carries DATA_V1 and matches no binding is refused, and so is a
 * binding that matches no edge: either would leave the run looking configured while an
 * edge could never be published or fetched.
 *
 * @returns How many edges were bound.
 * @throws std::invalid_argument on a missing or ambiguous match.
 */
std::size_t
bindNativeEdgeEndpoints(RoleSpec& spec,
                        const std::vector<NativeEdgeEndpointBinding>& bindings);


struct RoleExecutionContext
{
  using StreamEventSink = std::function<bool(const std::vector<std::uint8_t>&)>;

  std::shared_ptr<class NativeWorkStatistics> workStatistics;

  std::string sessionId;
  std::string role;
  std::string requestId;
  // Stable Provider boot identity propagated from the selected decode-state
  // binding into adapter-owned phase records.  It is metadata only; no model
  // or state bytes cross this boundary.
  std::string providerBootId;
  std::uint64_t attemptEpoch = 0;
  std::uint64_t inferenceEpoch = 0;
  // Set only while a stateful adapter owns an entire streamed decode loop.
  // CUDA state outputs remain in the adapter's persistent device bindings for
  // intermediate epochs; the adapter exports one final state bundle only
  // after the stream has reached a terminal token so Provider state
  // bookkeeping can commit the request atomically.
  bool streamingStateExecution = false;
  // Ask the adapter for typed host outputs instead of encoded bytes. This is a
  // representation preference only: it grants nothing, changes no session
  // option or identity, and is never read from configuration. The Qwen parent
  // sets it on a child whose step it has already validated; CUDA, legacy PP and
  // standalone reference runs leave it false and keep the wire path.
  bool preferLocalTensorOutputs = false;
  // Authenticated logical token lineage for this exact role/epoch.  Adapter
  // runners use it only to materialize graph-declared positional inputs; it
  // is copied from the sealed RoleSpec and never inferred from activation
  // tensor shape or application-controlled metadata.
  std::optional<GenerationEpochLineageV1> generationLineage;
  // Number of newly admitted logical tokens represented by this invocation.
  // This is derived from exact predecessor/candidate state identities by the
  // Provider worker.  It lets downstream stages create position/mask inputs
  // even though they receive activations rather than input_ids.
  std::uint32_t generationInputTokenCount = 0;
  // Optional bounded slice of one epoch-zero PREFILL invocation. Null keeps
  // the ordinary whole-role path. A present value is valid only for a folder
  // RANGE role with no predecessor state scope; the Provider must release or
  // poison a partially advanced child before reusing the runner.
  std::optional<PrefillChunkContext> prefillChunk;
  std::map<std::string, TensorBundle> inputsByScope;
  // Exact request-scoped dependency and redistribution contracts corresponding
  // to inputsByScope. Adapter runners use these to apply GATHER/SCATTER/RESHARD
  // rather than guessing layout semantics from tensor names.
  std::map<std::string, DependencyEdge> inputEdgesByScope;
  // Set only for the request's terminal streamed role.  Native adapters may
  // publish an already serialized application event through this sink while
  // executing incremental decode; the worker/handler owns Core admission and
  // terminal End/Response, and dependency transport never carries events.
  StreamEventSink streamEventSink;
  // The one sealed step this invocation is executing, when the role carries a
  // step template. Null keeps the ordinary whole-role call, which is why every
  // existing runner is unaffected.
  //
  // C4 fixes the execution shape: `NativeModelRunner::run(ctx)` stays the only
  // port, the context gains this optional reference, and a composite runner
  // resolves it against its sealed entry table before calling the ordinary ONNX
  // runner. There is deliberately no `runStep` virtual and no second scheduler,
  // so an adapter that does not understand steps can still be told the plan is
  // step-based by the presence of `roleSteps`.
  std::shared_ptr<const NativeExecutionStepSpec> activeStep;
  // The full template for this role, so a composite runner can resolve local
  // producer steps and identify which remote slots it still owes. Null on the
  // legacy path.
  std::shared_ptr<const std::vector<NativeExecutionStepSpec>> roleSteps;
  // Slot-resolved values for the active step: local slots already produced in
  // this unit, remote slots already admitted. Keyed by sealed slot id.
  std::map<std::string, TensorBundle> stepInputsBySlot;
  std::shared_ptr<const AutomaticOnnxRequestBinding> automaticBinding;
  // Synchronous worker-owned fence; never retained by an adapter/session.
  // It may run under the adapter execution lock and must not re-enter the runner.
  std::function<void()> executionGuard;
  // Borrowed tensor observation; the adapter must never retain this sink.
  NativeTensorObserver observeBackendTensor;
  // Borrowed invocation binding. The backend must clear it before returning from run().
  NativeTensorExchange exchangeTensor;
};

using RoleRunner = std::function<std::map<std::string, TensorBundle>(
  const RoleExecutionContext&)>;

struct RoleTiming
{
  std::string role;
  std::chrono::steady_clock::time_point queuedAt;
  std::chrono::steady_clock::time_point workerStartedAt;
  std::chrono::steady_clock::time_point startedAt;
  std::chrono::steady_clock::time_point finishedAt;
};

struct DataflowResult
{
  std::map<std::string, TensorBundle> outputsByScope;
  std::vector<RoleTiming> roleTimings;
};

} // namespace ndnsf::di

#endif // NDNSF_DISTRIBUTED_INFERENCE_DATAFLOW_TYPES_HPP
