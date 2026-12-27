#ifndef NDNSF_DI_TRAINING_REPLICA_STRATEGY_HPP
#define NDNSF_DI_TRAINING_REPLICA_STRATEGY_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training.hpp"

#include <vector>

namespace ndnsf::di {

/** Bounded full-replica training split strategy.
 *
 * Every training role is a full replica of the same source graph, so this
 * strategy partitions nothing: it reuses the prepared FULL source candidate
 * read-only as the material and requirement description, and replaces the
 * execution contract with the sealed training template of one request binding.
 * Both constructor arguments are owned copies, so successive bindings against
 * the same prepared model never mutate a shared template or planning cache.
 */
class TrainingReplicaStrategy final : public CooperativeModelSplitStrategy
{
public:
  /** `fullTemplate` must be the single-role FULL ONNX source candidate of the
   * prepared planning cache; it is used only to describe the material. */
  TrainingReplicaStrategy(NativeTrainingRequestBinding binding,
                          NativeSplitCandidate fullTemplate);

  NativeStrategyIdentity identity() const override;
  std::vector<NativeSplitCandidate> enumerate(
    const NativeModelDescriptor& model, const NativeGraphSnapshot& graph,
    const NativeCandidateBudget& budget, const ExtensionControl& control) const override;

private:
  const NativeTrainingRequestBinding m_binding;
  const NativeSplitCandidate m_fullTemplate;
};

} // namespace ndnsf::di

#endif // NDNSF_DI_TRAINING_REPLICA_STRATEGY_HPP
