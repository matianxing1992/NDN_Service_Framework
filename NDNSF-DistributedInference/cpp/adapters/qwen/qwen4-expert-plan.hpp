#ifndef NDNSF_DI_ADAPTERS_QWEN_QWEN4_EXPERT_PLAN_HPP
#define NDNSF_DI_ADAPTERS_QWEN_QWEN4_EXPERT_PLAN_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalRolePreparer.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"

namespace ndnsf::di::qwen4 {

/** Bind an explicit Qwen4 V2 plan to the verified canonical source and local state ports. */
NativeSplitCandidate
bindQwen4ExpertPlan(const NativeInspectedModel& model, const NativeOnnxGraphInspection& inspection,
                    const NativeCanonicalSource& source, NativeExecutionPlan plan,
                    const NativeStateTensorMapping& states,
                    std::map<std::string, NativeRoleResourceRequirement> resources,
                    const NativeRequestControl& control);

/** Keep request options bound to the physical state pairs certified by the catalog. */
void
validateQwen4ExpertGenerationState(const NativeSplitCandidate& candidate,
                                  const NativeGenerationExecutionContractV1& generation);

} // namespace ndnsf::di::qwen4

#endif
