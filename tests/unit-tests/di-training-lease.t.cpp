// Spec 294 T002: training lease charge, expired lease and failure release.
// The training increment must reach the lease charge and its signed proof
// unchanged, an expired training lease must not hold capacity, and a failed
// reservation must release it.

#include "tests/boost-test.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/ExecutionLeaseService.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/placement-host-memory.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-plan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training.hpp"
#include "tests/fixtures/spec294/training-plan-fixture.hpp"

#include <string>
#include <vector>

namespace ndnsf::di::test {
namespace {

using namespace ndnsf::di::training_fixture;

NativeTrainingPlanV1
trainingPlan()
{
  const auto binding = makeTrainingBinding("/requester", makeSyncDpSpec(2, 2, 1),
                                           makeTrainingGeometry(8, 32),
                                           makeParameterByteSizes(8));
  return buildNativeTrainingPlanV1(binding.spec, binding.geometry, binding.programDigest,
                                   binding.layoutDigest, binding.initializerDigest,
                                   binding.frozenBaseDigest, binding.trainingSourceDigest,
                                   binding.trainingGraphDigest, binding.parameterByteSizes);
}

NativeSelectionRoleV3
trainingRole(std::uint64_t roleIndex)
{
  const auto plan = trainingPlan();
  NativeSelectionRoleV3 role;
  role.role = role.selectedRole = "trainer-" + std::to_string(roleIndex);
  role.rank = 0;
  role.roleKind = "COMPONENT_SET";
  role.backend = "onnxruntime-cpu";
  role.maxSourceBytes = 1U << 20;
  role.maxAssembledBytes = 1U << 20;
  role.maxNodes = 64;
  role.requiredDeviceMemoryMb = 64;
  role.trainingBinding = nativeTrainingRoleBindingFor(plan, roleIndex);
  return role;
}

std::string
trainingProofWire(const NativeSelectionRoleV3& role)
{
  NativeLeaseResourceProof proof;
  proof.binding = nativeExecutionLeaseProof("/requester", "/provider/a", "/Inference",
                                            "/request", nativePlanningDigest("training-plan"),
                                            "epoch-a", {role.role});
  proof.charges.emplace(role.role, nativeLeaseResourceCharge(role, 1));
  const auto wire = proof.encode();
  return std::string(wire.begin(), wire.end());
}

LeaseOperationRequest
trainingPrepare(const NativeSelectionRoleV3& role, const std::string& idempotencyKey,
                std::uint64_t expiresAtMs)
{
  LeaseOperationRequest prepare;
  prepare.operation = LeaseOperation::Prepare;
  prepare.requestId = "request-1";
  prepare.planDigest = nativePlanningDigest("training-plan");
  prepare.idempotencyKey = idempotencyKey;
  prepare.targetServiceName = "/Inference";
  prepare.providerEpoch = "epoch-a";
  prepare.resourceBindingSchema = NATIVE_EXECUTION_RESOURCE_SCHEMA;
  const auto proof = trainingProofWire(role);
  prepare.resourceBindingProof = ndn::Buffer(proof.begin(), proof.end());
  prepare.roles = {role.role};
  prepare.expiresAtMs = expiresAtMs;
  return prepare;
}

} // namespace

BOOST_AUTO_TEST_SUITE(DiTrainingLease)

BOOST_AUTO_TEST_CASE(TrainingChargeIsSharedByPlacementLeaseAndProof)
{
  const auto role = trainingRole(0);
  const auto increment = trainingResourceIncrementForRole(*role.trainingBinding);
  const auto baseline = detail::roleHostMemoryBytes(role.maxSourceBytes, role.maxAssembledBytes,
                                                    role.backend, role.requiredDeviceMemoryMb);
  BOOST_REQUIRE(baseline.has_value());
  const auto total = nativeTrainingRoleTotalCharge(role, role.backend);
  BOOST_REQUIRE(total.has_value());

  const auto lease = nativeLeaseResourceCharge(role, 1);
  BOOST_CHECK_EQUAL(lease.hostBytes, total->hostBytes);
  BOOST_CHECK_EQUAL(lease.stagingBytes, total->stagingBytes);
  BOOST_CHECK_EQUAL(lease.stagingBytes, role.maxAssembledBytes + increment.trainingStagingBytes);
  BOOST_CHECK_GE(lease.hostBytes, *baseline + increment.trainingHostBytes);
  BOOST_CHECK_EQUAL(lease.cpuMillicores, detail::roleCpuMillicores(role.backend, 1));

  NativeLeaseResourceProof proof;
  proof.binding = nativeExecutionLeaseProof("/requester", "/provider/a", "/Inference",
                                            "/request", nativePlanningDigest("training-plan"),
                                            "epoch-a", {role.role});
  proof.charges.emplace(role.role, lease);
  const auto decoded = NativeLeaseResourceProof::decode(proof.encode());
  BOOST_CHECK_EQUAL(decoded.binding, proof.binding);
  BOOST_REQUIRE_EQUAL(decoded.charges.size(), 1U);
  BOOST_CHECK_EQUAL(decoded.charges.at(role.role).hostBytes, lease.hostBytes);
  BOOST_CHECK_EQUAL(decoded.charges.at(role.role).stagingBytes, lease.stagingBytes);
  BOOST_CHECK_EQUAL(decoded.total().hostBytes, lease.hostBytes);
  BOOST_CHECK_EQUAL(decoded.total().stagingBytes, lease.stagingBytes);
}

BOOST_AUTO_TEST_CASE(ChargeWithoutTrainingBindingOrWithATamperedBindingIsRejected)
{
  auto plain = trainingRole(0);
  plain.trainingBinding.reset();
  const auto lease = nativeLeaseResourceCharge(plain, 1);
  BOOST_CHECK_EQUAL(lease.stagingBytes, plain.maxAssembledBytes);

  auto tampered = trainingRole(0);
  tampered.trainingBinding->trainingHostBytes += 1;
  BOOST_CHECK_THROW(tampered.trainingBinding->validate(), std::invalid_argument);
  BOOST_CHECK_THROW(nativeTrainingRoleCharge(tampered), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(ExpiredTrainingLeaseHoldsNoCapacityAndCannotBeInspected)
{
  ExecutionLeaseService service(
    "/provider/a", "/Inference",
    [] (const LeaseOperationRequest&, const ExecutionLeaseRequestContext&) {
      return std::vector<std::string>{"training-slot:0"};
    },
    "epoch-a");
  const ExecutionLeaseRequestContext context{
    "/requester", "/provider/a", EXECUTION_LEASE_SERVICE_NAME, "request-1"};
  const auto role = trainingRole(0);

  const auto expired = decodeLeaseOperationResponse(service.handle(context,
    encodeLeaseOperationRequest(trainingPrepare(role, "prepare-expired", 999)), 1000));
  BOOST_CHECK(!expired.status);
  BOOST_CHECK_EQUAL(service.table().counters(1000).activePrepared, 0U);

  const auto prepared = decodeLeaseOperationResponse(service.handle(context,
    encodeLeaseOperationRequest(trainingPrepare(role, "prepare-live", 1500)), 1000));
  BOOST_REQUIRE(prepared.status);
  BOOST_CHECK_EQUAL(service.table().counters(1000).activePrepared, 1U);
  BOOST_CHECK_EQUAL(service.table().counters(1501).activePrepared, 0U);

  LeaseOperationRequest inspect;
  inspect.operation = LeaseOperation::Inspect;
  inspect.requestId = "request-1";
  inspect.planDigest = nativePlanningDigest("training-plan");
  inspect.targetServiceName = "/Inference";
  inspect.providerEpoch = "epoch-a";
  inspect.leaseId = prepared.leaseId;
  const auto inspected = decodeLeaseOperationResponse(service.handle(context,
    encodeLeaseOperationRequest(inspect), 1501));
  BOOST_CHECK(!inspected.status);
}

BOOST_AUTO_TEST_CASE(FailedTrainingReservationReleasesItsCapacity)
{
  ExecutionLeaseService service(
    "/provider/a", "/Inference",
    [] (const LeaseOperationRequest&, const ExecutionLeaseRequestContext&) {
      return std::vector<std::string>{"training-slot:0"};
    },
    "epoch-a");
  const ExecutionLeaseRequestContext context{
    "/requester", "/provider/a", EXECUTION_LEASE_SERVICE_NAME, "request-1"};
  const auto role = trainingRole(0);

  const auto prepared = decodeLeaseOperationResponse(service.handle(context,
    encodeLeaseOperationRequest(trainingPrepare(role, "prepare-1", 5000)), 1000));
  BOOST_REQUIRE(prepared.status);
  BOOST_CHECK_EQUAL(service.table().counters(1000).activePrepared, 1U);

  LeaseOperationRequest abort;
  abort.operation = LeaseOperation::Abort;
  abort.requestId = "request-1";
  abort.planDigest = nativePlanningDigest("training-plan");
  abort.targetServiceName = "/Inference";
  abort.providerEpoch = "epoch-a";
  abort.leaseId = prepared.leaseId;
  abort.idempotencyKey = "abort-1";
  const auto aborted = decodeLeaseOperationResponse(service.handle(context,
    encodeLeaseOperationRequest(abort), 1100));
  BOOST_REQUIRE(aborted.status);
  BOOST_CHECK_EQUAL(service.table().counters(1100).activePrepared, 0U);

  // The released slot is usable again by a fresh reservation.
  const auto retry = decodeLeaseOperationResponse(service.handle(context,
    encodeLeaseOperationRequest(trainingPrepare(role, "prepare-2", 6000)), 1200));
  BOOST_CHECK(retry.status);
  BOOST_CHECK_EQUAL(service.table().counters(1200).activePrepared, 1U);
}

BOOST_AUTO_TEST_SUITE_END()

} // namespace ndnsf::di::test
