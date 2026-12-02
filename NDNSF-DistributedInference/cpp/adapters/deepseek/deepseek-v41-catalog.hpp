#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_CATALOG_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_CATALOG_HPP

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-facts.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-split.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalRolePreparer.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace ndnsf::di {
struct NativeEncodedRequest;
} // namespace ndnsf::di

namespace ndnsf::di::deepseek {

/** One sealed DeepSeek-V4.1 layout derived from the versioned model facts and
 * the verified source graph.
 *
 * The catalog builder is the only owner of this translation: it proves that the
 * facts' layer order, node ownership, legal cut and state slots correspond to
 * the source export before any role or Provider is chosen. `graph` is the
 * semantic planning graph whose node ids are the facts' node ids; `nodeMapping`
 * is the checked semantic-id to canonical-ONNX-ordinal table that the role
 * preparer uses for the original source frontier. `candidate` is sealed against
 * both, and `stateMapping` maps each fact state slot to the physical source
 * input/output tensors the assembler will bind.
 */
struct DeepSeekV41CatalogLayout
{
  DeepSeekV41Facts facts;
  NativeGraphSnapshot graph;
  NativeSplitCandidate candidate;
  NativeStateTensorMapping stateMapping;
  NativeCanonicalRolePreparer::NodeMap nodeMapping;
};

/** One carried tensor that crosses a pipeline cut and must become a remote
 *  step slot on the consumer role (C14). */
struct DeepSeekV41CarriedPlanSlot
{
  std::string name;
  std::string dtype;
  std::vector<std::int64_t> shape;
  std::string producerRole;
  std::vector<std::string> consumerRoles;
};

/** Typed contract of one role output tensor. */
struct DeepSeekV41CarriedOutputContract
{
  std::string dtype;
  std::vector<std::int64_t> shape;
};

/** Validate that a carried remote slot does not conflict with a consumer's
 *  sealed graph input: an existing same-name port must carry the same dtype and
 *  shape; a consumer role without any sealed input contract is rejected, while
 *  an absent port is legal because the remote slot supplies it.
 */
void
nativeValidateCarriedConsumerPorts(
  const std::vector<DeepSeekV41CarriedPlanSlot>& slots,
  const std::map<std::string,
    std::map<std::string, DeepSeekV41CarriedOutputContract>>& consumerInputs);

/** Derive the remote carried slots of one cut from the facts.
 *
 * `roleRanges` maps role name to its half-open layer interval; `roleOutputs`
 * names the typed outputs each role's sealed assembly exposes;
 * `carriedPhysicalOutputs` maps the logical carried key
 * (`<kind>.<producerLayer>`) to the physical successor tensors the owner
 * assembly exposes for it. A crossing carried tensor must already be exposed by
 * the producer role (owner extra output); when it is not, the caller fails
 * closed instead of inventing an unbacked remote slot.
 */
std::vector<DeepSeekV41CarriedPlanSlot>
nativeDeepSeekCarriedPlanSlots(const DeepSeekV41Facts& facts, std::uint64_t cut,
                               const std::map<std::string,
                                 std::pair<std::uint64_t, std::uint64_t>>& roleRanges,
                               const std::map<std::string,
                                 std::map<std::string, DeepSeekV41CarriedOutputContract>>& roleOutputs,
                               const std::map<std::string, std::vector<std::string>>&
                                 carriedPhysicalOutputs);


/** Rank-stage project of a single-stage tensor-parallel layout (C12/T20b).
 *
 * One CALL_SUBGRAPH step per rank owns the full declared layer range and the
 * per-rank artifact digest; one receiving SUM step reduces the per-rank partial
 * outputs. The stage-bound dependencies are included so the plan builder can
 * adopt the project without re-deriving the rank geometry.
 */
struct DeepSeekV41RankStagePlan
{
  std::vector<std::string> roles;
  std::vector<NativeExecutionStepSpec> steps;
  std::vector<NativeDependencySpec> dependencies;
};

/** Build the rank-stage project of one base role at `degree`.
 *
 * `artifactDigestByRankRole` must declare exactly one frozen ONNX artifact per
 * rank role; `partialSlot`/`outputSlot` describe the typed partial and reduced
 * tensor. The helper is layout-only: it does not inspect ONNX bytes.
 */
DeepSeekV41RankStagePlan
nativeBuildDeepSeekRankStagePlan(const DeepSeekV41Facts& facts, std::uint64_t degree,
                                 const std::string& baseRole,
                                 std::pair<std::uint64_t, std::uint64_t> sourceLayers,
                                 const std::map<std::string, std::string>& artifactDigestByRankRole,
                                 const NativeStepSlotSpec& partialSlot,
                                 const NativeStepSlotSpec& outputSlot);

/** Declared tensor-parallel geometry of one DeepSeek catalog splitter.
 *
 * `degree` 1 keeps the historical single-rank form.  For degree>1 the splitter
 * must carry one artifact digest per rank role (`<base>#<rank>`, rank from 0);
 * the facts v2 `parallel` section is the authority on whether the degree is
 * legal for every shardable axis.
 */
struct DeepSeekV41TensorDegrees
{
  std::uint64_t degree = 1;
  /** Rank role id -> artifact digests; exactly one whole-region artifact per rank. */
  std::map<std::string, std::vector<std::string>> artifactDigestsByRankRole;
};

/** Parse and validate the optional `tensor_degrees` / `rank_artifact_digests_by_role`
 *  declaration of a DEEPSEEK_V41 splitter against the sealed facts.
 *
 * Absent `tensor_degrees` means degree 1 and keeps the 272 byte-compatible form;
 * the two fields must appear together.  A degree above one requires facts v2
 * with the parallel section, a legal degree and one digest per rank role.
 */
DeepSeekV41TensorDegrees
nativeDeepSeekTensorDegrees(const DeepSeekV41Facts& facts, const NativeJson& splitter,
                            const std::vector<std::string>& roles);

/** Build the sealed DeepSeek-V41 layout declared by one catalog.
 *
 * `splitter` is the catalog's `splitter` object with
 * `kind = "DEEPSEEK_V41"`; `factsSection` is `root.deepseek_v41`;
 * `nodeMapping` is the catalog's checked `node_mapping`. `sourceGraph` and
 * `graphMetadata` are the canonical ONNX inspection of the pinned source bytes,
 * whose graph digest must already equal the catalog's sealed
 * `canonical_graph_digest`.
 *
 * Two explicit forms are accepted.  A layout with one role is the FULL
 * whole-graph form: it owns every model-fact layer, has no `layer_cut`, no
 * cross-role `boundary_outputs`, and owns the model's single shared Engram tail
 * as that role's state.  A layout with two roles is the pipeline form: it names
 * one facts-admitted whole-layer cut, its exact handoff frontier, and one
 * role-local Engram tail per role.  The FULL role name must keep the maintained
 * `stage`/`pipeline` token so the shared role preparer derives its whole-layer
 * interval.
 *
 * The returned facts/graph/candidate/state map are all-or-nothing: every check
 * runs before the layout is returned, so a rejected catalog publishes no partial
 * candidate, role or state mapping.
 */
DeepSeekV41CatalogLayout
buildDeepSeekV41CatalogLayout(const NativeModelDescriptor& descriptor,
                              const NativeGraphSnapshot& sourceGraph,
                              const std::string& graphMetadata,
                              const NativeJson& splitter,
                              const NativeJson& factsSection,
                              const NativeCanonicalRolePreparer::NodeMap& nodeMapping,
                              std::map<std::string, NativeRoleResourceRequirement> requirements,
                              const NativeStateTensorMapping& stateMapping,
                              const NativeRequestControl& control);

/** Record the built-in reduction and state alias nodes in prepared graph metadata. */
void
recordDeepSeekV41RankNodeFacts(NativeOnnxGraphInspection& source,
                              const std::vector<std::uint8_t>& canonicalBytes,
                              const NativeAssemblyControl& control);

/** Compile physically partitioned rank graphs against the inspected canonical source.
 * Stage ends are exclusive and must cover the model in order. The state map
 * names the physical source input and successor pairs for this graph.
 */
NativeExecutionPlan
nativeCompileDeepSeekV41RankPlan(
  const std::string& canonicalSourceDigest, const NativeOnnxGraphInspection& source,
  const DeepSeekV41Facts& facts,
  const NativeCanonicalRolePreparer::NodeMap& nodeMapping,
  const NativeJson& rankSource, const std::vector<std::pair<std::string, std::uint64_t>>& stageEnds,
  const std::string& stateSuccessorMap, const std::string& serviceName,
  const NativeRequestControl& control);

/** Expand a checked whole-layer layout into physical placement roles and recipes. */
void
expandDeepSeekV41RankCatalogLayout(
  DeepSeekV41CatalogLayout& layout, const std::string& canonicalSourceDigest,
  const NativeOnnxGraphInspection& source, const NativeJson& rankSource,
  const std::vector<std::pair<std::string, std::uint64_t>>& stageEnds,
  const NativeRequestControl& control);

/** Facts-derived persistent state contract of one sealed DeepSeek-V4.1 layout.
 *
 * The names are the physical source boundary tensors the role assemblies bind,
 * in facts order (role order, then layer order, then slot order).  The successor
 * map is the canonical comma-separated `input=output` form consumed by the ONNX
 * runner; `successorInputByOutput` is its inverse.  Fixed shapes are the slots
 * whose every dimension is static, which is what makes them safe to declare as
 * explicit `inputShape.<name>` runner metadata instead of relying on the
 * name-based dynamic-dimension heuristic.
 */
struct DeepSeekV41StateContract
{
  std::vector<std::string> stateInputNames;
  std::vector<std::string> stateOutputNames;
  std::string stateSuccessorMap;
  std::map<std::string, std::string> successorInputByOutput;
  std::map<std::string, std::vector<std::int64_t>> fixedStateShapes;
  // Declared epoch-zero value of every physical state input.  The facts own the
  // declaration; the runner uses it only when the caller supplied no state for
  // the first epoch.  A complete contract declares every state input.
  std::map<std::string, NativeStateInitialValue> stateInitialValues;
};

/** Derive the prepared state contract from the catalog's bound state mapping.
 *
 * `candidate.roleStateInputsByRole`/`roleStateOutputsByRole` are the physical
 * source-bound contracts the role preparer sealed from the facts; pairing them by
 * index reproduces the semantic slot order.  A missing pair, an incomplete role
 * cover or a duplicate name rejects the layout instead of filling it in.
 */
DeepSeekV41StateContract
buildDeepSeekV41StateContract(const DeepSeekV41Facts& facts,
                              const NativeSplitCandidate& candidate,
                              const std::vector<NativeSelectionRoleV3>& roles);

/** Facts-free view of the prepared state contract.
 *
 * The request-time planner holds the sealed candidate but not the model-facts
 * section, so it compares the request generation contract against the prepared
 * physical names and successor pairing from the bound role contracts alone.
 */
DeepSeekV41StateContract
deepSeekV41PreparedStateContract(const NativeSplitCandidate& candidate,
                               const std::vector<NativeSelectionRoleV3>& roles = {});

/** Check the prepared state mapping against the authenticated model facts.
 *
 * Every facts slot must map to one physical role boundary input and one physical
 * role boundary output with the declared dtype and shape, the declared valid
 * region must agree with the physical shape, and no physical tensor may be
 * claimed by two slots.  A contradiction rejects the catalog before Selection.
 */
void
validateDeepSeekV41StateContract(const DeepSeekV41Facts& facts,
                                 const NativeSplitCandidate& candidate,
                                 const NativeStateTensorMapping& mapping,
                                 const std::vector<NativeSelectionRoleV3>& roles);

/** Reject a request generation contract that differs from the prepared state.
 *
 * The request may not reorder, rename or re-pair the sealed state, because the
 * runner binds its next epoch through this map.  Two same-dtype/same-shape state
 * pairs swapped in the request options are therefore rejected here instead of
 * silently feeding the wrong successor.
 */
void
validateDeepSeekV41RequestStateContract(
  const DeepSeekV41StateContract& prepared,
  const NativeGenerationExecutionContractV1& request);

/** Runner metadata that makes the state contract explicit for one role.
 *
 * Returns `statefulModel`, `stateInputNames`, `stateOutputNames`,
 * `stateSuccessorMap` and `inputShape.<name>` for the role's fixed-shape state
 * inputs.  It intentionally never declares a position policy or the reserved
 * Qwen/Llama input names: the DeepSeek position/cursor arithmetic is inside the
 * frozen graph and the cursor is an ordinary explicit int64 state pair.
 */
std::map<std::string, std::string>
deepSeekV41RunnerStateMetadata(const NativeSelectionProjectionV3& projection);

/** One sealed DeepSeek-V4.1 execution plan with its prepared state contract. */
struct DeepSeekV41ExecutionPlan
{
  NativeExecutionPlan plan;
  DeepSeekV41StateContract states;
};

/** Build the V2 token-local step plan of one DeepSeek-V4.1 layout.
 *
 * Each role gets exactly one whole-region `CALL_SUBGRAPH` step with no
 * `onnxNodeIndices`, its facts-derived `localStateSlots`, `EPOCH_INPUT` for every
 * non-state role input and `REMOTE_STEP` for the sealed cross-role tensors.  A
 * single-role FULL layout uses the same builder and produces no remote step; the
 * PP and FULL layouts share the original graph and each keeps its own plan.
 * Token feedback is bound later, per consumer, from the request's token name.
 */
DeepSeekV41ExecutionPlan
buildDeepSeekV41ExecutionPlan(const DeepSeekV41Facts& facts,
                              const NativeSplitCandidate& candidate,
                              const std::vector<NativeSelectionRoleV3>& roles,
                              const std::string& serviceName,
                              const NativeStateTensorMapping* stateMapping = nullptr);

/** Bind one TOKEN_FEEDBACK control edge per token-consuming role.
 *
 * This is the existing `nativeGenerationFeedbackTopology` /
 * `bindNativeGenerationFeedback` pair; it adds exactly one edge per consumer so
 * a two-role pipeline declares two feedback consumers rather than one.
 */
void
bindDeepSeekV41GenerationFeedback(NativeExecutionPlan& plan,
                                  const std::string& egressRole,
                                  const std::string& tokenInputName,
                                  const std::string& requestId,
                                  std::uint64_t attempt,
                                  const std::map<std::string, std::string>& providerByRole);

/** Request-time admission result of the frozen generation contract. */
struct DeepSeekV41GenerationAdmission
{
  std::uint64_t prefillTokenCount = 0;
};

/** Reject a request whose generation contract rewrites a sealed model fact.
 *
 * The request may not rename the token input, move the EOS list, introduce a
 * position policy, address a token outside the frozen vocabulary or exceed the
 * frozen context limit.  `request` supplies the authenticated inline token
 * payload; the token tensor must carry the frozen token input name.  The model
 * facts are sealed at preparation, so this is the request-time half of the same
 * contract the catalog received.
 */
DeepSeekV41GenerationAdmission
validateDeepSeekV41GenerationRequest(const DeepSeekV41Facts& facts,
                                     const NativeGenerationExecutionContractV1& generation,
                                     const NativeEncodedRequest& request,
                                     const NativeRequestControl& control);

/** Common token admission using generation facts from an authenticated model. */
DeepSeekV41GenerationAdmission
validateDeepSeekV41GenerationRequest(const DeepSeekV41GenerationFacts& facts,
                                     const NativeGenerationExecutionContractV1& generation,
                                     const NativeEncodedRequest& request,
                                     const NativeRequestControl& control);

/** Request-time consumer of the sealed non-model input caps.
 *
 * Charges each role's fixed-shape state inputs, every symbolic cross-role
 * handoff tensor at the sealed context limit, and the token input at the same
 * limit.  The prepare-time check charges a symbolic dimension as one, so only
 * this request-time bound accounts for the context the request may actually
 * execute.
 */
void
validateDeepSeekV41RequestInputBytes(const DeepSeekV41Facts& facts,
                                     const NativeSplitCandidate& candidate,
                                     const std::vector<NativeSelectionRoleV3>& roles);

} // namespace ndnsf::di::deepseek

#endif // NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_CATALOG_HPP
