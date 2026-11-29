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

/** Build the sealed two-stage layout declared by one DeepSeek-V41 catalog.
 *
 * `splitter` is the catalog's `splitter` object with
 * `kind = "DEEPSEEK_V41"`; `factsSection` is `root.deepseek_v41`;
 * `nodeMapping` is the catalog's checked `node_mapping`. `sourceGraph` and
 * `graphMetadata` are the canonical ONNX inspection of the pinned source bytes,
 * whose graph digest must already equal the catalog's sealed
 * `canonical_graph_digest`.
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
deepSeekV41PreparedStateContract(const NativeSplitCandidate& candidate);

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
                              const std::string& serviceName);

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

} // namespace ndnsf::di::deepseek

#endif // NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_CATALOG_HPP
