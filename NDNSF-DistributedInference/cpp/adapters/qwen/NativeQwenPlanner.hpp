#ifndef NDNSF_DI_NATIVE_QWEN_PLANNER_HPP
#define NDNSF_DI_NATIVE_QWEN_PLANNER_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace ndnsf::di {
struct NativeOnnxGraphInspection;
struct NativeSourceRegionBoundary;
struct NativeStateTensorMapping;
}

namespace ndnsf::di::qwen {

struct QwenTpShape;

/** Expand bounded stage/rank specifications from a full, single-stage catalog.
 * NativeRequestCatalog still admits every proposed layout against the actual source. */
NativeJson
deriveQwenLayoutCatalog(NativeJson catalog, const NativeJson& requests, std::size_t limit);

enum class QwenTpProjection
{
  PARTIAL_SUM,
  FULL_K,
  FULL_K_LOCAL_OUTPUT,
};

/** Native counterpart of the maintained three-stage Qwen splitter.
 *
 * The adapter consumes an already inspected, digest-bound graph.  It does not
 * read model files, contact a Provider, or choose a placement.
 */
class NativeQwenLayerSplit final : public CooperativeModelSplitStrategy
{
public:
  using LayerRange = std::pair<std::uint64_t, std::uint64_t>;

  NativeQwenLayerSplit(
    std::vector<LayerRange> layerRanges,
    std::map<std::string, std::string> artifactDigestsByRole,
    std::map<std::string, std::uint64_t> weightBytesByRole,
    std::vector<std::string> roles = {
      "/LLM/Pipeline/Stage/0", "/LLM/Pipeline/Stage/1",
      "/LLM/Pipeline/Stage/2"},
    std::vector<std::uint64_t> tensorDegrees = {1, 1, 1},
    std::string inputIngressRole = {},
    std::string resultEgressRole = {},
    std::string modelFamily = "qwen",
    /** Per-rank artifact digests, used only when a stage declares degree > 1.
     * Each vector must hold exactly `degree` distinct digests: two ranks of one
     * stage hold different shards, so reusing one digest would give both ranks
     * the same artifact identity. Empty keeps the legacy single-artifact path.
     */
    std::map<std::string, std::vector<std::string>> rankArtifactDigestsByRole = {},
    bool tensorEqualAlignment = false);

  /** Compare alternative layouts that cover the same decoder graph. */
  explicit NativeQwenLayerSplit(std::vector<NativeQwenLayerSplit> layouts);

  NativeStrategyIdentity identity() const override;

  /** Lower configured windows using admitted source facts and return the unit-to-stage map. */
  std::pair<NativeSplitCandidate, std::map<std::string, std::string>>
  lowerSourceHybrid(const NativeModelDescriptor& model, const NativeGraphSnapshot& graph,
    const QwenTpShape& shape,
    const std::map<std::string, NativeRoleResourceRequirement>& resources,
    const NativeOnnxGraphInspection& source,
    const std::function<NativeSourceRegionBoundary(
      const std::vector<std::string>&, const std::vector<std::string>&)>& region,
    const NativeStateTensorMapping& stateMapping, const ExtensionControl& control,
    const std::map<std::string, std::vector<std::uint64_t>>& rankWeights = {},
    QwenTpProjection projection = QwenTpProjection::PARTIAL_SUM) const;
  /** Bind the source-derived hidden width used for every cut tensor.
   *
   * The planning graph keeps batch and sequence symbolic, so a cut tensor is
   * only priceable once its hidden width is known from the source graph. The
   * width is read from the admitted source facts; it is never guessed. Calling
   * this again replaces the width, and a nullopt keeps the symbolic width. */
  void bindSourceHidden(std::optional<std::uint64_t> hidden);

  /** Build the maintained semantic graph from pinned model metadata. This is
   * not a mapping from decoder layers to canonical ONNX node indices. */
  NativeGraphSnapshot inspectGraph(const NativeModelDescriptor& model,
    const std::string& revision, std::uint64_t maxNodes) const;
  std::vector<NativeSplitCandidate> enumerateFromMetadata(const NativeModelDescriptor& model,
    const std::string& revision, std::uint64_t maxNodes, const NativeCandidateBudget& budget) const;
  std::vector<NativeSplitCandidate> enumerate(
    const NativeModelDescriptor& model,
    const NativeGraphSnapshot& graph,
    const NativeCandidateBudget& budget) const;

  std::vector<NativeSplitCandidate> enumerate(
    const NativeModelDescriptor& model,
    const NativeGraphSnapshot& graph,
    const NativeCandidateBudget& budget,
    const ExtensionControl& control) const override;

private:
  std::vector<NativeSplitCandidate> enumerateImpl(
    const NativeModelDescriptor& model,
    const NativeGraphSnapshot& graph,
    const NativeCandidateBudget& budget,
    const ExtensionControl* control) const;

  std::vector<LayerRange> m_layerRanges;
  std::map<std::string, std::string> m_artifactDigestsByRole;
  std::map<std::string, std::vector<std::string>> m_rankArtifactDigestsByRole;
  std::map<std::string, std::uint64_t> m_weightBytesByRole;
  std::vector<std::string> m_roles;
  std::vector<std::uint64_t> m_tensorDegrees;
  std::string m_inputIngressRole;
  std::string m_resultEgressRole;
  std::string m_modelFamily;
  bool m_tensorEqualAlignment = false;
  std::optional<std::uint64_t> m_sourceHidden;
  std::vector<NativeQwenLayerSplit> m_layouts;
};

} // namespace ndnsf::di::qwen

#endif // NDNSF_DI_NATIVE_QWEN_PLANNER_HPP
