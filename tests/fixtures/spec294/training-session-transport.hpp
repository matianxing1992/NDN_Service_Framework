// In-memory training fixtures use the same endpoint projection for each sealed writer.
#ifndef NDNSF_TESTS_FIXTURES_SPEC294_TRAINING_SESSION_TRANSPORT_HPP
#define NDNSF_TESTS_FIXTURES_SPEC294_TRAINING_SESSION_TRANSPORT_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeSelectionJsonValues.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-training-session.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-plan.hpp"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace ndnsf::di::training_session_fixture {

inline constexpr std::uint64_t ATTEMPT_EPOCH = 1;
inline constexpr char TRAINING_SECURITY_PROFILE[] = "NDNSF_DATA_V1";
inline constexpr std::size_t TRAINING_SEGMENT_COUNT = 8;

inline std::vector<std::uint64_t>
parameterByteSizes(const TrainingLayout& layout)
{
  std::vector<std::uint64_t> sizes;
  for (const auto& parameter : layout.parameters) {
    std::uint64_t elements = 1;
    for (const auto dimension : parameter.shape)
      elements *= static_cast<std::uint64_t>(dimension);
    sizes.push_back(elements * sizeof(float));
  }
  return sizes;
}

inline std::uint64_t
roleIndexOf(const NativeTrainingPlanV1& plan, const std::string& role)
{
  const auto roles = plan.roles();
  const auto found = std::find(roles.begin(), roles.end(), role);
  if (found == roles.end())
    throw std::invalid_argument("training plan has no such role: " + role);
  return static_cast<std::uint64_t>(found - roles.begin());
}

struct Projection
{
  const NativeTrainingPlanV1& plan;
  std::string requestId;
  std::string planDigest;
};

/**
 * Project one sealed training edge of the plan for one reader.
 *
 * Every fact the object name commits to comes from the sealed plan edge and the
 * writer's own role, so the writer's output projection and every reader's input
 * projection instantiate the identical sealed object name.
 */
inline DependencyEdge
makeSealedTrainingEdge(const Projection& fixture, const NativeTrainingPlanEdgeV1& sealed,
                       const std::string& reader)
{
  const auto writer = sealed.writers.front();
  NativeTensorEndpointV3 endpoint;
  endpoint.producerNamespace = "/provider-" + writer;
  endpoint.requester = "/requester";
  endpoint.requestId = fixture.requestId;
  endpoint.attempt = ATTEMPT_EPOCH;
  endpoint.planDigest = fixture.planDigest;
  endpoint.groupId = "training-group";
  endpoint.groupEpoch = "epoch-1";
  endpoint.dependencyId = "training/" + sealed.operationKind + "/" + writer;
  endpoint.operation = sealed.operationKind;
  endpoint.round = 0;
  endpoint.sourceKind = "ROLE";
  endpoint.producerRole = writer;
  endpoint.producerRank = roleIndexOf(fixture.plan, writer);
  endpoint.consumerRole = reader;
  endpoint.consumerRoles = sealed.readers;
  endpoint.tensorId = "training/" + sealed.operationKind;
  endpoint.bundleTensorNames = {"training/" + sealed.operationKind};
  endpoint.tensorDigest = nativePlanningDigest("tensor-" + sealed.operationKind + "-" + writer);
  endpoint.layoutDigest = fixture.plan.layoutDigest;
  endpoint.targetLayoutDigest = fixture.plan.layoutDigest;
  endpoint.microbatch = 0;
  endpoint.segmentCount = TRAINING_SEGMENT_COUNT;
  endpoint.manifestDigest = nativePlanningDigest("manifest-" + sealed.operationKind + "-" +
                                                 writer);
  endpoint.securityProfile = TRAINING_SECURITY_PROFILE;
  endpoint.noProgressDeadlineMs = 30000;
  endpoint.hardDeadlineMs = 60000;
  endpoint.namingStepId = "training";
  endpoint.namingPortId = "training/" + sealed.operationKind;
  endpoint.endpointDigest = detail::tensorEndpointDigest(endpoint);
  return projectTensorEndpoint(endpoint,
    "training/" + sealed.operationKind + "/" + writer + "/" + reader,
    endpoint.producerNamespace);
}

inline NativeTrainingTransport
makeTransport(const Projection& fixture, std::uint64_t roleIndex,
              const std::shared_ptr<DependencyIo>& io, const std::string& sessionId)
{
  const auto role = fixture.plan.roles()[static_cast<std::size_t>(roleIndex)];
  NativeTrainingTransport transport;
  transport.io = io;
  transport.sessionId = sessionId;
  for (const auto& sealed : fixture.plan.edges) {
    const auto writer = sealed.writers.front();
    if (writer == role) {
      transport.outputs.push_back(makeSealedTrainingEdge(fixture, sealed, sealed.readers.front()));
    }
    else if (std::find(sealed.readers.begin(), sealed.readers.end(), role) !=
             sealed.readers.end()) {
      transport.inputs.push_back(makeSealedTrainingEdge(fixture, sealed, role));
    }
  }
  return transport;
}

} // namespace ndnsf::di::training_session_fixture

#endif // NDNSF_TESTS_FIXTURES_SPEC294_TRAINING_SESSION_TRANSPORT_HPP
