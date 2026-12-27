#ifndef NDNSF_DISTRIBUTED_INFERENCE_TRAINING_PLAN_HPP
#define NDNSF_DISTRIBUTED_INFERENCE_TRAINING_PLAN_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/training.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace ndnsf::di {

// Defined by NativeExecutionPlan.hpp, which includes this header; the training
// dependency projection only needs the name here.
struct NativeDependencySpec;

/** One sealed training dependency class and its exact writer/reader roles. */
struct NativeTrainingPlanEdgeV1
{
  /** START, GRADIENT or GRADIENT_{UP,GROUP,DOWN}, DELTA, DELTA_GROUP, CANDIDATE,
   * READY, DECISION, APPLIED, ADVANCE, COMPLETE. */
  std::string operationKind;
  /** Exactly one logical writer role. */
  std::vector<std::string> writers;
  /** Ordered distinct logical reader roles. */
  std::vector<std::string> readers;
  /** Protection profile for a network edge; "ecdsa-manifest" for training. */
  std::string protection;
};

/** Bounded training template sealed into a NativeExecutionPlan. It is mutually
 * exclusive with a token generation contract and is bound into the plan core
 * digest, so changing any role, shard, batch or edge invalidates the plan.
 * The template carries the complete bounded training computation table so a
 * Provider can reconstruct the optimizer, shard ranges and bucket layout from
 * the sealed plan alone. */
struct NativeTrainingPlanV1
{
  std::string schema = "ndnsf-di-training-plan-v1";
  std::string specDigest;
  std::string programDigest;
  std::string layoutDigest;
  std::string initializerDigest;
  std::string frozenBaseDigest;
  std::string trainingSourceDigest;
  std::string trainingGraphDigest;
  NativeTrainingGeometryV1 geometry;
  /** Complete validated training description; also bound by specDigest. */
  TrainingSpec spec;
  /** Byte extent of each parameter bucket; a bucket never splits a parameter. */
  std::vector<std::uint64_t> bucketBytes;
  std::vector<NativeTrainingPlanEdgeV1> edges;

  /** Ordered logical role names `trainer-0..trainer-{replicas-1}`. */
  std::vector<std::string> roles() const;
  const std::string& coordinatorRole() const;
  std::uint64_t totalSteps() const { return spec.totalSteps(); }

  /** Reject incomplete identity, an inconsistent role/edge graph or a
   * generation contract mismatch. */
  void validate() const;
  NativeJson canonicalJson() const;
};

/** Build the sealed training template from one validated request spec. */
NativeTrainingPlanV1
buildNativeTrainingPlanV1(const TrainingSpec& spec,
                          const NativeTrainingGeometryV1& geometry,
                          const std::string& programDigest,
                          const std::string& layoutDigest,
                          const std::string& initializerDigest,
                          const std::string& frozenBaseDigest,
                          const std::string& trainingSourceDigest,
                          const std::string& trainingGraphDigest,
                          const std::vector<std::uint64_t>& parameterByteSizes);

NativeJson nativeTrainingPlanJson(const NativeTrainingPlanV1& plan);
NativeTrainingPlanV1 nativeTrainingPlanFromJson(const NativeJson& value);

/** Validate one sealed role against the plan template: identity, position,
 * shard identity and recomputed resource lower bound must agree exactly. */
void validateNativeTrainingRoleBinding(const NativeTrainingPlanV1& plan,
                                       const NativeTrainingRoleBindingV1& binding,
                                       const std::string& role);

/** Build the canonical role binding for one logical role position. */
NativeTrainingRoleBindingV1
nativeTrainingRoleBindingFor(const NativeTrainingPlanV1& plan, std::uint64_t roleIndex);

/** Project one NDNSF_DATA_V1 dependency per sealed training edge, in sealed
 * edge order. Each dependency carries the edge's writer as its only producer,
 * its readers as consumers, one logical `training/<kind>` tensor and no step
 * binding, so the training template alone decides the execution edges. */
std::vector<NativeDependencySpec>
nativeTrainingDependenciesFor(const NativeTrainingPlanV1& plan);

} // namespace ndnsf::di

#endif // NDNSF_DISTRIBUTED_INFERENCE_TRAINING_PLAN_HPP
