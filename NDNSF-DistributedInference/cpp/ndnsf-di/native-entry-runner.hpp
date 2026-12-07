#ifndef NDNSF_DI_NATIVE_ENTRY_RUNNER_HPP
#define NDNSF_DI_NATIVE_ENTRY_RUNNER_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeModelRunner.hpp"

#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ndnsf::di {

struct NativeSelectionRoleV3;

/** Byte identity of one model and its optional external initializer in a source program. */
struct NativeSourceEntryFiles
{
  std::string entryId;
  std::string graphDigest;
  std::uint64_t graphBytes = 0;
  std::string initializerDigest;
  std::uint64_t initializerBytes = 0;
};

/** The signed array order defines the file layout. Entry IDs never become path components. */
std::filesystem::path
nativeSourceEntryGraphPath(const std::filesystem::path& root, std::size_t index);

std::string
encodeNativeSourceEntryFiles(const std::vector<NativeSourceEntryFiles>& entries);

std::vector<NativeSourceEntryFiles>
decodeNativeSourceEntryFiles(const std::string& wire);

/** Model-independent graph boundary supplied by an admitted adapter.
 *
 * File identity is optional for legacy planning-only tables. Material admission verifies
 * graph bytes and typed slots before execution; this value validates binding references.
 * Local state is explicit: each input names its exact successor output. Model-specific
 * names, kinds and layer numbers belong to the adapter, not this runtime contract.
 */
struct NativeSubgraphEntryContract
{
  std::string entryId;
  std::string unitId;
  std::vector<std::string> inputNames;
  std::vector<std::string> outputNames;
  std::string relativeGraphPath;
  std::string graphDigest;
  std::map<std::string, std::string> inputSlotByGraphName;
  // Producer tensor names for ports whose graph names differ across an admitted edge.
  std::map<std::string, std::string> inputTensorByGraphName;
  std::map<std::string, std::string> outputSlotByGraphName;
  std::map<std::string, std::string> passthroughSlotByInputGraphName;
  std::map<std::string, std::string> stateSuccessorByInputGraphName;

  void validate() const;
  bool operator==(const NativeSubgraphEntryContract& other) const;
};

inline constexpr const char* NATIVE_ONNX_ENTRY_TABLE = "canonicalOnnxEntries";
inline constexpr const char* NATIVE_ONNX_ENTRY_CAPABILITY_V1 = "onnx-call-entry-v1";
inline constexpr const char* NATIVE_ONNX_STATEFUL_ENTRY_CAPABILITY_V1 =
  "onnx-stateful-call-entry-v1";

/** Check that an indexed peer rank gets epoch lineage from its first CALL input. */
bool
nativeCanonicalOnnxUsesRemoteGenerationLineage(const NativeExecutionPlan& plan,
                                               const NativeSelectionRoleV3& role);

/** Resolve the signed ordinary slots and physical generation state ports of each cut. */
std::map<std::string, NativeSubgraphEntryContract>
nativeCanonicalOnnxEntryContracts(const NativeSelectionProjectionV3& projection);

/** Cache binding for a canonical cut, including its selected generation successors. */
std::string
nativeCanonicalOnnxEntryBinding(const NativeSelectionProjectionV3& projection);

/** Encode one validated local entry file and its graph boundary. */
NativeJson
nativeCanonicalOnnxEntryRow(const NativeSubgraphEntryContract& entry);

std::vector<NativeSubgraphEntryContract>
readNativeOnnxEntryTable(const NativeModelRunnerSpec& spec);

/** CALL entries that require a real local or remote step result before they can execute. */
std::vector<std::string>
nativeDependencyInputEntries(const NativeExecutionPlan& plan, const std::string& role);

/** Recheck an assembled entry table against the current selected step template. */
void
validateNativeOnnxEntryTable(const NativeSelectionProjectionV3& projection,
                            const NativeModelRunnerSpec& spec);

/** Rebind only invocation-owned entry IDs while retaining certified graphs and ports. */
void
bindNativeOnnxEntryTable(const NativeSelectionProjectionV3& projection,
                        NativeModelRunnerSpec& spec);

/** Execute one admitted CALL; ProviderRoleWorker owns readiness, SUM and publication.
 *
 * Stateful children retain their sessions. Stateless CUDA entries may verify readiness
 * serially and own each backend session only for its CALL. Calls and state transitions follow
 * the existing owner's serialization.
 * Output views retain their child's storage owner. State transactions and opaque handle
 * spelling are shared with the legacy Qwen adapter.
 */
class NativeEntryRunner : public NativeModelRunner
{
public:
  using ChildFactory = std::function<std::shared_ptr<NativeModelRunner>(
    const NativeModelRunnerSpec&)>;
  using SpecFactory = std::function<NativeModelRunnerSpec(const NativeSubgraphEntryContract&)>;

  NativeEntryRunner(std::vector<NativeSubgraphEntryContract> entries,
                    ChildFactory childFactory, SpecFactory specFactory);
  NativeEntryRunner(std::vector<NativeSubgraphEntryContract> entries,
                    ChildFactory childFactory, SpecFactory specFactory, bool releaseAfterCall);

  std::map<std::string, TensorBundle> run(const RoleExecutionContext& ctx) override;
  const NativeStepInterval* stepInterval() const noexcept override;
  const std::vector<NativeSubgraphEntryContract>& entryContracts() const { return m_entries; }
  std::string checkTemplate(const std::vector<NativeExecutionStepSpec>& steps,
                            const std::string& unitId) const;
  bool supportsOpaqueStateHandles() const override;
  std::optional<NativeOpaqueStateHandleV1>
  stateHandleSnapshot(const std::string& sessionId) const override;
  void releaseSessionState(const std::string& sessionId) override;
  bool supportsConversationStateTransfer() const override;
  std::optional<NativeConversationStateHandleV1>
  promoteSessionStateToConversation(const std::string& sessionId,
                                    const std::string& conversationKey) override;
  bool restoreConversationState(const NativeConversationStateHandleV1& state,
                                const std::string& sessionId) override;
  bool releaseConversationState(const NativeConversationStateHandleV1& state) override;
  std::optional<ExecutionEvidence> executionEvidenceSnapshot() const override;
  std::optional<NativeRuntimeMetrics> runtimeMetricsSnapshot() const override;

protected:
  /** Bind a resident child to the compiled suffix before publishing this runner. */
  void bindStepInterval(std::string entryId, NativeStepInterval interval);

private:
  const NativeSubgraphEntryContract* findEntry(const std::string& entryId) const;

  std::vector<NativeSubgraphEntryContract> m_entries;
  std::map<std::string, std::shared_ptr<NativeModelRunner>> m_children;
  std::optional<NativeStepInterval> m_interval;
  NativeModelRunner* m_intervalChild = nullptr;
  ChildFactory m_callFactory;
  std::map<std::string, NativeModelRunnerSpec> m_callSpecs;
  std::map<std::string, std::optional<ExecutionEvidence>> m_readiness;
  std::map<std::string, std::optional<ExecutionEvidence>> m_callEvidence;
  std::map<std::string, NativeRuntimeMetrics> m_callMetrics;
  std::string m_requestId;
  std::uint64_t m_attempt = 0;
  std::uint64_t m_callSequence = 0;
};

} // namespace ndnsf::di

#endif // NDNSF_DI_NATIVE_ENTRY_RUNNER_HPP
