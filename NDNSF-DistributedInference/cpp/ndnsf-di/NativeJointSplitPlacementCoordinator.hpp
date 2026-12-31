#ifndef NDNSF_DI_NATIVE_JOINT_SPLIT_PLACEMENT_COORDINATOR_HPP
#define NDNSF_DI_NATIVE_JOINT_SPLIT_PLACEMENT_COORDINATOR_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/placement-host-memory.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace ndnsf::di {

/** One candidate split/placement skeleton the joint coordinator may choose.
 *
 * The coordinator is model-agnostic: it prices layers through a caller-supplied
 * resource profile and the admitted provider/edge observations, and it never
 * includes an adapter header.  A skeleton only declares how many pipeline
 * stages exist, how many tensor ranks each stage owns and which relative rank
 * weights that stage uses.  Concrete layer boundaries and providers are chosen
 * by the anchor-aware DP.
 */
enum class NativeJointSkeletonMode
{
  SINGLE,
  PIPELINE,
  TENSOR_PARALLEL,
  HYBRID,
};

/** Single configured skeleton. */
struct NativeJointSkeleton
{
  NativeJointSkeletonMode mode = NativeJointSkeletonMode::SINGLE;
  /** Number of pipeline stages, including tensor-parallel stages when HYBRID. */
  std::size_t stageCount = 1;
  /** Tensor-parallel degree per stage; 1 for a pure pipeline stage. */
  std::vector<std::uint64_t> stageTensorDegrees = {1};
  /** Relative rank weights within each stage; empty means symmetric. */
  std::vector<std::vector<std::uint64_t>> stageRankWeights;

  void validate() const;
};

/** Per-tensor-degree calibration timing supplied by calibration v2. */
struct NativeJointDegreeTiming
{
  double prefillMsPerLayer = 0.0;
  double decodeMsPerLayer = 0.0;
  double coldMs = 0.0;
  double assembledMs = 0.0;
  double warmMs = 0.0;
  double tpSyncMs = 0.0;
};

/** Provider-local resource and calibration facts the coordinator prices against.
 *
 * Values are copied from already-admitted offers/observations; the coordinator
 * never re-authenticates them.  Missing capabilities fail closed: a provider
 * that cannot accept the declared role backend or has no measured link is not
 * eligible for that role.
 */
struct NativeJointProviderProfile
{
  std::string provider;
  /** Execution backend and device selected from the admitted offer. */
  std::string backend = "onnxruntime-cpu";
  std::string deviceId = "cpu";
  /** Available free and total device VRAM in bytes (CUDA only; 0 for CPU). */
  std::uint64_t deviceMemoryBytes = 0;
  std::uint64_t totalDeviceMemoryBytes = 0;
  /** CPU capacity of the Provider (advertised limit). */
  std::uint64_t cpuMillicores = 0;
  /** CPU millicores one role on this Provider charges (threads * 1000). */
  std::uint64_t roleCpuMillicores = 1000;
  std::uint64_t hostMemoryBytes = 0;
  std::uint64_t stagingBytes = 0;
  std::uint64_t runtimeMemoryBytes = 0;
  std::uint64_t workerCount = 1;
  double prefillMsPerLayer = 0.0;
  double decodeMsPerLayer = 0.0;
  /** Three-state preparation cost (cold / assembled / warm) for a role. */
  double coldMs = 0.0;
  double assembledMs = 0.0;
  double warmMs = 0.0;
  /** Provider NIC capability; edges carry the measured directed sample. */
  double bandwidthMbps = 0.0;
  /** Requester ACK RTT for control cost, separate from directed tensor edges. */
  double rttMs = 0.0;
  double lossRatio = 0.0;
  std::uint64_t queueDepth = 0;
  std::optional<double> estimatedWaitMs;
  double cpuThrottledRatio = 0.0;
  std::uint64_t artifactBytes = 0;
  bool acceptsRoles = true;
  /** Cold-only measurements for unsharded pipeline roles, indexed by [begin, end). */
  std::map<std::pair<std::uint64_t, std::uint64_t>, double> pipelineColdMs;
  /** Optional measured timings keyed by tensor-parallel degree (2, 3, 4). */
  std::map<std::uint64_t, NativeJointDegreeTiming> timingByDegree;
};

/** Supported directed transfer observation for one provider pair. */
struct NativeJointEdgeObservation
{
  double bandwidthMbps = 0.0;
  double rttMs = 0.0;
  double lossRatio = 0.0;
  double wireOverheadRatio = 1.0;
  std::uint64_t payloadBytes = 0;
  bool measured = false;
};

/** Deterministic per-role capacity facts derived from the layer profile.
 *
 * `weightBytesPerLayer`, KV, activation, workspace and transient bytes are the
 * split inputs; KV scales with the expected context and the layer count.  The
 * guarantee `assembledBytes >= weightBytesPerLayer * layers + fixedBytes` is
 * enforced when the profile is validated.
 */
struct NativeJointLayerResourceProfile
{
  std::uint64_t totalLayers = 0;
  std::uint64_t weightBytesPerLayer = 0;
  std::uint64_t kvBytesPerTokenFullModel = 0;
  std::uint64_t activationBytesPerLayer = 0;
  std::uint64_t workspaceBytesPerLayer = 0;
  std::uint64_t transientBytesPerLayer = 0;
  std::uint64_t fixedBytes = 0;
  std::uint64_t embeddingBytes = 0;
  std::uint64_t headBytes = 0;
  /** Weights shared between embedding and final-norm-head (e.g., tied lm_head).
   * Charged to the final stage only when !isFirst to avoid double-counting on
   * a whole-model stage. */
  std::uint64_t tiedHeadBytes = 0;
  std::uint64_t perStageOverheadBytes = 0;
  /** Hidden-state bytes per token, used to price a cut tensor transfer. */
  std::uint64_t hiddenBytes = 0;
  double assemblyHeadroomFactor = 1.10;
  /** When a catalog binds a source, each role stages the full source. */
  std::uint64_t sourceLimitBytes = 0;
  std::uint64_t assemblyLimitBytes = 0;
  std::uint64_t runtimePeakBytes = 0;
  /** Fixed non-weight runtime device overhead (activation + workspace +
   * transient) used when estimating per-stage CUDA VRAM demand. */
  std::uint64_t runtimeFixedDeviceBytes = 0;
  double deviceHeadroomFactor = 1.10;

  /** Bytes per token by cut index. Empty without inspected boundary facts. */
  std::vector<std::uint64_t> pipelineBytesPerToken;

  struct PipelineMemory
  {
    std::uint64_t initializerBytes;
    std::uint64_t peakBytes;
  };

  /** Source-bound accounting for an unsharded [begin, end) stage. */
  std::function<PipelineMemory(std::uint64_t, std::uint64_t)> pipelineMemory;

  /** Model-owned slice geometry and stage reservations, before cost pruning. */
  std::uint64_t tensorUnits = 0;
  std::function<std::vector<std::uint64_t>(const std::vector<std::uint64_t>&)> tensorSlices;
  std::function<PipelineMemory(std::uint64_t, std::uint64_t,
                               const std::vector<std::uint64_t>&)> tensorMemory;

  /** Necessary conditions for any rank, before choosing layers or probing links. */
  bool
  mayFitRole(const NativeJointProviderProfile& provider) const;

  /** Deterministic cold-staged bytes for `layers` decoder layers at the
   * expected generated/context length, covering embedding and head. */
  std::uint64_t
  assembledBytes(std::uint64_t layers, std::uint64_t contextTokens) const;

  /** Cold host charge for `layers`: source bytes + assembled bytes, plus runtime
   * memory when it is larger. */
  std::uint64_t
  hostBytes(std::uint64_t layers, std::uint64_t contextTokens,
            std::uint64_t runtimeMemoryBytes) const;

  /** Estimated per-rank CUDA VRAM charge rounded up to whole MiB. */
  std::uint64_t
  deviceBytes(std::uint64_t layers, std::uint64_t contextTokens,
              bool isFirst, bool isLast, double rankFraction = 1.0) const;

  void validate() const;
};

/** One role placement produced by the DP. */
struct NativeJointRolePlacement
{
  std::string role;
  std::string stage;
  std::uint64_t rank = 0;
  std::uint64_t layerBegin = 0;
  std::uint64_t layerEnd = 0;
  std::string provider;
  std::string backend = "onnxruntime-cpu";
  std::string deviceId = "cpu";
  std::uint64_t cpuMillicores = 0;
  std::uint64_t hostBytes = 0;
  std::uint64_t stagingBytes = 0;
  double estimatedWaitMs = 0.0;
  std::uint64_t tensorDegree = 1;
  std::uint64_t rankWeight = 1;
};

/** Complete candidate produced by the coordinator for one skeleton. */
struct NativeJointCandidate
{
  NativeJointSkeletonMode mode = NativeJointSkeletonMode::SINGLE;
  std::vector<NativeJointRolePlacement> roles;
  /** Stages plus the decoded layer intervals they own. */
  std::vector<std::string> stageOrder;
  std::vector<std::pair<std::uint64_t, std::uint64_t>> stageLayers;
  /** Provider order for the chosen stages; for a tensor-parallel stage the
   * providers are joined with `+` in rank order. */
  std::vector<std::string> stageProviders;
  /** Set when adjacent stages assigned to one provider were merged. */
  bool mergedAdjacentStages = false;
  double estimatedCostMs = 0.0;
  double estimatedTransferMs = 0.0;
  double estimatedQueueWaitMs = 0.0;
  double estimatedPrepareMs = 0.0;
  double estimatedPrefillMs = 0.0;
  double estimatedDecodeMs = 0.0;
  std::uint32_t skeletonIndex = 0;
  std::string skeletonLabel;
};

/** Anchors that bound the DP search: layer intervals that already have a
 * verified residency observation on a Provider, so warm preparation may be
 * priced for them without relaxing cold capacity limits. */
struct NativeJointAnchor
{
  std::string role;
  std::uint64_t layerBegin = 0;
  std::uint64_t layerEnd = 0;
  std::uint64_t rank = 0;
  /** Empty matches any Provider (retained for backward compatibility). */
  std::string provider;
  detail::RoleResidencyTier tier = detail::RoleResidencyTier::EXACT_LOADED;
  std::uint64_t degree = 1;
  /** Additional verified-path cost for an exact cold interval. */
  double acquisitionMs = 0;
};

/** Inputs to one joint coordinator run.
 *
 * The coordinator performs no I/O, touches no wire bytes and owns no authority:
 * it only enumerates skeletons and solves the bounded placement DP against the
 * supplied observations.
 */
struct NativeJointSplitPlacementRequest
{
  NativeJointLayerResourceProfile layerProfile;
  std::vector<NativeJointProviderProfile> providers;
  std::map<std::pair<std::string, std::string>, NativeJointEdgeObservation> edges;
  std::uint64_t generatedTokens = 1;
  std::uint64_t expectedTurns = 1;
  std::uint64_t inputTokens = 1;
  std::size_t maxCandidates = 4;
  /** Hard budget in milliseconds; the solver must stop before this deadline. */
  double maxPolicyMs = 2000.0;
  /** Optional explicit skeletons; empty derives the maintained set. */
  std::vector<NativeJointSkeleton> skeletons;
  /** Prepared-artifact anchors; matching segments may use warm preparation. */
  std::vector<NativeJointAnchor> anchors;
  /** Optional model/app expected-cost oracle. When set it replaces the
   * analytical score for ranking complete candidates; a nullopt result marks
   * the candidate infeasible. */
  std::function<std::optional<double>(const NativeJointCandidate&)> expectedCostOracle;
};

/** Result of one coordinator run. */
struct NativeJointSplitPlacementResult
{
  std::vector<NativeJointCandidate> candidates;
  std::size_t skeletonsEvaluated = 0;
  bool budgetExhausted = false;
};

/** Model-agnostic joint split/placement coordinator.
 *
 * Public surface:
 *  - `defaultSkeletons`: Single, PP-K (K=2..4), TP-2 symmetric and asymmetric
 *    1:2/1:3, and Hybrid (PP+TP).
 *  - `run` / `selectTopCandidates`: enumerates skeletons, solves the
 *    anchor-aware O(K*L^2) DP with same-provider adjacent-layer merging, and
 *    returns Top-B candidates sorted deterministically by
 *    (estimatedCostMs, skeletonIndex, stageProviders, stageLayers).
 *  - `solve`: one skeleton, public for deterministic unit tests.
 */
class NativeJointSplitPlacementCoordinator
{
public:
  NativeJointSplitPlacementCoordinator() = default;
  explicit NativeJointSplitPlacementCoordinator(std::size_t maxStages,
                                                 std::size_t maxProviders = 16);

  /** Maintained skeleton set for a decoder with `layers` layers. */
  static std::vector<NativeJointSkeleton> defaultSkeletons(std::uint64_t layers);

  /** Check a concrete ordered allocation without scoring or solving a DP. */
  std::optional<NativeJointCandidate>
  admit(const NativeJointSplitPlacementRequest& request, const NativeJointSkeleton& shape,
        const std::vector<std::uint64_t>& ends, const std::vector<std::size_t>& owners) const;

  /** Run the bounded joint search. A request with no feasible placement
   * returns an empty candidate list and marks `budgetExhausted` only when the
   * policy deadline stopped the search. */
  NativeJointSplitPlacementResult
  run(const NativeJointSplitPlacementRequest& request) const;

  /** Top-B ranked joint layout candidates. */
  std::vector<NativeJointCandidate>
  selectTopCandidates(const NativeJointSplitPlacementRequest& request) const
  {
    return run(request).candidates;
  }

  /** Anchor-aware DP for one skeleton. Public for deterministic unit tests. */
  std::optional<NativeJointCandidate>
  solve(const NativeJointSplitPlacementRequest& request,
        const NativeJointSkeleton& skeleton,
        const std::vector<NativeJointAnchor>& anchors) const;

private:
  std::size_t m_maxStages = 4;
  std::size_t m_maxProviders = 16;
};

/** Deterministic short description of a skeleton, used in evidence logs. */
std::string
nativeJointSkeletonLabel(const NativeJointSkeleton& skeleton);

} // namespace ndnsf::di

#endif // NDNSF_DI_NATIVE_JOINT_SPLIT_PLACEMENT_COORDINATOR_HPP
