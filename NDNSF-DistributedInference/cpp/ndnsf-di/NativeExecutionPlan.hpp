#ifndef NDNSF_DISTRIBUTED_INFERENCE_NATIVE_EXECUTION_PLAN_HPP
#define NDNSF_DISTRIBUTED_INFERENCE_NATIVE_EXECUTION_PLAN_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/dataflow-types.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-plan.hpp"

#include <ndn-cxx/encoding/block.hpp>
#include <ndn-cxx/encoding/buffer.hpp>
#include <ndn-cxx/name.hpp>
#include <ndn-cxx/security/security-common.hpp>

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace ndnsf::di {

struct ExecutionAttemptKey
{
  std::string requestId;
  std::uint64_t attemptEpoch = 0;

  void validate() const;
  std::string scopedSessionId() const;
  std::map<std::string, std::string> assignmentFields() const;

  bool operator==(const ExecutionAttemptKey& other) const noexcept;
};

enum class ExecutionAttemptAdmission
{
  Accepted,
  Stale,
  Cancelled,
  DuplicateTerminal,
};

const char* toString(ExecutionAttemptAdmission admission) noexcept;
std::ostream& operator<<(std::ostream& os, ExecutionAttemptAdmission admission);

class ExecutionAttemptAuthority
{
public:
  ExecutionAttemptAdmission admit(const ExecutionAttemptKey& key);
  ExecutionAttemptAdmission admit(const ExecutionAttemptKey& key, std::string controlScope);
  bool cancel(const ExecutionAttemptKey& key);
  bool cancel(const ExecutionAttemptKey& key, const std::string& controlScope,
              const std::string& controlDigest);
  bool supersedeLegacy(const ExecutionAttemptKey& key, std::uint64_t replacementEpoch);
  bool complete(const ExecutionAttemptKey& key);
  bool isAuthoritative(const ExecutionAttemptKey& key) const;

private:
  struct State
  {
    std::uint64_t currentEpoch = 0;
    bool cancelled = false;
    bool terminal = false;
    std::string controlScope;
    std::string cancellationDigest;
  };

  mutable std::mutex m_mutex;
  std::map<std::string, State> m_states;
};

struct SegmentNamingSpec
{
  std::string mode = "ndn-segment-component";
  std::size_t staticSegmentCount = 0;
  bool dynamicFallback = true;
};

/** One sealed typed boundary of an execution step.
 *
 * A slot names a tensor the step produces or consumes and fixes the shape,
 * dtype and layout contract the runtime must verify before the step runs. The
 * source distinguishes where a consumed slot comes from, so the executor can
 * admit epoch entry inputs and step dependencies independently instead of
 * waiting for one flat "all role inputs ready" gate.
 */
struct NativeStepSlotSpec
{
  std::string slotId;
  std::string dtype;
  std::vector<std::variant<std::int64_t, std::string>> shape;
  std::string layoutDigest;
  // EPOCH_INPUT | TOKEN_FEEDBACK | LOCAL_STEP | REMOTE_STEP | LOCAL_STATE
  std::string source;
  // Set only for LOCAL_STEP/REMOTE_STEP: the step in this same token template
  // that produces the slot. Empty for every other source.
  std::string producerStepId;
  // Set together with producerStepId: the exact output slot of that producer.
  // A consumer names its own input slot, so matching by name would be a guess;
  // the data model requires an explicit producer slot instead.
  std::string producerSlotId;

  void validate() const;
};

/** One step of the sealed token-local execution projection.
 *
 * A step belongs to exactly one placement unit and the template as a whole
 * must be a DAG. `operation` selects a subgraph call (which must reference a
 * verified recipe entry) or a local SUM (which must not fabricate an artifact
 * entry or an empty ONNX graph). Both kinds share one dependency admission and
 * lifecycle.
 */
struct NativeExecutionStepSpec
{
  std::string stepId;
  std::string unitId;
  // CALL_SUBGRAPH | SUM
  std::string operation;
  // Required for CALL_SUBGRAPH and rejected for SUM.
  std::string artifactEntry;
  std::vector<NativeStepSlotSpec> inputSlots;
  std::vector<NativeStepSlotSpec> outputSlots;
  // Indexed canonical entries use physical input names from the signed generation contract.
  std::vector<std::string> localStateSlots;
  // Half-open interval of source model layers owned by this step, if declared.
  std::pair<std::uint64_t, std::uint64_t> sourceLayers{};
  // Canonical source node selection for ONNX CALLs. Its owning
  // role's assembly recipe independently restricts the union of these cuts.
  std::vector<std::uint64_t> onnxNodeIndices;
  // Bounded repetition of this step inside one request. A step that repeats
  // must feed at least one output back into an input slot so the iterations
  // form a state chain instead of an unrelated replay.
  std::uint32_t iterations = 1;

  void validate() const;
};

/** Upper bound for an explicitly bounded in-request loop. */
inline constexpr std::uint32_t NATIVE_STEP_MAX_ITERATIONS = 4096;

/** Step-plan version a plan must declare before its steps may run. */
inline constexpr const char* NATIVE_STEP_PLAN_VERSION_V1 = "step-plan-v1";
/** Capability value a Provider must advertise to accept a step plan. */
inline constexpr const char* NATIVE_STEP_PLAN_CAPABILITY_V1 = "step-plan-v1";
/** Step-plan version that admits per-stage degrees, including degree-one stages.
 * It describes the step/layout contract only; it is not the plan's outer version. */
inline constexpr const char* NATIVE_STEP_PLAN_VERSION_V2 = "step-plan-v2";
/** Capability value a Provider must advertise to accept a v2 step plan. */
inline constexpr const char* NATIVE_STEP_PLAN_CAPABILITY_V2 = "step-plan-v2";
/** Capability value a Provider must advertise to perform a local SUM. */
inline constexpr const char* NATIVE_SUM_CAPABILITY_V1 = "sum-v1";
/** Initially qualified epoch-zero PP prefill slice size. */
inline constexpr std::uint32_t NATIVE_PREFILL_CHUNK_TOKENS_V1 = 512;
/** Bound on the number of derived prefill slices of one admitted prompt. */
inline constexpr std::uint32_t NATIVE_MAX_PREFILL_CHUNKS_V1 = 1024;
/** Per-role publication limits, also used for pre-Selection admission. */
inline constexpr std::uint64_t NATIVE_EXACT_MEMORY_BYTES = 64ULL << 20;
inline constexpr std::uint64_t NATIVE_EXACT_OBJECTS = 8192;
/** Provider policy for internal tensor Data. The first profile is the default. */
struct NativeTensorAuthProfile
{
  const char* name;
  const char* capability;
  ndn::KeyType signatureKeyType;
  bool useManifest;
};

inline constexpr NativeTensorAuthProfile NATIVE_TENSOR_AUTH_PROFILES[] = {
  {"hmac-salt", "tensor-group-mac-v1", ndn::KeyType::NONE, true},
  {"rsa", "tensor-rsa-v1", ndn::KeyType::RSA, false},
  {"ecdsa", "tensor-ecdsa-v1", ndn::KeyType::EC, false},
  {"rsa-manifest", "tensor-rsa-manifest-v1", ndn::KeyType::RSA, true},
  {"ecdsa-manifest", "tensor-ecdsa-manifest-v1", ndn::KeyType::EC, true},
};
inline constexpr auto NATIVE_GROUP_TENSOR_MAC_V1 = NATIVE_TENSOR_AUTH_PROFILES[0].capability;
inline constexpr const char* NATIVE_DIRECTIONAL_TENSOR_V1 = "tensor-direction-members-v1";
inline constexpr const char* NATIVE_SHARED_TP_MEMBERS_V1 = "tp-shared-members-v1";
inline constexpr const char* NATIVE_SHARED_TP_PARTIAL_CAPABILITY_V1 = "tp-shared-partial-v1";
/** Provider can materialize an ONNX Conv input-channel partial and suffix bias. */
inline constexpr const char* NATIVE_SOURCE_TRANSFORM_CAPABILITY_V1 = "onnx-source-transform-v1";
inline constexpr const char* NATIVE_RECEIVING_STAGE_SUM_CAPABILITY_V1 = "tp-receiving-stage-sum-v1";

struct NativeDependencySpec
{
  NativeDependencySpec() = default;

  NativeDependencySpec(std::vector<std::string> producers,
                       std::vector<std::string> consumers,
                       std::string keyScope,
                       std::string topicPrefix,
                       std::string objectNameTemplate,
                       std::size_t expectedSegments = 0,
                       std::size_t expectedBytes = 0,
                       std::vector<std::string> tensors = {});

  std::vector<std::string> producers;
  std::vector<std::string> consumers;
  std::string keyScope;
  std::string topicPrefix;
  std::string objectNameTemplate;
  std::size_t expectedSegments = 0;
  std::size_t expectedBytes = 0;
  std::vector<std::string> tensors;
  // Internal request-scoped control edges (for example TOKEN_FEEDBACK) are
  // still ordinary signed Data dependencies, but they do not change which
  // role owns the user-facing final response.
  std::string operationKind;
  SegmentNamingSpec segmentNaming;
  // Cross-Provider dependencies may opt into the authenticated,
  // request-scoped NDNSF_DATA_V1 transport. Ordinary dependencies retain the
  // existing COLLAB-LARGE path.
  bool useNdnsfDataV1 = false;
  std::uint64_t collectiveOperationIndex = 0;
  std::string collectiveProducerRank;
  std::string collectiveSourceLayoutDigest;
  std::string collectiveTargetLayoutDigest;
  std::string collectiveTensorDigest;
  std::vector<RedistributionSpec> redistributions;
  // Explicit dependency identity, unique within one plan. It reuses the
  // existing keyScope value rather than introducing a second identity space;
  // groupId stays a security/membership label and is never used to look a
  // dependency up.
  std::string dependencyId;
  // Step binding for tensor-parallel plans: the producing step/output slot and
  // the consuming step/input slot. Empty for legacy pipeline dependencies.
  std::string producerStepId;
  std::string producerSlotId;
  std::string consumerStepId;
  std::string consumerSlotId;
};

/** One complete request-scoped execution unit. Tensor-parallel ranks are
 * represented as separate roles; a role is never spread across Providers.
 */
struct NativeExecutionRoleV3
{
  std::string roleId;
  std::string stageId;
  std::uint64_t rank = 0;
  std::uint64_t layerBegin = 0;
  std::uint64_t layerEnd = 0;
  std::string backend;
  std::string adapterId;
  std::string adapterVersion;
};

/** Exact named tensor object authorized by one sealed role dataflow contract. */
/** The semantic facts a tensor object owns.
 *
 * These are what `<RepresentationId>` commits to: the request/attempt/round binding, the producing role, step,
 * layer interval and output port, the operation and rank, and the object's own content and layout digests. Transport
 * sizing and the plan digest are deliberately absent — they describe how an object is moved, not what it is.
 */
struct NativeTensorSemanticFacts
{
  std::string requestId;
  std::uint64_t attempt = 0;
  std::uint64_t round = 0;
  std::uint64_t index = 0;
  std::string phase;
  std::string role;
  std::string step;
  std::uint64_t layerBegin = 0;
  std::uint64_t layerEnd = 0;
  std::string port;
  std::string operation;
  std::uint64_t rank = 0;
  std::uint64_t microbatch = 0;
  std::string tensorId;
  std::string tensorDigest;
  std::string layoutDigest;
  std::string targetLayoutDigest;
  std::string securityProfile;
  // Framing facts: they decide how the object is split and bundled into original packets, so a different framing is
  // a different representation even when the execution coordinates are identical.
  std::uint64_t segmentCount = 0;
  std::string bundleTensorNamesDigest;
  std::uint64_t inlineFirstSegment = 0;
  std::optional<TensorSegmentManifestGeometry> segmentManifest;
  std::string namingCapabilityDigest;
  std::string publicRequestId;
};

std::string computeTensorRepresentationCommitment(const NativeTensorSemanticFacts& facts);
/** The same commitment as a direct Generic name component, without a hex round trip. */
ndn::name::Component
computeTensorRepresentationCommitmentComponent(const NativeTensorSemanticFacts& facts);

/** Convert the scheduled feedback consumption epoch to its production epoch. */
std::uint64_t tensorPublicationRound(const std::string& operation, std::uint64_t operationEpoch,
                                     const std::string& namingCapabilityDigest);

struct NativeTensorEndpointV3
{
  std::string producerNamespace;
  std::string requester;
  std::string requestId;
  std::uint64_t attempt = 0;
  std::string planDigest;
  std::string groupId;
  std::string groupEpoch;
  // The sealed dependency this endpoint carries material for. `groupId` is the transport
  // security group shared by every dependency of a provider pair, so it cannot identify one;
  // and for a tensor-parallel plan the tensor name is `partial` on all 56 contributions. This
  // identity is what binds the runtime edge back to its dependency, and with it to the step
  // slots that dependency names.
  std::string dependencyId;
  std::string operation;
  std::uint64_t round = 0;
  std::string sourceKind;
  std::string producerRole;
  std::uint64_t producerRank = 0;
  std::string consumerRole;
  std::vector<std::string> consumerRoles;
  std::string tensorId;
  // Concrete members carried by one logical transport tensor.  The signed
  // tensorId remains the adapter/transport identity; these names bind the
  // runtime bundle to the producer/consumer ONNX boundary without aliasing
  // several concrete tensors to one name.
  std::vector<std::string> bundleTensorNames;
  std::string tensorDigest;
  std::string layoutDigest;
  std::string targetLayoutDigest;
  std::uint64_t microbatch = 0;
  // Signed epoch-zero PP prefill partition. Zero keeps the ordinary whole-role
  // object. A nonzero value is the complete admitted prompt length; the base
  // endpoint then describes chunk zero and `segmentManifest` is the exact
  // geometry of one full `NATIVE_PREFILL_CHUNK_TOKENS_V1` slice. Later slices
  // are derived from this signed base, never accepted from an external Name.
  std::uint32_t prefillTokenCount = 0;
  // Exact geometry of the shorter final slice. Present iff the admitted length
  // is not a whole number of slices.
  std::optional<TensorSegmentManifestGeometry> prefillTailSegmentManifest;
  std::size_t segmentCount = 0;
  std::string manifestDigest;
  std::string securityProfile;
  std::uint64_t noProgressDeadlineMs = 0;
  std::uint64_t hardDeadlineMs = 0;
  std::string endpointDigest;
  // Optional signed prefetch hints; actual manifest/content remain authority.
  std::uint64_t prefetchBundleBytes = 0;
  std::uint64_t prefetchSegmentBytes = 0;
  // Signed endpoint opt-in: dynamic manifest and segment0 share one Data.
  bool inlineFirstSegment = false;
  std::optional<TensorSegmentManifestGeometry> segmentManifest;
  // A compact generation base binds epoch zero above and the later epochs here.
  std::optional<TensorSegmentManifestGeometry> continuationSegmentManifest;
  // Fixed, signed generation projection: zero for application input and
  // non-generation roles; otherwise the generation contract's operation stride.
  std::uint64_t namingOperationStride = 0;
  // N5 naming coordinates. Empty means the endpoint was produced before this row existed and keeps the legacy
  // name schema; a set phase requires the rest to be consistent and selects the fixed N5 schema.
  std::string namingStepId;      // verified step id, or role-execution for a non-step PP
  std::uint64_t namingLayerBegin = 0;
  std::uint64_t namingLayerEnd = 0;  // zero means the coordinates declare no layer interval
  std::string namingPortId;
  // Public digest of the signed capability used to protect this invocation's object.
  std::string namingCapabilityDigest;
  std::string publicRequestId;
};

namespace detail {
struct TensorBundleNaming;
}

/** Reuse only a matching immutable ordered list. No execution facts are cached. */
std::string
computeTensorBundleNamesDigest(const DependencyEdge& edge);

/**
 * Immutable compact identity of one sealed tensor object name.
 *
 * Retains the canonical URI and the exact Name TLV produced by the sealed role
 * projection. The Block shares its wire buffer with the source Name, so the
 * sidecar copies neither packet bytes nor the parsed component vector. It is a
 * presentation accelerator only: authority always comes from the sealed edge,
 * and a stale URI must make readers fall back to the ordinary URI path.
 */
class ProjectedTensorName
{
public:
  explicit
  ProjectedTensorName(const ndn::Name& name,
                      std::shared_ptr<const detail::TensorBundleNaming> bundle = {});

  /** Size of the complete segment Name TLV, subject to the publishing name budget. */
  std::size_t
  segmentWireSize(std::uint64_t segmentNo) const;

  const std::string&
  uri() const noexcept
  {
    return m_uri;
  }

  const ndn::Block&
  wire() const noexcept
  {
    return m_wire;
  }

private:
  const std::string m_uri;
  const ndn::Block m_wire;
  const std::shared_ptr<const detail::TensorBundleNaming> m_bundle;

  friend std::string
  computeTensorBundleNamesDigest(const DependencyEdge& edge);
};

/** Build the typed, canonical base Name of one V3 tensor object.
 *
 * This is the one authoritative constructor; the string helper below is its
 * URI wrapper. The returned Name is bound-checked before it is returned.
 */
ndn::Name
makeTensorObjectName(const NativeTensorEndpointV3& endpoint);

/**
 * Return the immutable base name shared by the manifest and every segment of
 * one V3 tensor object. Readable labels occupy one bounded Generic component;
 * their complete identity remains in the signed endpoint and tensor key.
 */
std::string
tensorObjectNamePrefix(const NativeTensorEndpointV3& endpoint);

/** Exact signed TensorObjectManifest Data name declared by the endpoint. */
std::string
tensorObjectManifestName(const NativeTensorEndpointV3& endpoint);

/** Exact segment Data name. The final component is an NDN Segment component. */
std::string
tensorObjectSegmentName(const NativeTensorEndpointV3& endpoint,
                        std::size_t segmentNo);

/** Complete object contract identity, independent of unknown runtime bytes. */
std::string
computeTensorExecutionObjectDigest(const NativeTensorEndpointV3& endpoint);

/** The same typed segment suffix used by endpoint and validated runtime edge. */
ndn::Name
makeTensorSegmentDataName(const ndn::Name& objectPrefix, std::uint64_t segmentNo);

struct NativeReadinessPredicateV3
{
  std::string mode;
  std::vector<std::string> endpointDigests;
  std::size_t quorum = 0;
};

struct NativeGenerationEndpointRangeV1
{
  std::uint64_t epochCount = 0;
  std::uint64_t operationStride = 0;
};

struct NativeRoleDataflowContractV3
{
  std::string requestId;
  std::uint64_t attempt = 0;
  std::string planDigest;
  std::string role;
  std::vector<NativeTensorEndpointV3> mayPublish;
  std::vector<NativeTensorEndpointV3> mustFetch;
  std::vector<NativeReadinessPredicateV3> waitFor;
  bool terminalResponseOwner = false;
  std::string dataflowDigest;
  // Present only for a V3 invocation; endpoint vectors contain base slots.
  std::optional<NativeGenerationEndpointRangeV1> endpointRange;
};

/** A Provider-local CPU or exactly-one-device binding for one role. */
struct NativeDeviceBindingV3
{
  std::string mode;
  std::string provider;
  std::string role;
  std::string offerDigest;
  std::string topologyProfileDigest;
  std::string resourceSnapshotDigest;
  std::uint64_t resourceSequence = 0;
  std::string offerScopedDeviceHandle;
  std::string sharingPolicy;
};

/** Communication a sealed step plan must move between units, derived from the
 * step slots rather than from provider-local measurements.
 *
 * Unknown is never zero: a slot whose dtype or any dimension is symbolic cannot
 * be costed, so it is counted in unknownTransferTensors instead of contributing
 * a made-up byte count. A caller that sums only knownTransferBytes would then
 * understate the real cost whenever unknownTransferTensors is non-zero.
 */
struct NativeStepCommunicationCost
{
  std::uint64_t remoteEdges = 0;
  std::uint64_t knownTransferBytes = 0;
  std::uint64_t unknownTransferTensors = 0;
};

/** One logical pipeline stage and the units that execute it. The stage's degree is
 * its member count; a unit belongs to exactly one stage.
 */
struct NativeStageLayout
{
  std::string stageId;
  /** Digest of the admitted source region this stage covers; opaque to consumers. */
  std::string sourceRegionDigest;
  std::vector<std::string> unitRoleIds;

  std::uint64_t degree() const { return unitRoleIds.size(); }
  void validate() const;
  std::string canonicalJson() const;
};

/** Declared epoch-zero value of one Provider-owned state input.
 *
 * The first inference epoch has no Provider-owned predecessor, so the runner
 * must construct the state.  A model-fact declaration distinguishes the
 * ordinary all-zero default from a declared broadcast integer (an Engram pad
 * tail) and from a negative-infinity fill (compressed score buffers).  The
 * declaration is sealed with the plan; a caller cannot supply or override it.
 */
struct NativeStateInitialValue
{
  enum class Kind
  {
    Zeros,
    Value,
    NegInf,
  };

  Kind kind = Kind::Zeros;
  std::int64_t value = 0;

  bool operator==(const NativeStateInitialValue& other) const noexcept
  {
    return kind == other.kind && value == other.value;
  }
  bool operator!=(const NativeStateInitialValue& other) const noexcept
  {
    return !(*this == other);
  }
};

/** Canonical plan/metadata spelling: "zeros", "neg_inf" or "value:<int64>". */
std::string
nativeStateInitialValueSpelling(const NativeStateInitialValue& value);

/** Parse the canonical spelling; throws std::invalid_argument on any other text. */
NativeStateInitialValue
nativeStateInitialValueFromSpelling(const std::string& text);

struct NativeExecutionPlan
{
  int version = 1;
  std::string serviceName;
  std::string modelName;
  std::string modelFamily = "generic-onnx";
  std::string modelFormat = "unknown";
  std::string plannerKind = "onnx-dag";
  std::string executionPolicy = "DATA_DRIVEN_V2";
  // Signed stride for request-scoped streamed DATA_V1 operation indexes.
  // Zero means the plan is not authorized for multi-epoch DATA_V1 execution.
  std::uint64_t streamingOperationStride = 0;
  std::vector<std::string> roles;
  std::vector<NativeDependencySpec> dependencies;
  // Sealed token-local step template. Empty for every legacy pipeline plan,
  // which then keeps its original whole-role run path unchanged.
  std::vector<NativeExecutionStepSpec> steps;
  // Step-plan version this plan requires. Empty means the plan carries no step
  // semantics; a non-empty value must equal NATIVE_STEP_PLAN_VERSION_V1 and
  // imply a non-empty `steps` template.
  std::string stepPlanVersion;
  // Tensor-parallel degree this plan was sealed for. 1 means pipeline; the
  // value is part of the sealed contract and is never chosen by a Provider.
  // For a v2 plan this is the derived maximum of the per-stage degrees, not an
  // execution geometry of its own.
  std::uint64_t tensorDegree = 1;
  // Per-stage unit membership. Empty for every v1 plan and for legacy whole-role
  // plans; a v2 plan may leave it empty only when it has a single implied stage.
  std::vector<NativeStageLayout> stageLayout;
  // Declared epoch-zero value of each state input, keyed by the physical state
  // input tensor name.  Empty keeps every legacy plan's canonical bytes and
  // digest unchanged; a DeepSeek plan declares every facts state slot here.
  std::map<std::string, NativeStateInitialValue> stateInitialValues;
  // Bounded distributed-training template. Mutually exclusive with a token
  // generation contract and with a step template; the training template owns
  // the dependency-edge classes that a training plan executes.
  std::optional<NativeTrainingPlanV1> training;

  /** Reject malformed step templates, dependency bindings and version skew. */
  void validateSteps() const;
  /** Sealed tensor degree of the stage that owns `role`; falls back to tensorDegree
   * for a plan without a stage layout. A unit's geometry must never be read from the
   * plan-wide maximum, because stages in one plan may have different degrees. */
  std::uint64_t degreeForRole(const std::string& role) const;
};

/** Identify the multi-consumer representation. Full validation is owned by the plan. */
bool isSharedTensorPartial(const NativeDependencySpec& dependency) noexcept;

/** Resolve the unique sealed SUM input for this consumer. The views borrow from plan. */
std::pair<std::string_view, std::string_view>
findSharedPartialInput(const NativeExecutionPlan& plan, const NativeDependencySpec& dependency,
                       std::string_view consumerRole);

/** Reduce the two raw boundary contributions on the result stage and keep upstream SUMs in use. */
std::optional<NativeExecutionPlan>
makeReceivingStageReduction(const NativeExecutionPlan& plan, std::string_view resultRole);

/** Sum every REMOTE_STEP input of a sealed step plan. A plan without steps has
 * no inter-unit step traffic and yields an all-zero cost.
 */
NativeStepCommunicationCost
nativeStepCommunicationCost(const NativeExecutionPlan& plan);

/** Provider-local R1 reservation policy. This class deliberately lives in DI:
 * generic NDNSF applications are not required to reserve exclusive resources.
 */
struct DiReservationPolicy
{
  std::size_t globalLimit = 1;
  std::size_t requesterLimit = 1;
  std::size_t serviceLimit = 1;
  std::uint64_t tentativeLeaseMs = 5000;
};

struct DiReservationRequest
{
  std::string providerName;
  std::string requesterName;
  std::string requestId;
  std::string serviceName;
  std::string planDigest;
  ndn::Buffer resourceBindingProof;
  std::vector<std::string> conflictKeys;
  bool authorized = false;
};

enum class DiReservationState { Tentative, Committed, Released, Expired };

struct DiReservationLease
{
  std::string reservationId;
  std::string providerName;
  std::string providerBootId;
  std::string requesterName;
  std::string requestId;
  std::string serviceName;
  std::string planDigest;
  ndn::Buffer resourceBindingProof;
  std::vector<std::string> conflictKeys;
  std::uint64_t expiresAtMs = 0;
  DiReservationState state = DiReservationState::Tentative;
};

struct DiReservationResult
{
  bool status = false;
  std::string reasonCode;
  DiReservationLease lease;
  bool idempotentReplay = false;
};

/** Authorization-first, bounded and idempotent reservation authority for
 * DIReservationSelectionV1 positive ACK generation. No model lifecycle work
 * is performed by this authority.
 */
class DiReservationAuthority
{
public:
  DiReservationAuthority(std::string providerBootId,
                         DiReservationPolicy policy = {});
  ~DiReservationAuthority();

  DiReservationResult
  reserve(const DiReservationRequest& request, std::uint64_t nowMs);

  DiReservationResult commit(const std::string& reservationId,
                             std::uint64_t nowMs);
  bool release(const std::string& reservationId, const std::string& cause,
               std::uint64_t nowMs);

  std::size_t cleanupExpired(std::uint64_t nowMs);
  void releaseAll(std::uint64_t nowMs, const std::string& cause = "PROVIDER_SHUTDOWN");

private:
  struct Record
  {
    DiReservationLease lease;
    std::string releaseCause;
  };

  std::string keyFor(const DiReservationRequest& request) const;
  bool withinQuota(const DiReservationRequest& request, std::uint64_t nowMs);

private:
  std::string m_providerBootId;
  DiReservationPolicy m_policy;
  std::mutex m_reservationMutex;
  std::map<std::string, Record> m_records;
  std::map<std::string, std::string> m_keyByReservation;
  std::uint64_t m_nextReservationId = 1;
};

struct NativeProviderAssignment
{
  std::map<std::string, std::string> providerByRole;
};

struct NativePlanSession
{
  std::string sessionId;
  NativeExecutionPlan plan;
  NativeProviderAssignment assignment;
  std::map<std::string, RoleSpec> rolesByName;
};

std::string
trimSlashes(std::string value);

std::string
replaceAll(std::string value, const std::string& from, const std::string& to);

std::string
plannedDataNameFromTemplate(const std::string& objectNameTemplate,
                            const std::string& sessionId,
                            const std::string& keyScope,
                            const std::string& producerRole,
                            const std::string& consumerRole,
                            const std::string& topicPrefix,
                            const std::string& producerProvider,
                            std::size_t sequence = 0);

std::string
plannedSegmentName(const std::string& plannedDataName, std::size_t segmentNo);

std::vector<std::string>
plannedSegmentNamesForEdge(const DependencyEdge& edge);

bool
hasStaticSegmentPlan(const NativeDependencySpec& dependency);

std::string
providerForRole(const NativeProviderAssignment& assignment,
                const std::string& role,
                const std::string& fallbackProvider = "");

RoleSpec
roleSpecFor(const NativeExecutionPlan& plan,
            const std::string& role,
            const std::string& sessionId,
            const NativeProviderAssignment& assignment,
            const std::string& localProvider = "");

/**
 * Build one request-scoped role projection for a streamed inference epoch.
 * `sequence` is substituted into `{sequence}` in every dependency name and
 * is recorded as the edge round.  The legacy overload above remains the
 * sequence-zero projection used by unary and pre-streaming callers.
 */
RoleSpec
roleSpecFor(const NativeExecutionPlan& plan,
            const std::string& role,
            const std::string& sessionId,
            const NativeProviderAssignment& assignment,
            const std::string& localProvider,
            std::size_t sequence);

RoleSpec
roleSpecFor(const NativeExecutionPlan& plan,
            const std::string& role,
            const ExecutionAttemptKey& attempt,
            const NativeProviderAssignment& assignment,
            const std::string& localProvider = "");

NativePlanSession
deployNativePlanSession(NativeExecutionPlan plan,
                        std::string sessionId,
                        NativeProviderAssignment assignment);

} // namespace ndnsf::di

#endif // NDNSF_DISTRIBUTED_INFERENCE_NATIVE_EXECUTION_PLAN_HPP
