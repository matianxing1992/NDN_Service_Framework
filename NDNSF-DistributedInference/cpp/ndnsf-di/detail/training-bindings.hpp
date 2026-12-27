#ifndef NDNSF_DISTRIBUTED_INFERENCE_DETAIL_TRAINING_BINDINGS_HPP
#define NDNSF_DISTRIBUTED_INFERENCE_DETAIL_TRAINING_BINDINGS_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-plan.hpp"

namespace ndnsf::di::detail {

/** Canonical optimizer identifier shared by the spec and sealed roles. */
const char*
trainingOptimizerName(TrainingOptimizerKind kind);

/** The same typed computation table used for the spec digest and the sealed plan. */
NativeJson
trainingSpecValue(const TrainingSpec& spec);

/** Derive the common fields once per validation pass, never across plan changes. */
class TrainingRoleBindings
{
public:
  explicit TrainingRoleBindings(const NativeTrainingPlanV1& plan);

  NativeTrainingRoleBindingV1
  forRole(std::uint64_t index) const;

  void
  validate(const NativeTrainingRoleBindingV1& binding, const std::string& role) const;

private:
  NativeTrainingRoleBindingV1 m_common;
  std::vector<std::string> m_roles;
  std::vector<NativeTrainingShardIdentityV1> m_shards;
};

} // namespace ndnsf::di::detail

#endif // NDNSF_DISTRIBUTED_INFERENCE_DETAIL_TRAINING_BINDINGS_HPP
