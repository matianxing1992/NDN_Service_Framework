#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_CATALOG_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_CATALOG_HPP

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-facts.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-split.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalRolePreparer.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"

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

} // namespace ndnsf::di::deepseek

#endif // NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_CATALOG_HPP
