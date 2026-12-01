#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_SPLIT_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_SPLIT_HPP

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-facts.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalRolePreparer.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"

#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace ndnsf::di::deepseek {

/** Region-frontier dependency of the DeepSeek splitter.
 *
 * Mirrors `NativeCanonicalPreparationCatalog::sourceRegion` /
 * `NativeCanonicalRolePreparer::sourceRegion` exactly.  The C1 catalog owns the
 * wiring and binds the model into the closure:
 *
 *   [&] (const auto& nodes, const auto& outputs, const auto& control) {
 *     return preparation->sourceRegion(inspectedModel, nodes, outputs, control);
 *   }
 *
 * Until that wiring exists this is a constructor argument.  A strategy without
 * the port refuses to publish a candidate instead of inventing a frontier.
 */
using DeepSeekV41SourceRegionFn = std::function<NativeSourceRegionBoundary(
  const std::vector<std::string>& nodeIds,
  const std::vector<std::string>& additionalOutputs,
  const NativeRequestControl& control)>;

inline constexpr const char* NATIVE_DEEPSEEK_RANK_PLANNER = "native-deepseek-rank";

/** Strategy identity bound to the versioned `DEEPSEEK_V41` facts section.
 *
 * The catalog must place this identity into the candidate's `splitter` field
 * before constructing the strategy; the strategy re-checks it and never
 * rewrites the sealed candidate.
 */
NativeStrategyIdentity
deepSeekV41SplitterIdentity(const DeepSeekV41Facts& facts);

/** DeepSeek-V4.1 whole-layer splitter (contract C2).
 *
 * The strategy owns one immutable, already validated candidate plus the model
 * facts and its model/graph identity.  A candidate with one role is the FULL
 * whole-graph layout: it covers every model-fact layer, owns the single shared
 * Engram tail as that role's state, and has no cut or cross-role frontier.  A
 * candidate with two roles is the pipeline layout: it must name one facts-admitted
 * whole-layer cut and one role-local Engram tail per role.  The strategy never
 * copies weights, reads a model file, chooses a Provider, or accepts a
 * graph/ordinal the facts did not verify.  Both enumeration overloads return the
 * same frozen result and apply the same budget check; the cooperative overload
 * additionally enforces the supplied deadline and cancellation predicate.
 */
/** Validate one whole-layer cut against the sealed facts.
 *
 * The cut must be admitted by the facts: either dependency-safe and starting a
 * full-attention/terminal-SWA horizon (272 closed-cut rule), or separating only
 * producers whose carried state is declared for every crossing consumer (C14).
 * It must also be listed in `legalWholeLayerCuts`. Throws std::invalid_argument
 * with the table's reason; shared by the split strategy and the catalog.
 */
void
nativeValidateDeepSeekCut(const DeepSeekV41Facts& facts, std::uint64_t cut);

class DeepSeekV41SplitStrategy final : public NativeModelSplitStrategy,
                                       public CooperativeModelSplitStrategy
{
public:
  /** Contract C2 signature: the sealed candidate and its model/graph identity.
   *
   * The versioned facts section and the region-frontier port are immutable C1
   * inputs that are not members of `NativeSplitCandidate`.  They are supplied
   * by the second constructor; this form therefore refuses to construct so a
   * caller cannot accidentally run an unverified DeepSeek split.
   */
  explicit DeepSeekV41SplitStrategy(NativeSplitCandidate candidate);

  /** Full form used by the C1 catalog and the unit tests.
   *
   * `sourceRegion` follows the catalog/preparer signature.  An empty port is
   * accepted at construction (the C1 wiring point) and rejected by
   * `enumerate` before any candidate is returned.
   */
  DeepSeekV41SplitStrategy(NativeSplitCandidate candidate, DeepSeekV41Facts facts,
                           DeepSeekV41SourceRegionFn sourceRegion = {});

  NativeStrategyIdentity identity() const override;

  /** Versioned model facts frozen with the sealed layout.
   *
   * Request-time admission compares the generation contract and its
   * `nonModelInputMaxBytes` bound against these values; the planner must never
   * accept a request-owned substitute for a sealed fact. */
  const DeepSeekV41Facts& frozenFacts() const noexcept { return m_facts; }

  std::vector<NativeSplitCandidate>
  enumerate(const NativeModelDescriptor& model, const NativeGraphSnapshot& graph,
            const NativeCandidateBudget& budget) const override;

  std::vector<NativeSplitCandidate>
  enumerate(const NativeModelDescriptor& model, const NativeGraphSnapshot& graph,
            const NativeCandidateBudget& budget, const ExtensionControl& control) const override;

private:
  struct FrozenCandidates
  {
    std::string modelDigest;
    std::string graphDigest;
    std::string strategyDigest;
    std::vector<NativeSplitCandidate> candidates;
  };

  std::vector<NativeSplitCandidate>
  enumerateImpl(const NativeModelDescriptor& model, const NativeGraphSnapshot& graph,
                const NativeCandidateBudget& budget, const ExtensionControl* control) const;

  NativeSplitCandidate m_candidate;
  std::string m_candidateModelJson;
  DeepSeekV41Facts m_facts;
  NativeStrategyIdentity m_identity;
  DeepSeekV41SourceRegionFn m_sourceRegion;
  mutable std::mutex m_cacheMutex;
  mutable std::optional<FrozenCandidates> m_cache;
};

} // namespace ndnsf::di::deepseek

#endif // NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_SPLIT_HPP
