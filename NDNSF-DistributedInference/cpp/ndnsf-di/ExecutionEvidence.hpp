#ifndef NDNSF_DISTRIBUTED_INFERENCE_EXECUTION_EVIDENCE_HPP
#define NDNSF_DISTRIBUTED_INFERENCE_EXECUTION_EVIDENCE_HPP

#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <memory>
#include <string>
#include <vector>

namespace ndnsf::di {

struct NativeModelRunnerSpec;

enum class RunnerKind
{
  SyntheticDelay,
  WiringOnly,
  OnnxRuntimeCpu,
  OnnxRuntimeCuda,
  NativeGgufCpu,
  NativeYoloPostprocess,
  Transformers,
  LlamaServer,
  Unknown,
  NativeGgufCuda,
  GgufFolderCpu,
  GgufFolderCuda,
  GgufStrataCuda,
};

std::string toString(RunnerKind kind);
RunnerKind runnerKindFromString(const std::string& value);

struct ExecutionEvidence
{
  struct NodeProviderAssignment
  {
    std::string role;
    std::string nodeName;
    std::string provider;
    bool modelNode = true;
  };

  using NodeProviderAssignments = std::vector<NodeProviderAssignment>;

  std::string schema = "ndnsf-di-execution-evidence-v1";
  std::string providerName;
  std::string providerBootId;
  std::uint64_t evidenceEpoch = 0;
  RunnerKind runnerKind = RunnerKind::Unknown;
  bool realCompute = false;
  std::string deviceKind;
  std::string deviceId;
  // A provider may execute different roles on different devices.  Keep the
  // scalar deviceId for single-device/backward-compatible evidence, and use
  // deviceIds when the provider aggregate spans more than one device.
  std::vector<std::string> deviceIds;
  std::string runtimeVersion;
  std::string modelDigest;
  std::string planDigest;
  std::map<std::string, std::string> artifactDigests;
  std::vector<std::string> roles;
  bool cpuFallbackUsed = false;
  /** Declared CPU fallback ops admitted by the deployment/catalog identity. */
  std::vector<std::string> declaredCpuOps;
  /** Per declared op, the number of model nodes that ran on the CPU EP. */
  std::map<std::string, std::uint64_t> declaredCpuFallbackNodes;
  bool loadCompleted = false;
  bool warmupCompleted = false;
  // A CPU role may expose a boundary input whose authenticated contract
  // carries no rank (the canonical source value_info has no usable shape).
  // No synthetic zero tensor can be a valid warm-up value for structural
  // consumers such as Reshape; the first real request supplies the producer's
  // tensors and is the executable evidence for this session.
  bool warmupSkippedUnrankedInput = false;
  // A sealed entry waits for its actual producer-bound input values.
  bool warmupDeferredDependencyInput = false;
  bool
  canDeferDependencyInputWarmup() const
  {
    return ((runnerKind == RunnerKind::OnnxRuntimeCpu ||
             runnerKind == RunnerKind::NativeGgufCpu ||
             runnerKind == RunnerKind::GgufFolderCpu ||
             runnerKind == RunnerKind::LlamaServer) && deviceKind == "cpu") ||
           ((runnerKind == RunnerKind::OnnxRuntimeCuda ||
             runnerKind == RunnerKind::NativeGgufCuda ||
             runnerKind == RunnerKind::GgufFolderCuda ||
             runnerKind == RunnerKind::GgufStrataCuda) && deviceKind == "cuda");
  }
  bool
  warmupReady() const
  {
    return warmupCompleted || (loadCompleted &&
      ((warmupDeferredDependencyInput && canDeferDependencyInputWarmup()) ||
       (warmupSkippedUnrankedInput && runnerKind == RunnerKind::OnnxRuntimeCpu &&
        deviceKind == "cpu")));
  }
  std::string gpuUuid;
  std::vector<std::string> gpuUuids;
  std::string providerProfilePath;
  std::uint64_t createdAtMs = 0;
  // Optional additive observations; absent in older v1 records. They are not
  // caller metadata, and preparation/warmup alone cannot mark execution done.
  std::uint64_t processId = 0;
  std::string cudaVisibleDevices;
  std::string gpuIdentitySource;
  std::string requestId;
  std::uint64_t attemptEpoch = 0;
  bool executionCompleted = false;
  bool exactForwardCacheHit = false;
  std::string profileRequestId;
  std::uint64_t profileAttemptEpoch = 0;

  struct EntryProfile
  {
    std::string entryId;
    std::string path;
    std::string requestId;
    std::uint64_t attemptEpoch = 0;

    bool operator==(const EntryProfile& other) const
    {
      return entryId == other.entryId && path == other.path &&
             requestId == other.requestId && attemptEpoch == other.attemptEpoch;
    }
  };
  std::vector<EntryProfile> entryProfiles;

  /** One approved host-resident integer control/state tensor.
   *
   * The gate admits only bounded integral/boolean tensors on the CPU; every
   * admitted node is recorded here so the qualification receipt can list the
   * node, operator, use category and element count against the declared limits.
   */
  struct CpuIntegerMetadataTensor
  {
    std::string nodeName;
    std::string op;
    std::string category;
    // Maximum element count observed over every sampled profile capture. A
    // later epoch may legitimately carry a bigger tensor than the first one, so
    // the audit never freezes the first observation.
    std::uint64_t elements = 0;
    // Ascending indexes into `profileCoverage` of the captures that observed
    // this node. Empty only for legacy records written before per-epoch
    // sampling; validation keeps the two lists mutually consistent.
    std::vector<std::uint64_t> observedSamples;

    bool operator==(const CpuIntegerMetadataTensor& other) const
    {
      return nodeName == other.nodeName && op == other.op &&
             category == other.category && elements == other.elements &&
             observedSamples == other.observedSamples;
    }
  };
  std::vector<CpuIntegerMetadataTensor> cpuIntegerMetadataTensors;

  /** One consumed ONNX Runtime provider-profile capture.
   *
   * CUDA profiling is sampled once per execution epoch instead of once per
   * Provider boot. Each record names the request/epoch the capture covered and
   * how many host integer nodes/elements it contained, so a receipt can report
   * per-request/per-epoch coverage and the worst margin rather than one
   * first-observation aggregate.
   */
  struct ProfileCoverage
  {
    std::uint64_t sample = 0;
    std::uint64_t epoch = 0;
    std::string requestId;
    std::uint64_t attemptEpoch = 0;
    std::string path;
    std::size_t observedNodes = 0;
    std::uint64_t maxElements = 0;

    bool operator==(const ProfileCoverage& other) const
    {
      return sample == other.sample && epoch == other.epoch &&
             requestId == other.requestId && attemptEpoch == other.attemptEpoch &&
             path == other.path && observedNodes == other.observedNodes &&
             maxElements == other.maxElements;
    }
  };
  std::vector<ProfileCoverage> profileCoverage;

  void validate() const;

  /**
   * Borrow the immutable inventory. The reference requires an owning observation
   * to retain this inventory; replacement or destruction of its last owner can
   * invalidate it. Default and moved-from observations have an empty inventory.
   */
  const NodeProviderAssignments&
  getNodeProviderAssignments() const noexcept;

  /** Copy caller storage, including rvalues, without changing older snapshots. */
  void
  setNodeProviderAssignments(const NodeProviderAssignments& assignments);

  /**
   * Copy groups once in their supplied order, preserving duplicate rows/groups.
   * Input references are borrowed only during this call. Publish the complete
   * replacement after construction succeeds; retain no mutable builder aliases.
   */
  void
  concatenateNodeProviderAssignments(
    const std::vector<std::reference_wrapper<const NodeProviderAssignments>>& groups);

private:
  std::shared_ptr<const NodeProviderAssignments> m_nodeProviderAssignments;
};

void bindExecutionObservation(ExecutionEvidence& evidence,
                              const std::string& requestId,
                              std::uint64_t attemptEpoch, bool cacheHit);

/** Identity of the request/epoch one provider-profile capture covers. */
struct ProfileObservationScope
{
  std::uint64_t epoch = 0;
  std::string requestId;
  std::uint64_t attemptEpoch = 0;
};

void applyOnnxRuntimeProviderProfile(ExecutionEvidence& evidence,
                                     const std::string& profilePath,
                                     const std::string& role,
                                     bool cpuFallbackUsed,
                                     const std::string& gpuUuid = "");

/** Admit graph-proven host metadata while requiring all model kernels on CUDA.
 * Inventories must come from the adapter's actual graph inspection. Optional
 * model nodes are proven no-ops that ORT may omit, never CPU exceptions.
 * `hostExchangeNodes` is the adapter-verified exact node-name -> operator map
 * for locally compiled rank-interval exchange nodes. It is disjoint from the
 * integral metadata and model inventories, and a non-empty map requires
 * detailed graph admission even when the integer metadata inventory is empty.
 * Supplying `scope` records the capture in `profileCoverage` so later epochs
 * aggregate instead of replacing the first observation.
 */
void applyOnnxRuntimeProviderProfile(
  ExecutionEvidence& evidence, const std::string& profilePath, const std::string& role,
  bool cpuFallbackUsed, const std::string& gpuUuid,
  const std::map<std::string, std::string>& hostMetadataNodes,
  const std::map<std::string, std::string>& modelNodes,
  const std::map<std::string, std::string>& optionalModelNodes,
  const std::map<std::string, std::string>& modelNodeAliases = {},
  const ProfileObservationScope& scope = {},
  const std::set<std::string>& declaredCpuOps = {},
  const std::map<std::string, std::string>& hostExchangeNodes = {});

/** Merge one profile capture's approved host integer audit into `evidence`.
 *
 * Per-node element counts become the maximum across all captures and the
 * capture's sample indexes are re-based onto `evidence.profileCoverage`. The
 * merge is transactional: a conflicting node identity leaves `evidence`
 * untouched and throws.
 */
void mergeCpuIntegerMetadataObservation(ExecutionEvidence& evidence,
                                        const ExecutionEvidence& observation);

std::string executionEvidenceToJson(const ExecutionEvidence& evidence);
ExecutionEvidence executionEvidenceFromJson(const std::string& json);

ExecutionEvidence executionEvidenceFromRunnerSpec(const NativeModelRunnerSpec& spec,
                                                  RunnerKind kind,
                                                  std::string runtimeVersion,
                                                  std::string deviceKind,
                                                  std::string deviceId = "");

enum class TerminalReason
{
  None,
  ProviderLost,
  StragglerDeadline,
  DependencyMissing,
  DependencyHashMismatch,
  PlanStale,
  TelemetryStale,
  CacheMissFullContextRequired,
  AttemptCancelled,
  NoCompatibleReplacement,
  RequestDeadline,
};

std::string toString(TerminalReason reason);
TerminalReason terminalReasonFromString(const std::string& value);

struct ExecutionAttemptMetadata
{
  std::string schema = "ndnsf-di-execution-attempt-v1";
  std::string requestId;
  std::uint64_t attemptEpoch = 0;
  std::string planId;
  TerminalReason terminalReason = TerminalReason::None;

  void validate() const;
};

std::string executionAttemptToJson(const ExecutionAttemptMetadata& attempt);
ExecutionAttemptMetadata executionAttemptFromJson(const std::string& json);

} // namespace ndnsf::di

#endif // NDNSF_DISTRIBUTED_INFERENCE_EXECUTION_EVIDENCE_HPP
