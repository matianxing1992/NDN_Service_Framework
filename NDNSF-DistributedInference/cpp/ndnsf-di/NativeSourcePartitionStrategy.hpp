#ifndef NDNSF_DI_NATIVE_SOURCE_PARTITION_STRATEGY_HPP
#define NDNSF_DI_NATIVE_SOURCE_PARTITION_STRATEGY_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-source-transform.hpp"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace ndnsf::di {

enum class NativeSourcePartitionMode
{
  FULL,
  COMPONENT,
  HYBRID,
  TENSOR_PARALLEL,
};

struct NativeOnnxTensorStepPlan;
/** Verified facts for one contiguous pair of FFN projections. */
struct NativeSourceFfnWindow
{
  NativeOnnxSourceTransformV1 transform;
  std::vector<std::string> nodes;
  std::vector<std::int64_t> inputShape;
  std::vector<std::int64_t> outputShape;
  std::uint64_t weightBytes = 0;
};

/** One canonical source window and the original typed frontier of its derived CALL. */
struct NativeSourceBlockEntry
{
  NativeOnnxSourceEntryRecipeV1 recipe;
  std::vector<NativeTensorContract> inputs;
  std::vector<NativeTensorContract> outputs;
  std::uint64_t initializerBytes = 0;
};

/** One verified component cut and the source initializer bytes for each role. */
struct NativeSourceComponentCut
{
  std::string boundaryNode;
  std::map<std::string, std::uint64_t> denseWeightBytesByRole;
};

/** Map source nodes to the contiguous regions started by ordered cut nodes. */
std::map<std::string, std::size_t>
mapNativeSourceRegions(const std::vector<std::string>& topologicalOrder,
                       const std::vector<std::string>& boundaries,
                       const std::function<void()>& checkActive);

/** Declarative mode and source boundary for a generic ONNX source plan. */
struct NativeSourcePartitionProfile
{
  NativeSourcePartitionMode mode = NativeSourcePartitionMode::FULL;
  std::string boundaryNode;
  std::vector<std::string> roles;
  std::string inputIngressRole;
  std::string resultEgressRole;
  std::string postprocessingJson = "{}";
  std::uint64_t inputChannels = 0;
  std::string convInputAxis = "input-channel";
  std::vector<std::int64_t> activationShape;
  std::vector<std::int64_t> partialShape;
  std::string activationDtype = "float32";
  std::string activationLayoutDigest;
  std::uint64_t convWeightBytes = 0;
  std::uint64_t convBiasBytes = 0;
  std::string convInputTensor;
  std::string convWeightInitializer;
  std::string convBiasInitializer;
  std::string convOutputTensor;
  std::vector<std::int64_t> convPads;
  std::vector<std::int64_t> convStrides;
  std::vector<std::int64_t> convDilations;
  std::optional<std::uint64_t> suffixWeightBytes;
  std::map<std::string, std::uint64_t> denseWeightBytesByRole;
  std::vector<NativeSourceFfnWindow> ffnWindows;
  std::optional<std::uint64_t> ffnPrefixWeightBytes;
  std::string suffixNode;
  std::vector<NativeSourceBlockEntry> blockEntries;
  std::vector<NativeSourceBlockEntry> outerEntries;
  std::shared_ptr<const NativeOnnxTensorStepPlan> tensorPlan;
  std::vector<NativeSourceComponentCut> additionalComponentCuts;
  std::vector<std::string> pipelineBoundaries;
};

/**
 * Build full, component and hybrid candidates from verified source facts.
 *
 * Full and component use ordinary source regions. Hybrid lowers a selected
 * degree-two Conv or paired projection region between single-role stages.
 */
class NativeSourcePartitionStrategy final : public CooperativeModelSplitStrategy
{
public:
  explicit NativeSourcePartitionStrategy(NativeSourcePartitionProfile profile);

  NativeStrategyIdentity identity() const override;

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
  void buildBlockSteps(NativeSplitCandidate& candidate,
                       const NativeGraphSnapshot& graph,
                       const ExtensionControl* control) const;

  std::vector<NativeSplitCandidate> enumerateImpl(
    const NativeModelDescriptor& model,
    const NativeGraphSnapshot& graph,
    const NativeCandidateBudget& budget,
    const ExtensionControl* control) const;

  NativeSplitCandidate
  enumerateCandidate(const NativeModelDescriptor& model, const NativeGraphSnapshot& graph,
                     const std::string& boundaryNode,
                     const std::map<std::string, std::uint64_t>& denseWeightBytesByRole,
                     const ExtensionControl* control) const;

  NativeSourcePartitionProfile m_profile;
};

} // namespace ndnsf::di

#endif // NDNSF_DI_NATIVE_SOURCE_PARTITION_STRATEGY_HPP
