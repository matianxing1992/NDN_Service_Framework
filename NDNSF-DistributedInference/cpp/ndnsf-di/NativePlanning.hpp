#ifndef NDNSF_DI_NATIVE_PLANNING_HPP
#define NDNSF_DI_NATIVE_PLANNING_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include <variant>

namespace ndnsf::di {

// Independent targeted probe response budget. Requests and V4 offers retain
// their own smaller limits; Core encrypts and segments large responses.
inline constexpr std::size_t NATIVE_PLACEMENT_PROBE_RESPONSE_MAX_BYTES = 8192;

class NativeAdmittedOfferV3;
class NativeObservationAwarePlacementV4;
struct NativeOfferBindingContext;
struct NativeSelectionRoleV3;
struct NativeRolePlacementProposalV3;
struct NativeRequestControl;
struct NativeSplitCandidate;

/** One provider-to-provider direction a placement policy wants measured. */
struct NativePlacementProbeEdgeV1
{
  std::string sourceProvider;
  std::string destinationProvider;
};

/** Exact, request-scoped measurements requested from one observer Provider. */
struct NativePlacementProbeObserverV1
{
  std::string observerProvider;
  std::vector<NativePlacementProbeEdgeV1> rttPairs;
  std::vector<NativePlacementProbeEdgeV1> goodputEdges;
};

/** Bounded first-pass placement intent. The requester adds fresh nonce and
 * wire bindings; strategies choose only the observers, edges, and kinds. */
struct NativePlacementProbeIntentV1
{
  std::vector<NativePlacementProbeObserverV1> observers;
  /** Empty for inference edges. Only the planner can request a stored-model source. */
  std::string repoSource = {};
};

struct NativeStrategyIdentity
{
  std::string name;
  std::string version;
  std::string configurationDigest;
  /** Splitter determinism is part of candidate identity, not placement wire metadata. */
  bool deterministic = true;

  void validate() const;
};

/** Cooperative cancellation/deadline fence supplied to extension code. */
struct NativePlacementCostInput;

struct ExtensionControl
{
  std::chrono::steady_clock::time_point deadline;
  std::function<bool()> cancelled;
  // Existing single-placement callers may use the legacy fallback search.
  bool allowPlacementBudgetFallback = true;
  // Borrowed only during synchronous proposal for one admitted candidate.
  const NativePlacementCostInput* costInput = nullptr;

  void requireActive() const;
};

struct NativeAdapterDescriptor
{
  /** Nonempty registry identity supplied by the inspected adapter. */
  std::string name;
  /** Nonempty adapter implementation version, independent of the model revision. */
  std::string version;
  /** Canonical SHA-256 identity of the adapter's configured state. */
  std::string stateDigest;
  /** Nonempty adapter ABI contract identifier supplied by its implementation. */
  std::string abi;
  /** Nonempty ordered format capabilities; model validation requires membership. */
  std::vector<std::string> modelFormats;
  /** Nonempty ordered task capabilities; preserved verbatim in descriptor identity. */
  std::vector<std::string> tasks;
  /** Nonempty ordered execution backend capabilities; not an authorization grant. */
  std::vector<std::string> backends;
  /** Nonempty ordered precision capabilities; model validation requires membership. */
  std::vector<std::string> precisions;
  /** Canonical SHA-256 identity of accepted application input schemas. */
  std::string inputSchemaDigest;
  /** Canonical SHA-256 identity of accepted application option schemas. */
  std::string optionsSchemaDigest;
  /** Canonical SHA-256 identity of the adapter's result schema. */
  std::string resultSchemaDigest;
  /** Canonical SHA-256 identity of its inspected graph schema. */
  std::string graphSchemaDigest;
  /** Canonical SHA-256 identity of its split candidate schema. */
  std::string splitSchemaDigest;
  /** Canonical SHA-256 identity of its persistent/model state schema. */
  std::string stateSchemaDigest;
  /** Whether the adapter declares graph inspection support; part of its identity. */
  bool graphInspectable = false;
  /** Whether the adapter declares model splitting support; part of its identity. */
  bool splittable = false;
  /** Whether its analysis is deterministic; mirrors the maintained default. */
  bool deterministicAnalysis = true;

  /** Reject incomplete identities or malformed digests before serialization. */
  void validate() const;
  /** Return the maintained Python AdapterDescriptor schema's canonical bytes. */
  std::string canonicalJson() const;
  /** SHA-256 of canonicalJson(), including every declared capability/schema. */
  std::string descriptorDigest() const;
};

/** Immutable model-source reference projected by a prepared request.  It is
 * an identity/capability tuple only; payload bytes and arbitrary fetch URLs
 * are deliberately outside this type. */
struct NativeModelArtifactReference
{
  std::string repoNamespace;
  std::string objectName;
  std::string manifestDigest;
  std::string objectDigest;
  std::uint64_t objectBytes = 0;
  std::string graphDigest;
  std::string protectionEpoch;
  std::string authorizationScope;
  std::string recipeDigest;
  std::uint32_t schemaVersion = 1;

  void validate() const;
  std::string canonicalJson() const;
};

struct NativeModelDescriptor
{
  std::string modelName;
  std::string contentDigest;
  std::string semanticsDigest;
  std::string graphDigest;
  std::string modelFormat;
  std::string precision;
  std::string adapterId;
  std::string adapterVersion;
  /** Full source-owned adapter contract; flat identity aliases must agree. */
  NativeAdapterDescriptor adapter;
  /** Optional source revision retained when a request is copied into a base descriptor. */
  std::string sourceRevision;
  /** Prepared model source identity; absent for legacy direct native callers. */
  std::optional<NativeModelArtifactReference> artifactReference;
  /** Stored/operator representation; "none" is the legacy public default. */
  std::string quantizationSubtype = "none";

  void validate() const;
  /** Canonical Python ModelDescriptor schema, including adapter and source_revision. */
  std::string canonicalJson() const;
  /** Descriptor identity; distinct from the model's contentDigest and wire aliases. */
  std::string modelDigest() const;
  /** SDK ModelRef identity used on request/offer wire; not source content or descriptor identity. */
  std::string intentDigest() const;
  /** Decode the complete SDK descriptor schema; reject unknown or lossy fields. */
  static NativeModelDescriptor fromCanonicalJson(const std::string& json);
};

/** N2 `<ModelPath>` facts for a published model object.
 *
 * A fact is only filled from verified preparation output; anything the preparation did not establish stays the
 * explicit word `unspecified` instead of being parsed out of a model label. */
struct NativeModelPathFacts
{
  std::string family;
  std::string size;
  std::string quantization;
  std::string revisionLabel;
};

/** Project the facts a descriptor and the selected plan establish; absent facts remain `unspecified`. */
NativeModelPathFacts nativeModelPathFacts(const NativeModelDescriptor& descriptor,
                                          const std::string& family,
                                          const std::string& quantization);

/** Same projection from the plan's own facts, for owners that hold no descriptor. */
NativeModelPathFacts nativeModelPathFacts(const std::string& modelName,
                                          const std::string& sourceRevision,
                                          const std::string& family,
                                          const std::string& quantization);

struct NativeGraphNode
{
  std::string id;
  std::string opType;
  std::uint64_t ordinal = 0;
};

struct NativeTensorContract
{
  std::string name;
  std::string dtype;
  std::vector<std::variant<std::int64_t, std::string>> shape;
  std::optional<std::uint64_t> estimatedBytes;

  void validate() const;
};

struct NativeGraphEdge
{
  std::string id;
  std::string producer;
  std::vector<std::string> consumers;
  NativeTensorContract tensor;
};

struct NativeGraphSnapshot
{
  std::string graphDigest;
  std::vector<NativeGraphNode> nodes;
  std::vector<std::string> topologicalOrder;
  std::vector<std::string> legalCutEdges;
  std::vector<NativeTensorContract> modelInputs;
  std::vector<NativeTensorContract> modelOutputs;
  std::vector<NativeGraphEdge> edges;

  void validate(const NativeModelDescriptor& model) const;
};

struct NativeCandidateBudget
{
  std::size_t maxCandidates = 1;
  std::uint64_t maxPolicyMs = 100;
  std::size_t maxReentries = 1;

  void validate() const;
};

struct NativeRoleResourceRequirement
{
  std::vector<std::string> backends;
  // Absent means unknown, not a zero-cost allocation. Adapters must explicitly
  // supply zero for budgets which do not apply to their execution profile.
  std::optional<std::uint64_t> weightBytes;
  std::optional<std::uint64_t> workspaceBytes;
  std::optional<std::uint64_t> kvBytes;
  std::optional<std::uint64_t> activationBytes;
  std::optional<std::uint64_t> transientBytes;
  double safetyMargin = 1.1;
  // Appended after every historical member so existing positional aggregate
  // initialization `{backends, weight, workspace, kv, activation, transient,
  // margin}` keeps its exact meaning.
  /** C13: read-only host mapping (for example an Engram table) owned by the role. */
  std::optional<std::uint64_t> hostModuleBytes;
  /** C12: per-rank collective/transfer buffers needed by a multi-rank role. */
  std::optional<std::uint64_t> collectiveBytes;
  /** Reserved throughput on the Provider's configured network interface. */
  std::uint64_t nicBytesPerSecond = 0;

  void validate() const;
  /** Complete maintained RoleResourceRequirement schema, preserving nulls.
   *  The host/collective fields appear only when a v2 profile declared them,
   *  so legacy canonical bytes keep their historical identity. */
  std::string canonicalJson() const;
  /** Python-compatible integer peak; null if unknown, throws on uint64 overflow. */
  std::optional<std::uint64_t> estimatedPeakGpuMemoryBytes() const;
  /** Device peak including the per-rank collective buffers (v2 only). */
  std::optional<std::uint64_t> estimatedPeakDeviceBytesWithCollectives() const;
  /** Host mapping bytes that must fit on the node; null when undeclared. */
  std::optional<std::uint64_t> estimatedHostModuleBytes() const;
};

/** Parse one resource profile entry.
 *
 *  Accepts the legacy 7-key profile (`backends` + five byte budgets +
 *  `safety_margin`) and the v2 9-key profile that additionally declares
 *  `host_module_bytes` and `collective_bytes`. Either shape may additionally
 *  declare a positive `nic_bytes_per_second`.
 */
NativeRoleResourceRequirement
nativeRoleResourceRequirementFromJson(const NativeJson& entry, const std::string& context,
                                      const std::vector<std::string>& allowedBackends);

/** Worst-case resource summary of one pipeline stage.
 *
 *  Device bytes are the maximum over the stage's ranks (a stage cannot be
 *  admitted by averaging a hot rank against a cold one). Host module bytes are
 *  the largest declared host mapping of the stage, assuming the ranks of one
 *  stage share the same read-only inode (C13); the total is the sum over stages
 *  because different stages may map different modules.
 */
struct NativeStageResourceSummary
{
  std::string stage;
  std::size_t ranks = 0;
  std::uint64_t worstDeviceBytes = 0;
  std::uint64_t hostModuleBytes = 0;
};

std::vector<NativeStageResourceSummary>
nativeSummarizeStageResources(const std::map<std::string, std::vector<std::string>>& rolesByStage,
                              const std::map<std::string, NativeRoleResourceRequirement>& profiles);

struct NativeProviderPlanningView
{
  std::string provider;
  std::string offerDigest;
  std::vector<std::string> acceptedRoles;
  std::vector<std::string> backends;
  std::vector<std::string> residencyDigests;
  std::uint64_t freeBytes = 0;
  std::uint64_t resourceSequence = 0;
  bool preparationAccepted = false;
  bool executionAllowed = false;
  // Execution capabilities the Provider declared and the planner verified.
  // Empty means the legacy whole-role path only. Kept last so existing
  // positional aggregate initialization keeps its meaning: inserting it beside
  // the other string vectors would silently shift residencyDigests, and both
  // fields have the same type, so the compiler could not catch the mistake.
  std::vector<std::string> capabilities;

  void validate() const;
};

struct NativePlanningSnapshot
{
  NativeModelDescriptor model;
  NativeGraphSnapshot graph;
  std::vector<NativeProviderPlanningView> offers;
  std::string requestId;
  std::uint64_t attempt = 1;
  std::string ackClosedDigest;
  std::chrono::steady_clock::time_point deadline;

  void validate() const;
};

/** Candidate-stage rank topology; redistribution values are shared with dataflow. */
struct NativeHybridPlan
{
  std::uint64_t stages = 0;
  std::vector<std::uint64_t> tensorDegrees;
  std::vector<std::string> rankLabels;
  std::vector<RedistributionSpec> redistributions;

  /** Validate canonical rank labels and complete adjacent-stage redistribution cover. */
  void validate() const;
  std::string canonicalJson() const;
};

using NativeEstimatedCost = std::variant<std::monostate, std::int64_t, std::uint64_t, double>;

struct NativeSplitCandidate
{
  std::string source;
  NativeStrategyIdentity splitter;
  NativeModelDescriptor model;
  std::string graphDigest;
  NativeExecutionPlan executionPlan;
  std::map<std::string, std::string> fragmentsByRole;
  std::map<std::string, std::vector<std::string>> artifactsByRole;
  std::map<std::string, NativeRoleResourceRequirement> requirementsByRole;
  std::vector<std::string> crossPartitionTensors;
  std::map<std::string, std::uint64_t> tensorDegreesByRole;
  std::map<std::string, std::vector<std::string>> rankArtifactDigestsByRole;
  /** Custom ONNX domains required by the sealed kernel ABI (C15); copied from
   *  the catalog and carried into every expanded role. */
  std::vector<std::string> customOpDomains;
  int selectionPriority = 0;
  std::string inputIngressRole;
  std::string resultEgressRole;
  std::string mergeKind;
  /** Owned JSON object; parsed strictly and canonicalized into the complete identity. */
  std::string postprocessingJson = "{}";
  std::map<std::string, NativeEstimatedCost> estimatedCosts;
  std::optional<NativeHybridPlan> hybridPlan;
  /** Equally weighted TP stages may use the native largest-remainder allocator
   * instead of the historical whole-head equal split. */
  bool tensorEqualAlignment = false;
  /** Caller-supplied claim, verified against computedDigest() at every candidate boundary. */
  std::string candidateDigest;

  // Planning node IDs, not canonical ONNX assembly indices. The adapter owns
  // the conversion between these two graph identity spaces.
  std::map<std::string, std::string> nodeRoles;
  // Per-role owned node ids, for a plan whose units share a node set. `nodeRoles` stays
  // single-valued because it identifies which role owns a node's source slice; two
  // tensor-parallel ranks both execute the same layers with different weight slices, so
  // the relation from role to node is one-to-many and cannot be read back out of a
  // single-valued map. Empty keeps the `nodeRoles` inverse for every ordinary candidate.
  std::map<std::string, std::vector<std::string>> roleNodeIdsByRole;
  // Tensor-parallel identity per role, for a plan whose units are already expanded. Empty
  // for every ordinary candidate, where per-role degree is the whole story. A sharded
  // unit reports degree one -- one Provider hosts it -- while it still is rank r of a
  // degree-N shard, and the recipe must carry that or both ranks assemble the same
  // weights.
  struct RoleTensorIdentity
  {
    std::uint64_t degree = 0;
    std::uint64_t rank = 0;
    std::string tensorShardV1;
  };
  std::map<std::string, RoleTensorIdentity> tensorIdentityByRole;
  /** Optional per-role source transform identity (source_transform_v1). */
  std::map<std::string, std::string> sourceTransformByRole;
  std::map<std::string, std::vector<NativeTensorContract>> roleStateInputsByRole;
  std::map<std::string, std::vector<NativeTensorContract>> roleStateOutputsByRole;

  void validate(const NativeGraphSnapshot& graph) const;
  /** Complete maintained SplitCandidate schema; excludes its derived candidateDigest. */
  std::string canonicalJson() const;
  std::string computedDigest() const;

private:
  friend class NativeRequestPreparation;
  // reuseCheckedGraph is allowed only immediately after full validation of
  // this same graph, without callbacks or input mutation. Model identity and
  // every candidate contract/digest check still run.
  void validateImpl(const NativeGraphSnapshot& graph, bool reuseCheckedGraph) const;
};

/** Parse and validate the canonical per-rank shard carried by the recipe. */
NativeJson
parseNativeTensorShardV1(const std::string& wire);

/** Bind the ordered role/axis table to its source stage and adapter. */
std::string
nativeTensorStageLayoutDigest(const std::string& adapter, const std::string& graphDigest,
                              const std::string& stage, const std::string& sourceRegionDigest,
                              const NativeJson& rankedAxes);

struct NativePlacementProposal
{
  std::string requestId;
  std::uint64_t attempt = 1;
  std::string modelDigest;
  std::string graphDigest;
  std::string candidateDigest;
  NativeStrategyIdentity strategy;
  NativeExecutionPlan executionPlan;
  NativeProviderAssignment assignment;

  void validate(const NativePlanningSnapshot& snapshot,
                const NativeSplitCandidate& candidate) const;
};

/** One model-agnostic dynamic layout materialization request.
 *
 * The planner derives a layout (stage layer ranges, tensor degrees, relative
 * rank weights) through the joint coordinator and asks the catalog-owned
 * materializer to lower it into an executable candidate and prepared roles.
 * `layout` is opaque to the planner; the catalog adapter owns its schema. */
struct NativeDynamicLayoutRequest
{
  NativeJson layout;
  std::uint64_t expectedTurns = 1;
};

/** Materialized dynamic candidate and its prepared roles. */
struct NativeDynamicLayoutResult
{
  NativeSplitCandidate candidate;
  std::vector<NativeSelectionRoleV3> roles;
};

/** Catalog-owned callback that materializes one dynamic layout. It captures the
 * catalog's immutable source facts and returns nullopt when the layout cannot
 * be lowered or its roles cannot be prepared. */
using DynamicLayoutMaterializer = std::function<std::optional<NativeDynamicLayoutResult>(
  const NativeDynamicLayoutRequest&, const NativeRequestControl&)>;

/** Bounded split strategy used by the native Runtime. */
class CooperativeModelSplitStrategy
{
public:
  virtual ~CooperativeModelSplitStrategy() = default;
  virtual NativeStrategyIdentity identity() const = 0;
  virtual std::vector<NativeSplitCandidate> enumerate(
    const NativeModelDescriptor&, const NativeGraphSnapshot&,
    const NativeCandidateBudget&, const ExtensionControl&) const = 0;
  /** Offer-aware enumeration for joint split/placement. The default forwards
   * to the legacy enumerate() so Wan, YOLO and historical splitters keep their
   * exact behaviour; an adaptive splitter may use `offerContext` (for example
   * admitted CPU/memory/network facts) to narrow the layout set. */
  virtual std::vector<NativeSplitCandidate> enumerateForOffers(
    const NativeModelDescriptor& model, const NativeGraphSnapshot& graph,
    const NativeCandidateBudget& budget, const NativeJson& offerContext) const
  {
    (void)offerContext;
    ExtensionControl control;
    return enumerate(model, graph, budget, control);
  }
};

class CooperativePlacementStrategy
{
public:
  virtual ~CooperativePlacementStrategy() = default;
  virtual NativeStrategyIdentity identity() const = 0;
  virtual NativeRolePlacementProposalV3 proposeRoles(
    const NativeOfferBindingContext&, const std::string&,
    const std::vector<NativeSelectionRoleV3>&,
    const std::vector<NativeAdmittedOfferV3>&, std::uint64_t,
    const ExtensionControl&) const = 0;
};

/** Startup-only registry for cooperative placement handles. */
class NativePlacementStrategyRegistry
{
public:
  void registerStrategy(std::string id,
                        std::shared_ptr<const CooperativePlacementStrategy> strategy);
  void replaceStrategy(std::string id,
                       std::shared_ptr<const CooperativePlacementStrategy> strategy);
  void freeze();
  bool frozen() const noexcept { return m_frozen; }
  std::shared_ptr<const CooperativePlacementStrategy> find(const std::string& id) const;

private:
  std::map<std::string, std::shared_ptr<const CooperativePlacementStrategy>> m_strategies;
  bool m_frozen = false;
};

class NativePreSplitFirstPlacement final : public CooperativePlacementStrategy
{
public:
  explicit NativePreSplitFirstPlacement(NativeStrategyIdentity identity = {
    "native-pre-split-first", "1",
    "sha256:34a7cfcdea48eecebb78f1118ce89cf0b546e4cf08ca99da943daeff28a0dac9"});

  NativeStrategyIdentity identity() const override;
  // Legacy concrete entry for migration fixtures; not the injectable strategy contract.
  NativePlacementProposal propose(const NativePlanningSnapshot& snapshot,
                                  const NativeSplitCandidate& candidate) const;

  NativeRolePlacementProposalV3 proposeRoles(
    const NativeOfferBindingContext& context, const std::string& ackClosedDigest,
    const std::vector<NativeSelectionRoleV3>& roles,
    const std::vector<NativeAdmittedOfferV3>& offers, std::uint64_t nowMs) const;

  NativeRolePlacementProposalV3 proposeRoles(
    const NativeOfferBindingContext& context, const std::string& ackClosedDigest,
    const std::vector<NativeSelectionRoleV3>& roles,
    const std::vector<NativeAdmittedOfferV3>& offers, std::uint64_t nowMs,
    const ExtensionControl& control) const override;

private:
  friend class NativeObservationAwarePlacementV4;
  NativeRolePlacementProposalV3 proposeRolesImpl(
    const NativeOfferBindingContext& context, const std::string& ackClosedDigest,
    const std::vector<NativeSelectionRoleV3>& roles,
    const std::vector<NativeAdmittedOfferV3>& offers, std::uint64_t nowMs,
    const ExtensionControl* control,
    const NativeJson* v4ProviderOffers = nullptr) const;

  NativeStrategyIdentity m_identity;
};

class NativeModelAdapter
{
public:
  virtual ~NativeModelAdapter() = default;
  virtual std::string adapterId() const = 0;
  virtual std::string adapterVersion() const = 0;
  virtual NativeModelDescriptor inspect(const std::string& modelName,
                                        const std::string& modelDigest) const = 0;
  virtual std::vector<std::uint8_t> encodeInput(
    const std::vector<std::uint8_t>& applicationInput) const = 0;
  virtual std::vector<std::uint8_t> decodeResult(
    const std::vector<std::uint8_t>& nativeResult) const = 0;
  /** Derive canonical conversation input tokens inside the trusted adapter. */
  virtual std::vector<std::int64_t> conversationInputTokens(
    const std::vector<std::uint8_t>& applicationInput) const;
};

class NativeAdapterRegistry
{
public:
  void registerAdapter(std::shared_ptr<const NativeModelAdapter> adapter);
  void replaceAdapter(std::shared_ptr<const NativeModelAdapter> adapter);
  void freeze();
  bool frozen() const noexcept { return m_frozen; }
  std::shared_ptr<const NativeModelAdapter> find(const std::string& adapterId) const;

private:
  std::map<std::string, std::shared_ptr<const NativeModelAdapter>> m_adapters;
  bool m_frozen = false;
};

/** Compose ordered single-window stage plans into one verified V2 plan. */
NativeExecutionPlan
composeNativeStagePlans(const std::vector<NativeExecutionPlan>& stages);

/** Capabilities a sealed plan requires from every unit that executes it.
 * A plan without steps requires none, so legacy pipeline Providers stay
 * admissible; a plan with steps requires the step-plan capability and, when it
 * contains a SUM step, the sum capability as well.
 */
std::vector<std::string>
nativePlanRequiredCapabilities(const NativeExecutionPlan& plan);

std::vector<std::string>
nativePlanRequiredCapabilities(const NativeSplitCandidate& candidate);

/** Identify tensor peers that must execute on distinct admitted Providers. */
std::vector<std::pair<std::string, std::string>>
nativeDistinctProviderPairs(const NativeSplitCandidate& candidate);

/** Whether one Provider's declared capabilities cover what the plan requires. */
bool
nativeProviderCanExecute(const NativeProviderPlanningView& offer,
                         const NativeExecutionPlan& plan);

std::string nativePlanningDigest(const std::string& canonical);
// Hash owned binary sources without allocating an intermediate string.
std::string nativePlanningDigest(const std::uint8_t* data, std::size_t size);

} // namespace ndnsf::di

#endif // NDNSF_DI_NATIVE_PLANNING_HPP
