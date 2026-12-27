#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-replica-strategy.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-plan.hpp"

#include <stdexcept>
#include <string>
#include <utility>

namespace ndnsf::di {

TrainingReplicaStrategy::TrainingReplicaStrategy(NativeTrainingRequestBinding binding,
                                                 NativeSplitCandidate fullTemplate)
  : m_binding(std::move(binding))
  , m_fullTemplate(std::move(fullTemplate))
{
  m_binding.validate();
  // The material description must be the FULL single-role source candidate of
  // the prepared cache: one role, the full-graph planner kind, and exactly that
  // role's requirement. Anything else would describe material this strategy
  // cannot claim to replicate.
  const auto& roles = m_fullTemplate.executionPlan.roles;
  if (roles.size() != 1 || m_fullTemplate.source != "PRE_SPLIT" ||
      m_fullTemplate.splitter.name != "native-source-partition" ||
      m_fullTemplate.executionPlan.plannerKind != "native-source-full" ||
      m_fullTemplate.requirementsByRole.size() != 1 ||
      m_fullTemplate.requirementsByRole.count(roles.front()) == 0) {
    throw std::invalid_argument(
      "training replica strategy requires the FULL single-role source candidate");
  }
}

NativeStrategyIdentity
TrainingReplicaStrategy::identity() const
{
  return {"training-replica", "1", nativePlanningDigest(m_binding.canonicalJson()), true};
}

std::vector<NativeSplitCandidate>
TrainingReplicaStrategy::enumerate(const NativeModelDescriptor& model,
                                  const NativeGraphSnapshot& graph,
                                  const NativeCandidateBudget& budget,
                                  const ExtensionControl& control) const
{
  control.requireActive();
  // A training plan emits exactly one candidate, so a budget that admits no
  // candidate at all cannot be served.
  budget.validate();
  model.validate();
  graph.validate(model);
  if (m_fullTemplate.graphDigest != graph.graphDigest)
    throw std::invalid_argument("training replica template is not bound to this graph");

  const auto plan = buildNativeTrainingPlanV1(m_binding.spec, m_binding.geometry,
    m_binding.programDigest, m_binding.layoutDigest, m_binding.initializerDigest,
    m_binding.frozenBaseDigest, m_binding.trainingSourceDigest, m_binding.trainingGraphDigest,
    m_binding.parameterByteSizes);
  const auto roles = plan.roles();
  const auto& coordinator = plan.coordinatorRole();
  const auto& templateRole = m_fullTemplate.executionPlan.roles.front();

  NativeSplitCandidate candidate;
  candidate.source = "GENERATED";
  candidate.splitter = identity();
  candidate.model = model;
  candidate.graphDigest = graph.graphDigest;
  // Plan identity comes from the prepared template; the execution contract is
  // replaced by the sealed training template, which carries no step template.
  candidate.executionPlan.version = m_fullTemplate.executionPlan.version;
  candidate.executionPlan.serviceName = m_fullTemplate.executionPlan.serviceName;
  candidate.executionPlan.modelName = m_fullTemplate.executionPlan.modelName;
  candidate.executionPlan.modelFamily = m_fullTemplate.executionPlan.modelFamily;
  candidate.executionPlan.modelFormat = m_fullTemplate.executionPlan.modelFormat;
  candidate.executionPlan.plannerKind = m_fullTemplate.executionPlan.plannerKind;
  candidate.executionPlan.executionPolicy = m_fullTemplate.executionPlan.executionPolicy;
  candidate.executionPlan.roles = roles;
  candidate.executionPlan.tensorDegree = 1;
  candidate.executionPlan.dependencies = nativeTrainingDependenciesFor(plan);
  candidate.executionPlan.training = plan;
  candidate.customOpDomains = m_fullTemplate.customOpDomains;
  candidate.postprocessingJson = "{}";
  // The coordinator is the only terminal response owner; a training plan has
  // no source ingress role.
  candidate.resultEgressRole = coordinator;

  for (const auto& node : graph.nodes) {
    control.requireActive();
    candidate.nodeRoles.emplace(node.id, coordinator);
  }
  for (const auto& role : roles) {
    control.requireActive();
    // Every role is a full replica of the same source graph.
    candidate.roleNodeIdsByRole[role] = graph.topologicalOrder;
    candidate.tensorDegreesByRole[role] = 1;
    const auto fragment = nativePlanningDigest(nativeCanonicalJson(NativeJson{
      {"candidate", candidate.splitter.name}, {"graph", graph.graphDigest},
      {"role", role}, {"nodes", graph.topologicalOrder}}));
    candidate.fragmentsByRole[role] = fragment;
    candidate.artifactsByRole[role] = {fragment};
    // Reuse the FULL template's own requirement: backends and byte budgets
    // describe the same material, so this strategy invents no budget.
    candidate.requirementsByRole[role] = m_fullTemplate.requirementsByRole.at(templateRole);
  }

  candidate.candidateDigest = candidate.computedDigest();
  candidate.validate(graph);
  control.requireActive();
  return {candidate};
}

} // namespace ndnsf::di
