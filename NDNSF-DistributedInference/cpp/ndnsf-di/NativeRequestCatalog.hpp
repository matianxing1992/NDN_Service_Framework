#pragma once
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-kernels.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalPreparationCatalog.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeJointSplitPlacementCoordinator.hpp"
#include <cstddef>
#include <optional>
#include <string_view>
#include <map>
#include <utility>

namespace ndnsf::di {

/** Byte limit shared by native catalog loading, publishing and reopening. */
inline constexpr std::size_t NATIVE_REQUEST_CATALOG_MAX_BYTES = 96U << 20;
/** A local requester configuration includes the catalog and bounded runtime settings. */
inline constexpr std::size_t NATIVE_RUNTIME_CONFIG_MAX_BYTES =
  NATIVE_REQUEST_CATALOG_MAX_BYTES + (4U << 20);

class NativePreparedPlanningTemplate;
struct AutomaticOnnxContract;
struct NativeOnnxNodeLayout;
struct NativeGgufFolder;
namespace deepseek { struct DeepSeekV41GenerationFacts; }
/** Exact legacy snapshot bytes, with verified immutable subtree reuse. */
std::string nativePlacementObservationCanonicalJson(const NativeJson& snapshot,
  const NativePreparedPlanningTemplate* prepared = nullptr);

/** Immutable graph/planning facts produced by User::prepare.  This contains
 * no ACK, Provider, grant, placement, request, or projection state. */
struct NativePreparedPlanningCandidate
{
  NativeSplitCandidate candidate;
  std::vector<NativeSelectionRoleV3> roles;
};

/** Factory-owned static facts; callers cannot manufacture a validation proof. */
class NativePreparedPlanningTemplate
{
public:
  const std::vector<NativePreparedPlanningCandidate>& candidates() const noexcept
  { return m_candidates; }
  const NativeExecutionPlan& execution(std::size_t index) const
  { return m_execution.at(index); }
  const NativeJson& roleJson(std::size_t index) const
  { return m_roleJson.at(index); }
  const deepseek::DeepSeekV41GenerationFacts* ggufGeneration() const noexcept
  { return m_ggufGeneration.get(); }
  bool matches(const NativeInspectedModel& model,
               const CooperativeModelSplitStrategy* splitter) const noexcept
  { return m_model.get() == &model && m_splitter.get() == splitter; }
  std::size_t retainedBytes() const noexcept { return m_retainedBytes; }

private:
  friend struct NativeRequestCatalog;
  friend std::string nativePlacementObservationCanonicalJson(
    const NativeJson&, const NativePreparedPlanningTemplate*);
  NativePreparedPlanningTemplate(std::shared_ptr<const NativeInspectedModel> model,
    std::shared_ptr<const CooperativeModelSplitStrategy> splitter,
    std::vector<NativePreparedPlanningCandidate> candidates,
    std::shared_ptr<const deepseek::DeepSeekV41GenerationFacts> ggufGeneration = {});
  std::shared_ptr<const NativeInspectedModel> m_model;
  std::shared_ptr<const CooperativeModelSplitStrategy> m_splitter;
  std::vector<NativePreparedPlanningCandidate> m_candidates;
  std::shared_ptr<const deepseek::DeepSeekV41GenerationFacts> m_ggufGeneration;
  std::vector<NativeExecutionPlan> m_execution;
  std::vector<NativeJson> m_roleJson;
  std::vector<std::map<std::string, std::string>> m_snapshotFixedCanonical;
  std::size_t m_retainedBytes = 0;
};

struct NativePreparedPlanningCache
{
  NativeStrategyIdentity splitter;
  std::vector<NativePreparedPlanningCandidate> candidates;
  /** Operator-pinned source profiles; usable only for their exact initial input. */
  NativeJson requestTransferProfiles = NativeJson::array();

  NativePreparedPlanningCache() = default;
  NativePreparedPlanningCache(NativeStrategyIdentity identity,
    std::vector<NativePreparedPlanningCandidate> prepared,
    NativeJson profiles = NativeJson::array())
    : splitter(std::move(identity)), candidates(std::move(prepared)),
      requestTransferProfiles(std::move(profiles)) {}
  // A public copy can be modified through its compatibility fields. Never
  // transfer the private factory proof to that independently mutable object.
  NativePreparedPlanningCache(const NativePreparedPlanningCache& other)
    : NativePreparedPlanningCache(other.splitter, other.candidates,
                                  other.requestTransferProfiles) {}
  NativePreparedPlanningCache(NativePreparedPlanningCache&& other)
    : NativePreparedPlanningCache(std::move(other.splitter), std::move(other.candidates),
                                  std::move(other.requestTransferProfiles)) {}
  NativePreparedPlanningCache& operator=(const NativePreparedPlanningCache& other)
  {
    if (this != &other) {
      m_template.reset();
      splitter = other.splitter; candidates = other.candidates;
      requestTransferProfiles = other.requestTransferProfiles;
    }
    return *this;
  }
  NativePreparedPlanningCache& operator=(NativePreparedPlanningCache&& other)
  {
    if (this != &other) {
      m_template.reset();
      splitter = std::move(other.splitter); candidates = std::move(other.candidates);
      requestTransferProfiles = std::move(other.requestTransferProfiles);
    }
    return *this;
  }
  std::shared_ptr<const NativePreparedPlanningTemplate> validatedTemplate(
    const NativeInspectedModel& model,
    const CooperativeModelSplitStrategy* strategy) const noexcept
  {
    return m_template && m_template->matches(model, strategy) ? m_template : nullptr;
  }
  std::size_t templateRetainedBytes() const noexcept
  { return m_template ? m_template->retainedBytes() : 0; }
  /** Return prepared wire values only for this exact, still unchanged role set. */
  const NativeJson* preparedRoleJson(std::size_t index) const;

private:
  friend struct NativeRequestCatalog;
  NativePreparedPlanningCache(NativeStrategyIdentity identity,
    std::vector<NativePreparedPlanningCandidate> prepared, NativeJson profiles,
    std::shared_ptr<const NativePreparedPlanningTemplate> owned)
    : NativePreparedPlanningCache(std::move(identity), std::move(prepared), std::move(profiles))
  { m_template = std::move(owned); }
  std::shared_ptr<const NativePreparedPlanningTemplate> m_template;
};

/** Loaded from operator-pinned model metadata and owned source bytes. This
 * does not authenticate remotely supplied metadata or perform network I/O. */
struct NativeRequestCatalog
{
  static constexpr char LOCAL_GGUF_SPLITTER[] = "DEEPSEEK_V41_GGUF";
  static bool isLocalGgufSplitter(std::string_view kind);
  static bool usesLocalGguf(const NativeJson& configuration);

  NativeInspectedModel model;
  std::shared_ptr<const NativeCanonicalPreparationCatalog> preparation;
  std::shared_ptr<const CooperativeModelSplitStrategy> cooperativeSplitter;
  NativeStateTensorMapping stateMapping;
  /** Prepare-time candidate/role analysis reused by every request. */
  std::shared_ptr<const NativePreparedPlanningCache> planningCache;
  /** Immutable automatic facts; absent for legacy prepared metadata. */
  std::shared_ptr<const AutomaticOnnxContract> automaticContract;
  /** Portable quantized-kernel ABI table (C15); required for quantized DeepSeek catalogs. */
  std::optional<std::vector<deepseek::DeepSeekV41KernelAbi>> kernelAbi;
  /** True when the catalog opted into the Spec 295 adaptive splitter. */
  bool adaptiveSplitter = false;
  /** Catalog-owned callback that materializes one dynamic joint layout using
   * the worker's exclusive tensor shape, planning inspection, source region,
   * state mapping and preparation objects (C12). Empty for legacy catalogs. */
  DynamicLayoutMaterializer dynamicLayoutMaterializer;
  /** Whole-model layer resource profile the joint coordinator prices against.
   * totalLayers == 0 means no layer profile was declared. */
  NativeJointLayerResourceProfile jointLayerProfile;

  static NativeRequestCatalog load(const std::string& configurationJson,
    NativeCanonicalSource source, const NativeAssemblyControl& control);

  /** Rebuild the same chat role using already authenticated whole-folder facts. */
  static NativeRequestCatalog loadStoredGgufChat(const std::string& configurationJson,
    const NativeGgufFolder& folder, const NativeAssemblyControl& control);

  /** Compute TP layouts during native catalog admission for source preflight.
   * The returned catalog retains its configured execution mode. */
  static NativeRequestCatalog loadWithTensorLayouts(const std::string& configurationJson,
    NativeCanonicalSource source, const NativeAssemblyControl& control,
    std::vector<NativeOnnxNodeLayout>& layouts);

private:
  static NativeRequestCatalog
  loadImpl(const std::string& configurationJson, NativeCanonicalSource source,
           const NativeAssemblyControl& control, std::vector<NativeOnnxNodeLayout>* layouts,
           const NativeGgufFolder* storedGguf = nullptr);
};
} // namespace ndnsf::di
