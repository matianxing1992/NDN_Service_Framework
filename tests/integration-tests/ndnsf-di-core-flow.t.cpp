#include "tests/fixtures/test-resource-paths.hpp"
#include "tests/fixtures/service-provider-test-access.hpp"
#include "tests/boost-test.hpp"
#include "tests/fixtures/spec182/native-qwen-config.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ExecutionLeaseService.hpp"

#include <atomic>

#include "NDNSF-DistributedInference/cpp/ndnsf-di/AsyncDataflowRuntime.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/DependencyWaitScheduler.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ExecutionEvidence.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeModelRunner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeSelectionJsonValues.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalOnnxAssembler.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/OnnxRuntimeModelRunner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderHandler.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProtectedProvider.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeStandaloneTokenizer.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ProviderGroupCoordinator.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeInferenceClient.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-cancellation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestPreparation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCatalogModelAdapter.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeOfferAdmission.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderOfferV3.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeAuthenticatedGrantClient.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestPlanner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestCatalog.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeV3Placement.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeInferenceProvider.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderOfferV4.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ProviderResourceProbe.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestEnvelope.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/local-pipeline-dependency-io.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/request-work-statistics.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeArtifactPolicyAuthority.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeSelectionJsonValues.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/NativeQwenPlanner.hpp"
#include "tests/fixtures/spec182/native-model-fixture.hpp"
#include "ndn-service-framework/HybridMessageCrypto.hpp"
#include "ndn-service-framework/ProducerDataNaming.hpp"
#include "ndn-service-framework/PolicyStatus.hpp"
#include "ndn-service-framework/ProtectedBlobManifest.hpp"
#include "ndn-service-framework/EncryptedLargeDataRangeStore.hpp"
#include "ndn-service-framework/InvocationStream.hpp"
#include "ndnsf-integration-fixture.hpp"
#include "fixture-controller-status.hpp"

#include <ndn-cxx/security/signing-helpers.hpp>
#include <ndn-cxx/security/verification-helpers.hpp>
#include <boost/asio/post.hpp>
#include <ndn-cxx/util/sha256.hpp>
#include <onnx/onnx_pb.h>
#include <openssl/evp.h>
#include <openssl/pem.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <future>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>

namespace ndn_service_framework {

} // namespace ndn_service_framework

namespace ndnsf::di::tests {
namespace test = ::ndn_service_framework::test;
namespace {

using namespace ndn_service_framework;

using namespace std::chrono_literals;

NativeExecutionPlan
makePlan()
{
  NativeExecutionPlan plan;
  plan.serviceName = "/LLM/Qwen";
  plan.modelName = "Qwen/Qwen3-0.6B";
  plan.roles = {"stage0", "stage1", "stage2"};
  plan.dependencies.emplace_back(
    std::vector<std::string>{"stage0"}, std::vector<std::string>{"stage1"},
    "epoch-key", "/activation", "/NDNSF-DI/{sessionId}/{producerRole}/{role}/{sequence}",
    2, 16, std::vector<std::string>{"hidden"});
  plan.dependencies.emplace_back(
    std::vector<std::string>{"stage1"}, std::vector<std::string>{"stage2"},
    "epoch-key", "/activation", "/NDNSF-DI/{sessionId}/{producerRole}/{role}/{sequence}",
    1, 8, std::vector<std::string>{"hidden"});
  return plan;
}


class FixtureRequest
{
public:
  void setPayload(std::string value) { m_payload = std::move(value); }
  const std::string& getPayload() const { return m_payload; }
  bool SerializeToString(std::string* output) const
  {
    *output = m_payload;
    return true;
  }
  bool ParseFromArray(const void* data, size_t size)
  {
    m_payload.assign(static_cast<const char*>(data), size);
    return true;
  }

private:
  std::string m_payload;
};

class FixtureResponse
{
public:
  void setLabel(std::string value) { m_label = std::move(value); }
  const std::string& getLabel() const { return m_label; }
  bool SerializeToString(std::string* output) const
  {
    *output = m_label;
    return true;
  }
  bool ParseFromArray(const void* data, size_t size)
  {
    m_label.assign(static_cast<const char*>(data), size);
    return true;
  }

private:
  std::string m_label;
};

struct TestHybridPublication
{
  HybridMessageKey key;
  ndn::Buffer wire;
};

TestHybridPublication
makeTestHybridPublication(const ndn::Name& messageName,
                          const ndn::Name& serviceName,
                          const ndn::Name& requestId,
                          const ndn::Name& senderPrefix,
                          const std::string& messageType,
                          const ndn::Buffer& plaintext)
{
  HybridMessageCrypto crypto;
  HybridCryptoCounters counters;
  const auto accessAttribute = hybridAccessAttributeForName(messageName, serviceName);
  auto key = crypto.getOrCreateSendKey(serviceName, senderPrefix,
                                       accessAttribute, messageType, counters);
  const auto associatedData = hybridAssociatedData(
      messageName, messageType, requestId, serviceName, senderPrefix,
      key.keyId, key.epochId);
  const auto encrypted = hybridAesGcmEncrypt(
      key.key, ndn::span<const uint8_t>(plaintext.data(), plaintext.size()),
      ndn::span<const uint8_t>(associatedData.data(), associatedData.size()));

  HybridMessageEnvelope envelope;
  envelope.setKeyId(key.keyId);
  envelope.setEpochId(key.epochId);
  envelope.setMessageType(messageType);
  envelope.setNonce(encrypted.nonce);
  envelope.setCipherText(encrypted.ciphertext);
  envelope.setAuthTag(encrypted.tag);
  const auto wireBlock = envelope.WireEncode();
  return {std::move(key), ndn::Buffer(wireBlock.data(), wireBlock.size())};
}

std::shared_ptr<NativeModelRunnerFactory>
makeNativeIngressTestRunnerFactory(
  std::shared_ptr<std::mutex> observedRolesMutex = nullptr,
  std::shared_ptr<std::set<std::string>> observedRoles = nullptr,
  std::shared_ptr<std::map<std::string, std::map<std::string, std::string>>>
    observedInputs = nullptr,
  std::shared_ptr<std::map<std::string, std::map<std::string, std::string>>>
    observedOutputs = nullptr,
  bool suppressBackboneOutput = false)
{
  auto factory = std::make_shared<RegistryNativeModelRunnerFactory>();
  factory->registerBackend(
    "onnxruntime",
    [observedRolesMutex, observedRoles, observedInputs, observedOutputs,
     suppressBackboneOutput] (
      const NativeModelRunnerSpec& spec) {
      const auto metadata = [&spec] (const std::string& key) {
        const auto it = spec.metadata.find(key);
        return it == spec.metadata.end() ? std::string() : it->second;
      };
      ExecutionEvidence evidence;
      evidence.providerName = metadata("test.providerName");
      evidence.providerBootId = metadata("test.providerBootId");
      evidence.evidenceEpoch = 1;
      evidence.runnerKind = RunnerKind::OnnxRuntimeCuda;
      evidence.realCompute = true;
      evidence.deviceKind = "cuda";
      evidence.deviceId = metadata("test.deviceId");
      evidence.deviceIds = {evidence.deviceId};
      evidence.runtimeVersion = "integration-test-ort";
      evidence.modelDigest = "sha256:test-model";
      evidence.planDigest = metadata("test.planDigest");
      evidence.artifactDigests[spec.role] = metadata("test.artifactDigest");
      evidence.roles = {spec.role};
      evidence.loadCompleted = true;
      evidence.warmupCompleted = true;
      evidence.createdAtMs = 1;
      evidence.validate();

      return makeNativeModelRunner(
        [role = spec.role, observedRolesMutex, observedRoles,
         observedInputs, observedOutputs,
         suppressBackboneOutput, failure = metadata("test.failure")] (
            const RoleExecutionContext& context) {
          if (!failure.empty()) {
            throw std::runtime_error(failure);
          }
          auto payloadText = [] (const TensorBundle& bundle) {
            return std::string(bundle.payload.begin(), bundle.payload.end());
          };
          if (observedRolesMutex != nullptr) {
            std::lock_guard<std::mutex> lock(*observedRolesMutex);
            if (observedRoles != nullptr) {
              observedRoles->insert(role);
            }
            if (observedInputs != nullptr) {
              for (const auto& input : context.inputsByScope) {
                (*observedInputs)[role][input.first] = payloadText(input.second);
              }
            }
          }

          std::map<std::string, TensorBundle> outputs;
          auto addOutput = [&outputs] (const std::string& scope,
                                       const std::string& text) {
            outputs.emplace(scope, TensorBundle{
              scope,
              std::vector<uint8_t>(text.begin(), text.end()),
              1,
              text.size(),
            });
          };

          // When dataflow observation is requested, make every runner consume
          // the exact upstream scope before producing the next scope.  This
          // prevents a four-role test from passing when roles execute as four
          // independent functions.
          const bool dataflowObserved = observedInputs != nullptr &&
            (role == "/Backbone" || role == "/Head/Shard/0" ||
             role == "/Head/Shard/1" || role == "/Aux" || role == "/Merge");
          if (dataflowObserved) {
            auto requiredInput = [&context, &payloadText] (const char* scope) {
              const auto found = context.inputsByScope.find(scope);
              if (found == context.inputsByScope.end()) {
                throw std::runtime_error(
                  std::string("missing required integration-test input: ") + scope);
              }
              return payloadText(found->second);
            };
            if (role == "/Backbone") {
              if (!suppressBackboneOutput) {
                addOutput("features", "features:" + requiredInput("request-input"));
              }
            }
            else if (role == "/Head/Shard/0") {
              addOutput("detections0",
                        "detections0:" + requiredInput("backbone-to-head0"));
            }
            else if (role == "/Head/Shard/1") {
              addOutput("detections1",
                        "detections1:" + requiredInput("backbone-to-head1"));
            }
            else if (role == "/Aux") {
              addOutput("aux", "aux:" + requiredInput("request-input"));
            }
            else if (role == "/Merge") {
              addOutput("final-response",
                        "native-response:" + requiredInput("head0-to-merge") + "|" +
                        requiredInput("head1-to-merge"));
            }
            else {
              throw std::runtime_error("unexpected integration-test role: " + role);
            }
          }
          else {
            addOutput("final-response", std::string("native-response:") + role);
          }

          if (observedRolesMutex != nullptr && observedOutputs != nullptr) {
            std::lock_guard<std::mutex> lock(*observedRolesMutex);
            for (const auto& output : outputs) {
              (*observedOutputs)[role][output.first] = payloadText(output.second);
            }
          }
          return outputs;
        },
        std::move(evidence));
    });
  return factory;
}

std::shared_ptr<NativeModelRunnerFactory>
makeHybridRedistributionRunnerFactory(
  std::shared_ptr<std::mutex> observedMutex,
  std::shared_ptr<std::set<std::string>> observedRoles)
{
  auto factory = std::make_shared<RegistryNativeModelRunnerFactory>();
  factory->registerBackend(
    "onnxruntime",
    [observedMutex, observedRoles] (const NativeModelRunnerSpec& spec) {
      const auto metadata = [&spec] (const std::string& key) {
        const auto it = spec.metadata.find(key);
        return it == spec.metadata.end() ? std::string() : it->second;
      };
      ExecutionEvidence evidence;
      evidence.providerName = metadata("test.providerName");
      evidence.providerBootId = metadata("test.providerBootId");
      evidence.evidenceEpoch = 1;
      evidence.runnerKind = RunnerKind::OnnxRuntimeCpu;
      evidence.realCompute = true;
      evidence.deviceKind = "cpu";
      evidence.deviceId = "0";
      evidence.deviceIds = {"0"};
      evidence.runtimeVersion = "integration-test-hybrid-cpu";
      evidence.modelDigest = "sha256:" + std::string(64, '9');
      evidence.planDigest = metadata("test.planDigest");
      evidence.artifactDigests[spec.role] = metadata("test.artifactDigest");
      evidence.roles = {spec.role};
      evidence.loadCompleted = true;
      evidence.warmupCompleted = true;
      evidence.createdAtMs = 1;
      evidence.validate();

      return makeNativeModelRunner(
        [role = spec.role, observedMutex, observedRoles] (
            const RoleExecutionContext& context) {
          {
            std::lock_guard<std::mutex> lock(*observedMutex);
            observedRoles->insert(role);
          }
          if (role == "S0R0") {
            NamedTensor activation;
            activation.name = "activation-0";
            activation.elementType = TensorElementType::Float32;
            activation.shape = {1, 4};
            const std::array<float, 4> values{{1.0F, 2.0F, 3.0F, 4.0F}};
            activation.payload.resize(sizeof(values));
            std::memcpy(activation.payload.data(), values.data(), sizeof(values));
            return std::map<std::string, TensorBundle>{
              {"boundary-0", makeEncodedTensorBundle("boundary-0", {activation})},
            };
          }

          const auto redistributed = applyCertifiedTensorRedistributions(context);
          if (role == "S1R0" || role == "S1R1") {
            const auto input = redistributed.find("boundary-0");
            if (input == redistributed.end()) {
              throw std::runtime_error("hybrid Stage 1 missing scattered activation");
            }
            auto tensors = decodeTensorBundle(input->second.payload);
            tensors.front().name = "activation-1";
            const auto outputScope = "boundary-1/from/" + role;
            return std::map<std::string, TensorBundle>{
              {outputScope, makeEncodedTensorBundle(outputScope, tensors)},
            };
          }
          if (role == "S2R0") {
            const auto input = redistributed.find("boundary-1");
            if (input == redistributed.end()) {
              throw std::runtime_error("hybrid Stage 2 missing gathered activation");
            }
            const auto tensors = decodeTensorBundle(input->second.payload);
            const auto& activation = findTensor(tensors, "activation-1");
            if (activation.shape != std::vector<std::int64_t>({1, 4}) ||
                activation.payload.size() != 4U * sizeof(float)) {
              throw std::runtime_error("hybrid oracle activation is incomplete");
            }
            std::array<float, 4> values{};
            std::memcpy(values.data(), activation.payload.data(),
                        activation.payload.size());
            const auto total = values[0] + values[1] + values[2] + values[3];
            const auto text = std::string("oracle:") + std::to_string(total);
            return std::map<std::string, TensorBundle>{
              {"final-response",
               TensorBundle{"final-response",
                            std::vector<std::uint8_t>(text.begin(), text.end()),
                            1,
                            text.size()}},
            };
          }
          throw std::runtime_error("unexpected hybrid integration-test role");
        },
        std::move(evidence));
    });
  return factory;
}

std::shared_ptr<NativeModelRunnerFactory>
makeHybrid212RunnerFactory(
  std::shared_ptr<std::mutex> observedMutex,
  std::shared_ptr<std::set<std::string>> observedRoles)
{
  auto factory = std::make_shared<RegistryNativeModelRunnerFactory>();
  factory->registerBackend(
    "onnxruntime",
    [observedMutex, observedRoles] (const NativeModelRunnerSpec& spec) {
      const auto metadata = [&spec] (const std::string& key) {
        const auto it = spec.metadata.find(key);
        return it == spec.metadata.end() ? std::string() : it->second;
      };
      ExecutionEvidence evidence;
      evidence.providerName = metadata("test.providerName");
      evidence.providerBootId = metadata("test.providerBootId");
      evidence.evidenceEpoch = 1;
      evidence.runnerKind = RunnerKind::OnnxRuntimeCpu;
      evidence.realCompute = true;
      evidence.deviceKind = "cpu";
      evidence.deviceId = "0";
      evidence.deviceIds = {"0"};
      evidence.runtimeVersion = "integration-test-hybrid-212-cpu";
      evidence.modelDigest = "sha256:" + std::string(64, '8');
      evidence.planDigest = metadata("test.planDigest");
      evidence.artifactDigests[spec.role] = metadata("test.artifactDigest");
      evidence.roles = {spec.role};
      evidence.loadCompleted = true;
      evidence.warmupCompleted = true;
      evidence.createdAtMs = 1;
      evidence.validate();

      return makeNativeModelRunner(
        [role = spec.role, observedMutex, observedRoles] (
            const RoleExecutionContext& context) {
          {
            std::lock_guard<std::mutex> lock(*observedMutex);
            observedRoles->insert(role);
          }
          if (role == "S0R0" || role == "S0R1") {
            NamedTensor activation;
            activation.name = "activation-0";
            activation.elementType = TensorElementType::Float32;
            activation.shape = {1, 2};
            const std::array<float, 2> values = role == "S0R0"
              ? std::array<float, 2>{{1.0F, 2.0F}}
              : std::array<float, 2>{{3.0F, 4.0F}};
            activation.payload.resize(sizeof(values));
            std::memcpy(activation.payload.data(), values.data(), sizeof(values));
            const auto scope = "boundary-0/from/" + role;
            return std::map<std::string, TensorBundle>{
              {scope, makeEncodedTensorBundle(scope, {activation})},
            };
          }

          const auto redistributed = applyCertifiedTensorRedistributions(context);
          if (role == "S1R0") {
            auto tensors = decodeTensorBundle(redistributed.at("boundary-0").payload);
            tensors.front().name = "activation-1";
            return std::map<std::string, TensorBundle>{
              {"boundary-1", makeEncodedTensorBundle("boundary-1", tensors)},
            };
          }
          if (role == "S2R1") {
            const auto tensors = decodeTensorBundle(
              redistributed.at("boundary-1").payload);
            const auto& activation = findTensor(tensors, "activation-1");
            if (activation.shape != std::vector<std::int64_t>({1, 2}) ||
                activation.payload.size() != 2U * sizeof(float)) {
              throw std::runtime_error("hybrid 212 peer shard is incomplete");
            }
            std::array<float, 2> values{};
            std::memcpy(values.data(), activation.payload.data(), activation.payload.size());
            const std::array<float, 1> partial{{values[0] + values[1]}};
            NamedTensor partialTensor;
            partialTensor.name = "partial-sum";
            partialTensor.elementType = TensorElementType::Float32;
            partialTensor.shape = {1};
            partialTensor.payload.resize(sizeof(partial));
            std::memcpy(partialTensor.payload.data(), partial.data(), sizeof(partial));
            return std::map<std::string, TensorBundle>{
              {"boundary-2", makeEncodedTensorBundle("boundary-2", {partialTensor})},
            };
          }
          if (role == "S2R0") {
            const auto localTensors = decodeTensorBundle(
              redistributed.at("boundary-1").payload);
            const auto& localActivation = findTensor(localTensors, "activation-1");
            const auto peerTensors = decodeTensorBundle(
              redistributed.at("boundary-2").payload);
            const auto& peerPartial = findTensor(peerTensors, "partial-sum");
            if (localActivation.shape != std::vector<std::int64_t>({1, 2}) ||
                localActivation.payload.size() != 2U * sizeof(float) ||
                peerPartial.payload.size() != sizeof(float)) {
              throw std::runtime_error("hybrid 212 final aggregation is incomplete");
            }
            std::array<float, 2> local{};
            float peer = 0.0F;
            std::memcpy(local.data(), localActivation.payload.data(),
                        localActivation.payload.size());
            std::memcpy(&peer, peerPartial.payload.data(), sizeof(peer));
            const auto text = std::string("oracle:") +
              std::to_string(local[0] + local[1] + peer);
            return std::map<std::string, TensorBundle>{
              {"final-response",
               TensorBundle{"final-response",
                            std::vector<std::uint8_t>(text.begin(), text.end()),
                            1,
                            text.size()}},
            };
          }
          throw std::runtime_error("unexpected hybrid 212 integration-test role");
        },
        std::move(evidence));
    });
  return factory;
}

struct NativeIngressCaseResult
{
  bool invocationV3 = false;
  std::size_t responseCallbacks = 0;
  std::size_t pendingUserCalls = 0;
  std::size_t pendingProviderRequests = 0;
  std::string responseError;
  bool requestObserved = false;
  bool assignmentFetchCompleted = false;
  bool handlerEntered = false;
  bool responseReceived = false;
  bool providerInputMatches = false;
  bool timedOut = false;
  bool statusFailed = false;
  std::string statusMessage;
};

enum class NativeIngressReferenceCase
{
  Inline,
  Valid,
  Missing,
  SizeMismatch,
  Malformed,
};

enum class NativeIngressFailureCase
{
  None,
  DeviceMismatch,
  ExecutionThrows,
  MissingFinalPayload,
};

class ScopedNativeIngressFetchTimeout
{
public:
  explicit ScopedNativeIngressFetchTimeout(bool enabled)
    : m_enabled(enabled)
  {
    if (!m_enabled) {
      return;
    }
    if (const char* previous = std::getenv("NDNSF_REQUEST_LARGE_FETCH_TIMEOUT_MS")) {
      m_hadPrevious = true;
      m_previous = previous;
    }
    // A genuinely missing object otherwise waits through the default 30 s
    // transport budget, which exceeds this fixture's 3 s event-loop pump.
    // Keep the production fallback path intact while bounding this negative
    // oracle to a deterministic local fetch deadline.
    ::setenv("NDNSF_REQUEST_LARGE_FETCH_TIMEOUT_MS", "1000", 1);
  }

  ScopedNativeIngressFetchTimeout(const ScopedNativeIngressFetchTimeout&) = delete;
  ScopedNativeIngressFetchTimeout& operator=(const ScopedNativeIngressFetchTimeout&) = delete;

  ~ScopedNativeIngressFetchTimeout()
  {
    if (!m_enabled) {
      return;
    }
    if (m_hadPrevious) {
      ::setenv("NDNSF_REQUEST_LARGE_FETCH_TIMEOUT_MS", m_previous.c_str(), 1);
    }
    else {
      ::unsetenv("NDNSF_REQUEST_LARGE_FETCH_TIMEOUT_MS");
    }
  }

private:
  bool m_enabled = false;
  bool m_hadPrevious = false;
  std::string m_previous;
};

NativeIngressCaseResult
runNativeIngressCase(
  bool mismatch,
  NativeIngressReferenceCase referenceCase = NativeIngressReferenceCase::Inline,
  NativeIngressFailureCase failureCase = NativeIngressFailureCase::None)
{
  ScopedNativeIngressFetchTimeout fetchTimeout(
    referenceCase == NativeIngressReferenceCase::Missing);
  test::BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Inference/NativeIngress");
  test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();

  const auto serviceName = environment.profile().serviceName;
  const auto requesterName = environment.user().getName();
  const auto requesterCertificate = environment.keyChain().getPib()
    .getIdentity(requesterName).getDefaultKey().getDefaultCertificate();
  const auto providerName = environment.provider().getName();
  const auto requestId = ndn::Name(mismatch
                                   ? "/native-ingress-mismatch"
                                   : "/native-ingress-success");
  const std::string role = "/role";
  const std::string planDigest = "sha256:native-ingress-plan";
  const std::string artifactDigest = "sha256:native-ingress-artifact";
  NativeIngressCaseResult result;

  NativeExecutionPlan plan;
  plan.serviceName = serviceName.toUri();
  plan.modelName = "integration-test-model";
  plan.roles = {role};
  plan.executionPolicy = "DATA_DRIVEN_V2";

  NativeProviderAssignment baseAssignment;
  baseAssignment.providerByRole[role] = providerName.toUri();

  NativeModelRunnerSpec runnerSpec;
  runnerSpec.role = role;
  runnerSpec.kind = "onnx-model";
  runnerSpec.backend = "onnxruntime";
  runnerSpec.path = "/integration-test/native-role.onnx";
  runnerSpec.metadata["test.providerName"] = providerName.toUri();
  runnerSpec.metadata["test.providerBootId"] = "native-ingress-provider-boot";
  runnerSpec.metadata["test.planDigest"] = planDigest;
  runnerSpec.metadata["test.artifactDigest"] = artifactDigest;
  // The runner is deliberately a deterministic CUDA-evidence fixture.  It
  // does not claim that this local process has a GPU; Tiger supplies that
  // separate real-ORT/CUDA validation gate.
  runnerSpec.metadata["test.deviceId"] = "0";
  if (failureCase == NativeIngressFailureCase::ExecutionThrows) {
    runnerSpec.metadata["test.failure"] = "SPEC217_NATIVE_EXECUTION_FAILURE";
  }

  auto observedInputMutex = std::make_shared<std::mutex>();
  auto observedInputs = std::make_shared<
    std::map<std::string, std::map<std::string, std::string>>>();

  NativeProviderHandlerConfig handlerConfig;
  handlerConfig.plan = plan;
  handlerConfig.assignment = baseAssignment;
  handlerConfig.runnerFactory = makeNativeIngressTestRunnerFactory(
    observedInputMutex, nullptr, observedInputs);
  handlerConfig.runnerSpecs = {runnerSpec};
  handlerConfig.localProviderName = providerName.toUri();
  handlerConfig.providerBootId = runnerSpec.metadata["test.providerBootId"];
  handlerConfig.planDigest = planDigest;
  handlerConfig.fetchTimeoutMs = 1000;
  handlerConfig.maxSegmentSize = 64;
  handlerConfig.freshnessMs = 60000;
  if (failureCase == NativeIngressFailureCase::MissingFinalPayload) {
    handlerConfig.finalResponseScope = "missing-final-response";
  }

  auto nativeRuntime = makeNativeProviderCollaborationRuntime(
    std::move(handlerConfig));
  auto nativeHandler = std::move(nativeRuntime.handler);
  std::string observedSelectionDigest;
  environment.provider().addCollaborationHandler(
    serviceName,
    [&, nativeHandler = std::move(nativeHandler)] (
          ServiceProvider::CollaborationContext& context,
          const RequestMessage& request) mutable {
      result.handlerEntered = true;
      observedSelectionDigest = context.assignment().selectionDigest;
      result.assignmentFetchCompleted =
        context.getArtifact(ndn::Name("/artifact/native" )).has_value();
      nativeHandler(context, request);
    });

  // Production subscriptions are installed only after service registration.
  if (!environment.user().getControllerVersion(environment.profile().serviceName))
    installSignedFixtureStatus(environment);
  environment.enableProductionIngressForTest();
  result.invocationV3 = environment.user().usesInvocationV3();

  // Publish a deterministic REQUEST-LARGE object without relying on NAC-ABE
  // key wrapping.  The Provider receives the exact test key through the
  // existing test-only receive-key hook; SegmentFetcher and AES-GCM still run
  // through the production assignment-preparation path.
  const std::string inputText = referenceCase != NativeIngressReferenceCase::Inline
    ? "native-ingress-repository-input" : "native-ingress-request";
  std::string requestWireText = inputText;
  const std::vector<uint8_t> artifactPayload(12000, 0x5a);
  HybridMessageCrypto artifactCrypto;
  HybridCryptoCounters artifactCounters;
  const auto artifactKey = artifactCrypto.getOrCreateSendKey(
    serviceName,
    requesterName,
    std::string("/SERVICE") + serviceName.toUri(),
    "REQUEST-LARGE",
    artifactCounters);
  ndn::Name encryptedDataName(requesterName);
  encryptedDataName.append("NDNSF").append("LARGE-DATA").append(serviceName);
  encryptedDataName.append(requestId).append("native-assignment-artifact");
  encryptedDataName.appendVersion();
  const auto artifactAdText = encryptedDataName.toUri() + "|REQUEST-LARGE|" +
                              serviceName.toUri();
  const ndn::Buffer artifactAd(
    reinterpret_cast<const uint8_t*>(artifactAdText.data()), artifactAdText.size());
  const auto encryptedArtifact = hybridAesGcmEncrypt(
    artifactKey.key,
    ndn::span<const uint8_t>(artifactPayload.data(), artifactPayload.size()),
    ndn::span<const uint8_t>(artifactAd.data(), artifactAd.size()));
  HybridMessageEnvelope artifactEnvelope;
  artifactEnvelope.setKeyId(artifactKey.keyId);
  artifactEnvelope.setEpochId(artifactKey.epochId);
  artifactEnvelope.setMessageType("REQUEST-LARGE");
  artifactEnvelope.setNonce(encryptedArtifact.nonce);
  artifactEnvelope.setCipherText(encryptedArtifact.ciphertext);
  artifactEnvelope.setAuthTag(encryptedArtifact.tag);
  const auto artifactBlock = artifactEnvelope.WireEncode();
  const ndn::Buffer artifactWire(artifactBlock.data(), artifactBlock.size());
  ndn::Segmenter artifactSegmenter(
    environment.keyChain(), ndn::security::signingByCertificate(requesterCertificate));
  const auto artifactSegments = artifactSegmenter.segment(
    ndn::span<const uint8_t>(artifactWire.data(), artifactWire.size()),
    encryptedDataName,
    64,
    ndn::time::milliseconds(60000));
  if (artifactSegments.empty()) {
    throw std::runtime_error("native ingress test produced no assignment segments");
  }
  environment.provider().cacheHybridReceiveKeyForTest(
    artifactKey.keyId, artifactKey.epochId, artifactKey.key);
  for (const auto& data : artifactSegments) {
        environment.user().cacheDataForTest(
            *data, ndn::time::milliseconds(60000));
        environment.userFace().put(*data);
  }

  if (referenceCase == NativeIngressReferenceCase::Malformed) {
    requestWireText = "{\"schema\":\"ndnsf-di-request-envelope-v2\"";
  }
  else if (referenceCase != NativeIngressReferenceCase::Inline) {
    auto publicationContext = environment.user().prepareServiceRequest(serviceName.toUri());
    LargeDataPublishOptions options;
    PublishedContentName contentName;
    contentName.label = "native-request-input";
    contentName.semanticRole = ContentSemanticRole::BlobObject;
    options.contentName = std::move(contentName);
    const ndn::Buffer inputPayload(inputText.begin(), inputText.end());
    const auto published = environment.user().publishEncryptedLargeData(
      publicationContext, inputPayload, "native-request-input",
      ndn::time::milliseconds(60000), true, options);
    BOOST_REQUIRE_MESSAGE(published.success, published.errorMessage);
    BOOST_REQUIRE(!published.manifestName.empty());

    auto referenceName = published.manifestName;
    if (referenceCase == NativeIngressReferenceCase::Missing) {
      // Select a different well-formed commitment in the same Producer namespace.
      const auto digestIndex = referenceName[-1] == ndn::name::Component("MANIFEST") ? -2 : -1;
      const auto missingDigest = makeNamingDigestComponent(std::string(64, '0'));
      BOOST_REQUIRE(referenceName[digestIndex] != missingDigest);
      referenceName.set(digestIndex, missingDigest);
      const auto producer = ProtectedBlobManifest::inferProducer(referenceName);
      BOOST_REQUIRE(producer && *producer == requesterName);
    }

    const auto declaredSize = referenceCase == NativeIngressReferenceCase::SizeMismatch
      ? published.plaintextSize + 1 : published.plaintextSize;
    requestWireText = nativeCanonicalJson({
      {"schema", "ndnsf-di-request-envelope-v2"},
      {"schema_version", 2},
      {"input_transport", "REPO_REF"},
      {"input_reference", {
        {"dataName", referenceName.toUri(ndn::name::UriFormat::CANONICAL)},
        {"manifestDigest", published.manifestDigest},
        {"plaintextSize", declaredSize},
        {"ciphertextDigest", published.contentDigest},
        {"authorizationScope", published.authorizationScope},
        {"protectionEpoch", published.protectionEpoch},
        {"encrypted", true},
      }},
    });
  }

  environment.providerPubSub().subscribeToProducer(
    environment.profile().userNode,
    [&] (const ndn::svs::SVSPubSub::SubscriptionData& publication) {
      const auto parsed = parseRequestNameV2(publication.name);
      if (parsed && parsed->serviceName.equals(serviceName) &&
          parsed->requestId.equals(requestId)) {
        result.requestObserved = true;
      }
    },
    true);

  RequestMessage request;
  ndn::Buffer requestPayload(
    reinterpret_cast<const uint8_t*>(requestWireText.data()), requestWireText.size());
  request.setPayload(requestPayload, requestPayload.size());
  request.setPolicyEpoch(environment.user().getCurrentPolicyEpoch());

  const auto returnedRequestId = environment.user().RequestService(
    std::vector<ndn::Name>{providerName},
    serviceName,
    request,
    200,
    ServiceUser::AckCandidatesHandler(
      [&] (const std::vector<AckSelectionCandidate>& candidates) {
        if (candidates.size() != 1 ||
            candidates.front().providerName != providerName) {
          throw std::runtime_error("native ingress test received invalid ACK candidates");
        }
        CollaborationAssignmentEnvelope assignment;
        assignment.role = role;
        assignment.assignedArtifact = ndn::Name("/artifact/native");
        const auto expectedDevice = mismatch ? "cuda:1" : "cuda:0";
        const auto text = std::string("role=") + role +
                          ";backend=onnxruntime;device=" + expectedDevice +
                          ";artifactDigest=" + artifactDigest +
                          ";artifactDataName=" +
                        encryptedDataName.toUri() + ";";
        assignment.opaquePayload = ndn::Buffer(
          reinterpret_cast<const uint8_t*>(text.data()), text.size());
        BOOST_REQUIRE(environment.user().setSelectionAssignmentPayloadForRequest(
          requestId, providerName, encodeCollaborationAssignmentEnvelope(assignment)));
        return candidates;
      }),
    // Leave enough global deadline for assignment segmentation, native
    // preparation, and one SVS response publication round.
    3000,
    [&] (const ndn::Name&) { result.timedOut = true; },
    [&] (const ResponseMessage& response) {
      ++result.responseCallbacks;
      result.responseError = response.getErrorInfo();
      result.responseReceived = response.getStatus();
    },
    tlv::FirstResponding,
    requestId);
  if (returnedRequestId != requestId) {
    throw std::runtime_error("native ingress test request ID was not preserved");
  }

  environment.pumpUntilWithAttributeAuthority([&] {
    if (!observedSelectionDigest.empty()) {
      const auto status = environment.provider().getSelectionExecutionStatus(
          observedSelectionDigest);
      if (status && status->state == SelectionExecutionState::Failed) {
        result.statusFailed = true;
        result.statusMessage = status->message;
      }
    }
    return result.responseCallbacks != 0 || result.timedOut;
  });
  {
    std::lock_guard<std::mutex> lock(*observedInputMutex);
    const auto roleIt = observedInputs->find(role);
    if (roleIt != observedInputs->end()) {
      const auto inputIt = roleIt->second.find("request-input");
      result.providerInputMatches = inputIt != roleIt->second.end() &&
        inputIt->second == inputText;
    }
  }
  result.pendingUserCalls = environment.user().getPendingCallCount();
  result.pendingProviderRequests =
    environment.provider().getPendingRequestCountForTesting();
  return result;
}

BOOST_AUTO_TEST_SUITE(Spec170NativePostSelection)

BOOST_AUTO_TEST_CASE(Spec217MissingTerminalPublisherCannotBecomeUnaryResponse)
{
  test::NdnsfIntegrationEnvironment environment(test::BootstrapProfile{});
  environment.bootstrap();
  RequestMessage request;
  StreamRequestOptions options;
  options.generationId.fill(0x17);
  options.streamEpoch = 1;
  options.eventKeyCommitment.fill(0x17);
  options.deadlineEpochMs = std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::system_clock::now().time_since_epoch()).count() + 60000;
  request.setStreamRequestOptions(options);
  ServiceProvider::CollaborationAssignment assignment;
  assignment.service = environment.profile().serviceName;
  assignment.role = "/terminal";
  assignment.ownsStreamTerminal = true;
  ServiceProvider::CollaborationContext context(
    environment.provider(), environment.user().getName(),
    ndn::Name("/spec217-missing-terminal-publisher"), request, assignment);
  BOOST_CHECK(!context.isStreamed());
  BOOST_CHECK(!context.failStream(StreamedInvocationErrorCode::ProviderFailure,
                                  "SPEC217_TERMINAL_PUBLISHER_REMOVED"));
  BOOST_CHECK_THROW(context.publishFinalFailureResponse(
    {}, "SPEC217_TERMINAL_PUBLISHER_REMOVED"), std::logic_error);
  BOOST_CHECK_THROW(context.publishFinalResponse({}), std::logic_error);
}

/**
 * Native post-Selection production gate.  Unlike the older structural D2a
 * test, this path publishes an encrypted Selection whose assignment points
 * at a segmented REQUEST-LARGE object.  Provider preparation must fetch and
 * reassemble that object before NativeProviderHandler validates the role's
 * execution evidence and publishes the final Response.
 */
BOOST_AUTO_TEST_CASE(ProductionIngressRunsNativePostSelectionAssignmentFetch)
{
  const auto result = runNativeIngressCase(false);
  BOOST_CHECK(result.requestObserved);
  BOOST_CHECK(result.assignmentFetchCompleted);
  BOOST_CHECK(result.handlerEntered);
  BOOST_CHECK(result.responseReceived);
  BOOST_CHECK(!result.statusFailed);
  BOOST_CHECK(!result.timedOut);
}

// A legacy REPO_REF envelope lacks the v3 discovery binding. Its manifest
// must never reach the input resolver, even when the object is available.
void
checkUnboundRepositoryInputRejected(const NativeIngressCaseResult& result)
{
  BOOST_REQUIRE(result.assignmentFetchCompleted);
  BOOST_REQUIRE(result.handlerEntered);
  BOOST_CHECK(result.requestObserved);
  BOOST_CHECK(!result.providerInputMatches);
  BOOST_CHECK(!result.responseReceived);
  BOOST_CHECK(!result.timedOut);
  BOOST_CHECK_EQUAL(result.responseCallbacks, 1U);
  BOOST_CHECK_EQUAL(result.responseError, "DI_SELECTION_REQUEST_CONTRACT_MISMATCH");
}

BOOST_AUTO_TEST_CASE(ProductionIngressRunsNativeRepositoryReferenceIntoProvider)
{
  const auto result = runNativeIngressCase(
    false, NativeIngressReferenceCase::Valid);
  if (result.invocationV3) {
    checkUnboundRepositoryInputRejected(result);
    return;
  }
  BOOST_CHECK(result.requestObserved);
  BOOST_CHECK(result.assignmentFetchCompleted);
  BOOST_CHECK(result.handlerEntered);
  BOOST_CHECK(result.providerInputMatches);
  BOOST_CHECK(result.responseReceived);
  BOOST_CHECK(!result.statusFailed);
  BOOST_CHECK(!result.timedOut);
}

BOOST_AUTO_TEST_CASE(ProductionIngressRejectsMissingNativeRepositoryReference)
{
  const auto result = runNativeIngressCase(
    false, NativeIngressReferenceCase::Missing);
  if (result.invocationV3) {
    checkUnboundRepositoryInputRejected(result);
    return;
  }
  BOOST_CHECK(result.requestObserved);
  BOOST_CHECK(result.assignmentFetchCompleted);
  BOOST_CHECK(result.handlerEntered);
  BOOST_CHECK(!result.providerInputMatches);
  BOOST_CHECK(result.statusFailed);
  BOOST_CHECK(result.statusMessage.find(
    "failed to fetch native DI request input reference") != std::string::npos);
  BOOST_CHECK(!result.responseReceived);
  BOOST_CHECK(!result.timedOut);
}

BOOST_AUTO_TEST_CASE(ProductionIngressRejectsNativeRepositoryReferenceSizeMismatch)
{
  const auto result = runNativeIngressCase(
    false, NativeIngressReferenceCase::SizeMismatch);
  if (result.invocationV3) {
    checkUnboundRepositoryInputRejected(result);
    return;
  }
  BOOST_CHECK(result.requestObserved);
  BOOST_CHECK(result.assignmentFetchCompleted);
  BOOST_CHECK(result.handlerEntered);
  BOOST_CHECK(!result.providerInputMatches);
  BOOST_CHECK(result.statusFailed);
  BOOST_CHECK_EQUAL(result.statusMessage, "DI_INPUT_REPO_SIZE_MISMATCH");
  BOOST_CHECK(!result.responseReceived);
  BOOST_CHECK(!result.timedOut);
}

BOOST_AUTO_TEST_CASE(ProductionIngressRejectsMalformedNativeRepositoryEnvelope)
{
  const auto result = runNativeIngressCase(
    false, NativeIngressReferenceCase::Malformed);
  BOOST_CHECK(result.requestObserved);
  BOOST_CHECK(result.assignmentFetchCompleted);
  BOOST_CHECK(result.handlerEntered);
  BOOST_CHECK(!result.providerInputMatches);
  BOOST_CHECK(result.statusFailed);
  BOOST_CHECK_EQUAL(result.statusMessage, "malformed native request JSON");
  BOOST_CHECK(!result.responseReceived);
  BOOST_CHECK(!result.timedOut);
}

/** The same wire path must expose a deterministic runtime mismatch instead
 * of silently waiting for a Response forever. */
BOOST_AUTO_TEST_CASE(ProductionIngressReportsNativeDeviceMismatch)
{
  const auto result = runNativeIngressCase(true);
  BOOST_TEST_MESSAGE("device mismatch: handler=" << result.handlerEntered
                    << " assignmentFetch=" << result.assignmentFetchCompleted
                    << " responseError=" << result.responseError
                    << " status=" << result.statusMessage
                    << " timedOut=" << result.timedOut);
  BOOST_CHECK(result.requestObserved);
  BOOST_CHECK(result.assignmentFetchCompleted);
  BOOST_CHECK(result.handlerEntered);
  BOOST_CHECK(result.statusFailed);
  BOOST_CHECK_EQUAL(result.statusMessage, "DI_RUNTIME_DEVICE_MISMATCH");
  BOOST_CHECK(!result.responseReceived);
}

BOOST_AUTO_TEST_CASE(Spec217NativeUnaryRejectionTerminatesRequester)
{
  for (const auto failureCase : {NativeIngressFailureCase::DeviceMismatch,
                                 NativeIngressFailureCase::ExecutionThrows,
                                 NativeIngressFailureCase::MissingFinalPayload}) {
    BOOST_TEST_CONTEXT(static_cast<int>(failureCase)) {
      const auto result = runNativeIngressCase(
        failureCase == NativeIngressFailureCase::DeviceMismatch,
        NativeIngressReferenceCase::Inline, failureCase);
      BOOST_REQUIRE(result.handlerEntered);
      BOOST_REQUIRE(!result.timedOut);
      BOOST_REQUIRE_EQUAL(result.responseCallbacks, 1U);
      BOOST_CHECK(!result.responseReceived);
      const auto expected = failureCase == NativeIngressFailureCase::DeviceMismatch
        ? "DI_RUNTIME_DEVICE_MISMATCH"
        : failureCase == NativeIngressFailureCase::ExecutionThrows
          ? "SPEC217_NATIVE_EXECUTION_FAILURE" : "DI_FINAL_RESPONSE_MISSING";
      BOOST_CHECK_EQUAL(result.responseError, expected);
      BOOST_CHECK_EQUAL(result.pendingUserCalls, 0U);
      BOOST_CHECK_EQUAL(result.pendingProviderRequests, 0U);
    }
  }
}

struct NativeMultiRoleIngressCaseResult
{
  std::size_t responseCallbacks = 0;
  bool responseSucceeded = false;
  std::string responseError;
  bool requestObserved = false;
  bool selectionPublished = false;
  bool assignmentFetchCompleted = false;
  bool handlerEntered = false;
  bool responsePublished = false;
  bool timedOut = false;
  bool statusFailed = false;
  std::string statusMessage;
  std::set<std::string> runnerRoles;
  std::map<std::string, std::map<std::string, std::string>> inputsByRole;
  std::map<std::string, std::map<std::string, std::string>> outputsByRole;
};

/**
 * Full same-Provider D2a-shaped production gate.  This intentionally uses
 * the canonical opaque assignment set emitted when one Provider owns several
 * roles.  The Provider must enter through the real Selection subscription,
 * prepare the first assignment artifact through SegmentFetcher, dispatch the
 * NativeProviderHandler, run all four role runners, and publish a Response.
 * The runner is deterministic, but the assignment/request/response lifecycle
 * is not mocked or entered through a post-decryption callback.
 */
NativeMultiRoleIngressCaseResult
runNativeMultiRoleIngressCase(bool suppressBackboneOutput = false)
{
  test::BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Inference/NativeMultiRoleIngress");
  test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();

  const auto serviceName = environment.profile().serviceName;
  const auto requesterName = environment.user().getName();
  const auto requesterCertificate = environment.keyChain().getPib()
    .getIdentity(requesterName).getDefaultKey().getDefaultCertificate();
  const auto providerName = environment.provider().getName();
  const auto requestId = ndn::Name("/native-multi-role-success");
  const std::vector<std::string> roles{
    "/Backbone", "/Head/Shard/0", "/Head/Shard/1", "/Merge"};
  const std::string planDigest = "sha256:native-multi-role-plan";
  const std::string artifactDataDigest = "sha256:native-multi-role-artifact";
  NativeMultiRoleIngressCaseResult result;

  NativeExecutionPlan plan;
  plan.serviceName = serviceName.toUri();
  plan.modelName = "integration-test-multi-role-model";
  plan.roles = roles;
  plan.executionPolicy = "DATA_DRIVEN_V2";
  plan.dependencies = {
    NativeDependencySpec{
      {"/Backbone"}, {"/Head/Shard/0"}, "backbone-to-head0", "/activation",
      "{producerProvider}/NDNSF/DI/ACTIVATION/{sessionId}/{keyScope}/"
      "{producerRole}/bundle/{sequence}",
      1, 256, {"features"}},
    NativeDependencySpec{
      {"/Backbone"}, {"/Head/Shard/1"}, "backbone-to-head1", "/activation",
      "{producerProvider}/NDNSF/DI/ACTIVATION/{sessionId}/{keyScope}/"
      "{producerRole}/bundle/{sequence}",
      1, 256, {"features"}},
    NativeDependencySpec{
      {"/Head/Shard/0"}, {"/Merge"}, "head0-to-merge", "/activation",
      "{producerProvider}/NDNSF/DI/ACTIVATION/{sessionId}/{keyScope}/"
      "{producerRole}/bundle/{sequence}",
      1, 128, {"detections0"}},
    NativeDependencySpec{
      {"/Head/Shard/1"}, {"/Merge"}, "head1-to-merge", "/activation",
      "{producerProvider}/NDNSF/DI/ACTIVATION/{sessionId}/{keyScope}/"
      "{producerRole}/bundle/{sequence}",
      1, 128, {"detections1"}},
  };

  NativeProviderAssignment baseAssignment;
  for (const auto& role : roles) {
    baseAssignment.providerByRole[role] = providerName.toUri();
  }

  std::vector<NativeModelRunnerSpec> runnerSpecs;
  runnerSpecs.reserve(roles.size());
  for (size_t index = 0; index < roles.size(); ++index) {
    NativeModelRunnerSpec spec;
    spec.role = roles[index];
    spec.kind = "onnx-model";
    spec.backend = "onnxruntime";
    spec.path = "/integration-test/native-multi-role.onnx";
    spec.metadata["test.providerName"] = providerName.toUri();
    spec.metadata["test.providerBootId"] = "native-multi-role-provider-boot";
    spec.metadata["test.planDigest"] = planDigest;
    spec.metadata["test.artifactDigest"] =
      "sha256:native-multi-role-" + std::to_string(index);
    spec.metadata["test.deviceId"] = std::to_string(index < 2 ? 0 : 1);
    runnerSpecs.push_back(std::move(spec));
  }

  auto observedRolesMutex = std::make_shared<std::mutex>();
  auto observedRoles = std::make_shared<std::set<std::string>>();
  auto observedInputs = std::make_shared<
    std::map<std::string, std::map<std::string, std::string>>>();
  auto observedOutputs = std::make_shared<
    std::map<std::string, std::map<std::string, std::string>>>();
  NativeProviderHandlerConfig handlerConfig;
  handlerConfig.plan = plan;
  handlerConfig.assignment = baseAssignment;
  handlerConfig.runnerFactory = makeNativeIngressTestRunnerFactory(
    observedRolesMutex, observedRoles, observedInputs, observedOutputs,
    suppressBackboneOutput);
  handlerConfig.runnerSpecs = runnerSpecs;
  handlerConfig.localProviderName = providerName.toUri();
  handlerConfig.providerBootId = "native-multi-role-provider-boot";
  handlerConfig.planDigest = planDigest;
  handlerConfig.workerCount = 4;
  handlerConfig.fetchTimeoutMs = 1000;
  handlerConfig.maxSegmentSize = 64;
  handlerConfig.freshnessMs = 60000;

  auto nativeRuntime = makeNativeProviderCollaborationRuntime(
    std::move(handlerConfig));
  auto nativeHandler = std::move(nativeRuntime.handler);
  std::string observedSelectionDigest;
  environment.provider().addCollaborationHandler(
    serviceName,
    [&, nativeHandler = std::move(nativeHandler)] (
          ServiceProvider::CollaborationContext& context,
          const RequestMessage& request) mutable {
      result.handlerEntered = true;
      observedSelectionDigest = context.assignment().selectionDigest;
      result.assignmentFetchCompleted =
        context.getArtifact(ndn::Name("/artifact").append(roles.front())).has_value();
      nativeHandler(context, request);
    });

  if (!environment.user().getControllerVersion(environment.profile().serviceName))
    installSignedFixtureStatus(environment);
  environment.enableProductionIngressForTest();

  // Publish one segmented REQUEST-LARGE object for the first envelope.  The
  // canonical assignment set is still used for all four roles; the remaining
  // role metadata is retained in the Selection and exercised by the native
  // local-plan runner set.
  const std::vector<uint8_t> artifactPayload(12000, 0x6b);
  HybridMessageCrypto artifactCrypto;
  HybridCryptoCounters artifactCounters;
  const auto artifactKey = artifactCrypto.getOrCreateSendKey(
    serviceName,
    requesterName,
    std::string("/SERVICE") + serviceName.toUri(),
    "REQUEST-LARGE",
    artifactCounters);
  ndn::Name encryptedDataName(requesterName);
  encryptedDataName.append("NDNSF").append("LARGE-DATA").append(serviceName);
  encryptedDataName.append(requestId).append("native-multi-role-artifact");
  encryptedDataName.appendVersion();
  const auto artifactAdText = encryptedDataName.toUri() + "|REQUEST-LARGE|" +
                              serviceName.toUri();
  const ndn::Buffer artifactAd(
    reinterpret_cast<const uint8_t*>(artifactAdText.data()), artifactAdText.size());
  const auto encryptedArtifact = hybridAesGcmEncrypt(
    artifactKey.key,
    ndn::span<const uint8_t>(artifactPayload.data(), artifactPayload.size()),
    ndn::span<const uint8_t>(artifactAd.data(), artifactAd.size()));
  HybridMessageEnvelope artifactEnvelope;
  artifactEnvelope.setKeyId(artifactKey.keyId);
  artifactEnvelope.setEpochId(artifactKey.epochId);
  artifactEnvelope.setMessageType("REQUEST-LARGE");
  artifactEnvelope.setNonce(encryptedArtifact.nonce);
  artifactEnvelope.setCipherText(encryptedArtifact.ciphertext);
  artifactEnvelope.setAuthTag(encryptedArtifact.tag);
  const auto artifactBlock = artifactEnvelope.WireEncode();
  const ndn::Buffer artifactWire(artifactBlock.data(), artifactBlock.size());
  ndn::Segmenter artifactSegmenter(
    environment.keyChain(), ndn::security::signingByCertificate(requesterCertificate));
  const auto artifactSegments = artifactSegmenter.segment(
    ndn::span<const uint8_t>(artifactWire.data(), artifactWire.size()),
    encryptedDataName,
    64,
    ndn::time::milliseconds(60000));
  BOOST_REQUIRE(!artifactSegments.empty());
  environment.provider().cacheHybridReceiveKeyForTest(
    artifactKey.keyId, artifactKey.epochId, artifactKey.key);
  for (const auto& data : artifactSegments) {
    environment.user().cacheDataForTest(
      *data, ndn::time::milliseconds(60000));
    environment.userFace().put(*data);
  }

  environment.providerPubSub().subscribeToProducer(
    environment.profile().userNode,
    [&] (const ndn::svs::SVSPubSub::SubscriptionData& publication) {
      const auto parsed = parseRequestNameV2(publication.name);
      if (parsed && parsed->serviceName.equals(serviceName) &&
          parsed->requestId.equals(requestId)) {
        result.requestObserved = true;
      }
    },
    true);

  // Observe publication as well as the Requester's actual decrypted callback.
  auto observeResponse = [&] (
      const ndn::svs::SVSPubSub::SubscriptionData& publication) {
    const auto parsed = parseResponseNameV2(publication.name);
    if (!parsed || !parsed->serviceName.equals(serviceName) ||
        !parsed->requestId.equals(requestId)) {
      return;
    }
    ndn::Block envelopeBlock(publication.data);
    HybridMessageEnvelope envelope;
    result.responsePublished = envelope.wireDecodeV3(envelopeBlock) &&
                               envelope.getMessageType() == "RESPONSE" &&
                               !envelope.getCipherText().empty();
  };
  auto providerSvsNode = environment.profile().providerNode;
  providerSvsNode.append("0");
  environment.providerPubSub().subscribeToProducer(
    providerSvsNode, observeResponse, true);
  environment.userPubSub().subscribeToProducer(
    providerSvsNode, observeResponse, true);

  RequestMessage request;
  const std::string requestText = "native-multi-role-request";
  ndn::Buffer requestPayload(
    reinterpret_cast<const uint8_t*>(requestText.data()), requestText.size());
  request.setPayload(requestPayload, requestPayload.size());
  request.setPolicyEpoch(environment.user().getCurrentPolicyEpoch());

  const auto returnedRequestId = environment.user().RequestService(
    std::vector<ndn::Name>{providerName},
    serviceName,
    request,
    500,
    ServiceUser::AckCandidatesHandler(
      [&] (const std::vector<AckSelectionCandidate>& candidates) {
        BOOST_REQUIRE_EQUAL(candidates.size(), 1U);
        BOOST_CHECK_EQUAL(candidates.front().providerName, providerName);

        std::vector<ndn::Buffer> assignmentItems;
        assignmentItems.reserve(roles.size());
        for (size_t index = 0; index < roles.size(); ++index) {
          CollaborationAssignmentEnvelope assignment;
          assignment.role = roles[index];
          assignment.assignedArtifact = ndn::Name("/artifact").append(roles[index]);
          const auto roleDigest =
            "sha256:native-multi-role-" + std::to_string(index);
          const auto device = index < 2 ? "cuda:0" : "cuda:1";
          std::string assignmentText =
            "role=" + roles[index] +
            ";backend=onnxruntime;device=" + device +
            ";artifactDigest=" + roleDigest + ";";
          if (index == 0) {
            assignmentText += "artifactDataName=" + encryptedDataName.toUri() + ";";
          }
          assignment.opaquePayload = ndn::Buffer(
            reinterpret_cast<const uint8_t*>(assignmentText.data()),
            assignmentText.size());
          assignmentItems.push_back(
            encodeCollaborationAssignmentEnvelope(assignment));
        }

        BOOST_REQUIRE(
          environment.user().setSelectionAssignmentPayloadForRequest(
            requestId, providerName,
            encodeOpaqueAssignmentSet(assignmentItems)));
        result.selectionPublished = true;
        return candidates;
      }),
    3000,
    [&] (const ndn::Name&) { result.timedOut = true; },
    [&] (const ResponseMessage& response) {
      ++result.responseCallbacks;
      result.responseSucceeded = response.getStatus();
      result.responseError = response.getErrorInfo();
    },
    tlv::FirstResponding,
    requestId);
  BOOST_REQUIRE_EQUAL(returnedRequestId, requestId);

  environment.pumpUntilWithAttributeAuthority([&] {
    if (!observedSelectionDigest.empty()) {
      const auto status = environment.provider().getSelectionExecutionStatus(
        observedSelectionDigest);
      if (status && status->state == SelectionExecutionState::Failed) {
        result.statusFailed = true;
        result.statusMessage = status->message;
      }
    }
    return result.responseCallbacks != 0 || result.timedOut;
  });
  {
    std::lock_guard<std::mutex> lock(*observedRolesMutex);
    result.runnerRoles = *observedRoles;
    result.inputsByRole = *observedInputs;
    result.outputsByRole = *observedOutputs;
  }
  return result;
}

BOOST_AUTO_TEST_CASE(ProductionIngressRunsNativeFourRoleTwoDeviceAssignmentRequestResponse)
{
  const auto result = runNativeMultiRoleIngressCase();
  BOOST_TEST_MESSAGE("multi-role result: handler=" << result.handlerEntered
                    << " assignmentFetch=" << result.assignmentFetchCompleted
                    << " responsePublished=" << result.responsePublished
                    << " statusFailed=" << result.statusFailed
                    << " statusMessage=" << result.statusMessage
                    << " timedOut=" << result.timedOut
                    << " runnerRoles=" << result.runnerRoles.size());
  BOOST_CHECK(result.requestObserved);
  BOOST_CHECK(result.selectionPublished);
  BOOST_CHECK(result.assignmentFetchCompleted);
  BOOST_CHECK(result.handlerEntered);
  BOOST_CHECK(result.responsePublished);
  BOOST_CHECK_EQUAL(result.responseCallbacks, 1U);
  BOOST_CHECK(result.responseSucceeded);
  BOOST_CHECK(!result.statusFailed);
  BOOST_CHECK(!result.timedOut);
  BOOST_CHECK_EQUAL(result.runnerRoles.size(), 4U);
  BOOST_CHECK(result.runnerRoles.count("/Backbone") != 0);
  BOOST_CHECK(result.runnerRoles.count("/Head/Shard/0") != 0);
  BOOST_CHECK(result.runnerRoles.count("/Head/Shard/1") != 0);
  BOOST_CHECK(result.runnerRoles.count("/Merge") != 0);
  BOOST_REQUIRE_EQUAL(result.inputsByRole.at("/Backbone").size(), 1U);
  BOOST_CHECK_EQUAL(result.inputsByRole.at("/Backbone").at("request-input"),
                    "native-multi-role-request");
  BOOST_REQUIRE_EQUAL(result.inputsByRole.at("/Head/Shard/0").size(), 1U);
  BOOST_CHECK_EQUAL(
    result.inputsByRole.at("/Head/Shard/0").at("backbone-to-head0"),
    "features:native-multi-role-request");
  BOOST_REQUIRE_EQUAL(result.inputsByRole.at("/Head/Shard/1").size(), 1U);
  BOOST_CHECK_EQUAL(
    result.inputsByRole.at("/Head/Shard/1").at("backbone-to-head1"),
    "features:native-multi-role-request");
  BOOST_REQUIRE_EQUAL(result.inputsByRole.at("/Merge").size(), 2U);
  BOOST_CHECK_EQUAL(
    result.inputsByRole.at("/Merge").at("head0-to-merge"),
    "detections0:features:native-multi-role-request");
  BOOST_CHECK_EQUAL(
    result.inputsByRole.at("/Merge").at("head1-to-merge"),
    "detections1:features:native-multi-role-request");
  BOOST_CHECK_EQUAL(
    result.outputsByRole.at("/Merge").at("final-response"),
    "native-response:detections0:features:native-multi-role-request|"
    "detections1:features:native-multi-role-request");
}

BOOST_AUTO_TEST_CASE(MissingBackboneOutputFailsBeforeGlobalRequestTimeout)
{
  const auto result = runNativeMultiRoleIngressCase(true);
  BOOST_CHECK(result.requestObserved);
  BOOST_CHECK(result.selectionPublished);
  BOOST_CHECK(result.assignmentFetchCompleted);
  BOOST_CHECK(result.handlerEntered);
  BOOST_CHECK(result.responsePublished);
  BOOST_CHECK_EQUAL(result.responseCallbacks, 1U);
  BOOST_CHECK(!result.responseSucceeded);
  BOOST_CHECK_EQUAL(result.responseError,
                    "runner did not publish output scope: backbone-to-head0");
  BOOST_CHECK(result.statusFailed);
  BOOST_CHECK(!result.timedOut);
  BOOST_CHECK_EQUAL(
    result.statusMessage,
    "runner did not publish output scope: backbone-to-head0");
  BOOST_REQUIRE_EQUAL(result.runnerRoles.size(), 1U);
  BOOST_CHECK(result.runnerRoles.count("/Backbone") != 0);
}

BOOST_AUTO_TEST_SUITE_END()

class SameProviderMultiRoleSelection final : public ParticipantSelectionPolicy
{
public:
  std::vector<SelectedParticipant>
  select(const std::vector<AckCandidate>& candidates,
         const std::vector<CollaborationRoleSpec>& roles) const override
  {
    if (candidates.size() != 1 || roles.empty()) {
      return {};
    }

    const auto& candidate = candidates.front();
    std::vector<SelectedParticipant> selected;
    selected.reserve(roles.size());
    for (const auto& role : roles) {
      const auto payloadText = std::string("opaque-role=") + role.role + ";";
      ndn::Buffer payload(
          reinterpret_cast<const uint8_t*>(payloadText.data()), payloadText.size());
      selected.push_back(SelectedParticipant{
          role.role,
          role.service,
          candidate.providerName,
          role.requiredArtifact,
          false,
          0,
          std::move(payload),
          candidate,
          {}});
    }
    return selected;
  }
};

class OneRolePerProviderSelection final : public ParticipantSelectionPolicy
{
public:
  std::vector<SelectedParticipant>
  select(const std::vector<AckCandidate>& candidates,
         const std::vector<CollaborationRoleSpec>& roles) const override
  {
    if (candidates.size() < roles.size() || roles.empty()) {
      return {};
    }

    std::vector<const AckCandidate*> ordered;
    ordered.reserve(candidates.size());
    for (const auto& candidate : candidates) {
      ordered.push_back(&candidate);
    }
    std::sort(ordered.begin(), ordered.end(), [] (const auto* left,
                                                   const auto* right) {
      return left->providerName.toUri() < right->providerName.toUri();
    });

    std::vector<SelectedParticipant> selected;
    selected.reserve(roles.size());
    for (size_t index = 0; index < roles.size(); ++index) {
      const auto& role = roles[index];
      const auto& candidate = *ordered[index];
      const auto payloadText = std::string("opaque-role=") + role.role + ";";
      ndn::Buffer payload(
          reinterpret_cast<const uint8_t*>(payloadText.data()), payloadText.size());
      selected.push_back(SelectedParticipant{
          role.role,
          role.service,
          candidate.providerName,
          role.requiredArtifact,
          false,
          0,
          std::move(payload),
          candidate,
          {}});
    }
    return selected;
  }
};

/**
 * Selection policy used by the streamed native D2b gate.  The policy keeps
 * the planner-owned role-to-Provider map and the exact V3 assignment bytes
 * separate from the request payload.  CommitCollaborationPlan then wraps
 * those bytes in the normal framework CollaborationAssignmentEnvelope and
 * emits the real encrypted Selection, including the streamed event-key grant.
 */
class StreamedNativeD2bSelection final : public ParticipantSelectionPolicy
{
public:
  StreamedNativeD2bSelection(
      std::map<std::string, ndn::Name> roleProviders,
      std::map<std::string, ndn::Buffer> roleAssignments)
    : m_roleProviders(std::move(roleProviders))
    , m_roleAssignments(std::move(roleAssignments))
  {
  }

  std::vector<SelectedParticipant>
  select(const std::vector<AckCandidate>& candidates,
         const std::vector<CollaborationRoleSpec>& roles) const override
  {
    std::vector<SelectedParticipant> selected;
    selected.reserve(roles.size());
    for (const auto& role : roles) {
      const auto providerIt = m_roleProviders.find(role.role);
      const auto assignmentIt = m_roleAssignments.find(role.role);
      if (providerIt == m_roleProviders.end() ||
          assignmentIt == m_roleAssignments.end()) {
        return {};
      }
      const auto candidateIt = std::find_if(
          candidates.begin(), candidates.end(),
          [&provider = providerIt->second, &role](const AckCandidate& candidate) {
            return candidate.providerName == provider &&
                   candidate.serviceName == role.service &&
                   candidate.ack.getStatus();
          });
      if (candidateIt == candidates.end()) {
        return {};
      }
      selected.push_back(SelectedParticipant{
          role.role,
          role.service,
          candidateIt->providerName,
          role.requiredArtifact,
          false,
          0,
          assignmentIt->second,
          *candidateIt,
          {}});
    }
    return selected;
  }

private:
  std::map<std::string, ndn::Name> m_roleProviders;
  std::map<std::string, ndn::Buffer> m_roleAssignments;
};

/**
 * Formal Spec175 selection policy: derive the role/provider and opaque
 * assignment from the successful Provider's ACK capability payload.  The
 * caller supplies only the requested role contract; it does not carry a
 * precomputed role-to-Provider map into Selection.
 */
class Spec175AckCapabilitySelection final : public ParticipantSelectionPolicy
{
public:
  Spec175AckCapabilitySelection() = default;

  explicit Spec175AckCapabilitySelection(
      std::map<std::string, ndn::Buffer> selectionAssignmentByProvider,
      std::map<std::string, ndn::Name> preferredProviderByRole = {})
    : m_selectionAssignmentByProvider(
        std::move(selectionAssignmentByProvider))
    , m_preferredProviderByRole(std::move(preferredProviderByRole))
  {
  }

  std::vector<SelectedParticipant>
  select(const std::vector<AckCandidate>& candidates,
         const std::vector<CollaborationRoleSpec>& roles) const override
  {
    if (std::getenv("NDNSF_DI_RUNTIME_TIMING") != nullptr) {
      std::cout << "NDNSF_DI_SPEC175_SELECTION candidates=" << candidates.size()
                << " roles=" << roles.size()
                << " assignmentProjections="
                << m_selectionAssignmentByProvider.size() << std::endl;
    }
    std::vector<SelectedParticipant> selected;
    selected.reserve(roles.size());
    for (const auto& role : roles) {
      const auto candidateIt = std::find_if(
          candidates.begin(), candidates.end(),
          [&, preferred = m_preferredProviderByRole.find(role.role)](
              const AckCandidate& candidate) {
            if (!candidate.ack.getStatus()) {
              return false;
            }
            if (preferred != m_preferredProviderByRole.end() &&
                candidate.providerName != preferred->second) {
              return false;
            }
            const auto payload = candidate.ack.getPayload();
            if (payload.empty()) {
              return false;
            }
            const std::string text(
                reinterpret_cast<const char*>(payload.data()), payload.size());
            const auto roleField = std::string("role=") + role.role + ";";
            const auto providerField =
                std::string("provider=") + candidate.providerName.toUri() + ";";
            return text.find(roleField) != std::string::npos &&
                   text.find(providerField) != std::string::npos;
          });
      if (candidateIt == candidates.end()) {
        return {};
      }
      const auto payload = candidateIt->ack.getPayload();
      const auto assignment = m_selectionAssignmentByProvider.find(
        candidateIt->providerName.toUri());
      selected.push_back(SelectedParticipant{
          role.role,
          role.service,
          candidateIt->providerName,
          role.requiredArtifact,
          false,
          0,
          assignment == m_selectionAssignmentByProvider.end()
            ? payload : assignment->second,
          *candidateIt,
          {}});
    }
    return selected;
  }

private:
  std::map<std::string, ndn::Buffer> m_selectionAssignmentByProvider;
  std::map<std::string, ndn::Name> m_preferredProviderByRole;
};

ProviderGroupCoordinatorOptions
makeD2bCoordinatorOptions()
{
  ProviderGroupCoordinatorOptions options;
  options.randomBytes = [] (std::size_t size) {
    return ProviderGroupBytes(size, 0x4d);
  };
  options.wrapEpochKey = [] (const std::string& provider,
                             const ProviderGroupBytes& key) {
    ProviderGroupBytes result(provider.begin(), provider.end());
    result.push_back(':');
    result.insert(result.end(), key.begin(), key.end());
    return result;
  };
  options.unwrapEpochKey = [] (const std::string& provider,
                               const ProviderGroupBytes& wrapped) {
    const ProviderGroupBytes prefix(provider.begin(), provider.end());
    if (wrapped.size() != prefix.size() + 1 + 32 ||
        !std::equal(prefix.begin(), prefix.end(), wrapped.begin()) ||
        wrapped[prefix.size()] != ':') {
      throw std::runtime_error("invalid integration-test wrapped epoch key");
    }
    return ProviderGroupBytes(
      wrapped.begin() + static_cast<std::ptrdiff_t>(prefix.size() + 1),
      wrapped.end());
  };
  const ProviderGroupBytes signingKey(32, 0x73);
  auto sign = [signingKey] (const ProviderGroupBytes& input) {
    ProviderGroupBytes mixed = signingKey;
    mixed.insert(mixed.end(), input.begin(), input.end());
    ProviderGroupBytes result(32, 0);
    for (std::size_t index = 0; index < mixed.size(); ++index) {
      result[index % result.size()] ^= mixed[index];
    }
    return result;
  };
  options.signCapability = sign;
  options.signManifest = sign;
  options.verifyCapability = [sign] (const ProviderGroupBytes& input,
                                     const ProviderGroupBytes& signature) {
    return sign(input) == signature;
  };
  options.verifyManifest = options.verifyCapability;
  return options;
}

std::string
bytesToHex(const ProviderGroupBytes& bytes)
{
  static constexpr char digits[] = "0123456789abcdef";
  std::string result;
  result.reserve(bytes.size() * 2);
  for (const auto byte : bytes) {
    result.push_back(digits[(byte >> 4) & 0x0f]);
    result.push_back(digits[byte & 0x0f]);
  }
  return result;
}

ProviderGroupBytes
bytesFromHex(const std::string& text)
{
  auto nibble = [] (char value) -> std::uint8_t {
    if (value >= '0' && value <= '9') {
      return static_cast<std::uint8_t>(value - '0');
    }
    if (value >= 'a' && value <= 'f') {
      return static_cast<std::uint8_t>(value - 'a' + 10);
    }
    if (value >= 'A' && value <= 'F') {
      return static_cast<std::uint8_t>(value - 'A' + 10);
    }
    throw std::invalid_argument("invalid hexadecimal capability field");
  };
  if (text.empty() || (text.size() % 2) != 0) {
    throw std::invalid_argument("invalid hexadecimal capability length");
  }
  ProviderGroupBytes result;
  result.reserve(text.size() / 2);
  for (std::size_t index = 0; index < text.size(); index += 2) {
    result.push_back(static_cast<std::uint8_t>(
      (nibble(text[index]) << 4) | nibble(text[index + 1])));
  }
  return result;
}

GroupOperationV1
makeD2bOperation()
{
  GroupOperationV1 operation;
  operation.operationIndex = 7;
  operation.kind = "ALL_GATHER";
  // The capability members below are ranks 0 and 1.  Keep every operation
  // endpoint expressed in that authenticated rank namespace; symbolic names
  // such as "receiver" are not valid GroupCapabilityV1 member ranks.
  operation.producerRanks = {"0"};
  operation.consumerRanks = {"1"};
  operation.tensorLayoutDigest = "layout-v1";
  operation.maxBytes = 32;
  operation.maxSegments = 2;
  return operation;
}

std::string
makeV3SelectionRoleJson(const std::string& logicalRole,
                        std::uint64_t rank,
                        const std::string& artifactDigest,
                        const std::string& recipeDigest,
                        const std::string& backend = "onnxruntime",
                        const std::string& device = "cpu:0",
                        const std::string& roleKind = "TENSOR_RANK",
                        bool completeAssembly = false)
{
  const auto deviceSet = (backend == "cpu" ||
                          (backend.size() > 4 &&
                           backend.compare(backend.size() - 4, 4, "-cpu") == 0))
    ? std::string("[]")
    : std::string("[\"") + device + "\"]";
  auto result = std::string("{\"adapter_id\":\"qwen-test\",") +
    "\"adapter_version\":\"1\",\"artifact_digest\":\"" +
    artifactDigest + "\",\"backend\":\"" + backend +
    "\",\"device_set\":" + deviceSet +
    (roleKind == "COMPONENT_SET"
      ? ",\"layer_begin\":0,\"layer_end\":0,\"rank\":"
      : ",\"layer_begin\":0,\"layer_end\":1,\"rank\":") +
    std::to_string(rank) + ",\"recipe_digest\":\"" + recipeDigest +
    "\",\"role\":\"" + logicalRole +
    "\",\"role_kind\":\"" + roleKind + "\"";
  if (roleKind == "COMPONENT_SET" && !completeAssembly) {
    result += ",\"node_indices\":[0]";
  }
  if (completeAssembly) {
    result +=
      ",\"model_manifest_digest\":\"sha256:" + std::string(64, '1') +
      "\",\"artifact_profile_digest\":\"sha256:" + std::string(64, '2') +
      "\",\"graph_digest\":\"sha256:" + std::string(64, '3') +
      "\",\"canonical_initializer_digest\":\"sha256:" + std::string(64, '4') +
      "\",\"adapter_descriptor_digest\":\"sha256:" + std::string(64, '5') +
      "\",\"assembler_descriptor_digest\":\"sha256:" + std::string(64, '6') +
      "\",\"backend_abi\":\"onnxruntime-cpu-v1\",\"node_indices\":[0]"
      ",\"expected_inputs\":[{\"name\":\"x\",\"dtype\":\"float32\",\"shape\":[\"1\",\"3\"]}]"
      ",\"expected_outputs\":[{\"name\":\"y\",\"dtype\":\"float32\",\"shape\":[\"1\",\"1\"]}]"
      ",\"precision\":\"float32\",\"quantization\":\"none\",\"layout\":\"NCHW\",\"padding\":\"none\""
      ",\"resource_envelope\":{\"maxSourceBytes\":1048576,\"maxAssembledBytes\":1048576,\"maxNodes\":64}";
  }
  return result + "}";
}

std::string
makeV3TensorEndpointJson(const std::string& producerNamespace,
                         const std::string& requester,
                         const std::string& requestId,
                         const std::string& planDigest,
                         const std::string& groupId,
                         std::uint64_t round,
                         const std::string& producerRole,
                         std::uint64_t producerRank,
                         const std::string& consumerRole,
                         const std::string& consumerRoles,
                         const std::string& tensorId,
                         const std::string& tensorDigest,
                         const std::string& layoutDigest,
                         const std::string& targetLayoutDigest,
                         const std::string& operation,
                         const std::string& manifestDigest,
                         std::uint64_t attempt = 1,
                         std::uint64_t namingOperationStride = 0)
{
  const auto wire = std::string("{\"attempt\":") + std::to_string(attempt) +
    ",\"consumer_role\":\"" +
    consumerRole + "\",\"consumer_roles\":[" + consumerRoles +
    "],\"endpoint_digest\":\"pending\"" +
    ",\"group_epoch\":\"" + std::to_string(attempt) +
    "\",\"group_id\":\"" + groupId +
    "\",\"hard_deadline_ms\":8000,\"layout_digest\":\"" +
    layoutDigest + "\",\"manifest_digest\":\"" + manifestDigest +
    "\",\"microbatch\":0,\"no_progress_deadline_ms\":2000,\"operation\":\"" +
    operation + "\",\"producer_namespace\":\"" + producerNamespace +
    "\",\"producer_rank\":" + std::to_string(producerRank) +
    ",\"producer_role\":\"" + producerRole +
    "\",\"plan_digest\":\"" + planDigest +
    "\",\"request_id\":\"" + requestId +
    "\",\"requester\":\"" + requester +
    "\",\"round\":" + std::to_string(round) +
    ",\"naming_operation_stride\":" + std::to_string(namingOperationStride) +
    ",\"security_profile\":\"NDNSF_DATA_V1\",\"segment_count\":1,"+
    "\"source_kind\":\"ROLE\",\"bundle_tensor_names\":[],"
    "\"target_layout_digest\":\"" +
    targetLayoutDigest + "\",\"tensor_digest\":\"" + tensorDigest +
    "\",\"tensor_id\":\"" + tensorId + "\"}";
  auto endpoint = nativeParseJson(wire);
  auto identity = endpoint;
  identity.erase("endpoint_digest");
  identity.erase("consumer_role");
  endpoint["endpoint_digest"] =
    nativePlanningDigest(nativeCanonicalJson(identity));
  return nativeCanonicalJson(endpoint);
}

// Fixtures declare ingress permission explicitly, just as the V3 sealer does.
// A role-to-role edge, including TOKEN_FEEDBACK, never grants request input.
std::string
withApplicationInput(std::string dataflow, const std::string& requester,
                     const std::string& requestId, const std::string& planDigest,
                     const std::string& role, std::uint64_t attempt = 1)
{
  NativeTensorEndpointV3 input;
  input.producerNamespace = requester;
  input.requester = requester;
  input.requestId = requestId;
  input.attempt = attempt;
  input.planDigest = planDigest;
  input.groupId = "request-input";
  input.groupEpoch = std::to_string(attempt);
  input.operation = "APPLICATION_INPUT";
  input.sourceKind = "APPLICATION_INPUT";
  input.consumerRole = role;
  input.consumerRoles = {role};
  input.tensorId = "request-input";
  input.tensorDigest = planDigest;
  input.layoutDigest = planDigest;
  input.targetLayoutDigest = planDigest;
  input.segmentCount = 1;
  input.manifestDigest = planDigest;
  input.securityProfile = "NDNSF_DATA_V1";
  input.noProgressDeadlineMs = 2000;
  input.hardDeadlineMs = 8000;
  auto identity = nativeEndpointJson(input);
  identity.erase("endpoint_digest");
  identity.erase("consumer_role");
  input.endpointDigest = nativePlanningDigest(nativeCanonicalJson(identity));
  const auto endpoint = nativeCanonicalJson(nativeEndpointJson(input));
  const std::string marker = "\"must_fetch\":[";
  const auto offset = dataflow.find(marker);
  if (offset == std::string::npos) {
    throw std::invalid_argument("fixture dataflow has no must_fetch array");
  }
  const auto first = offset + marker.size();
  dataflow.insert(first, endpoint + (dataflow[first] == ']' ? "" : ","));
  return dataflow;
}

[[maybe_unused]] std::string
makeV3SelectionProjectionJsonDisabled(const std::string& roleJson,
                              const std::string& logicalRole,
                              const std::string& roleKey,
                              std::uint64_t rank,
                              const std::string& provider,
                              const std::string& requestId,
                              const std::string& planDigest,
                              const std::string& capabilityHex,
                              const std::string& dependenciesJson,
                              const std::string& dataflowJson,
                              const std::string& offerDigest,
                              const std::string& device = "cpu:0")
{
#if 0
  return std::string("{\"ack_closed_digest\":\"") + planDigest +
    "\",\"assembly\":" + roleJson +
    ",\"attempt\":1,\"dataflow\":" + dataflowJson +
    ",\"deadline_ms\":9999999999999,\"dependencies\":" +
    dependenciesJson + ",\"device_binding\":{"mode":"SINGLE_DEVICE",\"offer_digest\":\"" +
    offerDigest + "\",\"offer_scoped_device_handle\":\"" + device +
    "\",\"provider\":\"" + provider + "\",\"resource_sequence\":1,"+
    "\"resource_snapshot_digest\":\"" + planDigest +
    "\",\"role\":\"" + roleKey +
    "\",\"sharing_policy\":\"EXCLUSIVE_ROLE\",\"topology_profile_digest\":\"" +
    planDigest + "\"},\"execution_role\":{"adapter_id\":\"qwen-test\",\"adapter_version\":\"1\",\"backend\":\"onnxruntime\",\"layer_begin\":0,\"layer_end\":1,\"rank\":" +
    std::to_string(rank) + ",\"role_id\":\"" + roleKey +
    "\",\"stage_id\":\"" + logicalRole +
    "\"},\"group_capability_v1\":\"" + capabilityHex +
    "\",\"offer_digest\":\"" + offerDigest +
    "\",\"plan_core_digest\":\"" + planDigest +
    "\",\"plan_digest\":\"" + planDigest +
    "\",\"provider\":\"" + provider +
    "\",\"request_id\":\"" + requestId +
    "\",\"roles\":[" + roleJson +
    "],\"schema\":\"ndnsf-di-selection-v3\",\"schema_version\":3,"+
    "\"security_policy_snapshot_digest\":\"" + planDigest + "\"}";
#endif
  return {};
}

std::string
makeV3SelectionProjectionJson(const std::string& roleJson,
                              const std::string& logicalRole,
                              const std::string& roleKey,
                              std::uint64_t rank,
                              const std::string& provider,
                              const std::string& requestId,
                              const std::string& planDigest,
                              const std::string& capabilityHex,
                              const std::string& dependenciesJson,
                              const std::string& dataflowJson,
                              const std::string& offerDigest,
                              const std::string& device = "cpu:0",
                              const std::string& generationContractJson = {},
                              std::uint64_t layerBegin = 0,
                              std::uint64_t layerEnd = 1,
                              std::uint64_t attempt = 1,
                              const std::string& requestContractDigest = {},
                              const std::string& conversationTurnBindingJson = {},
                              const std::string& conversationStateReferenceJson = {})
{
  return std::string("{\"ack_closed_digest\":\"") + planDigest +
    "\",\"assembly\":" + roleJson +
    ",\"attempt\":" + std::to_string(attempt) + ",\"dataflow\":" + dataflowJson +
    ",\"deadline_ms\":9999999999999,\"dependencies\":" +
    dependenciesJson + ",\"device_binding\":{\"mode\":\"SINGLE_DEVICE\",\"offer_digest\":\"" +
    offerDigest + "\",\"offer_scoped_device_handle\":\"" + device +
    "\",\"provider\":\"" + provider + "\",\"resource_sequence\":1," +
    "\"resource_snapshot_digest\":\"" + planDigest +
    "\",\"role\":\"" + roleKey +
    "\",\"sharing_policy\":\"EXCLUSIVE_ROLE\",\"topology_profile_digest\":\"" +
    planDigest + "\"},\"execution_role\":{\"adapter_id\":\"qwen-test\",\"adapter_version\":\"1\",\"backend\":\"onnxruntime\",\"layer_begin\":" +
    std::to_string(layerBegin) + ",\"layer_end\":" +
    std::to_string(layerEnd) + ",\"rank\":" +
    std::to_string(rank) + ",\"role_id\":\"" + roleKey +
    "\",\"stage_id\":\"" + logicalRole +
    "\"},\"group_capability_v1\":\"" + capabilityHex +
    "\",\"offer_digest\":\"" + offerDigest +
    "\",\"plan_core_digest\":\"" + planDigest +
    "\",\"plan_digest\":\"" + planDigest +
    "\",\"provider\":\"" + provider +
    "\",\"request_id\":\"" + requestId +
    "\"" + (requestContractDigest.empty()
      ? std::string()
      : std::string(",\"request_contract_digest\":\"") +
        requestContractDigest + "\"") +
    (generationContractJson.empty()
      ? std::string()
      : std::string(",\"generation_contract\":") + generationContractJson) +
    (conversationStateReferenceJson.empty()
      ? std::string()
      : std::string(",\"conversation_state_reference\":") +
        conversationStateReferenceJson) +
    (conversationTurnBindingJson.empty()
      ? std::string()
      : std::string(",\"conversation_turn_binding\":") +
        conversationTurnBindingJson) +
    ",\"roles\":[" + roleJson +
    "],\"schema\":\"ndnsf-di-selection-v3\",\"schema_version\":3," +
    "\"security_policy_snapshot_digest\":\"" + planDigest + "\"}";
}

std::string
spec175Digest(char value)
{
  return "sha256:" + std::string(64, value);
}

std::string
spec175JsonQuote(const std::string& value)
{
  std::string result;
  result.reserve(value.size() + 2);
  result.push_back('"');
  for (const auto character : value) {
    switch (character) {
      case '\\': result += "\\\\"; break;
      case '"': result += "\\\""; break;
      case '\b': result += "\\b"; break;
      case '\f': result += "\\f"; break;
      case '\n': result += "\\n"; break;
      case '\r': result += "\\r"; break;
      case '\t': result += "\\t"; break;
      default:
        if (static_cast<unsigned char>(character) < 0x20) {
          const char hex[] = "0123456789abcdef";
          result += "\\u00";
          result.push_back(hex[(static_cast<unsigned char>(character) >> 4) & 0x0f]);
          result.push_back(hex[static_cast<unsigned char>(character) & 0x0f]);
        }
        else {
          result.push_back(character);
        }
        break;
    }
  }
  result.push_back('"');
  return result;
}

std::string
spec175EventOracle(const std::vector<std::string>& events)
{
  std::ostringstream result;
  for (std::size_t index = 0; index < events.size(); ++index) {
    if (index != 0) {
      result << '|';
    }
    result << events[index];
  }
  return result.str();
}

std::string
makeSpec175TensorContractJson(const std::string& name,
                              const std::string& dtype,
                              const std::vector<std::string>& shape)
{
  std::string encodedShape;
  for (const auto& dimension : shape) {
    if (!encodedShape.empty()) {
      encodedShape += ',';
    }
    encodedShape += "\"" + dimension + "\"";
  }
  return "{\"name\":\"" + name + "\",\"dtype\":\"" + dtype +
    "\",\"shape\":[" + encodedShape + "]}";
}

std::string
makeSpec175CertifiedRoleJson(const std::string& role,
                             std::size_t roleIndex,
                             std::size_t providerCount,
                             const std::string& artifactDigest,
                             const std::string& recipeDigest)
{
  if (providerCount == 0 || 4 % providerCount != 0 || roleIndex >= providerCount) {
    throw std::invalid_argument("invalid Spec175 certified role partition");
  }
  const auto stateRows = 4 / providerCount;
  const auto layerBegin = roleIndex * stateRows;
  const auto layerEnd = layerBegin + stateRows;
  const auto stateShape = std::vector<std::string>{
    std::to_string(stateRows), "8"};
  std::vector<std::string> inputs;
  inputs.push_back(makeSpec175TensorContractJson(
    roleIndex == 0 ? "input_ids" : "hidden_in",
    roleIndex == 0 ? "int64" : "float32",
    roleIndex == 0
      ? std::vector<std::string>{"1", "sequence"}
      : std::vector<std::string>{"1", "sequence", "8"}));
  std::vector<std::string> outputs;
  outputs.push_back(makeSpec175TensorContractJson(
    roleIndex + 1 == providerCount ? "logits" : "hidden_out", "float32",
    {"1", "sequence", roleIndex + 1 == providerCount ? "32" : "8"}));
  for (const auto& name : {"attention_kv", "recurrent_state", "convolution_state"}) {
    inputs.push_back(makeSpec175TensorContractJson(
      std::string(name) + "_in", "float32", stateShape));
    outputs.push_back(makeSpec175TensorContractJson(
      std::string(name) + "_out", "float32", stateShape));
  }
  const auto join = [] (const std::vector<std::string>& values) {
    std::string result;
    for (const auto& value : values) {
      if (!result.empty()) result += ',';
      result += value;
    }
    return result;
  };
  std::string nodeIndices;
  for (std::size_t node = layerBegin; node < layerEnd; ++node) {
    if (!nodeIndices.empty()) nodeIndices += ',';
    nodeIndices += std::to_string(node);
  }
  return std::string("{\"adapter_id\":\"qwen-test\",") +
    "\"adapter_version\":\"1\",\"artifact_digest\":\"" + artifactDigest +
    "\",\"backend\":\"onnxruntime\",\"device_set\":[\"cpu:0\"]," +
    "\"layer_begin\":" + std::to_string(layerBegin) +
    ",\"layer_end\":" + std::to_string(layerEnd) +
    ",\"rank\":" + std::to_string(roleIndex) +
    ",\"protection_epoch\":\"plaintext-v1\"," +
    "\"required_device_memory_mb\":0,\"recipe_digest\":\"" + recipeDigest +
    "\",\"role\":\"" + role + "\",\"role_kind\":\"PIPELINE_RANGE\"," +
    "\"model_manifest_digest\":\"" + spec175Digest('5') +
    "\",\"artifact_profile_digest\":\"" + spec175Digest('6') +
    "\",\"graph_digest\":\"" + spec175Digest(static_cast<char>('a' + roleIndex)) +
    "\",\"canonical_initializer_digest\":\"" + spec175Digest('e') +
    "\",\"adapter_descriptor_digest\":\"" + spec175Digest('f') +
    "\",\"assembler_descriptor_digest\":\"" + spec175Digest('9') +
    "\",\"backend_abi\":\"onnxruntime-test-cpu-v1\"," +
    "\"node_indices\":[" + nodeIndices + "],\"expected_inputs\":[" +
    join(inputs) + "],\"expected_outputs\":[" + join(outputs) + "]," +
    "\"precision\":\"float32\",\"quantization\":\"none\"," +
    "\"layout\":\"native\",\"padding\":\"none\"," +
    "\"resource_envelope\":{\"maxSourceBytes\":4096," +
    "\"maxAssembledBytes\":4096,\"maxNodes\":" +
    std::to_string(stateRows) + "}}";
}

void
bindSpec175CertifiedRunnerMetadata(NativeModelRunnerSpec& spec,
                                   std::size_t roleIndex,
                                   std::size_t providerCount,
                                   const std::string& artifactDigest,
                                   const std::string& recipeDigest)
{
  spec.metadata["fragmentDigest"] = artifactDigest;
  spec.metadata["recipeDigest"] = recipeDigest;
  spec.metadata["modelManifestDigest"] = spec175Digest('5');
  spec.metadata["artifactProfileDigest"] = spec175Digest('6');
  spec.metadata["graphDigest"] = spec175Digest(static_cast<char>('a' + roleIndex));
  spec.metadata["canonicalInitializerDigest"] = spec175Digest('e');
  spec.metadata["adapterDescriptorDigest"] = spec175Digest('f');
  spec.metadata["assemblerDescriptorDigest"] = spec175Digest('9');
  spec.metadata["backendAbi"] = "onnxruntime-test-cpu-v1";
  spec.metadata["precision"] = "float32";
  spec.metadata["quantization"] = "none";
  spec.metadata["layout"] = "native";
  spec.metadata["padding"] = "none";
  spec.metadata["maxSourceBytes"] = "4096";
  spec.metadata["maxAssembledBytes"] = "4096";
  spec.metadata["maxNodes"] = std::to_string(4 / providerCount);
}

std::string
makeSpec175GenerationContractJson(std::size_t maxGeneratedTokens,
                                  std::size_t operationStride,
                                  const std::string& samplingDigest,
                                  const std::string& tokenizerDigest,
                                  const std::vector<std::int64_t>& committedPrefix = {},
                                  const std::string& samplingMode = "Greedy",
                                  double samplingTemperature = 0.0,
                                  std::size_t samplingTopK = 1,
                                  double samplingTopP = 1.0,
                                  double samplingRepetitionPenalty = 1.0,
                                  std::uint64_t samplingSeed = 1'750'001,
                                  const std::vector<std::string>& stopStrings = {})
{
  std::string committed;
  for (const auto token : committedPrefix) {
    if (!committed.empty()) committed += ',';
    committed += std::to_string(token);
  }
  std::string stops;
  for (const auto& stop : stopStrings) {
    if (!stops.empty()) {
      stops += ',';
    }
    stops += spec175JsonQuote(stop);
  }
  return std::string("{\"mode\":\"TOKEN_STREAMING\",") +
    "\"max_generated_tokens\":" + std::to_string(maxGeneratedTokens) +
    ",\"token_input_name\":\"input_ids\"," +
    "\"state_input_names\":[\"attention_kv_in\",\"recurrent_state_in\"," +
    "\"convolution_state_in\"],\"state_output_names\":[" +
    "\"attention_kv_out\",\"recurrent_state_out\",\"convolution_state_out\"]," +
    "\"eos_token_ids\":[2],\"sampling_digest\":\"" + samplingDigest +
    "\",\"tokenizer_digest\":\"" + tokenizerDigest +
    "\",\"sampling_mode\":" + spec175JsonQuote(samplingMode) +
    ",\"sampling_temperature\":" + std::to_string(samplingTemperature) +
    ",\"sampling_top_k\":" + std::to_string(samplingTopK) +
    ",\"sampling_top_p\":" + std::to_string(samplingTopP) +
    ",\"sampling_repetition_penalty\":" +
      std::to_string(samplingRepetitionPenalty) +
    ",\"sampling_seed\":" + std::to_string(samplingSeed) +
    ",\"stop_strings\":[" + stops +
    "],\"committed_prefix_token_ids\":[" + committed +
    "],\"streaming_operation_stride\":" + std::to_string(operationStride) + "}";
}

class ScopedSpec175CertifiedModels
{
public:
  explicit ScopedSpec175CertifiedModels(const std::string& caseId)
  {
    static std::atomic<std::uint64_t> sequence{0};
    const auto nonce = sequence.fetch_add(1, std::memory_order_relaxed);
    m_root = std::filesystem::temp_directory_path() /
      ("ndnsf-spec175-certified-" + caseId + "-" + std::to_string(nonce));
    std::filesystem::remove_all(m_root);
    std::filesystem::create_directories(m_root);
  }

  ScopedSpec175CertifiedModels(const ScopedSpec175CertifiedModels&) = delete;
  ScopedSpec175CertifiedModels& operator=(const ScopedSpec175CertifiedModels&) = delete;

  ~ScopedSpec175CertifiedModels()
  {
    std::error_code error;
    std::filesystem::remove_all(m_root, error);
  }

  std::filesystem::path
  materialize(const std::filesystem::path& source, std::size_t roleIndex)
  {
    const auto directory = m_root / ("role-" + std::to_string(roleIndex));
    std::filesystem::create_directories(directory);
    const auto destination = directory / "model.onnx";
    std::filesystem::copy_file(
      source, destination, std::filesystem::copy_options::overwrite_existing);
    return destination;
  }

private:
  std::filesystem::path m_root;
};

} // namespace

BOOST_AUTO_TEST_SUITE(Spec170NdnsfDiCoreFlow)

BOOST_AUTO_TEST_CASE(AttemptPlanAndDependencyNamesRemainBound)
{
  ExecutionAttemptAuthority authority;
  const ExecutionAttemptKey attempt{"/request-1", 1};
  BOOST_CHECK_EQUAL(authority.admit(attempt), ExecutionAttemptAdmission::Accepted);
  BOOST_CHECK(authority.isAuthoritative(attempt));
  BOOST_CHECK_THROW(authority.admit({"/request-1", 0}), std::invalid_argument);

  auto plan = makePlan();
  BOOST_REQUIRE_GE(plan.dependencies.size(), 2U);
  plan.dependencies.front().useNdnsfDataV1 = true;
  plan.dependencies.front().collectiveOperationIndex = 7;
  plan.dependencies.front().collectiveProducerRank = "0";
  plan.dependencies.front().collectiveSourceLayoutDigest = "layout/source";
  plan.dependencies.front().collectiveTargetLayoutDigest = "layout/target";
  plan.dependencies.front().collectiveTensorDigest = "sha256:tensor";
  NativeProviderAssignment assignment;
  assignment.providerByRole = {{"stage0", "/provider/p0"},
                               {"stage1", "/provider/p1"},
                               {"stage2", "/provider/p2"}};
  const auto stage1 = roleSpecFor(plan, "stage1", attempt, assignment);
  BOOST_REQUIRE_EQUAL(stage1.inputs.size(), 1);
  BOOST_REQUIRE_EQUAL(stage1.outputs.size(), 1);
  BOOST_CHECK_EQUAL(stage1.inputs.front().requestId, "/request-1");
  BOOST_CHECK_EQUAL(stage1.inputs.front().attemptEpoch, 1);
  BOOST_CHECK_EQUAL(stage1.inputs.front().expectedSegments, 2);
  BOOST_CHECK(stage1.inputs.front().useNdnsfDataV1);
  BOOST_CHECK_EQUAL(stage1.inputs.front().collectiveOperationIndex, 7U);
  BOOST_CHECK_EQUAL(stage1.inputs.front().collectiveProducerRank, "0");
  BOOST_CHECK_EQUAL(stage1.inputs.front().collectiveSourceLayoutDigest,
                    "layout/source");
  BOOST_CHECK_EQUAL(stage1.inputs.front().collectiveTargetLayoutDigest,
                    "layout/target");
  BOOST_CHECK_EQUAL(stage1.inputs.front().collectiveTensorDigest,
                    "sha256:tensor");
  BOOST_CHECK_EQUAL(stage1.outputs.front().expectedSegments, 1);
  BOOST_CHECK(stage1.inputs.front().plannedDataName.find("/attempt/1/") !=
              std::string::npos);
  BOOST_REQUIRE_EQUAL(plannedSegmentNamesForEdge(stage1.inputs.front()).size(), 2);

  BOOST_CHECK(authority.cancel(attempt));
  BOOST_CHECK_EQUAL(authority.admit(attempt), ExecutionAttemptAdmission::Cancelled);
  const ExecutionAttemptKey retry{"/request-1", 2};
  BOOST_CHECK_EQUAL(authority.admit(retry), ExecutionAttemptAdmission::Accepted);
  BOOST_CHECK_EQUAL(authority.admit(attempt), ExecutionAttemptAdmission::Stale);
  BOOST_CHECK(authority.complete(retry));
  BOOST_CHECK_EQUAL(authority.admit(retry), ExecutionAttemptAdmission::DuplicateTerminal);
}

BOOST_AUTO_TEST_CASE(ExactTensorDataUsesSignedConsumerPullAndSameNameRetry)
{
  ndn_service_framework::test::BootstrapProfile profile;
  profile.providerCount = 2;
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() ==
                ndn_service_framework::test::EnvironmentStatus::Ready);
  if (!environment.user().getControllerVersion(environment.profile().serviceName))
    installSignedFixtureStatus(environment);
  environment.enableProductionIngressForTest();

  auto& producerFace = environment.providerFace(0);
  auto& consumerFace = environment.providerFace(1);
  auto& producer = environment.provider(0);
  auto& consumer = environment.provider(1);

  auto forwardInterest = consumerFace.onSendInterest.connect(
      [&] (const ndn::Interest& interest) { producerFace.receive(interest); });
  auto forwardData = producerFace.onSendData.connect(
      [&] (const ndn::Data& data) { consumerFace.receive(data); });

  ServiceProvider::CollaborationAssignment assignment;
  assignment.role = "S0R0";
  assignment.service = profile.serviceName;
  // A transport-only Context has explicit fixture-owned, bounded authority.
  assignment.workDeadline = std::chrono::steady_clock::now() + 90s;
  assignment.workCurrent = [] { return true; };
  const ndn::Name requestId("/request/exact-tensor-data");
  ServiceProvider::CollaborationContext producerContext(
      producer, profile.userIdentity, requestId, RequestMessage(), assignment);
  ServiceProvider::CollaborationContext consumerContext(
      consumer, profile.userIdentity, requestId, RequestMessage(), assignment);

  ndn::Name manifestName(producer.getName());
  manifestName.append("NDNSF-DI").append("TENSOR").append("v1")
      .append("REQUESTER").append("746573742d75736572")
      .append("REQ").append("726571756573742d31")
      .append("ATTEMPT").appendNumber(1)
      .append("PLAN").append("7368613235363a706c616e")
      .append("GROUP").append("67726f75702d31")
      .append("EPOCH").appendNumber(3)
      .append("OP").appendNumber(0)
      .append("ROUND").appendNumber(0)
      .append("SOURCE-ROLE").append("53305230")
      .append("RANK").append("30")
      .append("TENSOR").append("61637469766174696f6e")
      .append("7368613235363a74656e736f72")
      .append("MICROBATCH").appendNumber(0)
      .append("MANIFEST");
  const ndn::Buffer manifestWire{'m', 'a', 'n', 'i', 'f', 'e', 's', 't'};
  BOOST_REQUIRE(producerContext.publishSignedExactData(
      "epoch/group-1", {{manifestName, manifestWire}}, 60000));

  std::size_t exactInterestCount = 0;
  bool everyInterestWasExact = true;
  auto observeInterests = consumerFace.onSendInterest.connect(
      [&] (const ndn::Interest& interest) {
        if (interest.getName() == manifestName) {
          ++exactInterestCount;
          everyInterestWasExact = everyInterestWasExact &&
                                  !interest.getCanBePrefix();
        }
      });

  struct ExactFetchObservation
  {
    ndn::Face* face = nullptr;
    std::shared_ptr<NativeWorkStatistics> statistics = makeNativeWorkStatistics();
    std::vector<std::string> phases;
    bool allOnFace = true;
    std::size_t deferredCallbacks = 0;
  };
  auto observation = std::make_shared<ExactFetchObservation>();
  observation->face = &consumerFace;
  CollaborationTransferMetrics transferMetrics;
  transferMetrics.localWorkObserver.owner = observation;
  transferMetrics.localWorkObserver.observe =
      [] (const std::shared_ptr<void>& owner,
          std::string_view phase,
          CollaborationLocalWorkObserver::Operation operation,
          void* operationContext) {
        auto state = std::static_pointer_cast<ExactFetchObservation>(owner);
        state->allOnFace = state->allOnFace &&
          state->face->getIoContext().get_executor().running_in_this_thread();
        state->phases.emplace_back(phase);
        NativeWorkScope work(state->statistics, phase, NativeWorkKind::LOCAL);
        operation(operationContext);
      };
  transferMetrics.localWorkObserver.addCount =
      [] (const std::shared_ptr<void>& owner,
          std::string_view name,
          std::uint64_t value) {
        auto state = std::static_pointer_cast<ExactFetchObservation>(owner);
        // The observer reports several named counters through one hook, so summing them all
        // would make this field a total rather than a deferred-callback count. Only the
        // deferred-validation counter belongs here; the rest still reach the statistics.
        if (name == "core.exact-data.deferred-validation-callbacks")
          state->deferredCallbacks += value;
        state->statistics->addCount(name, value);
      };
  const auto localWorkObserver = transferMetrics.localWorkObserver;
  auto fetched = std::async(std::launch::async, [&] {
    return consumerContext.fetchSignedExactData(
        "epoch/group-1", manifestName, producer.getName(), 1000, {},
        &transferMetrics);
  });
  environment.pumpUntil([&] {
    return fetched.wait_for(0ms) == std::future_status::ready;
  });
  const auto result = fetched.get();
  BOOST_REQUIRE(result);
  BOOST_CHECK(!transferMetrics.localWorkObserver.owner);
  BOOST_CHECK_EQUAL_COLLECTIONS(result->begin(), result->end(),
                                manifestWire.begin(), manifestWire.end());
  BOOST_CHECK_EQUAL(exactInterestCount, 1U);
  BOOST_CHECK(everyInterestWasExact);
  BOOST_CHECK_LE(observation->deferredCallbacks, 1U);
  BOOST_CHECK(observation->allOnFace);
  BOOST_REQUIRE_EQUAL(observation->phases.size(), 3U);
  BOOST_CHECK(std::find(observation->phases.begin(), observation->phases.end(),
                        "core-exact-data-admission") != observation->phases.end());
  BOOST_CHECK(std::find(observation->phases.begin(), observation->phases.end(),
                        "core-exact-data-validator-call") != observation->phases.end());
  BOOST_CHECK(std::find(observation->phases.begin(), observation->phases.end(),
                        "core-exact-data-slot-finalize") != observation->phases.end());
  const auto observationSnapshot = observation->statistics->snapshot();
  BOOST_CHECK(observationSnapshot.complete);
  BOOST_CHECK_EQUAL(observationSnapshot.activeSpans, 0U);
  BOOST_CHECK_EQUAL(observationSnapshot.droppedSpans, 0U);
  if (observation->deferredCallbacks != 0) {
    BOOST_REQUIRE(observationSnapshot.counts.count(
        "core.exact-data.deferred-validation-callbacks") > 0);
    BOOST_CHECK_EQUAL(observationSnapshot.counts.at(
        "core.exact-data.deferred-validation-callbacks"),
        observation->deferredCallbacks);
  }
  BOOST_REQUIRE(observationSnapshot.phases.count(
      "core-exact-data-admission") > 0);
  BOOST_CHECK_EQUAL(observationSnapshot.phases.at(
      "core-exact-data-admission").calls, 1U);
  BOOST_REQUIRE(observationSnapshot.phases.count(
      "core-exact-data-validator-call") > 0);
  BOOST_CHECK_EQUAL(observationSnapshot.phases.at(
      "core-exact-data-validator-call").calls, 1U);
  BOOST_REQUIRE(observationSnapshot.phases.count(
      "core-exact-data-slot-finalize") > 0);
  BOOST_CHECK_EQUAL(observationSnapshot.phases.at(
      "core-exact-data-slot-finalize").calls, 1U);

  ndn::time::milliseconds readinessLifetime{0};
  auto observeReadinessLifetime = consumerFace.onSendInterest.connect(
      [&] (const ndn::Interest& interest) {
        if (interest.getName() == manifestName) {
          readinessLifetime = interest.getInterestLifetime();
        }
      });
  auto readyFetch = std::async(std::launch::async, [&] {
    return consumerContext.fetchSignedExactData(
        "epoch/group-1", manifestName, producer.getName(), 1000, {}, nullptr, {},
        ServiceProvider::ExactDataFetchPhase::AwaitPublication);
  });
  environment.pumpUntil([&] {
    return readyFetch.wait_for(0ms) == std::future_status::ready;
  });
  const auto readyResult = readyFetch.get();
  BOOST_REQUIRE(readyResult);
  BOOST_CHECK_EQUAL_COLLECTIONS(readyResult->begin(), readyResult->end(),
                                manifestWire.begin(), manifestWire.end());
  BOOST_CHECK_GT(readinessLifetime.count(), 500);
  BOOST_CHECK_LE(readinessLifetime.count(), 1000);

  ndn::Name missingName = manifestName.getPrefix(-1);
  missingName.append("SEG").appendSegment(77);
  std::vector<ndn::Name> retryNames;
  auto observeRetries = consumerFace.onSendInterest.connect(
      [&] (const ndn::Interest& interest) {
        if (interest.getName() == missingName) {
          retryNames.push_back(interest.getName());
        }
      });
  CollaborationTransferMetrics failedTransferMetrics;
  failedTransferMetrics.localWorkObserver = localWorkObserver;
  auto missing = std::async(std::launch::async, [&] {
    return consumerContext.fetchSignedExactData(
        "epoch/group-1", missingName, producer.getName(), 650, {},
        &failedTransferMetrics);
  });
  environment.pumpUntil([&] {
    return missing.wait_for(0ms) == std::future_status::ready;
  });
  BOOST_CHECK(!missing.get());
  BOOST_CHECK(!failedTransferMetrics.localWorkObserver.owner);
  BOOST_REQUIRE_GE(retryNames.size(), 2U);
  BOOST_CHECK(std::all_of(retryNames.begin(), retryNames.end(),
                          [&] (const ndn::Name& name) {
                            return name == missingName;
                          }));

  retryNames.clear();
  ndn::time::milliseconds firstReadinessLifetime{0};
  auto observeReadinessRetries = consumerFace.onSendInterest.connect(
      [&] (const ndn::Interest& interest) {
        if (interest.getName() == missingName && firstReadinessLifetime.count() == 0) {
          firstReadinessLifetime = interest.getInterestLifetime();
        }
      });
  auto awaitingMissing = std::async(std::launch::async, [&] {
    return consumerContext.fetchSignedExactData(
        "epoch/group-1", missingName, producer.getName(), 650, {}, nullptr, {},
        ServiceProvider::ExactDataFetchPhase::AwaitPublication);
  });
  environment.pumpUntil([&] {
    return awaitingMissing.wait_for(0ms) == std::future_status::ready;
  });
  BOOST_CHECK(!awaitingMissing.get());
  BOOST_CHECK_GT(firstReadinessLifetime.count(), 500);
  BOOST_CHECK_LE(firstReadinessLifetime.count(), 650);
  BOOST_REQUIRE_GE(retryNames.size(), 2U);
  BOOST_CHECK(std::all_of(retryNames.begin(), retryNames.end(),
                          [&] (const ndn::Name& name) { return name == missingName; }));

  // A Nack arriving while the publication renewal is queued must not
  // subsequently replace that renewal with a second stale retry.
  ndn::Name racingName = manifestName.getPrefix(-1);
  racingName.append("SEG").appendSegment(79);
  std::size_t racingInterests = 0;
  bool racingNackDelivered = false;
  auto injectRenewalNack = consumerFace.onSendInterest.connect(
      [&] (const ndn::Interest& interest) {
        if (interest.getName() != racingName || ++racingInterests != 1) {
          return;
        }
        // Hold the single Face owner until renewal is due. The first pending
        // Interest cannot be replaced while this send handler is running, so
        // this Nack targets the live first attempt, not an already removed one.
        // Renewal and Nack recovery then both precede their five-ms adapters.
        std::this_thread::sleep_for(501ms);
        ndn::lp::Nack nack(interest);
        nack.setReason(ndn::lp::NackReason::CONGESTION);
        consumerFace.receive(nack);
        racingNackDelivered = true;
      });
  auto racingFetch = std::async(std::launch::async, [&] {
    return consumerContext.fetchSignedExactData(
        "epoch/group-1", racingName, producer.getName(), 650, {}, nullptr, {},
        ServiceProvider::ExactDataFetchPhase::AwaitPublication);
  });
  environment.pumpUntil([&] {
    return racingFetch.wait_for(0ms) == std::future_status::ready;
  });
  BOOST_CHECK(!racingFetch.get());
  BOOST_CHECK(racingNackDelivered);
  BOOST_CHECK_EQUAL(racingInterests, 2U);

  ndn::Name wrongSignerName = manifestName.getPrefix(-1);
  wrongSignerName.append("SEG").appendSegment(78);
  std::size_t wrongSignerInterests = 0;
  auto injectWrongSigner = consumerFace.onSendInterest.connect(
      [&] (const ndn::Interest& interest) {
        if (interest.getName() != wrongSignerName) {
          return;
        }
        ++wrongSignerInterests;
        auto data = std::make_shared<ndn::Data>(wrongSignerName);
        data->setFreshnessPeriod(ndn::time::milliseconds(1000));
        data->setContent(ndn::Buffer{'w', 'r', 'o', 'n', 'g'});
        environment.keyChain().sign(
            *data, ndn::security::signingByIdentity(consumer.getName()));
        boost::asio::post(consumerFace.getIoContext(),
                          [&consumerFace, data] { consumerFace.receive(*data); });
      });
  auto wrongSigner = std::async(std::launch::async, [&] {
    return consumerContext.fetchSignedExactData(
        "epoch/group-1", wrongSignerName, producer.getName(), 500);
  });
  environment.pumpUntil([&] {
    return wrongSigner.wait_for(0ms) == std::future_status::ready;
  });
  BOOST_CHECK(!wrongSigner.get());
  BOOST_CHECK_EQUAL(wrongSignerInterests, 1U);

  auto awaitingWrongSigner = std::async(std::launch::async, [&] {
    return consumerContext.fetchSignedExactData(
        "epoch/group-1", wrongSignerName, producer.getName(), 650, {}, nullptr, {},
        ServiceProvider::ExactDataFetchPhase::AwaitPublication);
  });
  environment.pumpUntil([&] {
    return awaitingWrongSigner.wait_for(0ms) == std::future_status::ready;
  });
  BOOST_CHECK(!awaitingWrongSigner.get());
  BOOST_CHECK_EQUAL(wrongSignerInterests, 2U);

  ndn::Name cancelledName = manifestName.getPrefix(-1);
  cancelledName.append("SEG").appendSegment(79);
  std::atomic<bool> cancelFetch{false};
  std::size_t cancelledInterests = 0;
  auto cancelOnFirstInterest = consumerFace.onSendInterest.connect(
      [&] (const ndn::Interest& interest) {
        if (interest.getName() == cancelledName) {
          ++cancelledInterests;
          cancelFetch = true;
        }
      });
  const auto cancelStarted = std::chrono::steady_clock::now();
  auto cancelled = std::async(std::launch::async, [&] {
    return consumerContext.fetchSignedExactData(
        "epoch/group-1", cancelledName, producer.getName(), 1000,
        [&] { return cancelFetch.load(); });
  });
  environment.pumpUntil([&] {
    return cancelled.wait_for(0ms) == std::future_status::ready;
  });
  const auto cancelElapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - cancelStarted);
  BOOST_CHECK(!cancelled.get());
  BOOST_CHECK_EQUAL(cancelledInterests, 1U);
  BOOST_CHECK_LT(cancelElapsed.count(), 500);

  cancelFetch = false;
  const auto awaitingCancelStarted = std::chrono::steady_clock::now();
  auto awaitingCancelled = std::async(std::launch::async, [&] {
    return consumerContext.fetchSignedExactData(
        "epoch/group-1", cancelledName, producer.getName(), 1000,
        [&] { return cancelFetch.load(); }, nullptr, {},
        ServiceProvider::ExactDataFetchPhase::AwaitPublication);
  });
  environment.pumpUntil([&] {
    return awaitingCancelled.wait_for(0ms) == std::future_status::ready;
  });
  BOOST_CHECK(!awaitingCancelled.get());
  BOOST_CHECK_EQUAL(cancelledInterests, 2U);
  BOOST_CHECK_LT(std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - awaitingCancelStarted).count(), 500);

  bool invalidPhaseReported = false;
  const auto invalidPhaseResult = consumerContext.fetchSignedExactData(
      "epoch/group-1", manifestName, producer.getName(), 1000, {}, nullptr,
      [&](std::exception_ptr error) { invalidPhaseReported = static_cast<bool>(error); },
      static_cast<ServiceProvider::ExactDataFetchPhase>(-1));
  BOOST_CHECK(!invalidPhaseResult);
  BOOST_CHECK(invalidPhaseReported);
  BOOST_CHECK_EQUAL(exactInterestCount, 2U);

  // All names must be pending before any object is produced. Reverse
  // publication order independently checks input-order reconstruction.
  std::vector<ndn::Name> batchNames;
  std::vector<std::pair<ndn::Name, ndn::Buffer>> batchObjects;
  for (std::size_t index = 0; index < 13; ++index) {
    auto name = manifestName.getPrefix(-1);
    name.append("SEG").appendSegment(1000 + index);
    batchNames.push_back(name);
    batchObjects.emplace_back(name, ndn::Buffer{'b', static_cast<std::uint8_t>(index)});
  }
  std::vector<ndn::Name> batchObserved;
  bool batchSelectorsExact = true;
  const auto faceOwner = std::this_thread::get_id();
  bool batchOneFaceOwner = true;
  auto observeBatch = consumerFace.onSendInterest.connect(
      [&] (const ndn::Interest& interest) {
        if (std::find(batchNames.begin(), batchNames.end(), interest.getName()) ==
            batchNames.end()) return;
        batchObserved.push_back(interest.getName());
        batchSelectorsExact = batchSelectorsExact && !interest.getCanBePrefix() &&
                              interest.getMustBeFresh();
        batchOneFaceOwner = batchOneFaceOwner && std::this_thread::get_id() == faceOwner;
      });
  std::atomic<bool> batchDispatched{false};
  std::atomic<bool> batchDispatchFailed{false};
  CollaborationTransferMetrics batchMetrics;
  auto batchFetch = std::async(std::launch::async, [&] {
    return consumerContext.fetchSignedExactDataBatch(
        "epoch/group-1", batchNames, producer.getName(), 1000, {}, &batchMetrics,
        [&](std::exception_ptr error) {
          batchDispatchFailed.store(static_cast<bool>(error));
          batchDispatched.store(true);
        }, ServiceProvider::ExactDataFetchPhase::AwaitPublication);
  });
  environment.pumpUntil([&] {
    return batchDispatched.load() || batchFetch.wait_for(0ms) == std::future_status::ready;
  });
  // Do not throw while a worker still borrows the environment: finish/drain
  // the batch before assertions that may abort the fixture.
  const auto beforePublication = batchObserved;
  const bool waitingForProduction = batchFetch.wait_for(0ms) != std::future_status::ready;
  std::reverse(batchObjects.begin(), batchObjects.end());
  const bool batchPublished = producerContext.publishSignedExactData(
      "epoch/group-1", batchObjects, 60000);
  environment.pumpUntil([&] { return batchFetch.wait_for(0ms) == std::future_status::ready; });
  const auto batchResult = batchFetch.get();
  BOOST_CHECK(batchPublished);
  BOOST_CHECK(batchDispatched.load());
  BOOST_CHECK(!batchDispatchFailed.load());
  BOOST_CHECK(waitingForProduction);
  BOOST_CHECK_EQUAL(beforePublication.size(), 13U);
  BOOST_CHECK_EQUAL_COLLECTIONS(beforePublication.begin(), beforePublication.end(),
                                batchNames.begin(), batchNames.end());
  BOOST_CHECK(batchSelectorsExact);
  BOOST_CHECK(batchOneFaceOwner);
  BOOST_REQUIRE(batchResult);
  BOOST_REQUIRE_EQUAL(batchResult->size(), 13U);
  for (std::size_t index = 0; index < 13; ++index) {
    const ndn::Buffer expected{'b', static_cast<std::uint8_t>(index)};
    BOOST_CHECK_EQUAL_COLLECTIONS((*batchResult)[index].begin(), (*batchResult)[index].end(),
                                  expected.begin(), expected.end());
  }
  BOOST_REQUIRE(batchMetrics.interestCount);
  BOOST_REQUIRE(batchMetrics.retryCount);
  BOOST_REQUIRE(batchMetrics.transportPayloadBytes);
  BOOST_REQUIRE(batchMetrics.wireBytes);
  BOOST_CHECK_EQUAL(*batchMetrics.interestCount, 13U);
  BOOST_CHECK_EQUAL(*batchMetrics.retryCount, 0U);
  BOOST_CHECK_EQUAL(*batchMetrics.transportPayloadBytes, 26U);
  BOOST_CHECK_GE(*batchMetrics.wireBytes, *batchMetrics.transportPayloadBytes);

  // Exercise the nonblocking entry directly on the Face owner: no waiting
  // worker exists for this batch, and publication follows all13 dispatches.
  std::vector<ndn::Name> asyncNames;
  std::vector<std::pair<ndn::Name, ndn::Buffer>> asyncObjects;
  for (std::size_t index = 0; index < 13; ++index) {
    auto name = manifestName.getPrefix(-1);
    name.append("SEG").appendSegment(2000 + index);
    asyncNames.push_back(name);
    asyncObjects.emplace_back(name, ndn::Buffer{'a', static_cast<std::uint8_t>(index)});
  }
  std::vector<ndn::Name> asyncObserved;
  auto observeAsync = consumerFace.onSendInterest.connect(
      [&](const ndn::Interest& interest) {
        if (std::find(asyncNames.begin(), asyncNames.end(), interest.getName()) !=
            asyncNames.end()) asyncObserved.push_back(interest.getName());
      });
  bool asyncDispatched = false;
  bool asyncDispatchError = false;
  unsigned validatedCallbacks = 0;
  auto asyncBatch = consumerContext.startSignedExactDataBatch(
      "epoch/group-1", asyncNames, producer.getName(), 1000, {},
      [&](std::exception_ptr error) {
        asyncDispatchError = static_cast<bool>(error);
        asyncDispatched = true;
      }, ServiceProvider::ExactDataFetchPhase::AwaitPublication,
      [&] { ++validatedCallbacks; return true; });
  const bool returnedBeforePump = !asyncDispatched;
  environment.pumpUntil([&] {
    return asyncDispatched || asyncBatch.wait_for(0ms) == std::future_status::ready;
  });
  const auto asyncBeforePublication = asyncObserved;
  const bool asyncWaiting = asyncBatch.wait_for(0ms) != std::future_status::ready;
  std::reverse(asyncObjects.begin(), asyncObjects.end());
  const bool asyncPublished = producerContext.publishSignedExactData(
      "epoch/group-1", asyncObjects, 60000);
  environment.pumpUntil([&] { return asyncBatch.wait_for(0ms) == std::future_status::ready; });
  const auto asyncResult = asyncBatch.get();
  BOOST_CHECK(returnedBeforePump);
  BOOST_CHECK(asyncDispatched);
  BOOST_CHECK(!asyncDispatchError);
  BOOST_CHECK(asyncWaiting);
  BOOST_CHECK(asyncPublished);
  BOOST_CHECK_EQUAL_COLLECTIONS(asyncBeforePublication.begin(), asyncBeforePublication.end(),
                                asyncNames.begin(), asyncNames.end());
  BOOST_REQUIRE(asyncResult);
  BOOST_REQUIRE_EQUAL(asyncResult->contents.size(), 13U);
  for (std::size_t index = 0; index < 13; ++index) {
    const ndn::Buffer expected{'a', static_cast<std::uint8_t>(index)};
    BOOST_CHECK_EQUAL_COLLECTIONS(asyncResult->contents[index].begin(), asyncResult->contents[index].end(),
                                  expected.begin(), expected.end());
  }
  BOOST_CHECK_EQUAL(validatedCallbacks, 13U);
  BOOST_REQUIRE(asyncResult->metrics.interestCount);
  BOOST_REQUIRE(asyncResult->metrics.retryCount);
  BOOST_CHECK_EQUAL(*asyncResult->metrics.interestCount, 13U);
  BOOST_CHECK_EQUAL(*asyncResult->metrics.retryCount, 0U);
  for (const bool throwFromCallback : {false, true}) {
    unsigned rejectedProgress = 0;
    auto rejected = consumerContext.startSignedExactDataBatch(
        "epoch/group-1", {asyncNames.front()}, producer.getName(), 650, {}, {},
        ServiceProvider::ExactDataFetchPhase::Published, [&]() -> bool {
          ++rejectedProgress;
          if (throwFromCallback) throw std::runtime_error("controlled progress failure");
          return false;
        });
    environment.pumpUntil([&] { return rejected.wait_for(0ms) == std::future_status::ready; });
    BOOST_CHECK(!rejected.get());
    BOOST_CHECK_EQUAL(rejectedProgress, 1U);
  }
  auto abandonedName = manifestName.getPrefix(-1);
  abandonedName.append("SEG").appendSegment(4000);
  unsigned abandonedReads = 0;
  unsigned abandonedErrors = 0;
  auto observeAbandoned = consumerFace.onSendInterest.connect(
      [&](const ndn::Interest& interest) {
        if (interest.getName() == abandonedName) ++abandonedReads;
      });
  {
    auto abandoned = consumerContext.startSignedExactDataBatch(
        "epoch/group-1", {abandonedName}, producer.getName(), 1000, {},
        [&](std::exception_ptr error) { if (error) ++abandonedErrors; },
        ServiceProvider::ExactDataFetchPhase::AwaitPublication);
  }
  bool abandonmentDrained = false;
  boost::asio::post(consumerFace.getIoContext(), [&] { abandonmentDrained = true; });
  environment.pumpUntil([&] { return abandonmentDrained; });
  BOOST_CHECK(abandonmentDrained);
  BOOST_CHECK_EQUAL(abandonedErrors, 1U);
  BOOST_CHECK_EQUAL(abandonedReads, 0U);

  const auto observedBeforeInvalid = batchObserved.size();
  unsigned rejectedBatches = 0;
  for (const auto& names : {std::vector<ndn::Name>{},
                            std::vector<ndn::Name>{batchNames.front(), batchNames.front()}}) {
    const auto invalid = consumerContext.fetchSignedExactDataBatch(
        "epoch/group-1", names, producer.getName(), 1000, {}, nullptr,
        [&](std::exception_ptr error) { if (error) ++rejectedBatches; },
        ServiceProvider::ExactDataFetchPhase::Published);
    BOOST_CHECK(!invalid);
  }
  BOOST_CHECK_EQUAL(rejectedBatches, 2U);
  BOOST_CHECK_EQUAL(batchObserved.size(), observedBeforeInvalid);

  auto missingBatchName = manifestName.getPrefix(-1);
  missingBatchName.append("SEG").appendSegment(1500);
  auto partialBatch = std::async(std::launch::async, [&] {
    return consumerContext.fetchSignedExactDataBatch(
        "epoch/group-1", {batchNames.front(), missingBatchName}, producer.getName(),
        200, {}, nullptr, {}, ServiceProvider::ExactDataFetchPhase::Published);
  });
  environment.pumpUntil([&] { return partialBatch.wait_for(0ms) == std::future_status::ready; });
  BOOST_CHECK(!partialBatch.get());

  auto wrongSignerBatch = std::async(std::launch::async, [&] {
    return consumerContext.fetchSignedExactDataBatch(
        "epoch/group-1", {batchNames.front(), wrongSignerName}, producer.getName(),
        650, {}, nullptr, {}, ServiceProvider::ExactDataFetchPhase::Published);
  });
  environment.pumpUntil([&] { return wrongSignerBatch.wait_for(0ms) == std::future_status::ready; });
  BOOST_CHECK(!wrongSignerBatch.get());

  cancelFetch = false;
  const auto cancelBatchStarted = std::chrono::steady_clock::now();
  auto cancelledBatch = std::async(std::launch::async, [&] {
    return consumerContext.fetchSignedExactDataBatch(
        "epoch/group-1", {batchNames.front(), cancelledName}, producer.getName(),
        1000, [&] { return cancelFetch.load(); }, nullptr, {},
        ServiceProvider::ExactDataFetchPhase::AwaitPublication);
  });
  environment.pumpUntil([&] { return cancelledBatch.wait_for(0ms) == std::future_status::ready; });
  BOOST_CHECK(!cancelledBatch.get());
  BOOST_CHECK_LT(std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - cancelBatchStarted).count(), 500);
}

BOOST_AUTO_TEST_CASE(V3DependencyIoPublishesManifestThenReconstructsExactSegments)
{
  // The large case lasts over the250ms idle window with authenticated
  // segment progress every50ms, and needs20 segments without a16 limit.
  for (const bool largeObject : {false, true}) {
    ndn_service_framework::test::BootstrapProfile profile;
    profile.providerCount = 2;
    ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
    environment.bootstrap();
    BOOST_REQUIRE(environment.status() ==
                  ndn_service_framework::test::EnvironmentStatus::Ready);
    if (!environment.user().getControllerVersion(environment.profile().serviceName))
      installSignedFixtureStatus(environment);
    environment.enableProductionIngressForTest();

    auto& producerFace = environment.providerFace(0);
    auto& consumerFace = environment.providerFace(1);
    auto& producer = environment.provider(0);
    auto& consumer = environment.provider(1);
    auto forwardInterest = consumerFace.onSendInterest.connect(
        [&] (const ndn::Interest& interest) { producerFace.receive(interest); });
    ndn::Scheduler delayedData(consumerFace.getIoContext());
    auto forwardData = producerFace.onSendData.connect(
        [&] (const ndn::Data& data) {
          if (largeObject && !data.getName().empty() && data.getName()[-1].isSegment()) {
            delayedData.schedule(ndn::time::milliseconds(
              50 * data.getName()[-1].toSegment()), [&, data] { consumerFace.receive(data); });
          }
          else {
            consumerFace.receive(data);
          }
        });

    const auto sha = [] (char value) {
      return std::string("sha256:") + std::string(64, value);
    };
    const ndn::Name requestId("/request/v3-exact-dependency");
    const std::string planDigest = sha('1');
    const std::string groupId = "group-v3-exact";
    const std::string sourceLayout = sha('2');
    const std::string targetLayout = sha('3');
    const std::string tensorDigest = sha('4');

    GroupOperationV1 operation;
    operation.operationIndex = 7;
    operation.kind = "PIPELINE_TRANSFER";
    operation.producerRanks = {"0"};
    operation.consumerRanks = {"1"};
    operation.tensorLayoutDigest = sourceLayout;
    operation.maxBytes = 256;
    operation.maxSegments = largeObject ? 32 : 8;

    auto producerCoordinator =
        std::make_shared<ProviderGroupCoordinator>(makeD2bCoordinatorOptions());
    const auto capability = producerCoordinator->createCapability(
        requestId.toUri(), "attempt-1", planDigest, groupId, 3,
        {{producer.getName().toUri(), 0, "offer-producer",
          producer.getName().toUri()},
         {consumer.getName().toUri(), 1, "offer-consumer",
          consumer.getName().toUri()}},
        {operation}, largeObject ? 256 * 1024 : 1024, largeObject ? 250 : 1000, 5000);
    auto consumerCoordinator =
        std::make_shared<ProviderGroupCoordinator>(makeD2bCoordinatorOptions());
    consumerCoordinator->installCapability(
        capability,
        producerCoordinator->epochKeyForProvider(producer.getName().toUri()),
        true);

    NativeTensorEndpointV3 endpoint;
    endpoint.producerNamespace = producer.getName().toUri();
    endpoint.requester = profile.userIdentity.toUri();
    endpoint.requestId = requestId.toUri();
    endpoint.attempt = 1;
    endpoint.planDigest = planDigest;
    endpoint.groupId = groupId;
    endpoint.groupEpoch = "3";
    endpoint.operation = operation.kind;
    endpoint.round = operation.operationIndex;
    endpoint.sourceKind = "ROLE";
    endpoint.producerRole = "S0R0";
    endpoint.producerRank = 0;
    endpoint.consumerRole = "S1R0";
    endpoint.consumerRoles = {"S1R0"};
    endpoint.tensorId = "hidden";
    endpoint.tensorDigest = tensorDigest;
    endpoint.layoutDigest = sourceLayout;
    endpoint.targetLayoutDigest = targetLayout;
    endpoint.microbatch = 0;
    endpoint.segmentCount = operation.maxSegments;
    endpoint.manifestDigest = sha('5');
    endpoint.securityProfile = "NDNSF_DATA_V1";
    endpoint.noProgressDeadlineMs = capability.noProgressMs;
    endpoint.hardDeadlineMs = capability.hardDeadlineMs;
    {
      auto identity = nativeEndpointJson(endpoint);
      identity.erase("endpoint_digest"); identity.erase("consumer_role");
      endpoint.endpointDigest = nativePlanningDigest(nativeCanonicalJson(identity));
    }

    DependencyEdge edge;
    edge.scope = groupId;
    edge.producerRole = endpoint.producerRole;
    edge.consumerRole = endpoint.consumerRole;
    edge.consumerRoles = endpoint.consumerRoles;
    edge.plannedDataName = tensorObjectNamePrefix(endpoint);
    edge.tensors = {endpoint.tensorId};
    edge.requestId = endpoint.requestId;
    edge.attemptEpoch = endpoint.attempt;
    edge.useNdnsfDataV1 = true;
    edge.collectiveOperationIndex = operation.operationIndex;
    edge.collectiveProducerRank = "0";
    edge.collectiveSourceLayoutDigest = sourceLayout;
    edge.collectiveTargetLayoutDigest = targetLayout;
    edge.collectiveTensorDigest = tensorDigest;
    edge.transportScope = groupId;
    edge.producerProvider = producer.getName().toUri();
    edge.declaredByV3 = true;
    edge.manifestDataName = tensorObjectManifestName(endpoint);
    edge.maxSegments = endpoint.segmentCount;
    edge.endpointDigest = endpoint.endpointDigest;
    edge.executionObjectDigest = computeTensorExecutionObjectDigest(endpoint);
    edge.namingOperationStride = endpoint.namingOperationStride;
    edge.planDigest = planDigest;
    edge.manifestContractDigest = endpoint.manifestDigest;
    edge.tensorDigest = tensorDigest;
    edge.layoutDigest = sourceLayout;
    edge.securityProfile = endpoint.securityProfile;
    edge.operationKind = operation.kind;
    edge.round = operation.operationIndex;
    edge.microbatch = 0;
    edge.noProgressDeadlineMs = capability.noProgressMs;
    edge.hardDeadlineMs = capability.hardDeadlineMs;

    ServiceProvider::CollaborationAssignment producerAssignment;
    producerAssignment.role = endpoint.producerRole;
    producerAssignment.service = profile.serviceName;
    // A transport-only Context has explicit fixture-owned, bounded authority.
    producerAssignment.workDeadline = std::chrono::steady_clock::now() + 90s;
    producerAssignment.workCurrent = [] { return true; };
    ServiceProvider::CollaborationAssignment consumerAssignment;
    consumerAssignment.role = endpoint.consumerRole;
    consumerAssignment.service = profile.serviceName;
    consumerAssignment.workDeadline = producerAssignment.workDeadline;
    consumerAssignment.workCurrent = [] { return true; };
    ServiceProvider::CollaborationContext producerContext(
        producer, profile.userIdentity, requestId, RequestMessage(),
        producerAssignment);
    ServiceProvider::CollaborationContext consumerContext(
        consumer, profile.userIdentity, requestId, RequestMessage(),
        consumerAssignment);

    TensorBundle original{"hidden", {}, 0, 0};
    original.payload.resize(largeObject ? 140 : 19);
    for (std::size_t index = 0; index < original.payload.size(); ++index) {
      original.payload[index] = static_cast<std::uint8_t>(index);
    }
    NdnsfCollaborationDependencyIo producerIo(
        producerContext, largeObject ? 3000 : 1500, 7, 60000, producerCoordinator);
    NdnsfCollaborationDependencyIo consumerIo(
        consumerContext, largeObject ? 3000 : 1500, 7, 60000, consumerCoordinator);
    BOOST_REQUIRE_NO_THROW(producerIo.publishOutput("session-v3", edge, original));

    auto fetched = consumerIo.prefetchInput("session-v3", edge);
    environment.pumpUntil([&] {
      return fetched.wait_for(0ms) == std::future_status::ready;
    });
    std::optional<TensorBundle> reconstructed;
    BOOST_REQUIRE_NO_THROW(reconstructed = fetched.get());
    BOOST_REQUIRE(reconstructed);
    BOOST_CHECK_EQUAL_COLLECTIONS(
        reconstructed->payload.begin(), reconstructed->payload.end(),
        original.payload.begin(), original.payload.end());
    BOOST_CHECK_EQUAL(reconstructed->expectedSegments, largeObject ? 20U : 3U);
    BOOST_CHECK_EQUAL(reconstructed->expectedBytes, original.payload.size());
  }
}

BOOST_AUTO_TEST_CASE(V3DependencyIoWaitsForInitialProducerReadiness)
{
  ndn_service_framework::test::BootstrapProfile profile;
  profile.providerCount = 2;
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() ==
                ndn_service_framework::test::EnvironmentStatus::Ready);
  if (!environment.user().getControllerVersion(environment.profile().serviceName))
    installSignedFixtureStatus(environment);
  environment.enableProductionIngressForTest();

  auto& producerFace = environment.providerFace(0);
  auto& consumerFace = environment.providerFace(1);
  auto& producer = environment.provider(0);
  auto& consumer = environment.provider(1);
  auto forwardInterest = consumerFace.onSendInterest.connect(
      [&] (const ndn::Interest& interest) { producerFace.receive(interest); });
  auto forwardData = producerFace.onSendData.connect(
      [&] (const ndn::Data& data) { consumerFace.receive(data); });

  const auto sha = [] (char value) {
    return std::string("sha256:") + std::string(64, value);
  };
  const ndn::Name requestId("/request/v3-readiness-wait");
  const std::string planDigest = sha('1');
  const std::string groupId = "group-v3-readiness";
  const std::string sourceLayout = sha('2');
  const std::string targetLayout = sha('3');
  const std::string tensorDigest = sha('4');

  GroupOperationV1 operation;
  operation.operationIndex = 7;
  operation.kind = "PIPELINE_TRANSFER";
  operation.producerRanks = {"0"};
  operation.consumerRanks = {"1"};
  operation.tensorLayoutDigest = sourceLayout;
  operation.maxBytes = 256;
  operation.maxSegments = 8;

  auto producerCoordinator =
      std::make_shared<ProviderGroupCoordinator>(makeD2bCoordinatorOptions());
  const auto capability = producerCoordinator->createCapability(
      requestId.toUri(), "attempt-1", planDigest, groupId, 3,
      {{producer.getName().toUri(), 0, "offer-producer",
        producer.getName().toUri()},
       {consumer.getName().toUri(), 1, "offer-consumer",
        consumer.getName().toUri()}},
      {operation}, 1024, 100, 2000);
  auto consumerCoordinator =
      std::make_shared<ProviderGroupCoordinator>(makeD2bCoordinatorOptions());
  consumerCoordinator->installCapability(
      capability,
      producerCoordinator->epochKeyForProvider(producer.getName().toUri()),
      true);

  NativeTensorEndpointV3 endpoint;
  endpoint.producerNamespace = producer.getName().toUri();
  endpoint.requester = profile.userIdentity.toUri();
  endpoint.requestId = requestId.toUri();
  endpoint.attempt = 1;
  endpoint.planDigest = planDigest;
  endpoint.groupId = groupId;
  endpoint.groupEpoch = "3";
  endpoint.operation = operation.kind;
  endpoint.round = operation.operationIndex;
  endpoint.sourceKind = "ROLE";
  endpoint.producerRole = "S0R0";
  endpoint.producerRank = 0;
  endpoint.consumerRole = "S1R0";
  endpoint.consumerRoles = {"S1R0"};
  endpoint.tensorId = "hidden";
  endpoint.tensorDigest = tensorDigest;
  endpoint.layoutDigest = sourceLayout;
  endpoint.targetLayoutDigest = targetLayout;
  endpoint.microbatch = 0;
  endpoint.segmentCount = operation.maxSegments;
  endpoint.manifestDigest = sha('5');
  endpoint.securityProfile = "NDNSF_DATA_V1";
  endpoint.noProgressDeadlineMs = capability.noProgressMs;
  endpoint.hardDeadlineMs = capability.hardDeadlineMs;
  {
      auto identity = nativeEndpointJson(endpoint);
      identity.erase("endpoint_digest"); identity.erase("consumer_role");
      endpoint.endpointDigest = nativePlanningDigest(nativeCanonicalJson(identity));
    }

  DependencyEdge edge;
  edge.scope = groupId;
  edge.producerRole = endpoint.producerRole;
  edge.consumerRole = endpoint.consumerRole;
  edge.consumerRoles = endpoint.consumerRoles;
  edge.plannedDataName = tensorObjectNamePrefix(endpoint);
  edge.tensors = {endpoint.tensorId};
  edge.requestId = endpoint.requestId;
  edge.attemptEpoch = endpoint.attempt;
  edge.useNdnsfDataV1 = true;
  edge.collectiveOperationIndex = operation.operationIndex;
  edge.collectiveProducerRank = "0";
  edge.collectiveSourceLayoutDigest = sourceLayout;
  edge.collectiveTargetLayoutDigest = targetLayout;
  edge.collectiveTensorDigest = tensorDigest;
  edge.transportScope = groupId;
  edge.producerProvider = producer.getName().toUri();
  edge.declaredByV3 = true;
  edge.manifestDataName = tensorObjectManifestName(endpoint);
  edge.maxSegments = endpoint.segmentCount;
  edge.endpointDigest = endpoint.endpointDigest;
    edge.executionObjectDigest = computeTensorExecutionObjectDigest(endpoint);
    edge.namingOperationStride = endpoint.namingOperationStride;
  edge.planDigest = planDigest;
  edge.manifestContractDigest = endpoint.manifestDigest;
  edge.tensorDigest = tensorDigest;
  edge.layoutDigest = sourceLayout;
  edge.securityProfile = endpoint.securityProfile;
  edge.operationKind = operation.kind;
  edge.round = operation.operationIndex;
  edge.microbatch = 0;
  edge.noProgressDeadlineMs = capability.noProgressMs;
  edge.hardDeadlineMs = capability.hardDeadlineMs;

  ServiceProvider::CollaborationAssignment producerAssignment;
  producerAssignment.role = endpoint.producerRole;
  producerAssignment.service = profile.serviceName;
  // A transport-only Context has explicit fixture-owned, bounded authority.
  producerAssignment.workDeadline = std::chrono::steady_clock::now() + 90s;
  producerAssignment.workCurrent = [] { return true; };
  ServiceProvider::CollaborationAssignment consumerAssignment;
  consumerAssignment.role = endpoint.consumerRole;
  consumerAssignment.service = profile.serviceName;
  consumerAssignment.workDeadline = producerAssignment.workDeadline;
  consumerAssignment.workCurrent = [] { return true; };
  ServiceProvider::CollaborationContext producerContext(
      producer, profile.userIdentity, requestId, RequestMessage(),
      producerAssignment);
  ServiceProvider::CollaborationContext consumerContext(
      consumer, profile.userIdentity, requestId, RequestMessage(),
      consumerAssignment);

  const TensorBundle original{
      "hidden", {0, 1, 2, 3, 4, 5, 6, 7, 8, 9,
                 10, 11, 12, 13, 14, 15, 16, 17, 18}, 0, 0};
  NdnsfCollaborationDependencyIo producerIo(
      producerContext, 2000, 7, 60000, producerCoordinator);
  NdnsfCollaborationDependencyIo consumerIo(
      consumerContext, 2000, 7, 60000, consumerCoordinator);

  auto fetched = consumerIo.prefetchInput("session-v3-readiness", edge);
  const auto publishAt = std::chrono::steady_clock::now() + 250ms;
  bool published = false;
  std::exception_ptr publicationError;
  environment.pumpUntil([&] {
    if (!published && std::chrono::steady_clock::now() >= publishAt) {
      try {
        producerIo.publishOutput("session-v3-readiness", edge, original);
      }
      catch (...) {
        publicationError = std::current_exception();
      }
      published = true;
    }
    return fetched.wait_for(0ms) == std::future_status::ready;
  });
  BOOST_REQUIRE(published);
  BOOST_REQUIRE(!publicationError);

  std::optional<TensorBundle> reconstructed;
  BOOST_REQUIRE_NO_THROW(reconstructed = fetched.get());
  BOOST_REQUIRE(reconstructed);
  BOOST_CHECK_EQUAL_COLLECTIONS(
      reconstructed->payload.begin(), reconstructed->payload.end(),
      original.payload.begin(), original.payload.end());
  BOOST_CHECK_EQUAL(reconstructed->expectedSegments, 3U);
  BOOST_CHECK_EQUAL(reconstructed->expectedBytes, original.payload.size());
}

BOOST_AUTO_TEST_CASE(AsyncDataflowRunsThreeStagePipelineAndRejectsMissingOutput)
{
  const DependencyEdge input{"input", "", "stage0", "/input", 1, 4};
  const DependencyEdge mid{"mid", "stage0", "stage1", "/mid", 1, 4};
  const DependencyEdge out{"out", "stage1", "stage2", "/out", 1, 4};
  const DependencyEdge result{"result", "stage2", "", "/result", 1, 4};
  const std::vector<RoleSpec> roles{
    RoleSpec{"stage0", {input}, {mid}},
    RoleSpec{"stage1", {mid}, {out}},
    RoleSpec{"stage2", {out}, {result}},
  };

  AsyncDataflowRuntime runtime(2);
  const auto resultData = runtime.run(
    "session-1", roles, {{"input", TensorBundle{"input", {1, 2, 3, 4}, 1, 4}}},
    [] (const RoleExecutionContext& context) {
      if (context.role == "stage0") {
        return std::map<std::string, TensorBundle>{
          {"mid", TensorBundle{"mid", {5, 6, 7, 8}, 1, 4}}};
      }
      if (context.role == "stage1") {
        return std::map<std::string, TensorBundle>{
          {"out", TensorBundle{"out", {9, 10, 11, 12}, 1, 4}}};
      }
      return std::map<std::string, TensorBundle>{
        {"result", TensorBundle{"result", {13, 14, 15, 16}, 1, 4}}};
    });
  BOOST_REQUIRE_EQUAL(resultData.roleTimings.size(), 3);
  BOOST_REQUIRE(resultData.outputsByScope.count("result") != 0);
  BOOST_CHECK_EQUAL(resultData.outputsByScope.at("result").payload.back(), 16);

  BOOST_CHECK_THROW(
    runtime.run("session-failure", roles,
                {{"input", TensorBundle{"input", {1}, 1, 1}}},
                [] (const RoleExecutionContext& context) {
                  if (context.role == "stage1") {
                    throw std::runtime_error("injected provider failure");
                  }
                  return std::map<std::string, TensorBundle>{
                    {context.role == "stage0" ? "mid" : "result",
                     TensorBundle{"failure", {1}, 1, 1}}};
                }),
    std::runtime_error);
}

BOOST_AUTO_TEST_CASE(DependencyWaitCoversCompletionCancellationAndDeadline)
{
  DependencyWaitScheduler scheduler(1, 4);
  std::promise<DependencyWaitResult> completedPromise;
  auto completedFuture = completedPromise.get_future();
  BOOST_CHECK_EQUAL(
    scheduler.submit("complete", std::chrono::steady_clock::now() + 1s,
                     [] (const DependencyWaitControl&) {
                       return DependencyWaitStatus::Completed;
                     },
                     [&] (const DependencyWaitResult& result) {
                       completedPromise.set_value(result);
                     }),
    DependencyWaitSubmitResult::Accepted);
  BOOST_REQUIRE(scheduler.waitForIdle(1s));
  BOOST_CHECK_EQUAL(completedFuture.get().status, DependencyWaitStatus::Completed);

  std::promise<DependencyWaitResult> cancelledPromise;
  auto cancelledFuture = cancelledPromise.get_future();
  BOOST_CHECK_EQUAL(
    scheduler.submit("cancel", std::chrono::steady_clock::now() + 1s,
                     [] (const DependencyWaitControl& control) {
                       while (!control.isCancelled()) {
                         std::this_thread::sleep_for(1ms);
                       }
                       return DependencyWaitStatus::Cancelled;
                     },
                     [&] (const DependencyWaitResult& result) {
                       cancelledPromise.set_value(result);
                     }),
    DependencyWaitSubmitResult::Accepted);
  std::this_thread::sleep_for(5ms);
  BOOST_CHECK(scheduler.cancel("cancel"));
  BOOST_REQUIRE(scheduler.waitForIdle(1s));
  BOOST_CHECK_EQUAL(cancelledFuture.get().status, DependencyWaitStatus::Cancelled);

  std::promise<DependencyWaitResult> deadlinePromise;
  auto deadlineFuture = deadlinePromise.get_future();
  BOOST_CHECK_EQUAL(
    scheduler.submit("deadline", std::chrono::steady_clock::now() + 5ms,
                     [] (const DependencyWaitControl& control) {
                       while (!control.deadlineExpired()) {
                         std::this_thread::sleep_for(1ms);
                       }
                       return DependencyWaitStatus::DeadlineExpired;
                     },
                     [&] (const DependencyWaitResult& result) {
                       deadlinePromise.set_value(result);
                     }),
    DependencyWaitSubmitResult::Accepted);
  BOOST_REQUIRE(scheduler.waitForIdle(1s));
  BOOST_CHECK_EQUAL(deadlineFuture.get().status, DependencyWaitStatus::DeadlineExpired);
}

BOOST_AUTO_TEST_CASE(ExecutionEvidenceRoundTripsAndRejectsSecrets)
{
  ExecutionEvidence evidence;
  evidence.providerName = "/provider/p0";
  evidence.providerBootId = "boot-1";
  evidence.evidenceEpoch = 1;
  evidence.runnerKind = RunnerKind::WiringOnly;
  evidence.realCompute = false;
  evidence.deviceKind = "cpu";
  evidence.runtimeVersion = "test-runtime";
  evidence.modelDigest = "sha256:" + std::string(64, 'a');
  evidence.planDigest = "sha256:" + std::string(64, 'b');
  evidence.artifactDigests = {{"stage0", "sha256:" + std::string(64, 'c')}};
  evidence.roles = {"stage0"};
  evidence.loadCompleted = true;
  evidence.warmupCompleted = true;
  evidence.createdAtMs = 1;
  const auto json = executionEvidenceToJson(evidence);
  const auto restored = executionEvidenceFromJson(json);
  BOOST_CHECK_EQUAL(restored.providerName, evidence.providerName);
  BOOST_CHECK_EQUAL(toString(restored.runnerKind), std::string("wiring-only"));
  BOOST_CHECK_EQUAL(restored.artifactDigests.at("stage0"),
                    evidence.artifactDigests.at("stage0"));
  BOOST_CHECK_THROW(executionEvidenceFromJson(json.substr(0, json.size() - 1) +
                                               ",\"token\":\"secret\"}"),
                    std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(PreconfiguredEnvironmentSeparatesBootstrapFromRequests)
{
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment;
  BOOST_CHECK(environment.status() == ndn_service_framework::test::EnvironmentStatus::New);
  BOOST_CHECK_THROW(environment.beginRequest("before-bootstrap"), std::logic_error);

  environment.bootstrap();
  BOOST_CHECK(environment.status() == ndn_service_framework::test::EnvironmentStatus::Ready);
  BOOST_REQUIRE(!environment.snapshot().digest.empty());
  BOOST_CHECK(!environment.user().getAllowedServices().empty());
  BOOST_CHECK(environment.provider().getCurrentPolicyEpoch() > 0);
  BOOST_CHECK_THROW(environment.bootstrap(), std::logic_error);

  auto scope = environment.beginRequest("request-ready-1");
  BOOST_CHECK(environment.status() == ndn_service_framework::test::EnvironmentStatus::RequestActive);
  BOOST_CHECK_EQUAL(scope.snapshotDigest, environment.snapshot().digest);
  BOOST_CHECK_THROW(environment.beginRequest("request-ready-2"), std::logic_error);
  BOOST_CHECK_THROW(environment.resetRequest(scope), std::logic_error);

  environment.markRequestPublished(scope);
  environment.updateRequestResidue(
      scope, ndn_service_framework::test::RequestResidue{1, 0, 0, 0, 0});
  BOOST_CHECK_THROW(environment.resetRequest(scope), std::logic_error);
  environment.updateRequestResidue(scope, {});
  environment.resetRequest(scope);
  BOOST_CHECK(environment.status() == ndn_service_framework::test::EnvironmentStatus::Ready);
  BOOST_CHECK(!scope.active);
}

BOOST_AUTO_TEST_CASE(PreconfiguredEnvironmentAppliesDeterministicPacketFaults)
{
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment;
  environment.bootstrap();

  auto publishData = [&] (const char* suffix) {
    ndn::Data data(ndn::Name("/ndnsf/spec170/fault").append(suffix));
    const std::string payload = suffix;
    data.setContent(payload);
    environment.keyChain().sign(data, ndn::security::signingWithSha256());
    environment.userFace().put(data);
    environment.userFace().processEvents(ndn::time::milliseconds(5));
    environment.providerFace().processEvents(ndn::time::milliseconds(5));
  };

  ndn_service_framework::test::FaultProfile dropFault;
  dropFault.dropPackets = true;
  auto dropped = environment.beginRequest("fault-drop", dropFault);
  environment.markRequestPublished(dropped);
  publishData("drop");
  BOOST_CHECK_GE(environment.bridgeStats().droppedPackets, 1);
  BOOST_CHECK_EQUAL(environment.bridgeStats().forwardedData, 0);
  BOOST_CHECK_EQUAL(environment.bridgeStats().firstDroppedName,
                    "/ndnsf/spec170/fault/drop");
  environment.resetRequest(dropped);

  ndn_service_framework::test::FaultProfile duplicateFault;
  duplicateFault.duplicatePackets = true;
  auto duplicated = environment.beginRequest("fault-duplicate", duplicateFault);
  environment.markRequestPublished(duplicated);
  publishData("duplicate");
  BOOST_CHECK_EQUAL(environment.bridgeStats().duplicatedPackets, 1);
  BOOST_CHECK_EQUAL(environment.bridgeStats().forwardedData, 2);
  environment.resetRequest(duplicated);

  ndn_service_framework::test::FaultProfile reorderFault;
  reorderFault.reorderPackets = true;
  auto reordered = environment.beginRequest("fault-reorder", reorderFault);
  environment.markRequestPublished(reordered);
  publishData("first");
  BOOST_CHECK_EQUAL(environment.bridgeStats().reorderedPackets, 0);
  BOOST_CHECK_EQUAL(environment.bridgeStats().firstPendingName,
                    "/ndnsf/spec170/fault/first");
  publishData("second");
  BOOST_CHECK_EQUAL(environment.bridgeStats().reorderedPackets, 1);
  BOOST_CHECK_EQUAL(environment.bridgeStats().forwardedData, 2);
  environment.resetRequest(reordered);
}

BOOST_AUTO_TEST_CASE(PreconfiguredEnvironmentBootstrapsThreeProviders)
{
  ndn_service_framework::test::BootstrapProfile profile;
  profile.providerCount = 3;
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();

  BOOST_CHECK_EQUAL(environment.providerCount(), 3);
  BOOST_CHECK(environment.provider(0).getCurrentPolicyEpoch() > 0);
  BOOST_CHECK(environment.provider(1).getCurrentPolicyEpoch() > 0);
  BOOST_CHECK(environment.provider(2).getCurrentPolicyEpoch() > 0);
  BOOST_CHECK(environment.provider(0).getName() != environment.provider(1).getName());
  BOOST_CHECK(environment.provider(1).getName() != environment.provider(2).getName());
  BOOST_CHECK(!environment.user().getAllowedServices().empty());
  BOOST_CHECK_THROW(environment.providerFace(3), std::out_of_range);
  BOOST_CHECK_THROW(environment.providerPubSub(3), std::out_of_range);

  auto scope = environment.beginRequest("three-provider-ready");
  environment.markRequestPublished(scope);
  environment.resetRequest(scope);
}

BOOST_AUTO_TEST_CASE(Spec175UnaryYoloI14CompletesWithoutStreamState)
{
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment;
  environment.bootstrap();
  auto scope = environment.beginRequest("fixture-request-1");

  const auto serviceName = environment.profile().serviceName;
  const auto providerName = environment.provider().getName();
  std::atomic<bool> requestPublished{false};
  std::atomic<bool> providerReceived{false};
  std::atomic<bool> handlerCalled{false};
  std::atomic<bool> ackPublished{false};
  std::atomic<bool> responsePublished{false};
  std::atomic<bool> responseReceived{false};
  std::atomic<bool> selectionSeen{false};
  std::atomic<ndn_service_framework::ServiceUser::RequestLifecycleState>
      lifecycleState{ndn_service_framework::ServiceUser::RequestLifecycleState::QUEUED_LOCAL};
  std::vector<uint8_t> deferredResponseWire;
  ndn::Name deferredResponseName;
  ndn::Name deferredResponseRequestId;

  environment.provider().addHandler<FixtureRequest, FixtureResponse>(
      serviceName,
      std::function<void(const ndn::Name&, const FixtureRequest&, FixtureResponse&)>(
          [&] (const ndn::Name& requester, const FixtureRequest& request,
               FixtureResponse& response) {
            BOOST_CHECK_EQUAL(requester, environment.user().getName());
            BOOST_CHECK_EQUAL(request.getPayload(), "fixture-payload");
            handlerCalled = true;
            response.setLabel("fixture-response");
          }));

  environment.providerPubSub().subscribeToProducer(
      environment.profile().userNode,
      [&] (const ndn::svs::SVSPubSub::SubscriptionData& publication) {
        const auto parsed = parseRequestNameV2(publication.name);
        if (!parsed || parsed->serviceName != serviceName) {
          const auto selection = parseServiceSelectionNameV2(publication.name);
          if (selection) {
            selectionSeen.store(true, std::memory_order_release);
          }
          if (selection && selection->requesterName == environment.user().getName() &&
              selection->providerName == providerName &&
              selection->serviceName == serviceName &&
              selection->requestId == deferredResponseRequestId &&
              !responsePublished.load(std::memory_order_acquire) &&
              !deferredResponseWire.empty()) {
            environment.providerPubSub().publish(
                deferredResponseName,
                ndn::span<const uint8_t>(deferredResponseWire.data(),
                                         deferredResponseWire.size()));
            responsePublished.store(true, std::memory_order_release);
          }
          return;
        }
        providerReceived = true;
        ndn::Block requestBlock(publication.data);
        RequestMessage publishedRequest;
        BOOST_REQUIRE(publishedRequest.WireDecode(requestBlock));
        const auto response = environment.provider().handleDecryptedRequestByName(
            publication.name, requestBlock);
        BOOST_REQUIRE(response.getStatus());

        RequestAckMessage ack;
        ack.setStatus(true);
        ack.setMessage("fixture-ack");
        ack.setUserToken(publishedRequest.getUserToken());
        ack.setProviderToken("fixture-provider-token");
        const auto ackName = makeRequestAckNameV2(
            providerName, parsed->requesterName, parsed->serviceName,
            parsed->requestId);
        deferredResponseRequestId = parsed->requestId;
        deferredResponseName = makeResponseNameV2(
            providerName, parsed->requesterName, parsed->serviceName,
            parsed->requestId);
        const auto responseBlock = response.WireEncode();
        deferredResponseWire.assign(responseBlock.data(),
                                    responseBlock.data() + responseBlock.size());
        const auto ackBlock = ack.WireEncode();
        environment.providerPubSub().publish(
            ackName, ndn::span<const uint8_t>(ackBlock.data(), ackBlock.size()));
        ackPublished = true;
      },
      true);

  environment.userPubSub().subscribeToProducer(
      environment.profile().providerNode,
      [&] (const ndn::svs::SVSPubSub::SubscriptionData& publication) {
        const auto parsedAck = parseRequestAckNameV2(publication.name);
        if (parsedAck && parsedAck->serviceName == serviceName) {
          ndn::Block ackBlock(publication.data);
          if (environment.user().handleRequestAckByName(publication.name, ackBlock)) {
            ackPublished.store(true, std::memory_order_release);
          }
          return;
        }

        const auto parsedResponse = parseResponseNameV2(publication.name);
        if (!parsedResponse || parsedResponse->serviceName != serviceName) {
          return;
        }
        ndn::Block responseBlock(publication.data);
        responseReceived = environment.user().handleDecryptedResponseByName(
            publication.name, responseBlock);
      },
      true);

  environment.user().setLocalPublicationHandler(
      [&] (const ndn::Name& messageName, const ndn::Buffer& wire) {
        if (!parseServiceSelectionNameV2(messageName)) {
          return;
        }
        environment.userPubSub().publish(
            messageName,
            ndn::span<const uint8_t>(wire.data(), wire.size()));
      });
  environment.user().setRequestPublisher(
      [&] (const ndn::Name&, const ndn::Name& requestName,
           const std::vector<ndn::Name>& providers,
           const ndn::Name& publishedServiceName,
           const RequestMessage& requestMessage, size_t strategy) {
        BOOST_REQUIRE_EQUAL(providers.size(), 1);
        BOOST_CHECK_EQUAL(providers.front(), providerName);
        BOOST_CHECK_EQUAL(publishedServiceName, serviceName);
        BOOST_CHECK_EQUAL(strategy, tlv::FirstResponding);
        const auto requestBlock = requestMessage.WireEncode();
        environment.userPubSub().publish(
            requestName,
            ndn::span<const uint8_t>(requestBlock.data(), requestBlock.size()));
        requestPublished = true;
        environment.markRequestPublished(scope);
      });
  environment.user().setRequestLifecycleCallback(
      [&] (const ndn_service_framework::ServiceUser::RequestLifecycleStatus& status) {
        lifecycleState.store(status.state, std::memory_order_release);
      });

  FixtureRequest request;
  request.setPayload("fixture-payload");
  std::atomic<bool> typedCallbackCalled{false};
  ndn::Name requestId;
  requestId = environment.user().RequestService<FixtureRequest, FixtureResponse>(
      {providerName}, serviceName, request,
      std::function<void(const FixtureResponse&)>(
          [&] (const FixtureResponse& response) {
            BOOST_CHECK_EQUAL(response.getLabel(), "fixture-response");
            typedCallbackCalled.store(true, std::memory_order_release);
          }),
      std::function<void()>([&] {
        const auto status = environment.user().getRequestStatus(requestId);
        const auto cleanupReason = status ? status->finalCleanupReason : "unavailable";
        BOOST_FAIL(std::string("fixture request unexpectedly timed out: requestPublished=") +
                   (requestPublished ? "true" : "false") +
                   " providerReceived=" + (providerReceived ? "true" : "false") +
                   " handlerCalled=" + (handlerCalled ? "true" : "false") +
                   " ackPublished=" + (ackPublished ? "true" : "false") +
                   " responsePublished=" + (responsePublished ? "true" : "false") +
                   " responseReceived=" + (responseReceived ? "true" : "false") +
                   " selectionSeen=" + (selectionSeen ? "true" : "false") +
                   " cleanupReason=" + cleanupReason +
                   " lifecycle=" + ndn_service_framework::ServiceUser::requestLifecycleStateToString(
                       lifecycleState.load(std::memory_order_acquire)));
      }),
      5000, tlv::FirstResponding);
  BOOST_REQUIRE(!requestId.empty());
  BOOST_CHECK(!environment.user().hasStreamStateForTest(requestId));

  environment.pumpUntil([&] {
    return typedCallbackCalled.load(std::memory_order_acquire);
  });
  BOOST_CHECK(requestPublished.load(std::memory_order_acquire));
  BOOST_CHECK(providerReceived.load(std::memory_order_acquire));
  BOOST_CHECK(handlerCalled.load(std::memory_order_acquire));
  BOOST_CHECK(ackPublished.load(std::memory_order_acquire));
  BOOST_CHECK(responsePublished.load(std::memory_order_acquire));
  BOOST_CHECK(responseReceived.load(std::memory_order_acquire));
  BOOST_CHECK(typedCallbackCalled.load(std::memory_order_acquire));
  BOOST_CHECK(!environment.user().hasStreamStateForTest(requestId));
  environment.updateRequestResidue(scope, {});
  environment.resetRequest(scope);
}

BOOST_AUTO_TEST_CASE(PreconfiguredEnvironmentRunsThreeProviderCustomSelection)
{
  test::BootstrapProfile profile;
  profile.providerCount = 3;
  test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  auto scope = environment.beginRequest("three-provider-custom-selection");

  const auto serviceName = environment.profile().serviceName;
  std::vector<ndn::Name> providerNames;
  providerNames.reserve(environment.providerCount());
  for (size_t index = 0; index < environment.providerCount(); ++index) {
    providerNames.push_back(environment.provider(index).getName());
  }

  using DeferredResponse =
      std::pair<ndn::Name, std::vector<uint8_t>>;
  std::vector<std::map<std::string, DeferredResponse>> deferredResponses(
      environment.providerCount());
  std::vector<size_t> finalResponseCounts(environment.providerCount(), 0);
  bool requestPublished = false;
  bool customSelectionCalled = false;
  bool responseReceived = false;
  bool timedOut = false;

  for (size_t index = 0; index < environment.providerCount(); ++index) {
    auto& provider = environment.provider(index);
    provider.addHandler<FixtureRequest, FixtureResponse>(
        serviceName,
        std::function<void(const ndn::Name&, const FixtureRequest&, FixtureResponse&)>(
            [&, index] (const ndn::Name&, const FixtureRequest& request,
                        FixtureResponse& response) {
              BOOST_CHECK_EQUAL(request.getPayload(), "custom-selection");
              response.setLabel("provider-" + std::to_string(index));
            }));

    environment.providerPubSub(index).subscribeToProducer(
        environment.profile().userNode,
        [&, index] (const ndn::svs::SVSPubSub::SubscriptionData& publication) {
          if (auto parsedRequest = parseRequestNameV2(publication.name)) {
            if (!parsedRequest->serviceName.equals(serviceName)) {
              return;
            }
            ndn::Block requestBlock(publication.data);
            RequestMessage requestMessage;
            BOOST_REQUIRE(requestMessage.WireDecode(requestBlock));
            const auto response = environment.provider(index)
                                      .handleDecryptedRequestByName(
                                          publication.name, requestBlock);
            BOOST_REQUIRE(response.getStatus());

            RequestAckMessage ack;
            ack.setStatus(true);
            ack.setMessage("provider-" + std::to_string(index));
            ack.setUserToken(requestMessage.getUserToken());
            ack.setProviderToken(
                "fixture-provider-token-" + std::to_string(index));
            const auto ackName = makeRequestAckNameV2(
                providerNames[index], parsedRequest->requesterName,
                parsedRequest->serviceName, parsedRequest->requestId);
            const auto ackBlock = ack.WireEncode();
            environment.providerPubSub(index).publish(
                ackName,
                ndn::span<const uint8_t>(ackBlock.data(), ackBlock.size()));

            const auto responseName = makeResponseNameV2(
                providerNames[index], parsedRequest->requesterName,
                parsedRequest->serviceName, parsedRequest->requestId);
            const auto responseBlock = response.WireEncode();
            deferredResponses[index][parsedRequest->requestId.toUri()] =
                std::make_pair(
                    responseName,
                    std::vector<uint8_t>(
                        responseBlock.data(),
                        responseBlock.data() + responseBlock.size()));
            return;
          }

          const auto selection = parseServiceSelectionNameV2(publication.name);
          if (!selection || !selection->serviceName.equals(serviceName) ||
              !selection->providerName.equals(providerNames[index])) {
            return;
          }
          const auto it =
              deferredResponses[index].find(selection->requestId.toUri());
          if (it == deferredResponses[index].end()) {
            return;
          }
          environment.providerPubSub(index).publish(
              it->second.first,
              ndn::span<const uint8_t>(it->second.second.data(),
                                       it->second.second.size()));
          ++finalResponseCounts[index];
        },
        true);

    auto providerNode = environment.provider(index).getName();
    providerNode.append("provider").append("0");
    environment.userPubSub().subscribeToProducer(
        providerNode,
        [&] (const ndn::svs::SVSPubSub::SubscriptionData& publication) {
          if (auto parsedAck = parseRequestAckNameV2(publication.name)) {
            if (parsedAck->serviceName.equals(serviceName)) {
              ndn::Block ackBlock(publication.data);
              environment.user().handleRequestAckByName(
                  publication.name, ackBlock);
            }
            return;
          }
          if (auto parsedResponse = parseResponseNameV2(publication.name)) {
            if (!parsedResponse->serviceName.equals(serviceName)) {
              return;
            }
            ndn::Block responseBlock(publication.data);
            responseReceived =
                environment.user().handleDecryptedResponseByName(
                    publication.name, responseBlock) || responseReceived;
          }
        },
        true);
  }

  environment.user().setLocalPublicationHandler(
      [&] (const ndn::Name& messageName, const ndn::Buffer& wire) {
        if (!parseServiceSelectionNameV2(messageName)) {
          return;
        }
        environment.userPubSub().publish(
            messageName,
            ndn::span<const uint8_t>(wire.data(), wire.size()));
      });
  environment.user().setRequestPublisher(
      [&] (const ndn::Name&,
           const ndn::Name& requestName,
           const std::vector<ndn::Name>& providers,
           const ndn::Name& publishedServiceName,
           const RequestMessage& requestMessage,
           size_t strategy) {
        BOOST_REQUIRE_EQUAL(providers.size(), providerNames.size());
        BOOST_CHECK_EQUAL(publishedServiceName, serviceName);
        BOOST_CHECK_EQUAL(strategy, tlv::FirstResponding);
        const auto requestBlock = requestMessage.WireEncode();
        environment.userPubSub().publish(
            requestName,
            ndn::span<const uint8_t>(requestBlock.data(), requestBlock.size()));
        requestPublished = true;
        environment.markRequestPublished(scope);
      });

  RequestMessage requestMessage;
  const std::string payload = "custom-selection";
  ndn::Buffer requestPayload(
      reinterpret_cast<const uint8_t*>(payload.data()), payload.size());
  requestMessage.setPayload(requestPayload, requestPayload.size());
  const auto requestId = environment.user().RequestService(
      providerNames, serviceName, requestMessage, 40,
      ServiceUser::AckCandidatesHandler(
          [&] (const std::vector<AckSelectionCandidate>& candidates) {
            customSelectionCalled = true;
            std::vector<AckSelectionCandidate> selected;
            for (const auto& candidate : candidates) {
              if (candidate.providerName.equals(providerNames[1])) {
                selected.push_back(candidate);
              }
            }
            BOOST_REQUIRE_EQUAL(selected.size(), 1);
            return selected;
          }),
      1000,
      [&] (const ndn::Name&) { timedOut = true; },
      [&] (const ResponseMessage& response) {
        FixtureResponse typedResponse;
        const auto responsePayload = response.getPayload();
        BOOST_REQUIRE(typedResponse.ParseFromArray(
            responsePayload.data(), responsePayload.size()));
        BOOST_CHECK_EQUAL(typedResponse.getLabel(), "provider-1");
      },
      tlv::FirstResponding);
  BOOST_REQUIRE(!requestId.empty());

  environment.pumpUntil([&] { return responseReceived; });
  BOOST_CHECK(requestPublished);
  BOOST_CHECK(customSelectionCalled);
  BOOST_CHECK(!timedOut);
  BOOST_CHECK(responseReceived);
  BOOST_CHECK_EQUAL(finalResponseCounts[0], 0);
  BOOST_CHECK_EQUAL(finalResponseCounts[1], 1);
  BOOST_CHECK_EQUAL(finalResponseCounts[2], 0);
  environment.updateRequestResidue(scope, {});
  environment.resetRequest(scope);
}

/**
 * This gate deliberately enters through the provider's production SVS
 * subscriptions.  The older collaboration tests call the post-decryption
 * callback directly and therefore cannot catch a Selection publication or
 * Hybrid-decryption regression.
 */
BOOST_AUTO_TEST_CASE(ProductionIngressRunsRequestSelectionAssignmentDispatch)
{
  test::BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Inference/NativeTracer");
  test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();

  const auto serviceName = environment.profile().serviceName;
  const auto providerName = environment.provider().getName();
  const auto requestId = ndn::Name("/production-ingress-request");

  std::atomic<bool> handlerCalled{false};
  environment.provider().addCollaborationHandler(
      serviceName,
      [&] (ServiceProvider::CollaborationContext&, const RequestMessage& request) {
        BOOST_CHECK_EQUAL(request.getPayload().size(), 18);
        handlerCalled = true;
      });
  if (!environment.user().getControllerVersion(environment.profile().serviceName))
    installSignedFixtureStatus(environment);
  environment.enableProductionIngressForTest();

  RequestMessage request;
  request.setPolicyEpoch(environment.provider().getCurrentPolicyEpoch());
  const std::string requestText = "production-payload";
  ndn::Buffer requestPayload(
      reinterpret_cast<const uint8_t*>(requestText.data()), requestText.size());
  request.setPayload(requestPayload, requestPayload.size());
  CollaborationAssignmentEnvelope assignment;
  assignment.role = "backbone";
  assignment.assignedArtifact = ndn::Name("/artifact/backbone");
  const std::string opaqueText = "device=cpu;rank=0";
  assignment.opaquePayload = ndn::Buffer(
      reinterpret_cast<const uint8_t*>(opaqueText.data()), opaqueText.size());
  const auto submitted = environment.user().RequestService(
    {providerName}, serviceName, request, 200,
    ServiceUser::AckCandidatesHandler([&] (const std::vector<AckSelectionCandidate>& candidates) {
      BOOST_REQUIRE_EQUAL(candidates.size(), 1U);
      BOOST_REQUIRE_EQUAL(candidates.front().providerName, providerName);
      BOOST_REQUIRE(environment.user().setSelectionAssignmentPayloadForRequest(
        requestId, providerName, encodeCollaborationAssignmentEnvelope(assignment)));
      return candidates;
    }),
    3000, [] (const ndn::Name&) {}, [] (const ResponseMessage&) {}, tlv::AllSelected, requestId);
  BOOST_REQUIRE_EQUAL(submitted, requestId);
  environment.pumpUntilWithAttributeAuthority([&] { return handlerCalled.load(); });

  BOOST_CHECK(handlerCalled);
  BOOST_CHECK_EQUAL(environment.provider().getPendingRequestCountForTesting(), 0U);
}

/**
 * A deployed D2 User must learn the exact Provider key and SVS endpoint from
 * authenticated ACKs before it can seal the request-scoped GroupCapabilityV1.
 * This gate deliberately uses BeginCollaboration rather than manufacturing an
 * ACK/capability in the fixture.
 */
BOOST_AUTO_TEST_CASE(DeferredCollaborationAdvertisesDataV1ProviderOffer)
{
  test::BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Inference/D2bCapabilityOffer");
  test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();

  const auto serviceName = environment.profile().serviceName;
  const auto providerName = environment.provider().getName();
  const auto requestId = ndn::Name("/d2b-capability-offer");

  environment.provider().addCollaborationHandler(
    serviceName,
    [] (ServiceProvider::CollaborationContext&, const RequestMessage&) {});
  if (!environment.user().getControllerVersion(environment.profile().serviceName))
    installSignedFixtureStatus(environment);
  environment.enableProductionIngressForTest();

  RequestCapabilities capabilities;
  capabilities.setField("NDNSF_DATA_V1", "required");
  const std::string payloadText = "d2b-capability-request";
  ndn::Buffer payload(
    reinterpret_cast<const uint8_t*>(payloadText.data()), payloadText.size());
  std::optional<CollaborationAckClosure> closure;
  std::atomic<bool> timedOut{false};
  const auto returnedRequestId = environment.user().BeginCollaboration(
    serviceName, payload, 500, 5000,
    [&] (const CollaborationAckClosure& value) { closure = value; },
    [] (const ResponseMessage&) {},
    [&] (const ndn::Name&) { timedOut = true; },
    requestId,
    CollaborationAckCoverageHandler(),
    capabilities);
  BOOST_REQUIRE_EQUAL(returnedRequestId, requestId);

  environment.pumpUntilWithAttributeAuthority([&] { return closure.has_value() || timedOut; });
  BOOST_REQUIRE(!timedOut);
  BOOST_REQUIRE(closure.has_value());
  BOOST_REQUIRE_EQUAL(closure->candidates.size(), 1U);
  const auto& candidate = closure->candidates.front();
  BOOST_CHECK_EQUAL(candidate.providerName, providerName);
  BOOST_CHECK(closure->invocationV3);
  BOOST_CHECK(!candidate.ack.hasSelectionInputKeyOffer());
  BOOST_CHECK(candidate.authenticationEvidence.trustSchemaValidated);
  BOOST_CHECK_EQUAL(candidate.authenticationEvidence.signerIdentity, providerName.toUri());
  BOOST_CHECK(!candidate.authenticationEvidence.wireDigest.empty());
}

// All four publications traverse the real protected SVS subscriptions.
BOOST_AUTO_TEST_CASE(ProductionIngressRunsEndToEndSelectionAssignmentResponse)
{
  test::BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Inference/NativeTracer");
  test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();

  const auto serviceName = environment.profile().serviceName;
  const auto providerName = environment.provider().getName();
  const auto requestId = ndn::Name("/production-e2e-request");

  std::atomic<bool> ackObserved{false};
  std::atomic<bool> selectionObserved{false};
  std::atomic<bool> assignmentDispatched{false};
  std::atomic<bool> responseReceived{false};
  std::atomic<bool> timedOut{false};

  environment.provider().addCollaborationHandler(
      serviceName,
      [&] (ServiceProvider::CollaborationContext& context,
           const RequestMessage& request) {
        BOOST_CHECK_EQUAL(request.getPayload().size(), 11);
        BOOST_CHECK_EQUAL(context.assignment().roleProviders.size(), 4U);
        for (const auto& roleProvider : context.assignment().roleProviders) {
          BOOST_CHECK_EQUAL(roleProvider.second, providerName.toUri());
        }
        if (!assignmentDispatched.exchange(true)) {
          const std::string reply = "e2e-response";
          context.publishFinalResponse(ndn::Buffer(reply.begin(), reply.end()));
        }
      });
  // Register the service before attaching production subscriptions so the
  // provider installs its service-specific REQUEST/SELECTION regexes.
  if (!environment.user().getControllerVersion(environment.profile().serviceName))
    installSignedFixtureStatus(environment);
  environment.enableProductionIngressForTest();

  RequestMessage request;
  const std::string payload = "e2e-payload";
  ndn::Buffer requestPayload(
      reinterpret_cast<const uint8_t*>(payload.data()), payload.size());
  request.setPayload(requestPayload, requestPayload.size());
  request.setPolicyEpoch(environment.user().getCurrentPolicyEpoch());

  const auto returnedRequestId = environment.user().RequestService(
      std::vector<ndn::Name>{providerName}, serviceName, request, 500,
      ServiceUser::AckCandidatesHandler(
          [&] (const std::vector<AckSelectionCandidate>& candidates) {
            ackObserved = true;
            BOOST_REQUIRE_EQUAL(candidates.size(), 1U);
            BOOST_CHECK_EQUAL(candidates.front().providerName, providerName);

            const std::array<std::pair<const char*, const char*>, 4> roles{{
                {"backbone", "/artifact/backbone"},
                {"head-0", "/artifact/head-0"},
                {"head-1", "/artifact/head-1"},
                {"merge", "/artifact/merge"}}};
            std::vector<ndn::Buffer> assignmentItems;
            assignmentItems.reserve(roles.size());
            for (const auto& [role, artifact] : roles) {
              CollaborationAssignmentEnvelope assignment;
              assignment.role = role;
              assignment.assignedArtifact = ndn::Name(artifact);
              const std::string assignmentText =
                  std::string("device=cpu;role=") + role + ";";
              assignment.opaquePayload = ndn::Buffer(
                  reinterpret_cast<const uint8_t*>(assignmentText.data()),
                  assignmentText.size());
              assignmentItems.push_back(
                  encodeCollaborationAssignmentEnvelope(assignment));
            }

            BOOST_REQUIRE(environment.user().setSelectionAssignmentPayloadForRequest(
              requestId, providerName, encodeOpaqueAssignmentSet(assignmentItems)));
            selectionObserved = true;
            return candidates;
          }),
      3000,
      [&] (const ndn::Name&) { timedOut = true; },
      [&] (const ResponseMessage& response) {
        responseReceived = response.getStatus() && response.getProviderIdentity() == providerName.toUri() &&
                           std::string(reinterpret_cast<const char*>(
                               response.getPayload().data()),
                               response.getPayload().size()) == "e2e-response";
      },
      tlv::FirstResponding,
      requestId);
  BOOST_REQUIRE_EQUAL(returnedRequestId, requestId);

  environment.pumpUntilWithAttributeAuthority([&] { return responseReceived || timedOut; });
  BOOST_CHECK(ackObserved);
  BOOST_CHECK(!timedOut);
  BOOST_CHECK(assignmentDispatched);
  BOOST_CHECK_EQUAL(environment.provider().getPendingRequestCountForTesting(), 0U);

  BOOST_CHECK(selectionObserved);
  BOOST_CHECK(responseReceived);
  BOOST_CHECK(!timedOut);
}

/**
 * D2a CPU structural gate.  The request and four-role assignment enter the
 * real Provider SVS subscriptions; the selected Provider then runs the same
 * two-worker dataflow primitive used by the native DI path.  CPU execution is
 * intentional here: this gate proves assignment-to-runtime wiring without
 * pretending to prove CUDA visibility, which remains a Tiger-only claim.
 */
BOOST_AUTO_TEST_CASE(ProductionIngressRunsD2aAssignmentIntoTwoDeviceRuntime)
{
  test::BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Inference/D2aCpuRuntime");
  test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();

  const auto serviceName = environment.profile().serviceName;
  const auto requesterName = environment.user().getName();
  const auto providerName = environment.provider().getName();
  const auto requestId = ndn::Name("/d2a-production-runtime");

  std::atomic<bool> ackObserved{false};
  std::atomic<bool> handlerCalled{false};
  std::atomic<bool> runtimePassed{false};
  std::atomic<bool> timedOut{false};
  std::atomic<size_t> assignmentRoleCount{0};
  std::atomic<size_t> runtimeOutputCount{0};
  std::atomic<size_t> runtimeMaxActive{0};

  environment.provider().addCollaborationHandler(
      serviceName,
      [&] (ServiceProvider::CollaborationContext& context,
           const RequestMessage& request) {
        if (request.getPayload().size() != 11) {
          return;
        }
        const auto& roleProviders = context.assignment().roleProviders;
        assignmentRoleCount = roleProviders.size();
        const std::array<const char*, 4> expectedRoles{{
            "device-0", "device-1", "logical-rank-0", "logical-rank-1"}};
        for (const auto* role : expectedRoles) {
          const auto found = roleProviders.find(role);
          if (found == roleProviders.end() || found->second != providerName) {
            return;
          }
        }

        const DependencyEdge device0Output{
            "device-0-output", "device-0", "", "/d2a/device-0", 1, 4};
        const DependencyEdge device1Output{
            "device-1-output", "device-1", "", "/d2a/device-1", 1, 4};
        const DependencyEdge rank0Output{
            "logical-rank-0-output", "logical-rank-0", "", "/d2a/rank-0", 1, 4};
        const DependencyEdge rank1Output{
            "logical-rank-1-output", "logical-rank-1", "", "/d2a/rank-1", 1, 4};
        const std::vector<RoleSpec> roles{
            RoleSpec{"device-0", {}, {device0Output}},
            RoleSpec{"device-1", {}, {device1Output}},
            RoleSpec{"logical-rank-0", {}, {rank0Output}},
            RoleSpec{"logical-rank-1", {}, {rank1Output}},
        };

        AsyncDataflowRuntime runtime(2);
        std::atomic<size_t> active{0};
        const auto result = runtime.run(
            requestId.toUri(), roles, {},
            [&] (const RoleExecutionContext& execution) {
              const auto nowActive = active.fetch_add(1) + 1;
              auto observedMax = runtimeMaxActive.load();
              while (observedMax < nowActive &&
                     !runtimeMaxActive.compare_exchange_weak(observedMax, nowActive)) {
              }
              std::this_thread::sleep_for(2ms);
              active.fetch_sub(1);
              const std::string scope = execution.role + "-output";
              return std::map<std::string, TensorBundle>{
                  {scope, TensorBundle{scope, {1, 2, 3, 4}, 1, 4}}};
            });
        runtimeOutputCount = result.outputsByScope.size();
        runtimePassed = result.roleTimings.size() == roles.size() &&
                        result.outputsByScope.size() == roles.size();
        handlerCalled = true;
      });

  // Service registration must precede production SVS registration so the
  // service-specific REQUEST and SELECTION regexes are installed.
  if (!environment.user().getControllerVersion(environment.profile().serviceName))
    installSignedFixtureStatus(environment);
  environment.enableProductionIngressForTest();
  environment.user().setRequestPublisher(
      [&] (const ndn::Name&, const ndn::Name& requestName,
           const std::vector<ndn::Name>& providers,
           const ndn::Name& publishedService,
           const RequestMessage& request, size_t strategy) {
        if (providers.size() != 1 || providers.front() != providerName ||
            publishedService != serviceName || strategy != tlv::FirstResponding) {
          return;
        }
        const auto requestBlock = request.WireEncode();
        const auto encrypted = makeTestHybridPublication(
            requestName, serviceName, requestId, requesterName, "REQUEST",
            ndn::Buffer(requestBlock.data(), requestBlock.size()));
        environment.provider().cacheHybridReceiveKeyForTest(
            encrypted.key.keyId, encrypted.key.epochId, encrypted.key.key);
        environment.userPubSub().publish(
            requestName,
            ndn::span<const uint8_t>(encrypted.wire.data(), encrypted.wire.size()));
      });

  RequestMessage request;
  const std::string requestText = "d2a-payload";
  ndn::Buffer requestPayload(
      reinterpret_cast<const uint8_t*>(requestText.data()), requestText.size());
  request.setPayload(requestPayload, requestPayload.size());
  request.setPolicyEpoch(environment.user().getCurrentPolicyEpoch());
  const auto returnedRequestId = environment.user().RequestService(
      std::vector<ndn::Name>{providerName}, serviceName, request, 100,
      ServiceUser::AckCandidatesHandler(
          [&] (const std::vector<AckSelectionCandidate>& candidates) {
            ackObserved = true;
            if (candidates.size() != 1 || candidates.front().providerName != providerName) {
              return candidates;
            }
            const std::array<const char*, 4> roles{{
                "device-0", "device-1", "logical-rank-0", "logical-rank-1"}};
            std::vector<ndn::Buffer> assignmentItems;
            for (const auto* role : roles) {
              CollaborationAssignmentEnvelope assignment;
              assignment.role = role;
              assignment.assignedArtifact = ndn::Name("/artifact").append(role);
              const std::string opaque = std::string("device=") + role +
                                         ";rank=" + role + ";";
              assignment.opaquePayload = ndn::Buffer(
                  reinterpret_cast<const uint8_t*>(opaque.data()), opaque.size());
              assignmentItems.push_back(
                  encodeCollaborationAssignmentEnvelope(assignment));
            }
            BOOST_REQUIRE(environment.user().setSelectionAssignmentPayloadForRequest(
              requestId, providerName, encodeOpaqueAssignmentSet(assignmentItems)));
            return candidates;
          }),
      1000,
      [&] (const ndn::Name&) { timedOut = true; },
      [&] (const ResponseMessage&) {},
      tlv::FirstResponding,
      requestId);
  BOOST_REQUIRE_EQUAL(returnedRequestId, requestId);

  environment.pumpUntil([&] {
    return environment.provider().getPendingRequestCountForTesting() == 1 || timedOut;
  });
  RequestAckMessage ack;
  ack.setStatus(true);
  ack.setMessage("d2a-ack");
  const auto ackName = makeRequestAckNameV2(
      providerName, requesterName, serviceName, requestId);
  const auto ackBlock = ack.WireEncode();
  const auto encryptedAck = makeTestHybridPublication(
      ackName, serviceName, requestId, providerName, "ACK",
      ndn::Buffer(ackBlock.data(), ackBlock.size()));
  environment.user().cacheHybridReceiveKeyForTest(
      encryptedAck.key.keyId, encryptedAck.key.epochId, encryptedAck.key.key);
  environment.providerPubSub().publish(
      ackName,
      ndn::span<const uint8_t>(encryptedAck.wire.data(), encryptedAck.wire.size()));

  environment.pumpUntil([&] { return handlerCalled || timedOut; });
  BOOST_CHECK(ackObserved);
  BOOST_CHECK(handlerCalled);
  BOOST_CHECK(runtimePassed);
  BOOST_CHECK_EQUAL(assignmentRoleCount.load(), 4U);
  BOOST_CHECK_EQUAL(runtimeOutputCount.load(), 4U);
  BOOST_CHECK_GE(runtimeMaxActive.load(), 2U);
  BOOST_CHECK(!timedOut);
}

/**
 * D2b production-ingress gate.  Two selected Providers receive their own
 * assignment through SVS; the first Provider publishes authenticated
 * NDNSF_DATA_V1 segments from its CollaborationContext and the second
 * Provider fetches the exact segment names through its own context.  The
 * provider-to-provider DummyFace bridge is deliberately explicit so the
 * test exercises the same wire boundary as the two-node Tiger workload.
 */
enum class ProductionD2bDataV1Fault
{
  None,
  Tamper,
  Drop,
  Duplicate,
  Reorder,
};

void
runProductionD2bDataV1Case(ProductionD2bDataV1Fault fault)
{
  test::BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Inference/D2bDataV1");
  profile.providerCount = 2;
  test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  environment.disconnectProviderPeerTransportForTest();

  std::atomic<bool> faultApplied{false};
  std::optional<std::string> faultTargetName;
  std::optional<ndn::Data> delayedData;
  std::vector<ndn::signal::ScopedConnection> providerPeerBridges;
  for (size_t source = 0; source < environment.providerCount(); ++source) {
    for (size_t destination = 0; destination < environment.providerCount(); ++destination) {
      if (source == destination) {
        continue;
      }
      providerPeerBridges.emplace_back(
          environment.providerFace(source).onSendInterest.connect(
              [&environment, destination] (const ndn::Interest& interest) {
                auto packet = interest;
                auto& destinationFace = environment.providerFace(destination);
                boost::asio::post(
                    destinationFace.getIoContext(),
                    [&environment, destination, packet = std::move(packet)] {
                      environment.providerFace(destination).receive(packet);
                    });
              }));
      providerPeerBridges.emplace_back(
          environment.providerFace(source).onSendData.connect(
              [&environment, &faultApplied, &faultTargetName, &delayedData,
               destination, source, fault] (const ndn::Data& data) {
                auto forward = [&] (const ndn::Data& packet) {
                  auto copy = packet;
                  auto& destinationFace = environment.providerFace(destination);
                  boost::asio::post(
                      destinationFace.getIoContext(),
                      [&environment, destination, packet = std::move(copy)] {
                        environment.providerFace(destination).receive(packet);
                      });
                };
                if (source != 0 || destination != 1 ||
                    fault == ProductionD2bDataV1Fault::None ||
                    data.getContent().value_size() == 0) {
                  forward(data);
                  return;
                }
                try {
                  const ndn::Data& inner = data;
                  const auto named = parseProducerDataName(inner.getName(),
                    environment.provider(source).getName());
                  if (!named || named->nameSpace != "NDNSF-DI" || named->category != "tensor" ||
                      !inner.getName().get(-1).isSegment()) {
                    forward(data);
                    return;
                  }
                  const auto innerName = inner.getName().toUri();
                  if (fault == ProductionD2bDataV1Fault::Drop) {
                    if (!faultTargetName) {
                      faultTargetName = innerName;
                      faultApplied = true;
                    }
                    if (innerName == *faultTargetName) {
                      return;
                    }
                    forward(data);
                    return;
                  }
                  if (fault == ProductionD2bDataV1Fault::Duplicate &&
                      !faultApplied.exchange(true)) {
                    forward(data);
                    forward(data);
                    return;
                  }
                  if (fault == ProductionD2bDataV1Fault::Reorder) {
                    if (!delayedData) {
                      delayedData = data;
                      faultApplied = true;
                      return;
                    }
                    forward(data);
                    forward(*delayedData);
                    delayedData.reset();
                    return;
                  }
                  if (fault == ProductionD2bDataV1Fault::Tamper) {
                    if (!faultTargetName) {
                      faultTargetName = innerName;
                      faultApplied = true;
                    }
                    if (innerName != *faultTargetName) {
                      forward(data);
                      return;
                    }
                    const auto content = inner.getContent();
                    std::vector<std::uint8_t> bytes(content.value_begin(),
                                                    content.value_end());
                    if (!bytes.empty()) {
                      bytes.front() ^= 0x01;
                    }
                    ndn::Data mutatedInner = inner;
                    mutatedInner.setContent(ndn::span<const uint8_t>(
                      bytes.data(), bytes.size()));
                    environment.keyChain().sign(
                      mutatedInner, ndn::security::signingWithSha256());
                    forward(mutatedInner);
                    return;
                  }
                }
                catch (const std::exception&) {
                  // This outer Data is not the target SVS publication.
                }
                forward(data);
              }));
    }
  }

  const auto serviceName = environment.profile().serviceName;
  const auto requesterName = environment.user().getName();
  const auto provider0Name = environment.provider(0).getName();
  const auto provider1Name = environment.provider(1).getName();
  const auto producerPrefix = provider0Name;
  const auto consumerPrefix = provider1Name;
  const auto requestId = ndn::Name("/d2b-production-data-v1");

  ProviderGroupCoordinator producerCoordinator(makeD2bCoordinatorOptions());
  const auto operation = makeD2bOperation();
  const auto capability = producerCoordinator.createCapability(
      requestId.toUri(), "attempt-1", "plan-d2b", "group-d2b", 3,
      {{provider0Name.toUri(), 0, "offer-p0", producerPrefix.toUri()},
       {provider1Name.toUri(), 1, "offer-p1", consumerPrefix.toUri()}},
      {operation}, 64, 1000, 5000);
  const auto epochKey = producerCoordinator.epochKeyForProvider(
      provider0Name.toUri());
  ProviderGroupCoordinator receiverCoordinator(makeD2bCoordinatorOptions());
  receiverCoordinator.installCapability(capability, epochKey, true);
  NativeTensorEndpointV3 endpoint;
  endpoint.requester = requesterName.toUri(ndn::name::UriFormat::CANONICAL);
  endpoint.requestId = requestId.toUri(ndn::name::UriFormat::CANONICAL);
  endpoint.attempt = 1;
  endpoint.planDigest = nativePlanningDigest(capability.planDigest);
  endpoint.producerNamespace = provider0Name.toUri(ndn::name::UriFormat::CANONICAL);
  endpoint.producerRole = "producer";
  endpoint.consumerRole = "consumer";
  endpoint.consumerRoles = {"consumer"};
  endpoint.producerRank = 0;
  endpoint.groupId = capability.groupId;
  endpoint.groupEpoch = std::to_string(capability.epoch);
  endpoint.operation = operation.kind;
  endpoint.round = operation.operationIndex;
  endpoint.sourceKind = "ROLE";
  endpoint.tensorId = "tensor-d2b";
  endpoint.tensorDigest = nativePlanningDigest("tensor-d2b");
  endpoint.layoutDigest = endpoint.targetLayoutDigest = nativePlanningDigest("fixture-layout-d2b");
  endpoint.manifestDigest = nativePlanningDigest("fixture-manifest-d2b");
  endpoint.segmentCount = operation.maxSegments;
  endpoint.securityProfile = "NDNSF_DATA_V1";
  endpoint.noProgressDeadlineMs = capability.noProgressMs;
  endpoint.hardDeadlineMs = capability.hardDeadlineMs;
  auto endpointIdentity = nativeEndpointJson(endpoint);
  endpointIdentity.erase("endpoint_digest"); endpointIdentity.erase("consumer_role");
  endpoint.endpointDigest = nativePlanningDigest(nativeCanonicalJson(endpointIdentity));
  std::vector<ndn::Name> exactNames;
  std::vector<std::string> sealedNames;
  for (std::uint64_t index = 0; index != 2; ++index) {
    sealedNames.push_back(tensorObjectSegmentName(endpoint, index));
    exactNames.emplace_back(sealedNames.back());
  }
  const auto sealed = producerCoordinator.sealOperation(operation, "0", endpoint.layoutDigest,
    endpoint.targetLayoutDigest, endpoint.tensorDigest,
    {{'a', 'b'}, {'c', 'd'}}, 100, sealedNames);

  std::vector<std::pair<ndn::Name, ndn::Buffer>> publications;
  for (const auto& segment : sealed.segments) {
    const auto wire = ProviderGroupCoordinator::encodeSegment(
        sealed.manifest, segment);
    const ndn::Name canonicalDataName(segment.dataName);
    BOOST_REQUIRE(provider0Name.isPrefixOf(canonicalDataName));
    publications.emplace_back(canonicalDataName, ndn::Buffer(wire.begin(), wire.end()));
  }

  std::atomic<bool> ackObserved{false};
  std::atomic<bool> planCommitted{false};
  std::atomic<bool> planCommitFailed{false};
  std::atomic<bool> provider0Published{false};
  std::atomic<bool> provider1HandlerCalled{false};
  std::atomic<bool> consumerSubscriptionReady{false};
  std::atomic<bool> fetchCompleted{false};
  std::atomic<bool> timedOut{false};
  std::string planCommitError;
  auto fetchPromise = std::make_shared<
      std::promise<std::optional<std::vector<ndn::Buffer>>>>();
  auto fetchFuture = fetchPromise->get_future();
  std::thread fetchThread;

  environment.provider(0).addCollaborationHandler(
      serviceName,
      [&] (ServiceProvider::CollaborationContext& context,
           const RequestMessage& request) {
        if (request.getPayload().size() != 11 ||
            context.assignment().role != "producer") {
          return;
        }
        // The consumer Selection is intentionally committed first, but its
        // handler runs on another worker.  Do not let a scheduler race turn
        // the legacy subscribe-before-publish DATA_V1 contract into a flaky
        // test.  This wait is bounded and never runs on the Face event loop.
        for (int round = 0; round < 200 && !consumerSubscriptionReady; ++round) {
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        if (!consumerSubscriptionReady) {
          return;
        }
        provider0Published = context.publishSignedExactData(
            "/scope/d2b", publications, 60000);
      });
  environment.provider(1).addCollaborationHandler(
      serviceName,
      [&] (ServiceProvider::CollaborationContext& context,
           const RequestMessage& request) {
        if (request.getPayload().size() != 11 ||
            context.assignment().role != "consumer") {
          return;
        }
        provider1HandlerCalled = true;
        auto contextCopy = std::make_shared<ServiceProvider::CollaborationContext>(context);
        fetchThread = std::thread(
            [contextCopy, fetchPromise, producerPrefix, exactNames,
             &consumerSubscriptionReady, &fetchCompleted] {
              try {
                fetchPromise->set_value(contextCopy->fetchSignedExactDataBatch(
                    "/scope/d2b", exactNames, producerPrefix, 3000, {}, nullptr,
                    [&consumerSubscriptionReady](std::exception_ptr error) {
                      if (!error) consumerSubscriptionReady = true;
                    }, ServiceProvider::ExactDataFetchPhase::Published));
                fetchCompleted = true;
              }
              catch (...) {
                fetchPromise->set_exception(std::current_exception());
                fetchCompleted = true;
              }
            });
      });
  if (!environment.user().getControllerVersion(environment.profile().serviceName))
    installSignedFixtureStatus(environment);
  environment.enableProductionIngressForTest();

  // CommitCollaborationPlan owns Selection publication.  Route its encrypted
  // wire through the same user SVS instance as production; do not inject a
  // second Selection for a Provider that Core has already selected.
  environment.user().setLocalPublicationHandler(
      [&environment] (const ndn::Name& messageName, const ndn::Buffer& wire) {
        if (!parseServiceSelectionNameV2(messageName)) {
          return;
        }
        environment.userPubSub().publish(
            messageName,
            ndn::span<const uint8_t>(wire.data(), wire.size()));
      });

  environment.user().setRequestPublisher(
      [&] (const ndn::Name&, const ndn::Name& requestName,
           const std::vector<ndn::Name>&,
           const ndn::Name& publishedService,
           const RequestMessage& request, size_t strategy) {
        if (publishedService != serviceName || strategy != tlv::AllSelected) {
          return;
        }
        const auto requestBlock = request.WireEncode();
        const auto encrypted = makeTestHybridPublication(
            requestName, serviceName, requestId, requesterName, "REQUEST",
            ndn::Buffer(requestBlock.data(), requestBlock.size()));
        for (size_t index = 0; index < environment.providerCount(); ++index) {
          environment.provider(index).cacheHybridReceiveKeyForTest(
              encrypted.key.keyId, encrypted.key.epochId, encrypted.key.key);
        }
        environment.userPubSub().publish(
            requestName,
            ndn::span<const uint8_t>(encrypted.wire.data(), encrypted.wire.size()));
      });
  const std::string requestText = "d2b-payload";
  ndn::Buffer requestPayload(
      reinterpret_cast<const uint8_t*>(requestText.data()), requestText.size());

  const auto returnedRequestId = environment.user().BeginCollaboration(
      serviceName, requestPayload, 200, 5000,
      [&] (const CollaborationAckClosure& closure) {
        ackObserved = closure.candidates.size() == 2;
        if (!ackObserved) {
          return;
        }

        CollaborationPlan plan;
        plan.ackCollectionTimeMs = 200;
        plan.timeoutMs = 5000;
        // Consumer first: it installs the request-scoped legacy SVS
        // subscription before the producer publishes the first segment.
        for (const auto& role : {std::string("consumer"),
                                 std::string("producer")}) {
          CollaborationRoleSpec roleSpec;
          roleSpec.role = role;
          roleSpec.service = serviceName;
          roleSpec.requiredArtifact = ndn::Name("/artifact").append(role);
          plan.roles.push_back(std::move(roleSpec));
        }

        std::map<std::string, ndn::Name> roleProviders{
            {"consumer", provider1Name}, {"producer", provider0Name}};
        std::map<std::string, ndn::Buffer> roleAssignments;
        for (const auto& role : {std::string("consumer"),
                                 std::string("producer")}) {
          const std::string opaque = "rank=" + role + ";";
          roleAssignments.emplace(
              role, ndn::Buffer(
                  reinterpret_cast<const uint8_t*>(opaque.data()),
                  opaque.size()));
        }
        plan.participantSelector =
            std::make_shared<StreamedNativeD2bSelection>(
                std::move(roleProviders), std::move(roleAssignments));
        try {
          planCommitted = environment.user().CommitCollaborationPlan(
              closure.requestId, closure.digest, std::move(plan));
        }
        catch (const std::exception& error) {
          planCommitError = error.what();
          planCommitFailed = true;
        }
      },
      [&] (const ResponseMessage&) {},
      [&] (const ndn::Name&) { timedOut = true; },
      requestId);
  BOOST_REQUIRE_EQUAL(returnedRequestId, requestId);
  environment.pumpUntil([&] {
    // Keep driving every DummyFace until the asynchronous fetch reaches its
    // terminal state. Waiting on the future after stopping this pump would
    // prevent the outstanding SVS Interests/Data from making progress.
    return fetchCompleted ||
           planCommitFailed || timedOut;
  });
  BOOST_CHECK(ackObserved);
  BOOST_CHECK_MESSAGE(planCommitted, planCommitError);
  BOOST_CHECK(provider0Published);
  BOOST_CHECK(provider1HandlerCalled);
  BOOST_CHECK(!timedOut);

  std::optional<std::vector<ndn::Buffer>> fetched;
  std::exception_ptr fetchError;
  if (fetchFuture.wait_for(std::chrono::milliseconds(3500)) ==
      std::future_status::ready) {
    try {
      fetched = fetchFuture.get();
    }
    catch (...) {
      fetchError = std::current_exception();
    }
  }
  else {
    BOOST_ERROR("D2b DATA_V1 fetch did not become ready within its bounded deadline");
  }
  if (fetchThread.joinable()) {
    fetchThread.join();
  }
  if (fault == ProductionD2bDataV1Fault::Drop) {
    BOOST_CHECK(faultApplied);
    BOOST_CHECK(fetchError != nullptr || !fetched ||
                fetched->size() != sealed.segments.size());
    return;
  }
  if (fault == ProductionD2bDataV1Fault::Tamper) {
    BOOST_CHECK(faultApplied);
    // Core exact fetch rejects the tampered original at signature admission;
    // plaintext is never released. Crypto-only corruption/replay tests remain
    // in the group and direct SVS fixtures.
    BOOST_CHECK(fetchError != nullptr || !fetched);
    return;
  }
  if (fault == ProductionD2bDataV1Fault::Duplicate ||
      fault == ProductionD2bDataV1Fault::Reorder) {
    BOOST_CHECK(faultApplied);
  }
  if (fetchError != nullptr) {
    BOOST_FAIL("unexpected D2b DATA_V1 fetch failure");
  }
  BOOST_REQUIRE(fetched);
  BOOST_REQUIRE_EQUAL(fetched->size(), sealed.segments.size());

  std::vector<std::uint8_t> plaintext;
  for (std::size_t index = 0; index < fetched->size(); ++index) {
    const auto& wire = fetched->at(index);
    const auto decoded = ProviderGroupCoordinator::decodeSegment(
        ProviderGroupBytes(wire.begin(), wire.end()));
    BOOST_REQUIRE_EQUAL(decoded.segments.size(), 1U);
    const auto accepted = receiverCoordinator.acceptSegment(
        decoded.manifest, decoded.segments.front(), sealedNames.at(index));
    BOOST_REQUIRE(accepted == DataSegmentReplayWindow::Result::Accepted);
    const auto segmentPlaintext = receiverCoordinator.openSegment(
        decoded.manifest, decoded.segments.front(), sealedNames.at(index));
    plaintext.insert(plaintext.end(), segmentPlaintext.begin(), segmentPlaintext.end());
  }
  const std::vector<std::uint8_t> expected{'a', 'b', 'c', 'd'};
  BOOST_CHECK_EQUAL_COLLECTIONS(plaintext.begin(), plaintext.end(),
                                expected.begin(), expected.end());
}

BOOST_AUTO_TEST_CASE(ProductionIngressRunsD2bSelectionIntoExactC04Data)
{
  runProductionD2bDataV1Case(ProductionD2bDataV1Fault::None);
}

BOOST_AUTO_TEST_CASE(ProductionIngressRejectsTamperedD2bExactC04Data)
{
  runProductionD2bDataV1Case(ProductionD2bDataV1Fault::Tamper);
}

BOOST_AUTO_TEST_CASE(ProductionIngressBoundsDroppedD2bExactC04Data)
{
  runProductionD2bDataV1Case(ProductionD2bDataV1Fault::Drop);
}

BOOST_AUTO_TEST_CASE(ProductionIngressDeduplicatesD2bExactC04Data)
{
  runProductionD2bDataV1Case(ProductionD2bDataV1Fault::Duplicate);
}

BOOST_AUTO_TEST_CASE(ProductionIngressReordersD2bExactC04Data)
{
  runProductionD2bDataV1Case(ProductionD2bDataV1Fault::Reorder);
}

/**
 * True D2b vertical slice.  Unlike the transport-only gate above, this sends
 * one Request through ACK/Selection into two production NativeProviderHandler
 * instances.  Backbone execution publishes its dependency with
 * NDNSF_DATA_V1, Head consumes it through the second Provider's SVS endpoint,
 * and exactly one final Response publication is produced.
 */
void
runProductionNativeD2bCase(bool tamperCapability,
                            bool streamed = false,
                            bool usePostSelectionAssembly = false)
{
  test::BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Inference/D2bNativeE2e");
  profile.providerCount = 2;
  test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();

  const char* realOnnxModel = std::getenv("NDNSF_DI_TEST_ONNX_MODEL");
  const bool useRealOnnx = realOnnxModel != nullptr && *realOnnxModel != '\0';
  std::shared_ptr<NativeModelRunnerFactory> realRunnerFactory;
  if (useRealOnnx) {
#ifndef NDNSF_DI_ENABLE_ONNXRUNTIME_CPP
    BOOST_FAIL("NDNSF_DI_TEST_ONNX_MODEL requires C++ ONNX Runtime backend");
#else
    auto factory = std::make_shared<RegistryNativeModelRunnerFactory>();
    registerOnnxRuntimeBackend(*factory);
    realRunnerFactory = std::move(factory);
#endif
  }

  std::vector<ndn::signal::ScopedConnection> providerPeerBridges;
  for (size_t source = 0; source < environment.providerCount(); ++source) {
    for (size_t destination = 0; destination < environment.providerCount(); ++destination) {
      if (source == destination) {
        continue;
      }
      providerPeerBridges.emplace_back(
        environment.providerFace(source).onSendInterest.connect(
          [&environment, destination] (const ndn::Interest& interest) {
            environment.providerFace(destination).receive(interest);
          }));
      providerPeerBridges.emplace_back(
        environment.providerFace(source).onSendData.connect(
          [&environment, destination] (const ndn::Data& data) {
            environment.providerFace(destination).receive(data);
          }));
    }
  }

  const auto serviceName = environment.profile().serviceName;
  const auto requesterName = environment.user().getName();
  const auto provider0Name = environment.provider(0).getName();
  const auto provider1Name = environment.provider(1).getName();
  auto producerPrefix = environment.profile().providerNode;
  producerPrefix.append("0");
  auto consumerPrefix = environment.profile().providerNode;
  consumerPrefix.append("p1").append("0");
  const auto requestId = ndn::Name("/d2b-native-e2e");
  const std::string planDigest = "sha256:" + std::string(64, 'd');
  const std::string pipelineLayoutDigest = "sha256:" + std::string(64, 'e');
  const std::string featureTensorDigest = "sha256:" + std::string(64, 'f');

  NativeExecutionPlan plan;
  plan.serviceName = serviceName.toUri();
  plan.modelName = "d2b-native-e2e";
  plan.executionPolicy = "DATA_DRIVEN_V2";
  plan.roles = streamed
    ? std::vector<std::string>{"/Backbone", "/Head/Shard/0"}
    : std::vector<std::string>{"/Backbone", "/Aux", "/Head/Shard/0"};
  NativeDependencySpec dependency(
    {"/Backbone"}, {"/Head/Shard/0"}, "backbone-to-head0",
    "/d2b/features", "/d2b/{sessionId}/features", 1, 0, {"features"});
  dependency.useNdnsfDataV1 = true;
  dependency.collectiveOperationIndex = 7;
  dependency.collectiveProducerRank = "0";
  dependency.collectiveSourceLayoutDigest = pipelineLayoutDigest;
  dependency.collectiveTargetLayoutDigest = pipelineLayoutDigest;
  dependency.collectiveTensorDigest = featureTensorDigest;
  plan.dependencies = {dependency};

  GroupOperationV1 operation;
  operation.operationIndex = 7;
  operation.kind = "PIPELINE_TRANSFER";
  operation.producerRanks = {"0"};
  operation.consumerRanks = {"1"};
  operation.tensorLayoutDigest = pipelineLayoutDigest;
  operation.maxBytes = 4096;
  operation.maxSegments = 1;
  ProviderGroupCoordinator capabilitySealer(makeD2bCoordinatorOptions());
  const auto capability = capabilitySealer.createCapability(
    requestId.toUri(), "attempt-1", planDigest, "group-d2b-native", 1,
    {{provider0Name.toUri(), 0, "offer-p0", provider0Name.toUri()},
     {provider1Name.toUri(), 1, "offer-p1", provider1Name.toUri()}},
    {operation}, 4096, 2000, 8000);
  auto observedMutex = std::make_shared<std::mutex>();
  auto observedRoles = std::make_shared<std::set<std::string>>();
  auto observedInputs = std::make_shared<
    std::map<std::string, std::map<std::string, std::string>>>();
  auto observedOutputs = std::make_shared<
    std::map<std::string, std::map<std::string, std::string>>>();
  std::array<std::atomic<bool>, 2> handlerEntered{};
  std::array<std::atomic<bool>, 2> streamPublisherObserved{};
  std::array<std::atomic<size_t>, 2> coordinatorFactoryCalls{};
  auto evidenceMutex = std::make_shared<std::mutex>();
  auto observedEvidence = std::make_shared<
    std::map<std::string, ExecutionEvidence>>();
  auto headStatistics = std::make_shared<std::optional<NativeRequestStatistics>>();
  std::array<std::string, 2> selectionDigests;
  std::array<std::atomic<size_t>, 2> preparationFactoryCalls{};
  std::mutex responseNamesMutex;
  std::set<std::string> responseNames;
  std::atomic<size_t> uniqueResponsePublications{0};
  std::atomic<size_t> successfulResponses{0};
  std::atomic<size_t> deniedResponses{0};
  std::atomic<bool> ackObserved{false};
  std::atomic<bool> timedOut{false};
  std::atomic<bool> streamedPlanCommitted{false};
  std::atomic<bool> streamedComplete{false};
  std::atomic<bool> streamedError{false};
  std::mutex streamedResultMutex;
  std::vector<std::string> streamedEvents;
  std::string streamedResult;
  std::string streamedErrorMessage;

  NativeProviderAssignment assignment;
  assignment.providerByRole = {{"/Backbone", provider0Name.toUri()},
                               {"/Head/Shard/0", provider1Name.toUri()}};
  if (!streamed) {
    assignment.providerByRole["/Aux"] = provider0Name.toUri();
  }

  auto makeRunnerSpec = [&] (size_t index, const std::string& role) {
    NativeModelRunnerSpec spec;
    spec.role = role;
    spec.kind = "onnx-model";
    spec.backend = "onnxruntime";
    spec.path = usePostSelectionAssembly
      ? "/integration-test/model.onnx"
      : useRealOnnx
      ? std::string(realOnnxModel)
      : "/integration-test/d2b-native.onnx";
    spec.metadata["test.providerName"] = environment.provider(index).getName().toUri();
    spec.metadata["test.providerBootId"] = "d2b-native-boot-" + std::to_string(index);
    spec.metadata["test.planDigest"] = planDigest;
    const auto artifactDigest =
      "sha256:" + std::string(64, index == 0 ? 'a' : 'b');
    const auto recipeDigest =
      "sha256:" + std::string(64, index == 0 ? 'c' : 'e');
    spec.metadata["test.artifactDigest"] = artifactDigest;
    spec.metadata["test.deviceId"] = "0";
    if (usePostSelectionAssembly) {
      spec.metadata["fragmentDigest"] = artifactDigest;
      spec.metadata["recipeDigest"] = recipeDigest;
      spec.metadata["modelManifestDigest"] =
        "sha256:" + std::string(64, '1');
      spec.metadata["artifactProfileDigest"] =
        "sha256:" + std::string(64, '2');
      spec.metadata["graphDigest"] = "sha256:" + std::string(64, '3');
      spec.metadata["canonicalInitializerDigest"] =
        "sha256:" + std::string(64, '4');
      spec.metadata["adapterDescriptorDigest"] =
        "sha256:" + std::string(64, '5');
      spec.metadata["assemblerDescriptorDigest"] =
        "sha256:" + std::string(64, '6');
      spec.metadata["backendAbi"] = "onnxruntime-cpu-v1";
      spec.metadata["precision"] = "float32";
      spec.metadata["quantization"] = "none";
      spec.metadata["layout"] = "NCHW";
      spec.metadata["padding"] = "none";
      spec.metadata["maxSourceBytes"] = "1048576";
      spec.metadata["maxAssembledBytes"] = "1048576";
      spec.metadata["maxNodes"] = "64";
    }
    if (useRealOnnx) {
      spec.metadata["executionProvider"] = "cpu";
      spec.metadata["inputNames"] = "x";
      spec.metadata["inputShape"] = "1,3";
      spec.metadata["outputNames"] = "y";
      spec.metadata["outputScope"] = role == "/Backbone"
        ? "features"
        : role == "/Head/Shard/0" ? "detections0" : "aux";
      spec.metadata["evidence.providerName"] =
        environment.provider(index).getName().toUri();
      spec.metadata["evidence.providerBootId"] =
        "d2b-native-boot-" + std::to_string(index);
      spec.metadata["evidence.epoch"] = "1";
      spec.metadata["evidence.modelDigest"] =
        "sha256:" + std::string(64, 'm');
      spec.metadata["evidence.planDigest"] = planDigest;
      spec.metadata["evidence.artifactDigest"] = spec.metadata["test.artifactDigest"];
      spec.metadata["evidence.createdAtMs"] = "1";
    }
    return spec;
  };

  for (size_t index = 0; index < environment.providerCount(); ++index) {
    auto& provider = environment.provider(index);
    if (!streamed) {
    }
    provider.markHybridResponseKeyWrappedForTest(serviceName);
    if (!streamed) {
      const auto responseKey = provider.prepareHybridSendKeyForTest(serviceName, "RESPONSE");
      environment.user().cacheHybridReceiveKeyForTest(
        responseKey.keyId, responseKey.epochId, responseKey.key);
    }
    const std::string role = index == 0 ? "/Backbone" : "/Head/Shard/0";
    std::vector<NativeModelRunnerSpec> runnerSpecs{
      makeRunnerSpec(index, role),
    };
    if (index == 0 && !streamed) {
      runnerSpecs.push_back(makeRunnerSpec(index, "/Aux"));
    }
    NativeProviderHandlerConfig config;
    config.plan = plan;
    config.assignment = assignment;
    config.runnerFactory = useRealOnnx
      ? realRunnerFactory
      : makeNativeIngressTestRunnerFactory(
          observedMutex, observedRoles, observedInputs, observedOutputs);
    config.runnerSpecs = runnerSpecs;
    config.finalResponseScope = "detections0";
    config.localProviderName = provider.getName().toUri();
    config.providerBootId = runnerSpecs.front().metadata.at("test.providerBootId");
    config.planDigest = planDigest;
    config.fetchTimeoutMs = 3000;
    config.maxSegmentSize = 4096;
    config.freshnessMs = 60000;
    config.allowPreassembledV3Compatibility = !usePostSelectionAssembly;
    if (usePostSelectionAssembly) {
      config.runnerPreparationFactory =
        [&, index] (ServiceProvider::CollaborationContext& context,
                    const NativeSelectionProjectionV3& projection,
                    const std::shared_ptr<ProtectedRuntime>&) {
          ++preparationFactoryCalls[index];
          if (projection.canonicalArtifactName.empty() ||
              projection.canonicalArtifactName !=
                context.assignment().assignedArtifact.toUri() ||
              projection.provider != context.localProvider().toUri() ||
              projection.requestId != context.sessionId()) {
            throw std::runtime_error(
              "post-selection assembly factory received unbound projection");
          }
          const auto role = projection.executionRole.roleId;
          if (role.empty() || role != context.role()) {
            throw std::runtime_error(
              "post-selection assembly factory received wrong local role");
          }
          // This deterministic factory stands in for the adapter's canonical
          // source fetch/assembly helper.  The production implementation is
          // the same runnerPreparationFactory seam; this gate proves that a
          // V3 Selection cannot execute the startup preassembled runner.
          return makeRunnerSpec(index, role);
        };
    }
    config.groupCoordinatorFactory =
      [&, index, localProvider = provider.getName().toUri()] (
          ServiceProvider::CollaborationContext& context,
          const std::map<std::string, std::string>& fields,
          const std::shared_ptr<NativeWorkStatistics>& statistics) {
        ++coordinatorFactoryCalls[index];
        const auto field = fields.find("groupCapabilityV1");
        if (field == fields.end()) {
          throw std::runtime_error("missing request-scoped group capability");
        }
        auto decoded = ProviderGroupCoordinator::decodeCapability(
          bytesFromHex(field->second));
        if (decoded.requestId != context.sessionId() ||
            decoded.planDigest != planDigest) {
          throw std::runtime_error("group capability request/plan mismatch");
        }
        auto options = makeD2bCoordinatorOptions();
        options.workStatistics = statistics;
        options.localProvider = localProvider;
        auto coordinator = std::make_shared<ProviderGroupCoordinator>(
          std::move(options));
        coordinator->installCapability(std::move(decoded), {}, true);
        return coordinator;
      };
    if (useRealOnnx) {
      config.executionEvidenceObserver = std::make_shared<
        std::function<void(const ExecutionEvidence&)>>(
        [evidenceMutex, observedEvidence] (const ExecutionEvidence& evidence) {
          std::lock_guard<std::mutex> lock(*evidenceMutex);
          (*observedEvidence)[evidence.providerName + ":" + evidence.roles.front()] =
            evidence;
        });
      if (index == 1 && !streamed) {
        config.requestStatisticsObserver = std::make_shared<
          std::function<void(const NativeRequestStatistics&)>>(
          [evidenceMutex, headStatistics] (const NativeRequestStatistics& statistics) {
            std::lock_guard<std::mutex> lock(*evidenceMutex);
            *headStatistics = statistics;
          });
      }
    }
    auto runtime = makeNativeProviderCollaborationRuntime(std::move(config));
    auto nativeHandler = std::move(runtime.handler);
    provider.addCollaborationHandler(
      serviceName,
      [&, index, nativeHandler = std::move(nativeHandler)] (
          ServiceProvider::CollaborationContext& context,
          const RequestMessage& request) mutable {
        handlerEntered[index] = true;
        streamPublisherObserved[index] = context.isStreamed();
        selectionDigests[index] = context.assignment().selectionDigest;
        nativeHandler(context, request);
      });
  }

  if (!environment.user().getControllerVersion(environment.profile().serviceName))
    installSignedFixtureStatus(environment);
  environment.enableProductionIngressForTest();
  if (!streamed) {
    const auto assignmentKey =
      environment.user().prepareHybridSendKeyForTest(
        serviceName, "REQUEST-LARGE");
    for (size_t index = 0; index < environment.providerCount(); ++index) {
      environment.provider(index).cacheHybridReceiveKeyForTest(
        assignmentKey.keyId, assignmentKey.epochId, assignmentKey.key);
    }
  }
  else {
    // The deferred stream binding is cryptographically bound to the
    // request's one-time UserToken.  Let the real provider ACK path create
    // and echo its one-time ProviderToken, while pre-installing only the
    // LocalMock Hybrid keys needed to exercise production encryption.
    const auto selectionKey = environment.user().prepareHybridSendKeyForTest(
        serviceName, "SELECTION");
    for (size_t index = 0; index < environment.providerCount(); ++index) {
      auto& provider = environment.provider(index);
      const auto ackKey = provider.prepareHybridSendKeyForTest(
          serviceName, "ACK");
      environment.user().cacheHybridReceiveKeyForTest(
          ackKey.keyId, ackKey.epochId, ackKey.key);
      const auto responseKey = provider.prepareHybridSendKeyForTest(
          serviceName, "RESPONSE");
      environment.user().cacheHybridReceiveKeyForTest(
          responseKey.keyId, responseKey.epochId, responseKey.key);
      provider.cacheHybridReceiveKeyForTest(
          selectionKey.keyId, selectionKey.epochId, selectionKey.key);
    }
  }
  for (size_t index = 0; index < environment.providerCount(); ++index) {
    auto providerNode = environment.provider(index).getName();
    providerNode.append("provider").append("0");
    environment.userPubSub().subscribeToProducer(
      providerNode,
      [&] (const ndn::svs::SVSPubSub::SubscriptionData& publication) {
        const auto response = parseResponseNameV2(publication.name);
        if (response && response->serviceName.equals(serviceName) &&
            response->requestId.equals(requestId)) {
          std::lock_guard<std::mutex> lock(responseNamesMutex);
          responseNames.insert(publication.name.toUri());
          uniqueResponsePublications = responseNames.size();
        }
      },
      true);
  }

  environment.user().setRequestPublisher(
    [&] (const ndn::Name&, const ndn::Name& requestName,
         const std::vector<ndn::Name>& providers,
         const ndn::Name& publishedService,
         const RequestMessage& request, size_t strategy) {
      if (streamed) {
        BOOST_REQUIRE(providers.empty());
        BOOST_CHECK_EQUAL(strategy, tlv::AllSelected);
      }
      else {
        BOOST_REQUIRE_EQUAL(providers.size(), 2U);
        BOOST_CHECK_EQUAL(strategy, tlv::FirstResponding);
      }
      BOOST_CHECK_EQUAL(publishedService, serviceName);
      const auto requestBlock = request.WireEncode();
      const auto encrypted = makeTestHybridPublication(
        requestName, serviceName, requestId, requesterName, "REQUEST",
        ndn::Buffer(requestBlock.data(), requestBlock.size()));
      for (size_t index = 0; index < environment.providerCount(); ++index) {
        environment.provider(index).cacheHybridReceiveKeyForTest(
          encrypted.key.keyId, encrypted.key.epochId, encrypted.key.key);
      }
      environment.userPubSub().publish(
        requestName,
        ndn::span<const uint8_t>(encrypted.wire.data(), encrypted.wire.size()));
    });

  auto makeAssignmentPayload = [&] (
      size_t index, const std::vector<std::string>& assignedRoles) {
    const auto providerName = environment.provider(index).getName();
    const auto projectedCapability = capability.projectForProvider(
      providerName.toUri());
    std::string selectionCapabilityHex = bytesToHex(
      ProviderGroupCoordinator::encodeCapability(projectedCapability));
    if (tamperCapability) {
      // Preserve the projected wire shape while changing the request-scoped
      // capability.  The Provider must reject this before native execution.
      auto& byte = selectionCapabilityHex[selectionCapabilityHex.size() / 2];
      byte = byte == '0' ? '1' : '0';
    }
    const auto artifactDigest =
      "sha256:" + std::string(64, index == 0 ? 'a' : 'b');
    const auto recipeDigest =
      "sha256:" + std::string(64, index == 0 ? 'c' : 'e');
    const auto deviceSet = useRealOnnx ? "cpu:0" : "cuda:0";
    const auto endpoint = makeV3TensorEndpointJson(
      provider0Name.toUri(), requesterName.toUri(), requestId.toUri(),
      planDigest, "backbone-to-head0", 7, "/Backbone", 0,
      "/Head/Shard/0", "\"/Head/Shard/0\"", "features",
      featureTensorDigest, pipelineLayoutDigest, pipelineLayoutDigest,
      "PIPELINE_TRANSFER", featureTensorDigest);
    const auto dependenciesJson = std::string("[{\"consumers\":[\"/Head/Shard/0\"],") +
      "\"expected_segments\":0,\"key_scope\":\"backbone-to-head0\"," +
      "\"object_name_template\":\"{producerProvider}/NDNSF/DI/DATA/{sessionId}/{keyScope}/{producerRole}\"," +
      "\"producers\":[\"/Backbone\"],\"required\":true," +
      "\"tensors\":[\"features\"],\"topic_prefix\":\"/activation\"," +
      "\"transportProfile\":\"NDNSF_DATA_V1\"," +
      "\"collectiveOperationIndex\":7,\"collectiveProducerRank\":\"0\"," +
      "\"collectiveSourceLayoutDigest\":\"" + pipelineLayoutDigest + "\"," +
      "\"collectiveTargetLayoutDigest\":\"" + pipelineLayoutDigest + "\"," +
      "\"collectiveTensorDigest\":\"" + featureTensorDigest + "\"}]";
    std::vector<ndn::Buffer> assignmentItems;
    assignmentItems.reserve(assignedRoles.size());
    const auto addAssignment = [&] (const std::string& assignedRole) {
      const auto roleKind = assignedRole == "/Aux"
        ? "COMPONENT_SET" : "TENSOR_RANK";
      const auto roleJson = makeV3SelectionRoleJson(
        assignedRole, 0, artifactDigest, recipeDigest, "onnxruntime",
        deviceSet, roleKind, usePostSelectionAssembly);
      const auto isProducer = assignedRole == "/Backbone";
      const auto isConsumer = assignedRole == "/Head/Shard/0";
      const auto dataflow = std::string("{\"attempt\":1,\"dataflow_digest\":\"") +
        planDigest + "\",\"may_publish\":[" +
        (isProducer ? endpoint : std::string()) +
        "],\"must_fetch\":[" +
        (isConsumer ? endpoint : std::string()) +
        "],\"plan_digest\":\"" + planDigest +
        "\",\"request_id\":\"" + requestId.toUri() +
        "\",\"role\":\"" + assignedRole +
        "\",\"terminal_response_owner\":" +
        (assignedRole == "/Head/Shard/0" ? "true" : "false") +
        ",\"wait_for\":[]}";
      const auto text = makeV3SelectionProjectionJson(
        roleJson, assignedRole, assignedRole, 0, providerName.toUri(),
        requestId.toUri(), planDigest, selectionCapabilityHex,
        dependenciesJson, (isProducer || assignedRole == "/Aux")
          ? withApplicationInput(dataflow, requesterName.toUri(), requestId.toUri(),
                                 planDigest, assignedRole) : dataflow,
        artifactDigest, deviceSet, {}, 0, assignedRole == "/Aux" ? 0 : 1);
      CollaborationAssignmentEnvelope envelope;
      envelope.role = assignedRole;
      envelope.assignedArtifact = ndn::Name("/artifact").append(assignedRole);
      envelope.opaquePayload = ndn::Buffer(
        reinterpret_cast<const uint8_t*>(text.data()), text.size());
      assignmentItems.push_back(
        encodeCollaborationAssignmentEnvelope(envelope));
    };
    for (const auto& assignedRole : assignedRoles) {
      addAssignment(assignedRole);
    }
    return assignmentItems.size() == 1
      ? assignmentItems.front()
      : encodeOpaqueAssignmentSet(assignmentItems);
  };

  std::map<std::string, ndn::Buffer> streamedRoleAssignments;
  std::map<std::string, ndn::Name> streamedRoleProviders;
  if (streamed) {
    // ParticipantSelectionPolicy returns the application's opaque projection
    // bytes. CommitCollaborationPlan supplies the framework envelope; passing
    // an already-enveloped value here would create a nested envelope that the
    // Provider cannot parse as the V3 JSON projection.
    for (const auto& [role, providerIndex] :
         std::map<std::string, size_t>{{"/Backbone", 0},
                                       {"/Head/Shard/0", 1}}) {
      const auto enveloped = makeAssignmentPayload(providerIndex, {role});
      CollaborationAssignmentEnvelope envelope;
      if (!decodeCollaborationAssignmentEnvelope(enveloped, envelope) ||
          envelope.role != role || envelope.opaquePayload.empty()) {
        throw std::runtime_error(
          "streamed test failed to build opaque V3 assignment projection");
      }
      streamedRoleAssignments.emplace(role, std::move(envelope.opaquePayload));
    }
    streamedRoleProviders.emplace("/Backbone", provider0Name);
    streamedRoleProviders.emplace("/Head/Shard/0", provider1Name);

    // CommitCollaborationPlan publishes Selection through this production
    // local-publication boundary. No test calls the Provider selection
    // parser directly in the streamed path.
    environment.user().setLocalPublicationHandler(
      [&environment] (const ndn::Name& messageName, const ndn::Buffer& wire) {
        if (!parseServiceSelectionNameV2(messageName)) return;
        environment.userPubSub().publish(
          messageName, ndn::span<const uint8_t>(wire.data(), wire.size()));
      });
  }

  RequestMessage request;
  const std::string requestText = "d2b-native-payload";
  ndn::Buffer requestPayload;
  if (useRealOnnx) {
    const std::array<float, 3> values{{1.0F, 2.0F, 3.0F}};
    requestPayload = ndn::Buffer(
      reinterpret_cast<const uint8_t*>(values.data()), sizeof(values));
  }
  else {
    requestPayload = ndn::Buffer(
      reinterpret_cast<const uint8_t*>(requestText.data()), requestText.size());
  }
  request.setPayload(requestPayload, requestPayload.size());
  request.setPolicyEpoch(environment.user().getCurrentPolicyEpoch());
  ndn::Name returnedRequestId;
  if (streamed) {
    StreamRequestOptions streamOptions;
    streamOptions.maxEvents = 4;
    streamOptions.interestWindow = 2;
    streamOptions.reorderCapacity = 2;
    streamOptions.publisherQueueCapacity = 2;
    streamOptions.retentionMs = 3000;
    streamOptions.maxEventWireBytes = 4096;

    returnedRequestId = environment.user().BeginCollaboration(
      serviceName, requestPayload, 200, 8000,
      [&] (const CollaborationAckClosure& closure) {
        ackObserved = closure.candidates.size() == 2;
        CollaborationPlan streamPlan;
        streamPlan.ackCollectionTimeMs = 200;
        streamPlan.timeoutMs = 8000;
        for (const auto& [role, provider] : streamedRoleProviders) {
          CollaborationRoleSpec roleSpec;
          roleSpec.role = role;
          roleSpec.service = serviceName;
          roleSpec.requiredArtifact = ndn::Name("/artifact").append(role);
          roleSpec.terminalResponseOwner = role == "/Head/Shard/0";
          streamPlan.roles.push_back(std::move(roleSpec));
        }
        streamPlan.keyScopes.push_back(CollaborationKeyScope{
          "backbone-to-head0", {"/Backbone", "/Head/Shard/0"}});
        streamPlan.dependencies.push_back(CollaborationDependency{
          {"/Backbone"}, {"/Head/Shard/0"}, "backbone-to-head0",
          ndn::Name("/activation"), true});
        streamPlan.participantSelector =
          std::make_shared<StreamedNativeD2bSelection>(
            streamedRoleProviders, streamedRoleAssignments);
        try {
          streamedPlanCommitted = environment.user().CommitCollaborationPlan(
            closure.requestId, closure.digest, std::move(streamPlan));
        }
        catch (const std::exception& error) {
          std::lock_guard<std::mutex> lock(streamedResultMutex);
          streamedErrorMessage = error.what();
          streamedError = true;
        }
      },
      [&] (const ResponseMessage&) {},
      [&] (const ndn::Name&) { timedOut = true; },
      requestId,
      CollaborationAckCoverageHandler(),
      RequestCapabilities(),
      std::optional<StreamRequestOptions>(streamOptions),
      [&] (const ndn::Buffer& event) {
        std::lock_guard<std::mutex> lock(streamedResultMutex);
        streamedEvents.emplace_back(
          reinterpret_cast<const char*>(event.data()), event.size());
      },
      [&] (const ndn::Buffer& response) {
        std::lock_guard<std::mutex> lock(streamedResultMutex);
        streamedResult.assign(
          reinterpret_cast<const char*>(response.data()), response.size());
        streamedComplete = true;
      },
      [&] (const StreamedInvocationError& error) {
        std::lock_guard<std::mutex> lock(streamedResultMutex);
        streamedErrorMessage = error.message;
        streamedError = true;
      });
  }
  else {
    returnedRequestId = environment.user().RequestService(
      std::vector<ndn::Name>{provider0Name, provider1Name}, serviceName, request, 200,
      ServiceUser::AckCandidatesHandler(
        [&] (const std::vector<AckSelectionCandidate>& candidates) {
          ackObserved = candidates.size() == 2;
          if (candidates.size() == 2) {
            BOOST_REQUIRE(environment.user().setSelectionAssignmentPayloadForRequest(
              requestId,
              provider0Name,
              makeAssignmentPayload(
                0, std::vector<std::string>{"/Backbone", "/Aux"})));
            BOOST_REQUIRE(environment.user().setSelectionAssignmentPayloadForRequest(
              requestId,
              provider1Name,
              makeAssignmentPayload(
                1, std::vector<std::string>{"/Head/Shard/0"})));
          }
          return candidates;
        }),
      8000,
      [&] (const ndn::Name&) { timedOut = true; },
      [&] (const ResponseMessage& response) {
        if (response.getStatus()) ++successfulResponses;
        else ++deniedResponses;
      },
      tlv::FirstResponding,
      requestId);
  }
  BOOST_REQUIRE_EQUAL(returnedRequestId, requestId);

  environment.pumpUntil([&] {
    return (environment.provider(0).getPendingRequestCountForTesting() == 1 &&
            environment.provider(1).getPendingRequestCountForTesting() == 1) ||
           timedOut;
  });
  if (!streamed && usePostSelectionAssembly && !timedOut) {
    // The request is pending and the deterministic ACK has not been
    // published yet.  The production post-Selection preparation seam must
    // remain untouched for both Providers until authenticated Selection.
    BOOST_CHECK_EQUAL(preparationFactoryCalls[0].load(), 0U);
    BOOST_CHECK_EQUAL(preparationFactoryCalls[1].load(), 0U);
  }
  if (!streamed) {
  for (size_t index = 0; index < environment.providerCount(); ++index) {
    RequestAckMessage ack;
    ack.setStatus(true);
    ack.setMessage("d2b-native-ack-" + std::to_string(index));
    if (streamed) {
      const auto certificate = environment.keyChain().getPib().getIdentity(
          environment.provider(index).getName())
        .getDefaultKey().getDefaultCertificate();
      const auto publicKey = certificate.getPublicKey();
      ndn::Buffer publicKeyBuffer(publicKey.begin(), publicKey.end());
      ndn::util::Sha256 digest;
      digest << std::string(reinterpret_cast<const char*>(publicKey.data()),
                            publicKey.size());
      SelectionInputKeyOffer offer;
      offer.setField("schemaVersion", "NDNSF-STREAM-GRANT-V1");
      offer.setField("recipient", environment.provider(index).getName().toUri());
      offer.setField("recipientCertName", certificate.getName().toUri());
      offer.setField("recipientPublicKey", selectionGatedHex(publicKeyBuffer));
      offer.setField("recipientCertDigest", "sha256:" + digest.toString());
      offer.setField("providerBootEpoch",
                     environment.provider(index).getName().toUri() + ":" +
                       environment.provider(index).getProviderBootEpoch());
      ack.setSelectionInputKeyOffer(offer);
    }
    const auto ackName = makeRequestAckNameV2(
      environment.provider(index).getName(), requesterName, serviceName, requestId);
    const auto ackBlock = ack.WireEncode();
    const auto encrypted = makeTestHybridPublication(
      ackName, serviceName, requestId, environment.provider(index).getName(), "ACK",
      ndn::Buffer(ackBlock.data(), ackBlock.size()));
    environment.user().cacheHybridReceiveKeyForTest(
      encrypted.key.keyId, encrypted.key.epochId, encrypted.key.key);
    environment.providerPubSub(index).publish(
      ackName,
      ndn::span<const uint8_t>(encrypted.wire.data(), encrypted.wire.size()));
  }
  }

  if (streamed) {
    environment.pumpUntil([&] {
      return streamedPlanCommitted || streamedError || timedOut;
    });
  }
  const auto selectionFailed = [&] {
    for (size_t index = 0; index < environment.providerCount(); ++index) {
      if (selectionDigests[index].empty()) {
        continue;
      }
      const auto status = environment.provider(index).getSelectionExecutionStatus(
        selectionDigests[index]);
      if (status && (status->state == SelectionExecutionState::Failed ||
                     status->state == SelectionExecutionState::Rejected)) {
        return true;
      }
    }
    return false;
  };
  environment.pumpUntil([&] {
    if (streamed) {
      // Response publication and the terminal End event are independent SVS
      // publications.  Do not stop the production gate when the Response is
      // observed before the consumer has validated End and fired onComplete.
      return streamedComplete || streamedError || timedOut ||
             (tamperCapability && selectionFailed());
    }
    if (!tamperCapability && uniqueResponsePublications.load() == 1) {
      std::lock_guard<std::mutex> lock(*evidenceMutex);
      if (!useRealOnnx || headStatistics->has_value()) return true;
    }
    return streamedComplete || streamedError || timedOut ||
           (tamperCapability && selectionFailed() && deniedResponses.load() != 0);
  });

  BOOST_CHECK(ackObserved);
  if (!tamperCapability) {
    BOOST_CHECK(handlerEntered[0]);
    BOOST_CHECK(handlerEntered[1]);
    BOOST_CHECK_EQUAL(coordinatorFactoryCalls[0].load(), streamed ? 1U : 2U);
    BOOST_CHECK_EQUAL(coordinatorFactoryCalls[1].load(), 1U);
    BOOST_CHECK_EQUAL(uniqueResponsePublications.load(), 1U);
    BOOST_CHECK(!timedOut);
    if (streamed) {
      std::lock_guard<std::mutex> lock(streamedResultMutex);
      BOOST_CHECK(streamedPlanCommitted);
      BOOST_CHECK(streamedComplete);
      BOOST_CHECK(!streamedError);
      // Every selected role receives the streamed Request options, but only
      // the terminal role receives the Provider-specific event-key grant and
      // may publish user-facing events.  The Backbone remains data-plane only.
      BOOST_CHECK(!streamPublisherObserved[0]);
      BOOST_CHECK(streamPublisherObserved[1]);
      BOOST_REQUIRE_EQUAL(streamedEvents.size(), 1U);
      BOOST_CHECK_EQUAL(streamedEvents.front(), "detections0:features:d2b-native-payload");
      BOOST_CHECK_EQUAL(streamedResult, "detections0:features:d2b-native-payload");
    }
  }
  else {
    BOOST_CHECK(selectionFailed());
    BOOST_CHECK_EQUAL(successfulResponses.load(), 0U);
    BOOST_CHECK_EQUAL(deniedResponses.load(), 1U);
    BOOST_CHECK_GT(uniqueResponsePublications.load(), 0U);
    {
      std::lock_guard<std::mutex> lock(*observedMutex);
      BOOST_CHECK(observedRoles->empty());
      BOOST_CHECK(observedInputs->empty());
      BOOST_CHECK(observedOutputs->empty());
    }
    BOOST_CHECK(!timedOut);
  }
  if (!tamperCapability && !useRealOnnx) {
    std::lock_guard<std::mutex> lock(*observedMutex);
    BOOST_CHECK(observedRoles->count("/Backbone") != 0);
    BOOST_CHECK(observedRoles->count("/Head/Shard/0") != 0);
    if (!streamed) {
      BOOST_CHECK(observedRoles->count("/Aux") != 0);
      BOOST_REQUIRE(observedOutputs->count("/Aux") != 0);
      BOOST_CHECK_EQUAL(
        observedOutputs->at("/Aux").at("aux"),
        "aux:d2b-native-payload");
    }
    BOOST_REQUIRE(observedInputs->count("/Head/Shard/0") != 0);
    const auto& headInputs = observedInputs->at("/Head/Shard/0");
    BOOST_REQUIRE(headInputs.count("backbone-to-head0") != 0);
    BOOST_CHECK_EQUAL(headInputs.at("backbone-to-head0"),
                      "features:d2b-native-payload");
    BOOST_REQUIRE(observedOutputs->count("/Head/Shard/0") != 0);
    BOOST_CHECK_EQUAL(
      observedOutputs->at("/Head/Shard/0").at("detections0"),
      "detections0:features:d2b-native-payload");
  }
  else if (!tamperCapability) {
    std::lock_guard<std::mutex> lock(*evidenceMutex);
    BOOST_REQUIRE_EQUAL(observedEvidence->size(), 3U);
    for (const auto& item : *observedEvidence) {
      const auto& evidence = item.second;
      BOOST_CHECK(evidence.runnerKind == RunnerKind::OnnxRuntimeCpu);
      BOOST_CHECK(evidence.realCompute);
      BOOST_CHECK(!evidence.cpuFallbackUsed);
      BOOST_CHECK(evidence.loadCompleted);
      BOOST_CHECK(evidence.warmupCompleted);
      BOOST_CHECK_EQUAL(evidence.planDigest, planDigest);
      BOOST_REQUIRE_EQUAL(evidence.artifactDigests.size(), 1U);
    }
    BOOST_CHECK(observedEvidence->count(
      provider0Name.toUri() + ":/Backbone") != 0);
    BOOST_CHECK(observedEvidence->count(
      provider0Name.toUri() + ":/Aux") != 0);
    BOOST_CHECK(observedEvidence->count(
      provider1Name.toUri() + ":/Head/Shard/0") != 0);
    if (!streamed) {
      BOOST_REQUIRE(*headStatistics);
      const auto& statistics = **headStatistics;
      BOOST_CHECK(statistics.completionAdmitted);
      BOOST_REQUIRE(statistics.finalExecutionEvidence);
      const auto& headEvidence = *statistics.finalExecutionEvidence;
      BOOST_CHECK(headEvidence.runnerKind == RunnerKind::OnnxRuntimeCpu);
      BOOST_CHECK(headEvidence.executionCompleted);
      BOOST_CHECK_EQUAL(headEvidence.requestId, requestId.toUri());
      BOOST_CHECK_EQUAL(headEvidence.planDigest, planDigest);
      BOOST_REQUIRE_EQUAL(statistics.runtimeMetrics.size(), 1U);
    }
  }
  if (!tamperCapability && usePostSelectionAssembly) {
    BOOST_CHECK_EQUAL(preparationFactoryCalls[0].load(), streamed ? 1U : 2U);
    BOOST_CHECK_EQUAL(preparationFactoryCalls[1].load(), 1U);
  }
}

struct Spec175NativeTinyStreamResult
{
  std::size_t ackCandidates = 0;
  std::string ackProvider;
  std::string ackService;
  bool requestObserved = false;
  bool ackPublicationObserved = false;
  std::string requestPublicationName;
  std::size_t requestPublicationCount = 0;
  std::string ackPublicationName;
  bool ackClosed = false;
  bool recoveryAckClosed = false;
  bool planCommitted = false;
  bool timedOut = false;
  bool completed = false;
  std::size_t completionCallbacks = 0;
  bool failed = false;
  bool cancelled = false;
  bool streamedContext = false;
  std::size_t streamedProviderCount = 0;
  std::size_t replacementProviderExecutions = 0;
  std::size_t replacementEventsPublished = 0;
  std::size_t providerTransportDetachments = 0;
  std::size_t unselectedProviderExecutions = 0;
  std::size_t providerCoordinatorCompletions = 0;
  std::size_t providerFailures = 0;
  std::size_t streamErrorCallbacks = 0;
  std::vector<SelectionExecutionStatus> coreDeadlineFailures;
  bool permutedRoleProviderMap = false;
  std::vector<std::string> events;
  std::string finalPayload;
  std::string error;
  std::string providerFailureError;
  StreamedInvocationErrorCode errorCode = StreamedInvocationErrorCode::EventTimeout;
  ndn::Name errorRequestId;
  ndn::Name errorProviderName;
  ndn::Name injectedFailureProviderName;
  uint64_t errorExpectedCursor = 0;
  test::PacketBridgeStats bridgeStats;
  std::size_t retentionSuppressions = 0;
  std::size_t retentionExpirations = 0;
  std::size_t publicationSuppressions = 0;
  std::size_t publicationReorders = 0;
  std::size_t publicationDuplicates = 0;
  std::size_t tamperedPublications = 0;
  std::size_t publisherQueueHighWater = 0;
  std::size_t callbackQueueHighWater = 0;
  std::size_t callbackConcurrencyHighWater = 0;
  std::vector<ProviderDecodeStateSnapshot> decodeStateSnapshots;
  std::vector<NativeEpochCoordinatorResult::CacheObservation> cacheObservations;
  std::vector<NativeRequestStatistics> requestStatistics;
  bool requestStatisticsBeforeEpochCompletion = false;
  std::vector<std::int64_t> fullPrefixControlTokens;
  std::vector<std::size_t> fullPrefixControlInputExtents;
  std::size_t conversationReceipts = 0;
  std::size_t conversationCommitAcks = 0;
  std::size_t conversationRollbackAcks = 0;
  std::size_t conversationControlsPublished = 0;
  bool conversationCommitAckDropped = false;
  std::string conversationControlError;
};

enum class Spec175NativeTinyFault
{
  None,
  ReorderEvent3After4,
  DuplicateEvent4,
  DropFirstEvent5Data,
  NeverRetainedEvent5,
  RetentionExpiredEvent5,
  EndBeforeGapEvent5,
  CancelAfterThirdEvent,
  ExpiredDeadline,
  CallbackThrowsAtThirdEvent,
  TamperEventOneSignature,
  SlowConsumerCapacityOne,
  ProviderUnavailableAfterEvent3,
  ProviderUnavailableAfterEvent3WithReplacement,
  NativeFirstRoleFailure,
  NativeFinalRoleFailure,
};

enum class Spec190NativeConversationFault
{
  None,
  CommitAndFinalize,
  LostFinalize,
  CommitAckLoss,
  WrongRole,
  Malformed,
  NoControl,
};

struct Spec175NativeTinyCaseOptions
{
  std::string caseId;
  bool permuteRoleProviders = false;
  bool extraUnselectedProvider = false;
  bool allowReplacement = false;
  bool suppressProviderPeerSyncAfterCommit = false;
  Spec175NativeTinyFault fault = Spec175NativeTinyFault::None;
  std::string samplingMode = "Greedy";
  double samplingTemperature = 0.0;
  std::size_t samplingTopK = 1;
  double samplingTopP = 1.0;
  double samplingRepetitionPenalty = 1.0;
  std::uint64_t samplingSeed = 1'750'001;
  std::vector<std::string> stopStrings;
  std::filesystem::path tokenizerPath;
  std::string tokenizerDigest;
  Spec190NativeConversationFault conversationFault =
    Spec190NativeConversationFault::None;
};

std::filesystem::path
findSpec175TinyOneRoleFixture()
{
  return ndnsf::test::testFixturePath("spec175/tiny-causal-lm-v1/one-role/role-0.onnx");
}

std::filesystem::path
findSpec175TinyTwoRoleFixture()
{
  const auto first = ndnsf::test::testFixturePath(
    "spec175/tiny-causal-lm-v1/two-role/role-0.onnx");
  ndnsf::test::testFixturePath("spec175/tiny-causal-lm-v1/two-role/role-1.onnx");
  return first.parent_path();
}

std::filesystem::path
findSpec175TinyRoleFixture(std::size_t providerCount)
{
  if (providerCount == 2) return findSpec175TinyTwoRoleFixture();
  const auto first = ndnsf::test::testFixturePath(
    "spec175/tiny-causal-lm-v1/four-role/role-0.onnx");
  for (std::size_t index = 1; index < providerCount; ++index) {
    ndnsf::test::testFixturePath("spec175/tiny-causal-lm-v1/four-role/role-" +
                                std::to_string(index) + ".onnx");
  }
  return first.parent_path();
}

std::filesystem::path
findSpec175TinyStandaloneTokenizer()
{
  return ndnsf::test::testFixturePath("spec175/tiny-causal-lm-v1/standalone/tokenizer.json");
}

std::filesystem::path
findSpec175TinyUnicodeTokenizer()
{
  return ndnsf::test::testFixturePath(
    "spec175/tiny-causal-lm-v1/standalone/unicode/tokenizer.json");
}

ndn::Buffer
makeSpec175TinyRequestPayload()
{
  const std::int64_t token = 3;
  std::vector<std::uint8_t> bytes(sizeof(token));
  std::memcpy(bytes.data(), &token, sizeof(token));
  const auto bundle = ndnsf::di::makeEncodedTensorBundle(
    "input_ids",
    {ndnsf::di::NamedTensor{
      "input_ids", ndnsf::di::TensorElementType::Int64, {1, 1}, std::move(bytes)}});
  return ndn::Buffer(bundle.payload.data(), bundle.payload.size());
}

struct Spec175TinyFullPrefixControlResult
{
  std::vector<std::int64_t> tokens;
  std::vector<std::size_t> inputExtents;
};

Spec175TinyFullPrefixControlResult
runSpec175TinyFullPrefixControl(const NativeModelRunnerSpec& spec);

enum class RequestStatisticsFault
{
  NONE,
  OBSERVER,
  EXECUTION,
};

Spec175NativeTinyStreamResult
runSpec175NativeTinyOneRoleCase(RequestStatisticsFault statisticsFault = RequestStatisticsFault::NONE)
{
  Spec175NativeTinyStreamResult result;
#ifndef NDNSF_DI_ENABLE_ONNXRUNTIME_CPP
  result.failed = true;
  result.error = "NDNSF_DI_ENABLE_ONNXRUNTIME_CPP is disabled";
  return result;
#else
  const auto fixture = findSpec175TinyOneRoleFixture();
  if (fixture.empty()) {
    result.failed = true;
    result.error = "Spec175 tiny one-role ONNX fixture is unavailable";
    return result;
  }
  const auto tokenizerPath = findSpec175TinyStandaloneTokenizer();
  BOOST_REQUIRE(!tokenizerPath.empty());
  ScopedSpec175CertifiedModels certifiedModels("i01");
  const auto certifiedModel = certifiedModels.materialize(fixture, 0);

  test::BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Spec175/Formal/NativeTiny/I01");
  profile.providerCount = 1;
  test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();

  const auto serviceName = environment.profile().serviceName;
  const auto requesterName = environment.user().getName();
  const auto providerName = environment.provider().getName();
  const auto requestId = ndn::Name("/spec175-native-tiny-i01");
  const std::string role = "/LLM/Pipeline/Stage/0";
  const std::string planDigest = "sha256:" + std::string(64, '1');
  const std::string artifactDigest = "sha256:" + std::string(64, '2');
  const std::string modelDigest = "sha256:" + std::string(64, '3');
  const std::string recipeDigest = "sha256:" + std::string(64, '4');
  const std::string samplingDigest =
    "sha256:1750001000000000000000000000000000000000000000000000000000000000";
  const std::string tokenizerDigest =
    "sha256:bf0f0fa65dc5aafe690ee497b4c8e2abe408fb4788c5ef035964dc94f15ca5a6";
  const std::string providerBootId = "spec175-native-tiny-i01-boot";
  const auto makeCapabilityAssignment = [&] {
    return std::string("role=") + role +
      ";provider=" + providerName.toUri() +
      ";backend=onnxruntime;device=cpu:0;artifactDigest=" + artifactDigest +
      ";recipeDigest=" + recipeDigest + ";executionPolicy=DATA_DRIVEN_V2;";
  };

  NativeExecutionPlan plan;
  plan.serviceName = serviceName.toUri();
  plan.modelName = "spec175-tiny-causal-lm-v1";
  plan.modelFamily = "spec175-tiny-causal-lm";
  plan.modelFormat = "onnx";
  plan.plannerKind = "PreSplitFirstStrategy";
  plan.executionPolicy = "DATA_DRIVEN_V2";
  plan.roles = {role};
  NativeDependencySpec feedback;
  feedback.producers = {role};
  feedback.consumers = {role};
  feedback.keyScope = "token-feedback";
  feedback.topicPrefix = "/Spec175/Formal/NativeTiny/I01/feedback";
  feedback.objectNameTemplate =
    "{producerProvider}/NDNSF/DI/FEEDBACK/{sessionId}/{producerRole}/bundle/{sequence}";
  feedback.operationKind = "TOKEN_FEEDBACK";
  feedback.useNdnsfDataV1 = true;
  feedback.collectiveOperationIndex = 0;
  feedback.collectiveProducerRank = "0";
  feedback.collectiveSourceLayoutDigest = spec175Digest('c');
  feedback.collectiveTargetLayoutDigest = feedback.collectiveSourceLayoutDigest;
  feedback.collectiveTensorDigest = spec175Digest('d');
  plan.dependencies = {feedback};

  NativeProviderAssignment assignment;
  assignment.providerByRole.emplace(role, providerName.toUri());

  NativeModelRunnerSpec runnerSpec;
  runnerSpec.role = role;
  runnerSpec.kind = "spec175-tiny-stateful-onnx";
  runnerSpec.backend = "onnxruntime";
  runnerSpec.path = certifiedModel.string();
  runnerSpec.metadata["executionProvider"] = "cpu";
  runnerSpec.metadata["statefulModel"] = "true";
  runnerSpec.metadata["streamingGeneration"] = "true";
  runnerSpec.metadata["maxGeneratedTokens"] = "8";
  runnerSpec.metadata["eosTokenIds"] = "2";
  runnerSpec.metadata["samplingDigest"] = samplingDigest;
  runnerSpec.metadata["inputNames"] =
    "input_ids,attention_kv_in,recurrent_state_in,convolution_state_in";
  runnerSpec.metadata["outputNames"] =
    "logits,attention_kv_out,recurrent_state_out,convolution_state_out";
  runnerSpec.metadata["stateInputNames"] =
    "attention_kv_in,recurrent_state_in,convolution_state_in";
  runnerSpec.metadata["stateOutputNames"] =
    "attention_kv_out,recurrent_state_out,convolution_state_out";
  runnerSpec.metadata["fragmentDigest"] = artifactDigest;
  runnerSpec.metadata["evidence.providerName"] = providerName.toUri();
  runnerSpec.metadata["evidence.providerBootId"] = providerBootId;
  runnerSpec.metadata["evidence.epoch"] = "1";
  runnerSpec.metadata["evidence.modelDigest"] = modelDigest;
  runnerSpec.metadata["evidence.planDigest"] = planDigest;
  runnerSpec.metadata["evidence.artifactDigest"] = artifactDigest;
  runnerSpec.metadata["evidence.createdAtMs"] = "1";
  bindSpec175CertifiedRunnerMetadata(
    runnerSpec, 0, 1, artifactDigest, recipeDigest);

  std::vector<GroupOperationV1> operations;
  for (std::uint64_t index = 0; index < 9; ++index) {
    GroupOperationV1 operation;
    operation.operationIndex = index;
    operation.kind = "TOKEN_FEEDBACK";
    operation.producerRanks = {"0"};
    operation.consumerRanks = {"0"};
    operation.tensorLayoutDigest = feedback.collectiveSourceLayoutDigest;
    operation.maxBytes = 4096;
    operation.maxSegments = 1;
    operations.push_back(std::move(operation));
  }
  const auto providerPrefix = providerName;
  ProviderGroupCoordinator capabilitySealer(makeD2bCoordinatorOptions());
  const auto capability = capabilitySealer.createCapability(
    requestId.toUri(), "attempt-1", planDigest, "group-spec175-i01", 1,
    {{providerName.toUri(), 0, "offer-p0", providerPrefix.toUri()}},
    operations, 4096, 2000, 8000);
  const auto providerCapabilityHex = bytesToHex(
    ProviderGroupCoordinator::encodeCapability(
      capability.projectForProvider(providerName.toUri())));
  // The authenticated single-role generation keeps feedback in LocalDependencyIo.
  // Its signed plan dependency remains; it has no network tensor endpoint.
  const auto dependenciesJson = std::string("[{\"consumers\":[\"") + role +
    "\"],\"expected_segments\":0,\"key_scope\":\"token-feedback\"," +
    "\"object_name_template\":\"{producerProvider}/NDNSF-DI/{sessionId}/" +
    "{producerRole}/{role}/{sequence}\",\"operationKind\":\"TOKEN_FEEDBACK\"," +
    "\"producers\":[\"" + role + "\"],\"required\":true," +
    "\"tensors\":[\"input_ids\"],\"topic_prefix\":\"/Spec175/feedback\"," +
    "\"transportProfile\":\"NDNSF_DATA_V1\",\"collectiveOperationIndex\":0," +
    "\"collectiveProducerRank\":\"0\",\"collectiveSourceLayoutDigest\":\"" +
    feedback.collectiveSourceLayoutDigest +
    "\",\"collectiveTargetLayoutDigest\":\"" +
    feedback.collectiveTargetLayoutDigest +
    "\",\"collectiveTensorDigest\":\"" + feedback.collectiveTensorDigest +
    "\"}]";
  const auto roleJson = makeSpec175CertifiedRoleJson(
    role, 0, 1, artifactDigest, recipeDigest);
  const auto dataflowJson = std::string("{\"attempt\":1,\"dataflow_digest\":\"") +
    planDigest + "\",\"may_publish\":[],\"must_fetch\":[],\"plan_digest\":\"" + planDigest +
    "\",\"request_id\":\"" + requestId.toUri() + "\",\"role\":\"" + role +
    "\",\"terminal_response_owner\":true,\"wait_for\":[]}";
  const auto projectionJson = makeV3SelectionProjectionJson(
    roleJson, role, role, 0, providerName.toUri(), requestId.toUri(), planDigest,
    providerCapabilityHex, dependenciesJson,
    withApplicationInput(dataflowJson, requesterName.toUri(), requestId.toUri(),
                         planDigest, role), artifactDigest, "cpu:0",
    makeSpec175GenerationContractJson(
      8, 1, samplingDigest, tokenizerDigest), 0, 4);
  std::map<std::string, ndn::Buffer> selectionAssignmentByProvider;
  selectionAssignmentByProvider.emplace(
    providerName.toUri(),
    ndn::Buffer(reinterpret_cast<const std::uint8_t*>(projectionJson.data()),
                projectionJson.size()));

  auto runnerFactory = std::make_shared<RegistryNativeModelRunnerFactory>();
  registerOnnxRuntimeBackend(*runnerFactory);
  NativeProviderHandlerConfig handlerConfig;
  handlerConfig.plan = plan;
  handlerConfig.assignment = assignment;
  handlerConfig.runnerFactory = runnerFactory;
  handlerConfig.runnerSpecs = {runnerSpec};
  handlerConfig.finalResponseScope = "final-response";
  handlerConfig.localProviderName = providerName.toUri();
  handlerConfig.providerBootId = providerBootId;
  handlerConfig.planDigest = planDigest;
  handlerConfig.fetchTimeoutMs = 3000;
  handlerConfig.maxSegmentSize = 4096;
  handlerConfig.freshnessMs = 60000;
  handlerConfig.enableNativeEpochCoordinator = true;
  handlerConfig.maxGenerationEpochs = 8;
  handlerConfig.generationStateInputNames = {
    "attention_kv_in", "recurrent_state_in", "convolution_state_in"};
  handlerConfig.generationStateOutputNames = {
    "attention_kv_out", "recurrent_state_out", "convolution_state_out"};
  handlerConfig.generationEosTokenIds = {2};
  handlerConfig.generationSamplingDigest =
    runnerSpec.metadata.at("samplingDigest");
  handlerConfig.generationDecodersFactory =
    [tokenizerPath] (const std::string& digest) {
      NativeStandaloneTokenizerOptions options;
      options.tokenizerPath = tokenizerPath.string();
      return makeNativeStandaloneTokenizerDecoders(std::move(options), digest);
    };
  handlerConfig.requireGenerationTextOutput = true;
  handlerConfig.allowPreassembledV3Compatibility = true;
  auto nativeFailure = std::make_shared<std::atomic<bool>>(false);
  auto nativeFailureMessage = std::make_shared<std::string>();
  auto nativeFailureMutex = std::make_shared<std::mutex>();
  handlerConfig.nativeFailureObserver = std::make_shared<
    NativeProviderHandlerConfig::NativeFailureObserver>(
      [nativeFailure, nativeFailureMessage, nativeFailureMutex] (
          const std::string& failedRole, const std::string& message) {
        std::lock_guard<std::mutex> lock(*nativeFailureMutex);
        *nativeFailureMessage = failedRole + ": " + message;
        nativeFailure->store(true, std::memory_order_release);
      });
  auto cacheObservations = std::make_shared<
    std::vector<NativeEpochCoordinatorResult::CacheObservation>>();
  auto cacheObservationMutex = std::make_shared<std::mutex>();
  auto requestStatistics = std::make_shared<std::vector<NativeRequestStatistics>>();
  auto statisticsBeforeEpoch = std::make_shared<std::atomic<bool>>(false);
  auto epochCompleted = std::make_shared<std::atomic<bool>>(false);
  handlerConfig.epochCoordinatorCompletionObserver =
    std::make_shared<NativeProviderHandlerConfig::EpochCoordinatorCompletionObserver>(
      [cacheObservations, cacheObservationMutex, epochCompleted] (
          const std::string&, const NativeEpochCoordinatorResult& coordinated) {
        std::lock_guard<std::mutex> lock(*cacheObservationMutex);
        *cacheObservations = coordinated.cacheObservations;
        epochCompleted->store(true, std::memory_order_release);
      });
  handlerConfig.requestStatisticsObserver = std::make_shared<
    std::function<void(const NativeRequestStatistics&)>>(
      [requestStatistics, cacheObservationMutex, statisticsBeforeEpoch,
       epochCompleted, statisticsFault] (const NativeRequestStatistics& statistics) {
        if (!epochCompleted->load(std::memory_order_acquire))
          statisticsBeforeEpoch->store(true, std::memory_order_relaxed);
        {
          std::lock_guard<std::mutex> lock(*cacheObservationMutex);
          requestStatistics->push_back(statistics);
        }
        if (statisticsFault == RequestStatisticsFault::OBSERVER)
          throw std::runtime_error("intentional request statistics observer failure");
      });
  handlerConfig.groupCoordinatorFactory =
    [providerName = providerName.toUri(), planDigest, statisticsFault] (
        ServiceProvider::CollaborationContext& context,
        const std::map<std::string, std::string>& fields,
        const std::shared_ptr<NativeWorkStatistics>& statistics) {
      const auto field = fields.find("groupCapabilityV1");
      if (field == fields.end()) {
        throw std::runtime_error("Spec175 I01 assignment has no GroupCapabilityV1");
      }
      auto decoded = ProviderGroupCoordinator::decodeCapability(
        bytesFromHex(field->second));
      if (decoded.requestId != context.sessionId() ||
          decoded.planDigest != planDigest) {
        throw std::runtime_error("Spec175 I01 GroupCapabilityV1 binding mismatch");
      }
      auto options = makeD2bCoordinatorOptions();
      options.workStatistics = statistics;
      options.localProvider = providerName;
      auto coordinator = std::make_shared<ProviderGroupCoordinator>(
        std::move(options));
      coordinator->installCapability(std::move(decoded), {}, true);
      if (statisticsFault == RequestStatisticsFault::EXECUTION)
        throw std::runtime_error("intentional native execution failure");
      return coordinator;
    };
  auto nativeRuntime = makeNativeProviderCollaborationRuntime(
    std::move(handlerConfig));
  auto decodeStateSnapshotReader = nativeRuntime.decodeStateSnapshot;
  auto nativeHandler = std::move(nativeRuntime.handler);
  const auto capabilityAssignment = makeCapabilityAssignment();
  environment.provider().addCollaborationHandler(
    serviceName,
    [capabilityAssignment] (const RequestMessage&) {
      ServiceProvider::AckDecision decision;
      decision.status = true;
      decision.payload = ndn::Buffer(
        reinterpret_cast<const std::uint8_t*>(capabilityAssignment.data()),
        capabilityAssignment.size());
      return decision;
    },
    [&, nativeHandler = std::move(nativeHandler)] (
          ServiceProvider::CollaborationContext& context,
          const RequestMessage& request) mutable {
      result.streamedContext = context.isStreamed();
      nativeHandler(context, request);
    });

  if (!environment.user().getControllerVersion(environment.profile().serviceName))
    installSignedFixtureStatus(environment);
  environment.enableProductionIngressForTest();
  environment.provider().markHybridResponseKeyWrappedForTest(serviceName);
  const auto selectionKey = environment.user().prepareHybridSendKeyForTest(
    serviceName, "SELECTION");
  const auto ackKey = environment.provider().prepareHybridSendKeyForTest(
    serviceName, "ACK");
  environment.user().cacheHybridReceiveKeyForTest(
    ackKey.keyId, ackKey.epochId, ackKey.key);
  const auto responseKey = environment.provider().prepareHybridSendKeyForTest(
    serviceName, "RESPONSE");
  environment.user().cacheHybridReceiveKeyForTest(
    responseKey.keyId, responseKey.epochId, responseKey.key);
  environment.provider().cacheHybridReceiveKeyForTest(
    selectionKey.keyId, selectionKey.epochId, selectionKey.key);

  // Observe both production SVS publication boundaries.  These diagnostics
  // are intentionally independent of the User ACK closure: an empty closure
  // must tell us whether the Provider never emitted an ACK or the User could
  // not match/decrypt the emitted ACK.
  environment.providerPubSub().subscribeToProducer(
    environment.profile().userNode,
    [&] (const ndn::svs::SVSPubSub::SubscriptionData& publication) {
      if (const auto parsed = parseRequestNameV2(publication.name);
          parsed && parsed->serviceName.equals(serviceName) &&
          parsed->requestId.equals(requestId)) {
        result.requestObserved = true;
        result.requestPublicationName = publication.name.toUri();
      }
    },
    true);
  auto providerProducer = environment.profile().providerNode;
  providerProducer.append("0");
  environment.userPubSub().subscribeToProducer(
    providerProducer,
    [&] (const ndn::svs::SVSPubSub::SubscriptionData& publication) {
      if (const auto parsed = parseRequestAckNameV2(publication.name);
          parsed && parsed->serviceName.equals(serviceName) &&
          parsed->requestId.equals(requestId)) {
        result.ackPublicationObserved = true;
        result.ackPublicationName = publication.name.toUri();
      }
    },
    true);

  environment.user().setRequestPublisher(
    [&] (const ndn::Name&, const ndn::Name& requestName,
         const std::vector<ndn::Name>& providers,
         const ndn::Name& publishedService,
         const RequestMessage& request, size_t strategy) {
      BOOST_REQUIRE(providers.empty());
      BOOST_CHECK_EQUAL(publishedService, serviceName);
      BOOST_CHECK_EQUAL(strategy, tlv::AllSelected);
      result.requestPublicationName = requestName.toUri();
      const auto requestBlock = request.WireEncode();
      const auto encrypted = makeTestHybridPublication(
        requestName, serviceName, requestId, requesterName, "REQUEST",
        ndn::Buffer(requestBlock.data(), requestBlock.size()));
      environment.provider().cacheHybridReceiveKeyForTest(
        encrypted.key.keyId, encrypted.key.epochId, encrypted.key.key);
      environment.userPubSub().publish(
        requestName,
        ndn::span<const uint8_t>(encrypted.wire.data(), encrypted.wire.size()));
    });
  environment.user().setLocalPublicationHandler(
    [&environment] (const ndn::Name& messageName, const ndn::Buffer& wire) {
      if (parseServiceSelectionNameV2(messageName)) {
        environment.userPubSub().publish(
          messageName, ndn::span<const uint8_t>(wire.data(), wire.size()));
      }
    });

  const auto requestPayload = makeSpec175TinyRequestPayload();
  StreamRequestOptions streamOptions;
  streamOptions.maxEvents = 9;
  streamOptions.interestWindow = 4;
  streamOptions.reorderCapacity = 4;
  streamOptions.publisherQueueCapacity = 4;
  streamOptions.retentionMs = 3000;
  streamOptions.maxEventWireBytes = 4096;
  {
    const auto returnedRequestId = environment.user().BeginCollaboration(
      serviceName, requestPayload, 1000, 8000,
      [&] (const CollaborationAckClosure& closure) {
        result.ackCandidates = closure.candidates.size();
        if (!closure.candidates.empty()) {
          result.ackProvider = closure.candidates.front().providerName.toUri();
          result.ackService = closure.candidates.front().serviceName.toUri();
        }
        result.ackClosed = closure.candidates.size() == 1;
        CollaborationPlan collaborationPlan;
        collaborationPlan.ackCollectionTimeMs = 1000;
        collaborationPlan.timeoutMs = 8000;
        CollaborationRoleSpec roleSpec;
        roleSpec.role = role;
        roleSpec.service = serviceName;
        roleSpec.requiredArtifact = ndn::Name("/artifact").append(role);
        roleSpec.terminalResponseOwner = true;
        collaborationPlan.roles.push_back(std::move(roleSpec));
        collaborationPlan.participantSelector =
          std::make_shared<Spec175AckCapabilitySelection>(
            selectionAssignmentByProvider);
        try {
          result.planCommitted = environment.user().CommitCollaborationPlan(
            closure.requestId, closure.digest, std::move(collaborationPlan));
        }
        catch (const std::exception& error) {
          result.failed = true;
          result.error = error.what();
        }
      },
      [&] (const ResponseMessage&) {},
      [&] (const ndn::Name&) { result.timedOut = true; },
      requestId,
      CollaborationAckCoverageHandler(),
      RequestCapabilities(),
      std::optional<StreamRequestOptions>(streamOptions),
      [&] (const ndn::Buffer& event) {
        result.events.emplace_back(
          reinterpret_cast<const char*>(event.data()), event.size());
      },
      [&] (const ndn::Buffer& response) {
        result.finalPayload.assign(
          reinterpret_cast<const char*>(response.data()), response.size());
        result.completed = true;
        ++result.completionCallbacks;
      },
      [&] (const StreamedInvocationError& error) {
        result.failed = true;
        result.error = error.message;
      });
    BOOST_REQUIRE_EQUAL(returnedRequestId, requestId);
  }

  const auto terminal = [&] {
    if (result.timedOut || (result.failed && !result.planCommitted)) return true;
    if (!result.completed && !result.failed && !nativeFailure->load(std::memory_order_acquire))
      return false;
    std::lock_guard<std::mutex> lock(*cacheObservationMutex);
    return !requestStatistics->empty();
  };
  for (int round = 0; round < 16 && !terminal(); ++round) {
    environment.pumpUntil(terminal);
  }
  if (nativeFailure->load(std::memory_order_acquire)) {
    std::lock_guard<std::mutex> lock(*nativeFailureMutex);
    result.failed = true;
    result.error = *nativeFailureMessage;
  }
  result.decodeStateSnapshots.push_back(decodeStateSnapshotReader());
  {
    std::lock_guard<std::mutex> lock(*cacheObservationMutex);
    result.cacheObservations = *cacheObservations;
    result.requestStatistics = *requestStatistics;
  }
  result.requestStatisticsBeforeEpochCompletion =
    statisticsBeforeEpoch->load(std::memory_order_relaxed);
  const auto fullPrefix = runSpec175TinyFullPrefixControl(runnerSpec);
  result.fullPrefixControlTokens = fullPrefix.tokens;
  result.fullPrefixControlInputExtents = fullPrefix.inputExtents;
  return result;
#endif
}

Spec175TinyFullPrefixControlResult
runSpec175TinyFullPrefixControl(const NativeModelRunnerSpec& spec)
{
#ifndef NDNSF_DI_ENABLE_ONNXRUNTIME_CPP
  throw std::runtime_error("Spec175 full-prefix control requires ONNX Runtime");
#else
  RegistryNativeModelRunnerFactory factory;
  registerOnnxRuntimeBackend(factory);
  auto runner = factory.create(spec);

  Spec175TinyFullPrefixControlResult result;
  std::vector<std::int64_t> prefix{3};
  for (std::size_t epoch = 0; epoch < 8; ++epoch) {
    RoleExecutionContext context;
    context.sessionId = "spec175-tiny-full-prefix-control";
    context.role = spec.role;
    // This reference deliberately presents no predecessor state. The
    // production ONNX adapter therefore materializes the certified zero state
    // and recomputes the complete logical prefix on every call.
    context.inferenceEpoch = 0;
    std::vector<std::uint8_t> prefixBytes(
      prefix.size() * sizeof(std::int64_t));
    std::memcpy(prefixBytes.data(), prefix.data(), prefixBytes.size());
    context.inputsByScope.emplace(
      "input_ids",
      makeEncodedTensorBundle("input_ids", {NamedTensor{
      "input_ids", TensorElementType::Int64,
      {1, static_cast<std::int64_t>(prefix.size())},
      std::move(prefixBytes)}}));
    for (const auto* stateName : {
           "attention_kv_in", "recurrent_state_in", "convolution_state_in"}) {
      context.inputsByScope.emplace(
        stateName,
        makeEncodedTensorBundle(stateName, {NamedTensor{
          stateName, TensorElementType::Float32, {4, 8},
          std::vector<std::uint8_t>(4 * 8 * sizeof(float), 0)}}));
    }

    const auto outputs = runner->run(context);
    const auto encoded = outputs.find("onnx-output-bundle");
    if (encoded == outputs.end() ||
        !isEncodedTensorBundle(encoded->second.payload)) {
      throw std::runtime_error("Spec175 full-prefix control has no ONNX output");
    }
    const auto outputTensors = decodeTensorBundle(encoded->second.payload);
    const auto& logits = findTensor(outputTensors, "logits");
    if (logits.elementType != TensorElementType::Float32 ||
        logits.shape.empty() || logits.shape.back() <= 0 ||
        logits.payload.size() % sizeof(float) != 0) {
      throw std::runtime_error("Spec175 full-prefix control logits are invalid");
    }
    std::vector<float> values(logits.payload.size() / sizeof(float));
    std::memcpy(values.data(), logits.payload.data(), logits.payload.size());
    const auto vocabulary = static_cast<std::size_t>(logits.shape.back());
    if (values.size() < vocabulary || values.size() % vocabulary != 0) {
      throw std::runtime_error(
        "Spec175 full-prefix control logits vocabulary is invalid");
    }
    const auto begin = values.end() - static_cast<std::ptrdiff_t>(vocabulary);
    const auto token = static_cast<std::int64_t>(
      std::distance(begin, std::max_element(begin, values.end())));
    result.inputExtents.push_back(prefix.size());
    result.tokens.push_back(token);
    prefix.push_back(token);
    if (token == 2) {
      break;
    }
  }
  return result;
#endif
}

Spec175NativeTinyStreamResult
runSpec175NativeTinyMultiProviderCase(std::size_t providerCount,
                                      Spec175NativeTinyCaseOptions caseOptions)
{
  Spec175NativeTinyStreamResult result;
  const bool traceEnabled = std::getenv("SPEC175_TRACE") != nullptr;
  const auto trace = [&] (const std::string& message) {
    if (traceEnabled) {
      std::cerr << "SPEC175_TRACE " << caseOptions.caseId << ' '
                << message << std::endl;
    }
  };
#ifndef NDNSF_DI_ENABLE_ONNXRUNTIME_CPP
  result.failed = true;
  result.error = "NDNSF_DI_ENABLE_ONNXRUNTIME_CPP is disabled";
  return result;
#else
  if (providerCount < 2 || providerCount > 4) {
    result.failed = true;
    result.error = "Spec175 native tiny case requires 2-4 Providers";
    return result;
  }
  const auto fixture = findSpec175TinyRoleFixture(providerCount);
  if (fixture.empty()) {
    result.failed = true;
    result.error = "Spec175 tiny role ONNX fixture is unavailable";
    return result;
  }
  const auto defaultTokenizerPath = findSpec175TinyStandaloneTokenizer();
  const auto tokenizerPath = caseOptions.tokenizerPath.empty()
    ? defaultTokenizerPath : caseOptions.tokenizerPath;
  BOOST_REQUIRE(!tokenizerPath.empty());
  ScopedSpec175CertifiedModels certifiedModels(caseOptions.caseId);

  test::BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Spec175/Formal/NativeTiny/").append(
    caseOptions.caseId);
  const auto totalProviderCount = providerCount +
    (caseOptions.extraUnselectedProvider ? 1U : 0U);
  profile.providerCount = totalProviderCount;
  test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  trace("bootstrap-ready");

  auto suppressProviderPeerSync = std::make_shared<std::atomic<bool>>(false);
  const auto providerSyncPrefix = environment.profile().syncPrefix;
  std::vector<ndn::signal::ScopedConnection> providerPeerBridges;
  for (std::size_t source = 0; source < environment.providerCount(); ++source) {
    for (std::size_t destination = 0; destination < environment.providerCount(); ++destination) {
      if (source == destination) {
        continue;
      }
      providerPeerBridges.emplace_back(
        environment.providerFace(source).onSendInterest.connect(
          [&environment, destination, suppressProviderPeerSync,
           providerSyncPrefix] (const ndn::Interest& interest) {
            if (suppressProviderPeerSync->load(std::memory_order_acquire) &&
                providerSyncPrefix.isPrefixOf(interest.getName())) {
              return;
            }
            environment.providerFace(destination).receive(interest);
          }));
      providerPeerBridges.emplace_back(
        environment.providerFace(source).onSendData.connect(
          [&environment, destination, suppressProviderPeerSync,
           providerSyncPrefix] (const ndn::Data& data) {
            if (suppressProviderPeerSync->load(std::memory_order_acquire) &&
                providerSyncPrefix.isPrefixOf(data.getName())) {
              return;
            }
            environment.providerFace(destination).receive(data);
          }));
    }
  }

  const auto serviceName = environment.profile().serviceName;
  const auto requesterName = environment.user().getName();
  std::vector<std::string> roles;
  roles.reserve(providerCount);
  for (std::size_t index = 0; index < providerCount; ++index) {
    roles.push_back("/LLM/Pipeline/Stage/" + std::to_string(index));
  }
  const auto& role0 = roles.front();
  const auto& finalRole = roles.back();
  std::vector<std::size_t> roleProviderIndex(providerCount);
  for (std::size_t index = 0; index < providerCount; ++index) {
    roleProviderIndex[index] = caseOptions.permuteRoleProviders
      ? (index + 1) % providerCount : index;
  }
  NativeExecutionPlan plan;
  plan.serviceName = serviceName.toUri();
  plan.modelName = "spec175-tiny-causal-lm-v1";
  plan.modelFamily = "spec175-tiny-causal-lm";
  plan.modelFormat = "onnx";
  plan.plannerKind = "PreSplitFirstStrategy";
  plan.executionPolicy = "DATA_DRIVEN_V2";
  plan.streamingOperationStride = providerCount;
  plan.roles = roles;
  const auto objectTemplate =
    "{producerProvider}/NDNSF-DI/{sessionId}/{producerRole}/{role}/{sequence}";
  for (std::size_t index = 0; index + 1 < providerCount; ++index) {
    NativeDependencySpec activation(
      {roles[index]}, {roles[index + 1]}, "activation-" + std::to_string(index),
      "/Spec175/activation/" + std::to_string(index), objectTemplate,
      1, 0, {"hidden_in"});
    activation.operationKind = "ACTIVATION";
    activation.useNdnsfDataV1 = true;
    activation.collectiveOperationIndex = index;
    activation.collectiveProducerRank = std::to_string(index);
    activation.collectiveSourceLayoutDigest = "sha256:" +
      std::string(64, static_cast<char>('a' + index));
    activation.collectiveTargetLayoutDigest = activation.collectiveSourceLayoutDigest;
    activation.collectiveTensorDigest = "sha256:" +
      std::string(64, static_cast<char>('b' + index));
    plan.dependencies.push_back(std::move(activation));
  }
  NativeDependencySpec feedback(
    {finalRole}, {role0}, "token-feedback", "/Spec175/feedback",
    objectTemplate, 1, 0, {"input_ids"});
  feedback.operationKind = "TOKEN_FEEDBACK";
  feedback.useNdnsfDataV1 = true;
  feedback.collectiveOperationIndex = providerCount - 1;
  feedback.collectiveProducerRank = std::to_string(providerCount - 1);
  feedback.collectiveSourceLayoutDigest = "sha256:" + std::string(64, 'c');
  feedback.collectiveTargetLayoutDigest = feedback.collectiveSourceLayoutDigest;
  feedback.collectiveTensorDigest = "sha256:" + std::string(64, 'd');
  plan.dependencies.push_back(std::move(feedback));

  NativeProviderAssignment assignment;
  for (std::size_t index = 0; index < providerCount; ++index) {
    assignment.providerByRole.emplace(
      roles[index], environment.provider(roleProviderIndex[index]).getName().toUri());
  }
  result.permutedRoleProviderMap = caseOptions.permuteRoleProviders && std::all_of(
    roles.begin(), roles.end(), [&] (const auto& role) {
      const auto roleIndex = static_cast<std::size_t>(
        std::stoul(role.substr(role.find_last_of('/') + 1)));
      return assignment.providerByRole.at(role) !=
        environment.provider(roleIndex).getName().toUri();
    });
  const auto planDigest = std::string("sha256:") + std::string(64, '1');
  const auto recipeDigest = std::string("sha256:") + std::string(64, '4');
  const auto requestId = ndn::Name("/spec175-native-tiny-" + caseOptions.caseId);
  BOOST_REQUIRE_EQUAL(requestId.size(), 1U);
  const auto recoveryRequestId = ndn::Name(
    "/spec175-native-tiny-" + caseOptions.caseId + "-recovery");
  BOOST_REQUIRE_EQUAL(recoveryRequestId.size(), 1U);
  std::optional<test::RequestScope> requestScope;
  auto retentionExpirations = std::make_shared<std::atomic_size_t>(0);
  auto conversationCommitAckDropped = std::make_shared<std::atomic<bool>>(false);
  test::FaultProfile transportFaults;
  switch (caseOptions.fault) {
    case Spec175NativeTinyFault::ReorderEvent3After4:
      break;
    case Spec175NativeTinyFault::DuplicateEvent4:
      break;
    case Spec175NativeTinyFault::DropFirstEvent5Data:
      transportFaults.dropStreamDataCursor = 5;
      transportFaults.dropStreamDataCount = 1;
      break;
    case Spec175NativeTinyFault::RetentionExpiredEvent5:
      transportFaults.dropStreamInterestPredicate =
        [retentionExpirations, eventProducer = environment.provider(roleProviderIndex.back()).getName()] (const ndn::Interest& interest) {
          const auto parsed = test::inspectEventCursorForTest(interest.getName(), eventProducer);
          return parsed && *parsed == 5 &&
            retentionExpirations->load(std::memory_order_relaxed) == 0;
        };
      break;
    case Spec175NativeTinyFault::EndBeforeGapEvent5:
      transportFaults.dropStreamDataCursor = 5;
      transportFaults.dropStreamDataCount =
        std::numeric_limits<std::size_t>::max();
      break;
    case Spec175NativeTinyFault::ProviderUnavailableAfterEvent3:
      transportFaults.dropStreamDataCursor = 4;
      transportFaults.dropStreamDataCount =
        std::numeric_limits<std::size_t>::max();
      break;
    case Spec175NativeTinyFault::ProviderUnavailableAfterEvent3WithReplacement:
      break;
    case Spec175NativeTinyFault::CancelAfterThirdEvent:
    case Spec175NativeTinyFault::ExpiredDeadline:
    case Spec175NativeTinyFault::CallbackThrowsAtThirdEvent:
    case Spec175NativeTinyFault::SlowConsumerCapacityOne:
    case Spec175NativeTinyFault::None:
    case Spec175NativeTinyFault::NeverRetainedEvent5:
      break;
    case Spec175NativeTinyFault::TamperEventOneSignature:
      transportFaults.tamperStreamDataCursor = 1;
      transportFaults.tamperStreamDataCount = 1;
      break;
  }
  if (caseOptions.conversationFault == Spec190NativeConversationFault::CommitAckLoss) {
    const auto droppedProvider =
      environment.provider(roleProviderIndex.back()).getName();
    ServiceProviderTestAccess::setCollaborationPublicationInterceptor(
        environment.provider(roleProviderIndex.back()),
        [droppedProvider, conversationCommitAckDropped] (const ndn::Name& dataName) {
          const auto parsed = parseCollaborationDataName(dataName);
          if (!parsed || parsed->producerName != droppedProvider ||
              parsed->keyScope != "ndnsf-di-conversation-state-v1" ||
              parsed->topic != ndn::Name("/ndnsf-di/conversation/commit")) {
            return true;
          }
          if (!conversationCommitAckDropped->exchange(true)) {
            return false;
          }
          return true;
        });
  }
  const auto samplingDigest = std::string("sha256:") +
    "1750001000000000000000000000000000000000000000000000000000000000";
  const auto defaultTokenizerDigest = std::string(
    "sha256:bf0f0fa65dc5aafe690ee497b4c8e2abe408fb4788c5ef035964dc94f15ca5a6");
  const auto tokenizerDigest = caseOptions.tokenizerDigest.empty()
    ? defaultTokenizerDigest : caseOptions.tokenizerDigest;

  std::vector<GroupOperationV1> operations;
  // The multi-Provider tiny fixture uses a four-token causal run.  The
  // replacement proof commits three tokens and requires the spare to publish
  // the fourth token and End; the one-Provider fixture remains eight-token.
  const std::size_t maxGenerationEpochs =
    (caseOptions.caseId == "i02" || caseOptions.allowReplacement) ? 4 : 8;
  operations.reserve((maxGenerationEpochs + 1) * providerCount);
  for (std::uint64_t index = 0;
       index < (maxGenerationEpochs + 1) * providerCount; ++index) {
    const auto edgeOrdinal = static_cast<std::size_t>(index % providerCount);
    GroupOperationV1 operation;
    operation.operationIndex = index;
    operation.kind = edgeOrdinal + 1 == providerCount
      ? "TOKEN_FEEDBACK" : "ACTIVATION";
    const auto producerRank = edgeOrdinal + 1 == providerCount
      ? providerCount - 1 : edgeOrdinal;
    const auto consumerRank = edgeOrdinal + 1 == providerCount
      ? 0 : edgeOrdinal + 1;
    operation.producerRanks = {std::to_string(producerRank)};
    operation.consumerRanks = {std::to_string(consumerRank)};
    operation.tensorLayoutDigest = "sha256:" +
      std::string(64, edgeOrdinal + 1 == providerCount
        ? 'c' : static_cast<char>('a' + edgeOrdinal));
    operation.maxBytes = 4096;
    operation.maxSegments = 1;
    operations.push_back(std::move(operation));
  }
  ProviderGroupCoordinator capabilitySealer(makeD2bCoordinatorOptions());
  std::vector<GroupMemberV1> members;
  members.reserve(providerCount);
  for (std::size_t roleIndex = 0; roleIndex < providerCount; ++roleIndex) {
    const auto providerIndex = roleProviderIndex[roleIndex];
    // NativeGroupKeyAdmission binds this prefix to the authenticated Provider
    // identity from the ACK.  The SVS node is a transport producer name, not
    // the NDNSF_DATA_V1 endpoint namespace.
    const auto providerPrefix = environment.provider(providerIndex).getName();
    members.push_back(GroupMemberV1{
      environment.provider(providerIndex).getName().toUri(),
      roleIndex,
      "offer-p" + std::to_string(providerIndex),
      providerPrefix.toUri()});
  }
  const auto capability = capabilitySealer.createCapability(
    requestId.toUri(), "attempt-1", planDigest,
    "group-spec175-" + caseOptions.caseId, 1, members,
    operations, 4096, 2000, 8000);
  std::optional<GroupCapabilityV1> replacementCapability;
  auto replacementMembers = members;
  if (caseOptions.allowReplacement) {
    ProviderGroupCoordinator replacementCapabilitySealer(makeD2bCoordinatorOptions());
    const auto finalRoleIndex = providerCount - 1;
    const auto replacementPrefix =
      environment.provider(providerCount).getName();
    replacementMembers[finalRoleIndex] = GroupMemberV1{
      environment.provider(providerCount).getName().toUri(),
      finalRoleIndex,
      "offer-p" + std::to_string(providerCount),
      replacementPrefix.toUri()};
    replacementCapability = replacementCapabilitySealer.createCapability(
      recoveryRequestId.toUri(), "attempt-2", planDigest,
      "group-spec175-" + caseOptions.caseId + "-recovery", 2,
      replacementMembers, operations, 4096, 2000, 8000);
  }

  auto runnerFactory = std::make_shared<RegistryNativeModelRunnerFactory>();
  registerOnnxRuntimeBackend(*runnerFactory);
  const auto makeRunnerSpec = [&] (const std::string& role,
                                   const std::filesystem::path& path,
                                   const std::string& providerName) {
    const auto roleIndex = static_cast<std::size_t>(
      std::stoul(role.substr(role.find_last_of('/') + 1)));
    const auto artifactDigest =
      "sha256:" + std::string(64, static_cast<char>('2' + roleIndex));
    NativeModelRunnerSpec spec;
    spec.role = role;
    spec.kind = "spec175-tiny-stateful-onnx";
    spec.backend = "onnxruntime";
    spec.path = path.string();
    spec.metadata["executionProvider"] = "cpu";
    spec.metadata["statefulModel"] = "true";
    spec.metadata["inputNames"] = role == role0
      ? "input_ids,attention_kv_in,recurrent_state_in,convolution_state_in"
      : "hidden_in,attention_kv_in,recurrent_state_in,convolution_state_in";
    spec.metadata["outputNames"] = role == finalRole
      ? "logits,attention_kv_out,recurrent_state_out,convolution_state_out"
      : "hidden_out,attention_kv_out,recurrent_state_out,convolution_state_out";
    spec.metadata["stateInputNames"] =
      "attention_kv_in,recurrent_state_in,convolution_state_in";
    spec.metadata["stateOutputNames"] =
      "attention_kv_out,recurrent_state_out,convolution_state_out";
    spec.metadata["inputScope.input_ids"] = "request-input";
    if (role != role0) {
      const auto roleIndex = static_cast<std::size_t>(
        std::stoul(role.substr(role.find_last_of('/') + 1)));
      spec.metadata["inputScope.hidden_in"] =
        "activation-" + std::to_string(roleIndex - 1);
    }
    spec.metadata["outputAlias.hidden_out"] = "hidden_in";
    spec.metadata["fragmentDigest"] = artifactDigest;
    spec.metadata["recipeDigest"] = recipeDigest;
    spec.metadata["evidence.providerName"] = providerName;
    spec.metadata["evidence.providerBootId"] = providerName + "-boot";
    spec.metadata["evidence.modelDigest"] = planDigest;
    spec.metadata["evidence.planDigest"] = planDigest;
    spec.metadata["evidence.artifactDigest"] = spec.metadata["fragmentDigest"];
    spec.metadata["evidence.createdAtMs"] = "1";
    bindSpec175CertifiedRunnerMetadata(
      spec, roleIndex, providerCount, artifactDigest, recipeDigest);
    return spec;
  };

  std::vector<NativeModelRunnerSpec> specs;
  std::map<std::string, ndn::Buffer> selectionAssignmentByProvider;
  std::map<std::string, ndn::Buffer> recoverySelectionAssignmentByProvider;
  auto providerCoordinatorCompletions =
    std::make_shared<std::atomic_size_t>(0);
  auto providerFailures = std::make_shared<std::atomic_size_t>(0);
  auto retentionSuppressions = std::make_shared<std::atomic_size_t>(0);
  auto publicationSuppressions = std::make_shared<std::atomic_size_t>(0);
  auto publicationReorders = std::make_shared<std::atomic_size_t>(0);
  auto publicationDuplicates = std::make_shared<std::atomic_size_t>(0);
  auto unselectedProviderExecutions = std::make_shared<std::atomic_size_t>(0);
  auto replacementProviderExecutions = std::make_shared<std::atomic_size_t>(0);
  auto replacementEventsPublished = std::make_shared<std::atomic_size_t>(0);
  auto providerTransportDetachments = std::make_shared<std::atomic_size_t>(0);
  auto streamedContextByRole = std::make_shared<std::vector<bool>>(
    providerCount, false);
  auto streamedContextMutex = std::make_shared<std::mutex>();
  auto callbacksInFlight = std::make_shared<std::atomic_size_t>(0);
  auto callbackConcurrencyHighWater = std::make_shared<std::atomic_size_t>(0);
  auto providerFailureMutex = std::make_shared<std::mutex>();
  auto providerFailureMessage = std::make_shared<std::string>();
  std::vector<std::function<ProviderDecodeStateSnapshot()>>
    decodeStateSnapshotReaders;
  specs.reserve(providerCount);
  for (std::size_t roleIndex = 0; roleIndex < providerCount; ++roleIndex) {
    const auto providerIndex = roleProviderIndex[roleIndex];
    const auto certifiedModel = certifiedModels.materialize(
      fixture / ("role-" + std::to_string(roleIndex) + ".onnx"), roleIndex);
    specs.push_back(makeRunnerSpec(
      roles[roleIndex], certifiedModel,
      environment.provider(providerIndex).getName().toUri()));
  }
  const auto requestPayload = makeSpec175TinyRequestPayload();
  const auto requestContractDigest = nativePlanningDigest(
    requestPayload.data(), requestPayload.size());
  NativeJson roleMapJson = NativeJson::array();
  for (const auto& [role, provider] : assignment.providerByRole) {
    roleMapJson.push_back(NativeJson::array({role, provider}));
  }
  const auto conversationRoleMapDigest = nativePlanningDigest(
    nativeCanonicalJson(roleMapJson));
  const auto conversationRetentionDeadlineMs = static_cast<std::uint64_t>(
    std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count()) + 60000;
  const bool conversationRequest =
    caseOptions.conversationFault != Spec190NativeConversationFault::None;
  const auto conversationId = std::string("spec190-production-conversation");
  const auto conversationBindingJson = conversationRequest
    ? nativeCanonicalJson(NativeJson{
        {"schema", "ndnsf-di-conversation-turn-binding-v1"},
        {"version", 1}, {"conversation_id", conversationId},
        {"parent_context_epoch", 0}, {"successor_context_epoch", 1},
        {"service_name", serviceName.toUri()},
        {"plan_role_map_digest", conversationRoleMapDigest},
        {"request_contract_digest", requestContractDigest},
        {"retention_deadline_ms", conversationRetentionDeadlineMs},
        {"parent_checkpoint_digest", ""}})
    : std::string{};
  const auto makeProjectionPayload = [&] (
      std::size_t roleIndex,
      std::size_t providerIndex,
      const ndn::Name& projectionRequestId,
      std::uint64_t attempt,
      const std::string& projectedCapabilityHex,
      const std::vector<std::int64_t>& committedPrefix = {}) {
    const auto& projectionMembers =
      caseOptions.allowReplacement && projectionRequestId == recoveryRequestId
        ? replacementMembers : members;
    std::string dependenciesJson = "[";
    std::vector<std::string> mayPublish;
    std::vector<std::string> mustFetch;
    for (std::size_t edgeIndex = 0; edgeIndex < plan.dependencies.size(); ++edgeIndex) {
      const auto& dependency = plan.dependencies[edgeIndex];
      if (edgeIndex != 0) dependenciesJson += ',';
      dependenciesJson += std::string("{\"consumers\":[\"") +
        dependency.consumers.front() + "\"],\"expected_segments\":0," +
        "\"key_scope\":\"" + dependency.keyScope +
        "\",\"object_name_template\":\"" + dependency.objectNameTemplate +
        "\",\"operationKind\":\"" + dependency.operationKind +
        "\",\"producers\":[\"" + dependency.producers.front() +
        "\"],\"required\":true,\"tensors\":[\"" +
        dependency.tensors.front() + "\"],\"topic_prefix\":\"" +
        dependency.topicPrefix +
        "\",\"transportProfile\":\"NDNSF_DATA_V1\"," +
        "\"collectiveOperationIndex\":" +
        std::to_string(dependency.collectiveOperationIndex) +
        ",\"collectiveProducerRank\":\"" +
        dependency.collectiveProducerRank +
        "\",\"collectiveSourceLayoutDigest\":\"" +
        dependency.collectiveSourceLayoutDigest +
        "\",\"collectiveTargetLayoutDigest\":\"" +
        dependency.collectiveTargetLayoutDigest +
        "\",\"collectiveTensorDigest\":\"" +
        dependency.collectiveTensorDigest + "\"}";
      const auto producerRoleIndex = dependency.operationKind == "TOKEN_FEEDBACK"
        ? providerCount - 1 : edgeIndex;
      // Cross-role feedback carries the same signed C04 endpoint/stride as
      // activations; only the authenticated single-role self edge stays local.
      // A generation projection must carry one endpoint for every epoch.  The
      // production V3 parser validates this before the native coordinator can
      // enter sequence zero; a single epoch-0 endpoint is not a complete
      // sealed generation contract.
      for (std::size_t epoch = 0; epoch <= maxGenerationEpochs; ++epoch) {
      const auto round = epoch * providerCount +
        dependency.collectiveOperationIndex;
        const auto groupId = std::string("group-spec175-") + caseOptions.caseId;
        NativeTensorEndpointV3 certifiedEndpoint;
        certifiedEndpoint.producerNamespace =
          projectionMembers[producerRoleIndex].endpointPrefix;
        certifiedEndpoint.requester = requesterName.toUri();
        certifiedEndpoint.requestId = projectionRequestId.toUri();
        certifiedEndpoint.attempt = attempt;
        certifiedEndpoint.planDigest = planDigest;
        certifiedEndpoint.groupId = groupId;
        certifiedEndpoint.groupEpoch = std::to_string(attempt);
        certifiedEndpoint.operation = dependency.operationKind;
        certifiedEndpoint.round = round;
        certifiedEndpoint.namingOperationStride = providerCount;
        certifiedEndpoint.sourceKind = "ROLE";
        certifiedEndpoint.producerRole = dependency.producers.front();
        certifiedEndpoint.producerRank = producerRoleIndex;
        certifiedEndpoint.consumerRole = dependency.consumers.front();
        certifiedEndpoint.consumerRoles = {dependency.consumers.front()};
        certifiedEndpoint.tensorId = dependency.tensors.front();
        certifiedEndpoint.tensorDigest = dependency.collectiveTensorDigest;
        certifiedEndpoint.layoutDigest =
          dependency.collectiveSourceLayoutDigest;
        certifiedEndpoint.targetLayoutDigest =
          dependency.collectiveTargetLayoutDigest;
        certifiedEndpoint.segmentCount = 1;
        certifiedEndpoint.securityProfile = "NDNSF_DATA_V1";
        certifiedEndpoint.noProgressDeadlineMs = 2000;
        certifiedEndpoint.hardDeadlineMs = 8000;
        certifiedEndpoint.manifestDigest = nativePlanningDigest(
          nativeCanonicalJson(NativeJson{
            {"requestId", certifiedEndpoint.requestId},
            {"attempt", certifiedEndpoint.attempt},
            {"planDigest", certifiedEndpoint.planDigest},
            {"group", certifiedEndpoint.groupId},
            {"epoch", certifiedEndpoint.groupEpoch},
            {"operation", certifiedEndpoint.operation},
            {"round", certifiedEndpoint.round},
            {"producer", certifiedEndpoint.producerRole},
            {"consumers", certifiedEndpoint.consumerRoles},
            {"tensor", certifiedEndpoint.tensorId},
            {"bundleTensorNames", certifiedEndpoint.bundleTensorNames},
            {"tensorDigest", certifiedEndpoint.tensorDigest}}));
        const auto endpoint = makeV3TensorEndpointJson(
          projectionMembers[producerRoleIndex].endpointPrefix,
          requesterName.toUri(), projectionRequestId.toUri(), planDigest,
          groupId, round,
          dependency.producers.front(), producerRoleIndex,
          dependency.consumers.front(),
          "\"" + dependency.consumers.front() + "\"",
          dependency.tensors.front(), dependency.collectiveTensorDigest,
          dependency.collectiveSourceLayoutDigest,
          dependency.collectiveTargetLayoutDigest, dependency.operationKind,
          certifiedEndpoint.manifestDigest,
          attempt, certifiedEndpoint.namingOperationStride);
        if (dependency.producers.front() == roles[roleIndex]) {
          mayPublish.push_back(endpoint);
        }
        if (dependency.consumers.front() == roles[roleIndex]) {
          mustFetch.push_back(endpoint);
        }
      }
    }
    dependenciesJson += ']';
    const auto join = [] (const std::vector<std::string>& values) {
      std::string result;
      for (const auto& value : values) {
        if (!result.empty()) result += ',';
        result += value;
      }
      return result;
    };
    const auto& role = roles[roleIndex];
    const auto dataflowJson = std::string("{\"attempt\":") +
      std::to_string(attempt) + ",\"dataflow_digest\":\"" + planDigest +
      "\",\"may_publish\":[" + join(mayPublish) +
      "],\"must_fetch\":[" + join(mustFetch) +
      "],\"plan_digest\":\"" + planDigest +
      "\",\"request_id\":\"" + projectionRequestId.toUri() +
      "\",\"role\":\"" + role +
      "\",\"terminal_response_owner\":" +
      (role == finalRole ? "true" : "false") + ",\"wait_for\":[]}";
    const auto artifactDigest = specs[roleIndex].metadata.at("fragmentDigest");
    const auto roleJson = makeSpec175CertifiedRoleJson(
      role, roleIndex, providerCount, artifactDigest, recipeDigest);
    const auto stateRows = 4 / providerCount;
    const auto projection = makeV3SelectionProjectionJson(
      roleJson, role, role, roleIndex,
      environment.provider(providerIndex).getName().toUri(),
      projectionRequestId.toUri(), planDigest, projectedCapabilityHex,
      dependenciesJson, roleIndex == 0
        ? withApplicationInput(dataflowJson, requesterName.toUri(),
                               projectionRequestId.toUri(), planDigest, role, attempt)
        : dataflowJson, artifactDigest, "cpu:0",
      makeSpec175GenerationContractJson(
        maxGenerationEpochs, providerCount, samplingDigest,
        tokenizerDigest, committedPrefix, caseOptions.samplingMode,
        caseOptions.samplingTemperature, caseOptions.samplingTopK,
        caseOptions.samplingTopP, caseOptions.samplingRepetitionPenalty,
        caseOptions.samplingSeed, caseOptions.stopStrings),
      roleIndex * stateRows, (roleIndex + 1) * stateRows, attempt,
      conversationRequest ? requestContractDigest : std::string{},
      conversationBindingJson);
    return ndn::Buffer(
      reinterpret_cast<const std::uint8_t*>(projection.data()),
      projection.size());
  };
  for (std::size_t index = 0; index < providerCount; ++index) {
    const auto roleIt = std::find(
      roleProviderIndex.begin(), roleProviderIndex.end(), index);
    if (roleIt == roleProviderIndex.end()) {
      throw std::runtime_error("I02 role/provider assignment is incomplete");
    }
    const auto roleIndex = static_cast<std::size_t>(
      std::distance(roleProviderIndex.begin(), roleIt));
    const auto& role = roles[roleIndex];
    const auto providerName = environment.provider(index).getName().toUri();
    const auto providerCapabilityHex = bytesToHex(
      ProviderGroupCoordinator::encodeCapability(
        capability.projectForProvider(providerName)));
    NativeProviderHandlerConfig handlerConfig;
    handlerConfig.plan = plan;
    handlerConfig.assignment = assignment;
    handlerConfig.runnerFactory = runnerFactory;
    handlerConfig.runnerSpecs = {specs[roleIndex]};
    handlerConfig.finalResponseScope = "final-response";
    handlerConfig.localProviderName = environment.provider(index).getName().toUri();
    handlerConfig.providerBootId = environment.provider(index).getName().toUri() + "-boot";
    handlerConfig.planDigest = planDigest;
    handlerConfig.fetchTimeoutMs = 6000;
    handlerConfig.dependencyFetchTimeoutMs = conversationRequest ? 2000 : 6000;
    handlerConfig.maxSegmentSize = 4096;
    handlerConfig.freshnessMs = 60000;
    if (conversationRequest) {
      // The requester waits up to 5 s for the complete COMMIT ACK set and
      // then publishes compensating ROLLBACK controls.  Only that fault needs
      // the longer Provider control window; the normal and lost-FINALIZE
      // fixtures retain the 2 s baseline so their stream terminal budget is
      // not changed.
      handlerConfig.fetchTimeoutMs =
        caseOptions.conversationFault ==
            Spec190NativeConversationFault::CommitAckLoss ? 6000 : 2000;
    }
    handlerConfig.enableNativeEpochCoordinator = true;
    handlerConfig.maxGenerationEpochs = maxGenerationEpochs;
    handlerConfig.generationStateInputNames = {
      "attention_kv_in", "recurrent_state_in", "convolution_state_in"};
    handlerConfig.generationStateOutputNames = {
      "attention_kv_out", "recurrent_state_out", "convolution_state_out"};
    handlerConfig.generationEosTokenIds = {2};
    handlerConfig.generationSamplingDigest = samplingDigest;
    handlerConfig.generationSamplingMode = caseOptions.samplingMode;
    handlerConfig.generationSamplingTemperature = caseOptions.samplingTemperature;
    handlerConfig.generationSamplingTopK = caseOptions.samplingTopK;
    handlerConfig.generationSamplingTopP = caseOptions.samplingTopP;
    handlerConfig.generationSamplingRepetitionPenalty =
      caseOptions.samplingRepetitionPenalty;
    handlerConfig.generationSamplingSeed = caseOptions.samplingSeed;
    handlerConfig.generationStopStrings = caseOptions.stopStrings;
    handlerConfig.generationDecodersFactory =
      [tokenizerPath] (const std::string& digest) {
        NativeStandaloneTokenizerOptions options;
        options.tokenizerPath = tokenizerPath.string();
        return makeNativeStandaloneTokenizerDecoders(std::move(options), digest);
      };
    handlerConfig.requireGenerationTextOutput = true;
    handlerConfig.allowPreassembledV3Compatibility = true;
    handlerConfig.epochCoordinatorCompletionObserver =
      std::make_shared<NativeProviderHandlerConfig::EpochCoordinatorCompletionObserver>(
        [providerCoordinatorCompletions, trace] (
            const std::string& role, const NativeEpochCoordinatorResult&) {
          providerCoordinatorCompletions->fetch_add(1, std::memory_order_relaxed);
          trace("initial-coordinator-complete role=" + role);
        });
    handlerConfig.nativeFailureObserver =
      std::make_shared<NativeProviderHandlerConfig::NativeFailureObserver>(
        [providerFailures, providerFailureMutex, providerFailureMessage, trace] (
            const std::string& role, const std::string& reason) {
          providerFailures->fetch_add(1, std::memory_order_relaxed);
          trace("initial-provider-failure role=" + role + " reason=" + reason);
          std::lock_guard<std::mutex> lock(*providerFailureMutex);
          if (providerFailureMessage->empty()) {
            *providerFailureMessage = role + ": " + reason;
          }
        });
    handlerConfig.groupCoordinatorFactory =
      [&, localProvider = environment.provider(index).getName().toUri()] (
          ServiceProvider::CollaborationContext& context,
          const std::map<std::string, std::string>& fields,
          const std::shared_ptr<NativeWorkStatistics>& statistics) {
        const bool failFirst = caseOptions.fault ==
          Spec175NativeTinyFault::NativeFirstRoleFailure;
        const bool failFinal = caseOptions.fault ==
          Spec175NativeTinyFault::NativeFinalRoleFailure;
        if ((failFirst && context.role() == roles.front()) ||
            (failFinal && context.role() == roles.back())) {
          result.injectedFailureProviderName = context.localProvider();
          throw std::runtime_error("SPEC217_NATIVE_COORDINATOR_FAILURE");
        }
        const auto field = fields.find("groupCapabilityV1");
        if (field == fields.end()) {
          throw std::runtime_error(
            "Spec175 assignment has no GroupCapabilityV1");
        }
        auto decoded = ProviderGroupCoordinator::decodeCapability(
          bytesFromHex(field->second));
        if (decoded.requestId != context.sessionId() ||
            decoded.planDigest != planDigest) {
          throw std::runtime_error(
            "Spec175 GroupCapabilityV1 binding mismatch");
        }
        auto options = makeD2bCoordinatorOptions();
        options.workStatistics = statistics;
        options.localProvider = localProvider;
        auto coordinator = std::make_shared<ProviderGroupCoordinator>(
          std::move(options));
        coordinator->installCapability(std::move(decoded), {}, true);
        return coordinator;
      };
    auto nativeRuntime = makeNativeProviderCollaborationRuntime(
      std::move(handlerConfig));
    decodeStateSnapshotReaders.push_back(nativeRuntime.decodeStateSnapshot);
    auto nativeHandler = std::move(nativeRuntime.handler);
    const auto ackCapabilityOffer = std::string("role=") + role +
      ";provider=" + environment.provider(index).getName().toUri() +
      ";backend=onnxruntime;device=cpu:0;artifactDigest=" +
      specs[roleIndex].metadata.at("fragmentDigest") +
      ";recipeDigest=" + recipeDigest + ";executionPolicy=DATA_DRIVEN_V2;";
    selectionAssignmentByProvider.emplace(
      providerName, makeProjectionPayload(
        roleIndex, index, requestId, 1, providerCapabilityHex));
    if (caseOptions.allowReplacement && index == roleProviderIndex.front()) {
      const auto recoveryProviderCapabilityHex = bytesToHex(
        ProviderGroupCoordinator::encodeCapability(
          replacementCapability->projectForProvider(providerName)));
      recoverySelectionAssignmentByProvider.emplace(
        providerName, makeProjectionPayload(
          roleIndex, index, recoveryRequestId, 2,
          recoveryProviderCapabilityHex, {4, 5, 6}));
    }
    environment.provider(index).addCollaborationHandler(
      serviceName,
      [ackCapabilityOffer] (const RequestMessage&) {
        ServiceProvider::AckDecision decision;
        decision.status = true;
        decision.payload = ndn::Buffer(
          reinterpret_cast<const std::uint8_t*>(ackCapabilityOffer.data()),
          ackCapabilityOffer.size());
        return decision;
      },
      [nativeHandler = std::move(nativeHandler), roleIndex,
       streamedContextByRole, streamedContextMutex] (
          ServiceProvider::CollaborationContext& context,
          const RequestMessage& request) mutable {
        {
          std::lock_guard<std::mutex> lock(*streamedContextMutex);
          (*streamedContextByRole)[roleIndex] = context.isStreamed();
        }
        nativeHandler(context, request);
      });
  }

  for (std::size_t index = providerCount; index < totalProviderCount; ++index) {
    const auto providerName = environment.provider(index).getName().toUri();
    if (caseOptions.allowReplacement && index == providerCount) {
      const auto roleIndex = providerCount - 1;
      const auto& role = roles[roleIndex];
      const auto providerCapabilityHex = bytesToHex(
        ProviderGroupCoordinator::encodeCapability(
          replacementCapability->projectForProvider(providerName)));
      NativeProviderHandlerConfig handlerConfig;
      handlerConfig.plan = plan;
      handlerConfig.assignment = assignment;
      handlerConfig.assignment.providerByRole[role] = providerName;
      handlerConfig.runnerFactory = runnerFactory;
      handlerConfig.runnerSpecs = {makeRunnerSpec(
        role, specs[roleIndex].path,
        providerName)};
      handlerConfig.finalResponseScope = "final-response";
      handlerConfig.localProviderName = providerName;
      handlerConfig.providerBootId = providerName + "-boot";
      handlerConfig.planDigest = planDigest;
      handlerConfig.fetchTimeoutMs = 6000;
      handlerConfig.maxSegmentSize = 4096;
      handlerConfig.freshnessMs = 60000;
      handlerConfig.enableNativeEpochCoordinator = true;
      handlerConfig.maxGenerationEpochs = maxGenerationEpochs;
      handlerConfig.generationStateInputNames = {
        "attention_kv_in", "recurrent_state_in", "convolution_state_in"};
      handlerConfig.generationStateOutputNames = {
        "attention_kv_out", "recurrent_state_out", "convolution_state_out"};
      handlerConfig.generationEosTokenIds = {2};
      handlerConfig.generationSamplingDigest = samplingDigest;
      handlerConfig.generationSamplingMode = caseOptions.samplingMode;
      handlerConfig.generationSamplingTemperature = caseOptions.samplingTemperature;
      handlerConfig.generationSamplingTopK = caseOptions.samplingTopK;
      handlerConfig.generationSamplingTopP = caseOptions.samplingTopP;
      handlerConfig.generationSamplingRepetitionPenalty =
        caseOptions.samplingRepetitionPenalty;
      handlerConfig.generationSamplingSeed = caseOptions.samplingSeed;
      handlerConfig.generationStopStrings = caseOptions.stopStrings;
      handlerConfig.generationDecodersFactory =
        [tokenizerPath] (const std::string& digest) {
          NativeStandaloneTokenizerOptions options;
          options.tokenizerPath = tokenizerPath.string();
          return makeNativeStandaloneTokenizerDecoders(std::move(options), digest);
        };
      handlerConfig.requireGenerationTextOutput = true;
      handlerConfig.generationCommittedPrefixTokenIds = {4, 5, 6};
      handlerConfig.allowPreassembledV3Compatibility = true;
      handlerConfig.epochCoordinatorCompletionObserver =
        std::make_shared<NativeProviderHandlerConfig::EpochCoordinatorCompletionObserver>(
          [providerCoordinatorCompletions, replacementEventsPublished, trace] (
              const std::string& role,
              const NativeEpochCoordinatorResult& coordinatorResult) {
            providerCoordinatorCompletions->fetch_add(1, std::memory_order_relaxed);
            replacementEventsPublished->store(
              coordinatorResult.eventsPublished, std::memory_order_relaxed);
            trace("replacement-coordinator-complete role=" + role +
                  " events=" + std::to_string(coordinatorResult.eventsPublished));
          });
      handlerConfig.nativeFailureObserver =
        std::make_shared<NativeProviderHandlerConfig::NativeFailureObserver>(
          [providerFailures, providerFailureMutex, providerFailureMessage, trace] (
              const std::string& failureRole, const std::string& reason) {
            providerFailures->fetch_add(1, std::memory_order_relaxed);
            trace("replacement-provider-failure role=" + failureRole +
                  " reason=" + reason);
            std::lock_guard<std::mutex> lock(*providerFailureMutex);
            if (providerFailureMessage->empty()) {
              *providerFailureMessage = failureRole + ": " + reason;
            }
          });
      handlerConfig.groupCoordinatorFactory =
        [&, localProvider = providerName] (
            ServiceProvider::CollaborationContext& context,
            const std::map<std::string, std::string>& fields,
            const std::shared_ptr<NativeWorkStatistics>& statistics) {
          const auto field = fields.find("groupCapabilityV1");
          if (field == fields.end()) {
            throw std::runtime_error(
              "Spec175 replacement assignment has no GroupCapabilityV1");
          }
          auto decoded = ProviderGroupCoordinator::decodeCapability(
            bytesFromHex(field->second));
          if (decoded.requestId != context.sessionId() ||
              decoded.planDigest != planDigest) {
            throw std::runtime_error(
              "Spec175 replacement GroupCapabilityV1 binding mismatch");
          }
          auto options = makeD2bCoordinatorOptions();
          options.workStatistics = statistics;
          options.localProvider = localProvider;
          auto coordinator = std::make_shared<ProviderGroupCoordinator>(
            std::move(options));
          coordinator->installCapability(std::move(decoded), {}, true);
          return coordinator;
        };
      auto nativeRuntime = makeNativeProviderCollaborationRuntime(
        std::move(handlerConfig));
      decodeStateSnapshotReaders.push_back(nativeRuntime.decodeStateSnapshot);
      auto nativeHandler = std::move(nativeRuntime.handler);
      const auto ackCapabilityOffer = std::string("role=") + role +
        ";provider=" + providerName +
        ";backend=onnxruntime;device=cpu:0;artifactDigest=" +
        specs[roleIndex].metadata.at("fragmentDigest") +
        ";recipeDigest=" + recipeDigest +
        ";executionPolicy=DATA_DRIVEN_V2;";
      recoverySelectionAssignmentByProvider.emplace(
        providerName, makeProjectionPayload(
          roleIndex, index, recoveryRequestId, 2,
          providerCapabilityHex, {4, 5, 6}));
      environment.provider(index).addCollaborationHandler(
        serviceName,
        [ackCapabilityOffer] (const RequestMessage&) {
          ServiceProvider::AckDecision decision;
          decision.status = true;
          decision.payload = ndn::Buffer(
            reinterpret_cast<const std::uint8_t*>(ackCapabilityOffer.data()),
            ackCapabilityOffer.size());
          return decision;
        },
        [nativeHandler = std::move(nativeHandler), roleIndex,
         streamedContextByRole, streamedContextMutex,
         replacementProviderExecutions] (
            ServiceProvider::CollaborationContext& context,
            const RequestMessage& request) mutable {
          {
            std::lock_guard<std::mutex> lock(*streamedContextMutex);
            (*streamedContextByRole)[roleIndex] = context.isStreamed();
          }
          replacementProviderExecutions->fetch_add(1, std::memory_order_relaxed);
          nativeHandler(context, request);
        });
      continue;
    }
    const auto unusedOffer = std::string("role=/LLM/Pipeline/Unused;provider=") +
      providerName + ";backend=onnxruntime;device=cpu:0;";
    environment.provider(index).addCollaborationHandler(
      serviceName,
      [unusedOffer] (const RequestMessage&) {
        ServiceProvider::AckDecision decision;
        decision.status = true;
        decision.payload = ndn::Buffer(
          reinterpret_cast<const std::uint8_t*>(unusedOffer.data()),
          unusedOffer.size());
        return decision;
      },
      [unselectedProviderExecutions] (
          ServiceProvider::CollaborationContext&, const RequestMessage&) {
        unselectedProviderExecutions->fetch_add(1, std::memory_order_relaxed);
      });
  }

  auto& finalProvider = environment.provider(roleProviderIndex.back());
  const auto finalProviderIndex = roleProviderIndex.back();
  auto& finalProviderPubSub = environment.providerPubSub(roleProviderIndex.back());
  auto& finalProviderIo = environment.providerFace(roleProviderIndex.back()).getIoContext();
  auto heldPublication = std::make_shared<std::optional<ndn::Data>>();
  auto heldPublicationMutex = std::make_shared<std::mutex>();
  if (caseOptions.fault == Spec175NativeTinyFault::NeverRetainedEvent5) {
    ServiceProviderTestAccess::setStreamRetentionInterceptor(finalProvider,
      [retentionSuppressions, eventProducer = finalProvider.getName()] (const ndn::Data& data) {
        const auto parsed = test::inspectEventCursorForTest(data.getName(), eventProducer);
        if (parsed && *parsed == 5) {
          retentionSuppressions->fetch_add(1, std::memory_order_relaxed);
          return false;
        }
        return true;
      });
  }
  if (caseOptions.fault == Spec175NativeTinyFault::RetentionExpiredEvent5) {
    ServiceProviderTestAccess::setStreamRetentionExpiryObserver(finalProvider,
      [retentionExpirations, eventProducer = finalProvider.getName()] (const ndn::Name& name) {
        const auto parsed = test::inspectEventCursorForTest(name, eventProducer);
        if (parsed && *parsed == 5) {
          retentionExpirations->fetch_add(1, std::memory_order_relaxed);
        }
      });
  }
  if (caseOptions.fault == Spec175NativeTinyFault::ReorderEvent3After4 ||
      caseOptions.fault == Spec175NativeTinyFault::DuplicateEvent4 ||
      caseOptions.fault == Spec175NativeTinyFault::DropFirstEvent5Data ||
      caseOptions.fault == Spec175NativeTinyFault::RetentionExpiredEvent5 ||
      caseOptions.fault == Spec175NativeTinyFault::EndBeforeGapEvent5 ||
      caseOptions.fault == Spec175NativeTinyFault::TamperEventOneSignature ||
      caseOptions.fault == Spec175NativeTinyFault::ProviderUnavailableAfterEvent3 ||
      caseOptions.fault == Spec175NativeTinyFault::ProviderUnavailableAfterEvent3WithReplacement) {
    ServiceProviderTestAccess::setStreamPublicationInterceptor(finalProvider,
      [fault = caseOptions.fault, publicationSuppressions,
       publicationReorders, publicationDuplicates,
       providerTransportDetachments, heldPublication,
       heldPublicationMutex, &finalProviderPubSub,
       &finalProviderIo, eventProducer = finalProvider.getName()] (const ndn::Data& data) {
        const auto parsed = test::inspectEventCursorForTest(data.getName(), eventProducer);
        if (!parsed) {
          return true;
        }
        if (fault == Spec175NativeTinyFault::TamperEventOneSignature &&
            *parsed == 1) {
          // Keep the authentic packet in the IMS, suppress its normal SVS
          // publication, and let the transport fault mutate the exact Data on
          // the Provider-to-User link. This models one on-path corruption
          // without racing an untampered duplicate into the callback.
          publicationSuppressions->fetch_add(1, std::memory_order_relaxed);
          return false;
        }
        if (fault == Spec175NativeTinyFault::ProviderUnavailableAfterEvent3 &&
            *parsed >= 4) {
          publicationSuppressions->fetch_add(1, std::memory_order_relaxed);
          return false;
        }
        if (fault == Spec175NativeTinyFault::ProviderUnavailableAfterEvent3WithReplacement &&
            *parsed >= 4) {
          publicationSuppressions->fetch_add(1, std::memory_order_relaxed);
          return false;
        }
        if (fault == Spec175NativeTinyFault::ReorderEvent3After4 &&
            *parsed == 3) {
          std::lock_guard<std::mutex> lock(*heldPublicationMutex);
          *heldPublication = data;
          publicationSuppressions->fetch_add(1, std::memory_order_relaxed);
          return false;
        }
        if (fault == Spec175NativeTinyFault::ReorderEvent3After4 &&
            *parsed == 4) {
          std::optional<ndn::Data> held;
          {
            std::lock_guard<std::mutex> lock(*heldPublicationMutex);
            held = std::move(*heldPublication);
            heldPublication->reset();
          }
          if (held) {
            boost::asio::post(finalProviderIo,
              [pubSub = &finalProviderPubSub, held = std::move(*held)] () mutable {
                pubSub->publishPacket(held);
              });
            publicationReorders->fetch_add(1, std::memory_order_relaxed);
          }
          return true;
        }
        if (fault == Spec175NativeTinyFault::DuplicateEvent4 &&
            *parsed == 4) {
          boost::asio::post(finalProviderIo,
            [pubSub = &finalProviderPubSub, duplicate = ndn::Data(data)] () mutable {
              pubSub->publishPacket(duplicate);
            });
          publicationDuplicates->fetch_add(1, std::memory_order_relaxed);
          return true;
        }
        if ((fault == Spec175NativeTinyFault::DropFirstEvent5Data ||
             fault == Spec175NativeTinyFault::RetentionExpiredEvent5 ||
             fault == Spec175NativeTinyFault::EndBeforeGapEvent5) &&
            *parsed == 5) {
          publicationSuppressions->fetch_add(1, std::memory_order_relaxed);
          return false;
        }
        return true;
      });
  }

  if (!environment.user().getControllerVersion(environment.profile().serviceName))
    installSignedFixtureStatus(environment);
  environment.enableProductionIngressForTest();
  for (std::size_t index = 0; index < environment.providerCount(); ++index) {
    environment.provider(index).markHybridResponseKeyWrappedForTest(serviceName);
    const auto ackKey = environment.provider(index).prepareHybridSendKeyForTest(
      serviceName, "ACK");
    const auto responseKey = environment.provider(index).prepareHybridSendKeyForTest(
      serviceName, "RESPONSE");
    environment.user().cacheHybridReceiveKeyForTest(
      ackKey.keyId, ackKey.epochId, ackKey.key);
    environment.user().cacheHybridReceiveKeyForTest(
      responseKey.keyId, responseKey.epochId, responseKey.key);
  }
  const auto selectionKey = environment.user().prepareHybridSendKeyForTest(
    serviceName, "SELECTION");
  for (std::size_t index = 0; index < environment.providerCount(); ++index) {
    environment.provider(index).cacheHybridReceiveKeyForTest(
      selectionKey.keyId, selectionKey.epochId, selectionKey.key);
  }

  environment.user().setRequestPublisher(
    [&] (const ndn::Name&, const ndn::Name& requestName,
         const std::vector<ndn::Name>&, const ndn::Name& publishedService,
         const RequestMessage& request, size_t) {
      BOOST_REQUIRE_EQUAL(publishedService, serviceName);
      result.requestPublicationName = requestName.toUri();
      ++result.requestPublicationCount;
      const auto publicationRequestId = parseRequestNameV2(requestName)
        ? parseRequestNameV2(requestName)->requestId : requestId;
      const auto requestBlock = request.WireEncode();
      const auto encrypted = makeTestHybridPublication(
        requestName, serviceName, publicationRequestId,
        requesterName, "REQUEST",
        ndn::Buffer(requestBlock.data(), requestBlock.size()));
      for (std::size_t index = 0; index < environment.providerCount(); ++index) {
        environment.provider(index).cacheHybridReceiveKeyForTest(
          encrypted.key.keyId, encrypted.key.epochId, encrypted.key.key);
      }
      if (requestScope && publicationRequestId == requestId &&
          !requestScope->requestPublished) {
        environment.markRequestPublished(*requestScope);
      }
      environment.userPubSub().publish(
        requestName,
        ndn::span<const std::uint8_t>(encrypted.wire.data(), encrypted.wire.size()));
    });
  environment.user().setLocalPublicationHandler(
    [&environment] (const ndn::Name& messageName, const ndn::Buffer& wire) {
      if (parseServiceSelectionNameV2(messageName)) {
        environment.userPubSub().publish(
          messageName, ndn::span<const std::uint8_t>(wire.data(), wire.size()));
      }
    });

  StreamRequestOptions streamOptions;
  streamOptions.maxEvents = 9;
  streamOptions.interestWindow = 4;
  streamOptions.reorderCapacity = 4;
  streamOptions.publisherQueueCapacity = 4;
  streamOptions.retentionMs = 3000;
  streamOptions.maxEventWireBytes = 4096;
  if (caseOptions.fault == Spec175NativeTinyFault::RetentionExpiredEvent5) {
    streamOptions.retentionMs = 1000;
    // Keep retrying across the retention boundary. The fixture drops exact
    // cursor-5 Interests only until the Provider confirms eviction.
    streamOptions.interestLifetimeMs = 250;
    streamOptions.maxEventRetries = 8;
  }
  if (caseOptions.fault == Spec175NativeTinyFault::SlowConsumerCapacityOne) {
    streamOptions.publisherQueueCapacity = 1;
    streamOptions.callbackQueueCapacity = 1;
    streamOptions.interestWindow = 1;
  }
  if (caseOptions.fault == Spec175NativeTinyFault::TamperEventOneSignature) {
    // Security-negative ordering is intentional: express only cursor 1 so the
    // tampered first publication is authenticated before later valid cursors
    // can trigger an exact-name repair that overtakes it from the Provider IMS.
    streamOptions.interestWindow = 1;
  }
  if (caseOptions.fault == Spec175NativeTinyFault::ProviderUnavailableAfterEvent3 ||
      caseOptions.fault == Spec175NativeTinyFault::ProviderUnavailableAfterEvent3WithReplacement) {
    // Permit one exact-name retry before declaring the Provider unavailable.
    // Both cases detach the live Provider transport only after the application
    // has observed event 3. Their publication/transport interceptors withhold
    // cursor 4 so the original Interest and its retry fail at that boundary.
    // The timeout must still exceed normal CPU-ONNX token service time: 100 ms
    // occasionally declared the Provider dead before the injected third-event
    // boundary, violating the recovery fixture's committed-prefix contract.
    streamOptions.maxEventRetries = 1;
    streamOptions.interestLifetimeMs = 1000;
  }
  if (conversationRequest) {
    if (caseOptions.conversationFault == Spec190NativeConversationFault::LostFinalize) {
      // Keep one exact retry available after the Provider's 2 s control wait.
      // The collaboration deadline and the fault injection stay unchanged.
      streamOptions.maxEventRetries = 4;
    }
    else if (caseOptions.conversationFault ==
        Spec190NativeConversationFault::CommitAckLoss) {
      // The requester waits up to 5 s for the complete COMMIT ACK set before
      // publishing compensating ROLLBACK controls.  Keep event recovery open
      // for that fault without extending the normal lost-FINALIZE path.
      streamOptions.interestLifetimeMs = 1000;
      streamOptions.maxEventRetries = 8;
    }
  }
  {
    ndn::Buffer generation(sizeof(streamOptions.generationId));
    ndn::random::generateSecureBytes(
      ndn::span<uint8_t>(generation.data(), generation.size()));
    std::copy(generation.begin(), generation.end(), streamOptions.generationId.begin());
  }
  streamOptions.attemptEpoch = 1;
  streamOptions.streamEpoch = 1;
  streamOptions.allowReplacement = caseOptions.allowReplacement;
  streamOptions.maxReplacements = caseOptions.allowReplacement ? 1 : 0;
  if (caseOptions.fault == Spec175NativeTinyFault::ExpiredDeadline) {
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
    streamOptions.deadlineEpochMs = static_cast<std::uint64_t>(now - 1);
  }
  if (caseOptions.fault != Spec175NativeTinyFault::None ||
      caseOptions.conversationFault != Spec190NativeConversationFault::None) {
    requestScope = environment.beginRequest(requestId.toUri(), transportFaults);
  }
  bool replacementStarted = false;
  std::size_t recoveryEvents = 0;
  std::map<std::string, std::string> committedSelectionDigests;
  const auto commitPlan = [&] (const CollaborationAckClosure& closure) {
    trace("ack-closure request=" + closure.requestId.toUri() +
          " candidates=" + std::to_string(closure.candidates.size()));
    result.ackCandidates = closure.candidates.size();
    if (caseOptions.allowReplacement && closure.requestId == recoveryRequestId) {
      // The disconnected Provider must not be counted during recovery. The
      // closure is complete when every replacement-plan role is covered.
      result.recoveryAckClosed = closure.candidates.size() == providerCount;
    }
    else {
      result.ackClosed = closure.candidates.size() == totalProviderCount;
    }
    CollaborationPlan collaborationPlan;
    collaborationPlan.ackCollectionTimeMs = 1000;
    collaborationPlan.timeoutMs = 8000;
    for (std::size_t index = 0; index < providerCount; ++index) {
      CollaborationRoleSpec roleSpec;
      roleSpec.role = roles[index];
      roleSpec.service = serviceName;
      roleSpec.requiredArtifact = ndn::Name("/artifact").append(roles[index]);
      roleSpec.terminalResponseOwner = roles[index] == finalRole;
      collaborationPlan.roles.push_back(std::move(roleSpec));
    }
    for (std::size_t index = 0; index + 1 < providerCount; ++index) {
      collaborationPlan.keyScopes.push_back(CollaborationKeyScope{
        "activation-" + std::to_string(index), roles});
      collaborationPlan.dependencies.push_back(CollaborationDependency{
        {roles[index]}, {roles[index + 1]},
        "activation-" + std::to_string(index),
        ndn::Name("/Spec175/activation").append(std::to_string(index)), true});
    }
    collaborationPlan.keyScopes.push_back(CollaborationKeyScope{
      "token-feedback", roles});
    collaborationPlan.dependencies.push_back(CollaborationDependency{
      {finalRole}, {role0}, "token-feedback", ndn::Name("/Spec175/feedback"), true});
    if (conversationRequest) {
      collaborationPlan.keyScopes.push_back(CollaborationKeyScope{
        "ndnsf-di-conversation-state-v1", roles});
    }
    std::map<std::string, ndn::Name> preferredProviderByRole;
    if (caseOptions.allowReplacement) {
      preferredProviderByRole.emplace(
        role0, environment.provider(roleProviderIndex.front()).getName());
      preferredProviderByRole.emplace(
        finalRole,
        environment.provider(closure.requestId == recoveryRequestId
          ? providerCount : roleProviderIndex.back()).getName());
    }
    const auto& assignmentMap =
      caseOptions.allowReplacement && closure.requestId == recoveryRequestId
        ? recoverySelectionAssignmentByProvider
        : selectionAssignmentByProvider;
    collaborationPlan.participantSelector =
      std::make_shared<Spec175AckCapabilitySelection>(
        assignmentMap, std::move(preferredProviderByRole));
    try {
      result.planCommitted = environment.user().CommitCollaborationPlan(
        closure.requestId, closure.digest, std::move(collaborationPlan));
      if (result.planCommitted &&
          caseOptions.fault == Spec175NativeTinyFault::ExpiredDeadline) {
        for (const auto& status :
             environment.user().GetCollaborationStatusSnapshot(closure.requestId)) {
          committedSelectionDigests[status.providerName.toUri()] = status.selectionDigest;
        }
      }
      if (result.planCommitted &&
          caseOptions.suppressProviderPeerSyncAfterCommit) {
        suppressProviderPeerSync->store(true, std::memory_order_release);
        trace("provider-peer-sync-suppressed-after-plan-commit");
      }
      trace("plan-commit request=" + closure.requestId.toUri() +
            " committed=" + std::to_string(result.planCommitted));
    }
    catch (const std::exception& error) {
      result.failed = true;
      result.error = error.what();
    }
  };
  const auto controlConversation =
    [&] {
      try {
        const auto receipts = environment.user().waitForVerifiedCollaborationData(
          requestId, "ndnsf-di-conversation-state-v1",
          ndn::Name("/ndnsf-di/conversation/receipt"), providerCount,
          8000, true);
        result.conversationReceipts = receipts.size();
        if (receipts.size() != providerCount) {
          result.conversationControlError = "conversation receipt set incomplete";
          return;
        }
        if (caseOptions.conversationFault ==
              Spec190NativeConversationFault::NoControl) {
          return;
        }
        const auto checkpointDigest = spec175Digest('7');
        const auto publishControl = [&] (const NativeJson& receipt,
                                         const std::string& action,
                                         const std::string& role,
                                         bool malformed) {
          const auto provider = receipt.value("providerIdentity", std::string{});
          NativeJson control = malformed ? NativeJson::object() : NativeJson{
            {"schema", "ndnsf-di-conversation-promotion-control-v1"},
            {"action", action}, {"conversationId", conversationId},
            {"parentContextEpoch", 0}, {"successorContextEpoch", 1},
            {"serviceName", serviceName.toUri()},
            {"planRoleMapDigest", conversationRoleMapDigest},
            {"roleName", role},
            {"receiptDigest", receipt.value("receiptDigest", std::string{})},
            {"checkpointDigest", checkpointDigest},
            {"expiresAtMs", receipt.value("expiresAtMs", std::uint64_t{0})}};
          const auto wire = nativeCanonicalJson(control);
          if (!environment.user().publishCollaborationData(
                ndn::Name(provider), requestId,
                "ndnsf-di-conversation-state-v1",
                ndn::Name("/ndnsf-di/conversation/control"),
                ndn::Buffer(wire.begin(), wire.end()))) {
            throw std::runtime_error("conversation control publication rejected");
          }
          ++result.conversationControlsPublished;
        };
        for (const auto& record : receipts) {
          const auto receipt = nativeParseJson(std::string(
            record.payload.begin(), record.payload.end()));
          const auto role = receipt.value("roleName", std::string{});
          switch (caseOptions.conversationFault) {
            case Spec190NativeConversationFault::WrongRole:
              publishControl(receipt, "COMMIT", role + "-wrong", false);
              break;
            case Spec190NativeConversationFault::Malformed:
              publishControl(receipt, "COMMIT", role, true);
              break;
            case Spec190NativeConversationFault::LostFinalize:
            case Spec190NativeConversationFault::CommitAckLoss:
            case Spec190NativeConversationFault::None:
            case Spec190NativeConversationFault::CommitAndFinalize:
              publishControl(receipt, "COMMIT", role, false);
              break;
            case Spec190NativeConversationFault::NoControl:
              break;
          }
        }
        if (caseOptions.conversationFault ==
              Spec190NativeConversationFault::WrongRole ||
            caseOptions.conversationFault ==
              Spec190NativeConversationFault::Malformed) {
          return;
        }
        const auto commitAcks = environment.user().waitForVerifiedCollaborationData(
          requestId, "ndnsf-di-conversation-state-v1",
          ndn::Name("/ndnsf-di/conversation/commit"), providerCount,
          5000, true);
        result.conversationCommitAcks = commitAcks.size();
        if (commitAcks.size() != providerCount) {
          result.conversationControlError = "conversation commit ack set incomplete";
          if (caseOptions.conversationFault ==
              Spec190NativeConversationFault::CommitAckLoss) {
            for (const auto& record : receipts) {
              const auto receipt = nativeParseJson(std::string(
                record.payload.begin(), record.payload.end()));
              publishControl(receipt, "ROLLBACK",
                             receipt.value("roleName", std::string{}), false);
            }
            const auto rollbackAcks = environment.user().waitForVerifiedCollaborationData(
              requestId, "ndnsf-di-conversation-state-v1",
              ndn::Name("/ndnsf-di/conversation/rollback"), providerCount,
              5000, true);
            result.conversationRollbackAcks = rollbackAcks.size();
          }
          return;
        }
        if (caseOptions.conversationFault ==
              Spec190NativeConversationFault::LostFinalize) {
          return;
        }
        for (const auto& record : receipts) {
          const auto receipt = nativeParseJson(std::string(
            record.payload.begin(), record.payload.end()));
          publishControl(receipt, "FINALIZE",
                         receipt.value("roleName", std::string{}), false);
        }
      }
      catch (const std::exception& error) {
        result.conversationControlError = error.what();
      }
      catch (...) {
        result.conversationControlError = "unknown conversation controller error";
      }
    };
  const auto returnedRequestId = environment.user().BeginCollaboration(
    serviceName, requestPayload, 1000, 8000,
    [&] (const CollaborationAckClosure& closure) { commitPlan(closure); },
    [&] (const ResponseMessage& response) {
      // A successful encrypted Response can arrive before the stream's End
      // event. Stream completion is owned by the onComplete callback below,
      // which runs only after End and the matching Response are both verified.
      if (!response.getStatus()) {
        result.failed = true;
        result.error = response.getErrorInfo();
      }
    },
    [&] (const ndn::Name&) { result.timedOut = true; },
    requestId,
    CollaborationAckCoverageHandler(),
    RequestCapabilities(),
    std::optional<StreamRequestOptions>(streamOptions),
    [&] (const ndn::Buffer& event) {
      const auto inFlight = callbacksInFlight->fetch_add(
        1, std::memory_order_relaxed) + 1;
      auto observed = callbackConcurrencyHighWater->load(
        std::memory_order_relaxed);
      while (inFlight > observed &&
             !callbackConcurrencyHighWater->compare_exchange_weak(
               observed, inFlight, std::memory_order_relaxed)) {
      }
      result.events.emplace_back(
        reinterpret_cast<const char*>(event.data()), event.size());
      trace("event count=" + std::to_string(result.events.size()));
      if ((caseOptions.fault ==
             Spec175NativeTinyFault::ProviderUnavailableAfterEvent3 ||
           caseOptions.fault ==
             Spec175NativeTinyFault::ProviderUnavailableAfterEvent3WithReplacement) &&
          result.events.size() == 3 &&
          providerTransportDetachments->fetch_add(
            1, std::memory_order_relaxed) == 0) {
        // Establish the fault boundary at delivery, not publication: cursor
        // 1-3 are now application-observed, while cursor >=4 remains withheld
        // by the publication interceptor and exact repair cannot reach the
        // disconnected Provider.
        environment.disconnectProviderTransportForTest(finalProviderIndex);
        trace("provider-transport-detached-after-event-3");
      }
      if (caseOptions.fault == Spec175NativeTinyFault::CancelAfterThirdEvent &&
          result.events.size() == 3) {
        result.cancelled = true;
        environment.user().cancelStreamRequestForTest(requestId);
      }
      if (caseOptions.fault == Spec175NativeTinyFault::CallbackThrowsAtThirdEvent &&
          result.events.size() == 3) {
        callbacksInFlight->fetch_sub(1, std::memory_order_relaxed);
        throw std::runtime_error("Spec175 I10 callback failure");
      }
      if (caseOptions.fault == Spec175NativeTinyFault::SlowConsumerCapacityOne) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
      callbacksInFlight->fetch_sub(1, std::memory_order_relaxed);
    },
    [&] (const ndn::Buffer& response) {
      result.finalPayload.assign(
        reinterpret_cast<const char*>(response.data()), response.size());
      result.completed = true;
      ++result.completionCallbacks;
      trace("initial-complete");
    },
    [&] (const StreamedInvocationError& error) {
      ++result.streamErrorCallbacks;
      trace("initial-error code=" +
            std::to_string(static_cast<int>(error.code)) +
            " cursor=" + std::to_string(error.expectedCursor) +
            " message=" + error.message);
      if (caseOptions.allowReplacement && !replacementStarted) {
        replacementStarted = true;
        trace("replacement-begin");
        StreamRequestOptions recoveryOptions = streamOptions;
        recoveryOptions.attemptEpoch = 2;
        recoveryOptions.streamEpoch = 2;
        recoveryOptions.allowReplacement = false;
        recoveryOptions.maxReplacements = 0;
        recoveryOptions.maxEventRetries = 8;
        recoveryOptions.deadlineEpochMs = 0;
        environment.user().BeginCollaboration(
          serviceName, requestPayload, 1000, 8000,
          [&] (const CollaborationAckClosure& closure) { commitPlan(closure); },
          [&] (const ResponseMessage&) {},
          [&] (const ndn::Name&) { result.timedOut = true; },
          recoveryRequestId,
          CollaborationAckCoverageHandler(),
          RequestCapabilities(),
          std::optional<StreamRequestOptions>(recoveryOptions),
          [&] (const ndn::Buffer& event) {
            const auto inFlight = callbacksInFlight->fetch_add(
              1, std::memory_order_relaxed) + 1;
            auto observed = callbackConcurrencyHighWater->load(
              std::memory_order_relaxed);
            while (inFlight > observed &&
                   !callbackConcurrencyHighWater->compare_exchange_weak(
                     observed, inFlight, std::memory_order_relaxed)) {
            }
            ++recoveryEvents;
            result.events.emplace_back(
              reinterpret_cast<const char*>(event.data()), event.size());
            trace("replacement-event count=" +
                  std::to_string(recoveryEvents));
            if (caseOptions.fault == Spec175NativeTinyFault::SlowConsumerCapacityOne) {
              std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            callbacksInFlight->fetch_sub(1, std::memory_order_relaxed);
          },
          [&] (const ndn::Buffer& response) {
            result.finalPayload.assign(
              reinterpret_cast<const char*>(response.data()), response.size());
            result.completed = true;
            ++result.completionCallbacks;
            trace("replacement-complete");
          },
          [&] (const StreamedInvocationError& recoveryError) {
            trace("replacement-error code=" +
                  std::to_string(static_cast<int>(recoveryError.code)) +
                  " cursor=" +
                  std::to_string(recoveryError.expectedCursor));
            result.failed = true;
            result.error = recoveryError.message;
            result.errorCode = recoveryError.code;
            result.errorRequestId = recoveryError.requestId;
            result.errorProviderName = recoveryError.providerName;
            result.errorExpectedCursor = recoveryError.expectedCursor;
          });
        return;
      }
      result.failed = true;
      result.error = error.message;
      result.errorCode = error.code;
      result.errorRequestId = error.requestId;
      result.errorProviderName = error.providerName;
      result.errorExpectedCursor = error.expectedCursor;
    });
  BOOST_REQUIRE_EQUAL(returnedRequestId, requestId);
  // A rejected request must leave no worker waiting on the borrowed Face.
  // The future also joins on exception before the fixture leaves scope.
  std::future<void> conversationController;
  if (conversationRequest)
    conversationController = std::async(std::launch::async, controlConversation);
  const auto terminal = [&] {
    if (caseOptions.fault == Spec175NativeTinyFault::None && result.failed) return true;
    // An already-expired request is rejected by Core before Selection is
    // published to any Provider, so there is no Provider execution status to
    // observe and nativeFailureObserver must stay silent.
    if (caseOptions.fault == Spec175NativeTinyFault::ExpiredDeadline) {
      result.coreDeadlineFailures.clear();
      for (std::size_t index = 0; index < providerCount; ++index) {
        auto& provider = environment.provider(index);
        const auto digest = committedSelectionDigests.find(provider.getName().toUri());
        if (digest == committedSelectionDigests.end()) continue;
        const auto status = provider.getSelectionExecutionStatus(digest->second);
        if (status && status->state == SelectionExecutionState::Failed) {
          result.coreDeadlineFailures.push_back(*status);
        }
      }
    }
    const auto providerDone =
      providerFailures->load(std::memory_order_relaxed) +
      providerCoordinatorCompletions->load(std::memory_order_relaxed) +
      result.coreDeadlineFailures.size() >= providerCount;
    if (conversationController.valid() &&
        conversationController.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
      return false;
    }
    if (caseOptions.fault == Spec175NativeTinyFault::ExpiredDeadline) {
      return result.timedOut || result.failed || result.cancelled || result.completed;
    }
    return result.timedOut ||
      ((result.failed || result.cancelled || result.completed) && providerDone);
  };
  for (int round = 0; round < 32 && !terminal(); ++round) {
    trace("pump-begin round=" + std::to_string(round));
    environment.pumpUntil(terminal);
    trace("pump-end round=" + std::to_string(round) +
          " events=" + std::to_string(result.events.size()) +
          " completed=" + std::to_string(result.completed) +
          " failed=" + std::to_string(result.failed) +
          " providerCompletions=" + std::to_string(
            providerCoordinatorCompletions->load(std::memory_order_relaxed)));
  }
  if (conversationController.valid()) {
    conversationController.get();
  }
  result.providerCoordinatorCompletions =
    providerCoordinatorCompletions->load(std::memory_order_relaxed);
  result.providerFailures =
    providerFailures->load(std::memory_order_relaxed);
  result.bridgeStats = environment.bridgeStats();
  result.conversationCommitAckDropped =
    conversationCommitAckDropped->load(std::memory_order_acquire);
  result.retentionSuppressions =
    retentionSuppressions->load(std::memory_order_relaxed);
  result.retentionExpirations =
    retentionExpirations->load(std::memory_order_relaxed);
  result.publicationSuppressions =
    publicationSuppressions->load(std::memory_order_relaxed);
  result.publicationReorders =
    publicationReorders->load(std::memory_order_relaxed);
  result.publicationDuplicates =
    publicationDuplicates->load(std::memory_order_relaxed);
  result.tamperedPublications = result.bridgeStats.tamperedStreamDataPackets;
  result.publisherQueueHighWater = ServiceProviderTestAccess::streamPublisherHighWaterMark(finalProvider,
    requesterName, serviceName, requestId);
  result.callbackQueueHighWater =
    environment.user().streamCallbackQueueHighWaterMarkForTest(requestId);
  result.callbackConcurrencyHighWater =
    callbackConcurrencyHighWater->load(std::memory_order_relaxed);
  for (const auto& readSnapshot : decodeStateSnapshotReaders) {
    result.decodeStateSnapshots.push_back(readSnapshot());
  }
  result.unselectedProviderExecutions =
    unselectedProviderExecutions->load(std::memory_order_relaxed);
  {
    std::lock_guard<std::mutex> lock(*streamedContextMutex);
  result.streamedProviderCount = static_cast<std::size_t>(std::count(
      streamedContextByRole->begin(), streamedContextByRole->end(), true));
    result.streamedContext = !streamedContextByRole->empty() &&
      streamedContextByRole->back();
  }
  result.replacementProviderExecutions =
    replacementProviderExecutions->load(std::memory_order_relaxed);
  result.replacementEventsPublished =
    replacementEventsPublished->load(std::memory_order_relaxed);
  result.providerTransportDetachments =
    providerTransportDetachments->load(std::memory_order_relaxed);
  if (result.providerFailures != 0 && !result.cancelled) {
    result.failed = true;
    std::lock_guard<std::mutex> lock(*providerFailureMutex);
    result.providerFailureError = *providerFailureMessage;
    if (result.error.empty()) {
      result.error = result.providerFailureError;
    }
  }
  else if (result.completed &&
           result.providerCoordinatorCompletions < providerCount) {
    result.failed = true;
    result.error = "not every Provider epoch coordinator terminated cleanly";
  }
  ServiceProviderTestAccess::setStreamRetentionInterceptor(finalProvider, {});
  ServiceProviderTestAccess::setStreamRetentionExpiryObserver(finalProvider, {});
  ServiceProviderTestAccess::setStreamPublicationInterceptor(finalProvider, {});
  if (caseOptions.conversationFault == Spec190NativeConversationFault::CommitAckLoss) {
    ServiceProviderTestAccess::setCollaborationPublicationInterceptor(
      environment.provider(roleProviderIndex.back()), {});
  }
  if (requestScope) {
    environment.flushReorderedPackets();
    environment.updateRequestResidue(*requestScope, {});
    environment.resetRequest(*requestScope);
  }
  return result;
#endif
}

Spec175NativeTinyStreamResult
runSpec175NativeTinyTwoProviderCase(
  std::string caseId = "i02",
  Spec175NativeTinyFault fault = Spec175NativeTinyFault::None)
{
  Spec175NativeTinyCaseOptions options;
  options.caseId = std::move(caseId);
  options.fault = fault;
  return runSpec175NativeTinyMultiProviderCase(2, std::move(options));
}

Spec175NativeTinyStreamResult
runSpec175NativeTinyReplacementCase()
{
  Spec175NativeTinyCaseOptions options;
  options.caseId = "i12";
  options.extraUnselectedProvider = true;
  options.allowReplacement = true;
  options.fault = Spec175NativeTinyFault::ProviderUnavailableAfterEvent3WithReplacement;
  return runSpec175NativeTinyMultiProviderCase(2, std::move(options));
}

BOOST_AUTO_TEST_CASE(Spec190ProductionConversationControlsCommitAndFinalize)
{
  Spec175NativeTinyCaseOptions options;
  options.caseId = "spec190-production-commit-finalize";
  options.conversationFault =
    Spec190NativeConversationFault::CommitAndFinalize;
  const auto result = runSpec175NativeTinyMultiProviderCase(2, std::move(options));
  BOOST_TEST_MESSAGE("Spec190 production conversation completed=" << result.completed
                    << " failed=" << result.failed
                    << " receipts=" << result.conversationReceipts
                    << " commitAcks=" << result.conversationCommitAcks
                    << " rollbackAcks=" << result.conversationRollbackAcks
                    << " controls=" << result.conversationControlsPublished
                    << " error=" << result.error
                    << " controllerError=" << result.conversationControlError);
  BOOST_REQUIRE(result.ackClosed);
  BOOST_REQUIRE(result.planCommitted);
  BOOST_REQUIRE(result.completed);
  BOOST_REQUIRE(!result.failed);
  BOOST_REQUIRE(!result.timedOut);
  BOOST_REQUIRE_EQUAL(result.conversationReceipts, 2U);
  BOOST_REQUIRE_EQUAL(result.conversationCommitAcks, 2U);
  BOOST_REQUIRE_EQUAL(result.conversationControlsPublished, 4U);
  BOOST_REQUIRE(result.conversationControlError.empty());
}

BOOST_AUTO_TEST_CASE(Spec190ProductionConversationLostFinalizeRetainsCommittedState)
{
  Spec175NativeTinyCaseOptions options;
  options.caseId = "spec190-production-lost-finalize";
  options.conversationFault = Spec190NativeConversationFault::LostFinalize;
  const auto result = runSpec175NativeTinyMultiProviderCase(2, std::move(options));
  BOOST_TEST_MESSAGE("Spec190 production lost-finalize completed=" << result.completed
                    << " failed=" << result.failed
                    << " receipts=" << result.conversationReceipts
                    << " commitAcks=" << result.conversationCommitAcks
                    << " rollbackAcks=" << result.conversationRollbackAcks
                    << " controls=" << result.conversationControlsPublished
                    << " error=" << result.error);
  BOOST_REQUIRE(result.ackClosed);
  BOOST_REQUIRE(result.planCommitted);
  BOOST_REQUIRE(result.completed);
  BOOST_REQUIRE(!result.failed);
  BOOST_REQUIRE_EQUAL(result.conversationReceipts, 2U);
  BOOST_REQUIRE_EQUAL(result.conversationCommitAcks, 2U);
  BOOST_REQUIRE_EQUAL(result.conversationControlsPublished, 2U);
}

BOOST_AUTO_TEST_CASE(Spec190ProductionConversationOneSidedCommitAckLossRollsBack)
{
  Spec175NativeTinyCaseOptions options;
  options.caseId = "spec190-production-one-sided-commit-ack-loss";
  options.conversationFault = Spec190NativeConversationFault::CommitAckLoss;
  const auto result = runSpec175NativeTinyMultiProviderCase(2, std::move(options));
  BOOST_TEST_MESSAGE("Spec190 production one-sided commit-ack-loss completed="
                    << result.completed
                    << " failed=" << result.failed
                    << " receipts=" << result.conversationReceipts
                    << " commitAcks=" << result.conversationCommitAcks
                    << " rollbackAcks=" << result.conversationRollbackAcks
                    << " controls=" << result.conversationControlsPublished
                    << " dropped=" << result.conversationCommitAckDropped
                    << " error=" << result.error
                    << " controllerError=" << result.conversationControlError);
  BOOST_REQUIRE(result.ackClosed);
  BOOST_REQUIRE(result.planCommitted);
  BOOST_REQUIRE(!result.completed);
  BOOST_REQUIRE(result.failed);
  BOOST_REQUIRE_EQUAL(result.conversationReceipts, 2U);
  BOOST_REQUIRE_EQUAL(result.conversationCommitAcks, 1U);
  BOOST_REQUIRE_EQUAL(result.conversationRollbackAcks, 2U);
  BOOST_REQUIRE_EQUAL(result.conversationControlsPublished, 4U);
  BOOST_REQUIRE(result.conversationCommitAckDropped);
  BOOST_REQUIRE_EQUAL(result.conversationControlError,
                      "conversation commit ack set incomplete");
}

BOOST_AUTO_TEST_CASE(Spec190ProductionConversationRejectsWrongRoleControl)
{
  Spec175NativeTinyCaseOptions options;
  options.caseId = "spec190-production-wrong-role";
  options.conversationFault = Spec190NativeConversationFault::WrongRole;
  const auto result = runSpec175NativeTinyMultiProviderCase(2, std::move(options));
  BOOST_TEST_MESSAGE("Spec190 production wrong-role failed=" << result.failed
                    << " receipts=" << result.conversationReceipts
                    << " controls=" << result.conversationControlsPublished
                    << " error=" << result.error);
  BOOST_REQUIRE(result.ackClosed);
  BOOST_REQUIRE(result.planCommitted);
  BOOST_REQUIRE(!result.completed);
  BOOST_REQUIRE(result.failed);
  BOOST_REQUIRE_EQUAL(result.conversationReceipts, 2U);
  BOOST_REQUIRE_EQUAL(result.conversationCommitAcks, 0U);
  BOOST_REQUIRE_EQUAL(result.conversationControlsPublished, 2U);
}

// R4-B6 keeps the first real requester/provider conversation deliberately
// small.  The Provider is the production ServiceProvider and Core transport;
// its handler emits authenticated stream/receipt/control records directly so
// this case isolates the public native requester transaction from ONNX
// assembly.  The NativeProviderHandler/real model qualification remains T016.
std::shared_ptr<EVP_PKEY>
makeR4B6Ed25519Key(unsigned char seed)
{
  std::array<unsigned char, 32> bytes{};
  bytes.fill(seed);
  auto* key = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr,
                                            bytes.data(), bytes.size());
  if (key == nullptr) {
    throw std::runtime_error("R4-B6 Ed25519 key creation failed");
  }
  return std::shared_ptr<EVP_PKEY>(key, EVP_PKEY_free);
}

std::string
r4B6PublicPem(const std::shared_ptr<EVP_PKEY>& key)
{
  BIO* raw = BIO_new(BIO_s_mem());
  if (raw == nullptr || PEM_write_bio_PUBKEY(raw, key.get()) != 1) {
    if (raw != nullptr) BIO_free(raw);
    throw std::runtime_error("R4-B6 public key PEM encoding failed");
  }
  char* data = nullptr;
  const auto size = BIO_get_mem_data(raw, &data);
  std::string result(data, size > 0 ? static_cast<std::size_t>(size) : 0);
  BIO_free(raw);
  return result;
}

std::string
r4B6SignDigest(const std::shared_ptr<EVP_PKEY>& key, const std::string& digest)
{
  std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(
    EVP_MD_CTX_new(), EVP_MD_CTX_free);
  if (!context || EVP_DigestSignInit(context.get(), nullptr, nullptr, nullptr,
                                    key.get()) != 1) {
    throw std::runtime_error("R4-B6 offer signer initialization failed");
  }
  std::array<unsigned char, 64> signature{};
  std::size_t length = signature.size();
  if (EVP_DigestSign(context.get(), signature.data(), &length,
                     reinterpret_cast<const unsigned char*>(digest.data()),
                     digest.size()) != 1 || length != signature.size()) {
    throw std::runtime_error("R4-B6 offer signing failed");
  }
  std::array<unsigned char, 89> encoded{};
  if (EVP_EncodeBlock(encoded.data(), signature.data(),
                      static_cast<int>(length)) != 88) {
    throw std::runtime_error("R4-B6 offer signature encoding failed");
  }
  return std::string(reinterpret_cast<const char*>(encoded.data()), 88);
}

enum class Spec196ProbeResponseFault
{
  None,
  ReplayedNonce,
  StaleObservation,
  WrongRequestIdentity,
  WrongRequesterIdentity,
  WrongAttempt,
  WrongObserverIdentity,
  WrongObserverBoot,
  WrongTargetBoot,
  WrongScope,
  WrongDirectedEdge,
  DuplicateDataName,
  PartialGoodputTrain,
  OversizedResponse,
};

bool
rewriteSpec196ProbeResponse(ndn_service_framework::ResponseMessage& response,
                            Spec196ProbeResponseFault fault)
{
  if (fault == Spec196ProbeResponseFault::None)
    return false;

  const auto bytes = response.getPayload();
  auto value = nativeParseJson(std::string(bytes.begin(), bytes.end()));
  if (!value.is_object() || !value.contains("observations") ||
      !value.at("observations").is_array())
    return false;
  auto& observations = value["observations"];
  auto rtt = std::find_if(observations.begin(), observations.end(), [](const auto& row) {
    return row.is_object() && row.value("kind", std::string{}) == "active_probe_rtt";
  });
  if (rtt == observations.end())
    return false;

  switch (fault) {
    case Spec196ProbeResponseFault::ReplayedNonce:
      value["intent_nonce"] = "replayed-probe-nonce-0123456789";
      break;
    case Spec196ProbeResponseFault::StaleObservation:
      (*rtt)["observed_at_ms"] = std::uint64_t{1};
      break;
    case Spec196ProbeResponseFault::WrongRequestIdentity:
      value["request_id"] = "/foreign/request";
      break;
    case Spec196ProbeResponseFault::WrongRequesterIdentity:
      value["requester_identity"] = "/foreign/requester";
      break;
    case Spec196ProbeResponseFault::WrongAttempt:
      value["attempt"] = std::uint64_t{99};
      break;
    case Spec196ProbeResponseFault::WrongObserverIdentity:
      (*rtt)["observer"] = "/foreign/observer";
      break;
    case Spec196ProbeResponseFault::WrongObserverBoot:
      value["observer_boot_epoch"] = "foreign-observer-boot";
      break;
    case Spec196ProbeResponseFault::WrongTargetBoot:
      (*rtt)["peer_boot_epoch"] = "foreign-target-boot";
      break;
    case Spec196ProbeResponseFault::WrongScope:
      value["scope_digest"] = nativePlanningDigest("foreign-probe-scope");
      break;
    case Spec196ProbeResponseFault::WrongDirectedEdge:
      (*rtt)["target"] = value.at("observer_provider");
      (*rtt)["peer_boot_epoch"] = value.at("observer_boot_epoch");
      break;
    case Spec196ProbeResponseFault::DuplicateDataName:
    case Spec196ProbeResponseFault::PartialGoodputTrain: {
      const auto target = rtt->at("target");
      const auto observer = value.at("observer_provider");
      const auto dataName = rtt->value("data_name", std::string{});
      const auto observedAt = rtt->at("observed_at_ms");
      const auto expiresAt = rtt->at("expires_at_ms");
      const auto peerBoot = rtt->at("peer_boot_epoch");
      observations.erase(std::remove_if(observations.begin(), observations.end(),
        [](const auto& row) {
          return row.is_object() && row.value("kind", std::string{}) ==
            "active_probe_goodput";
        }), observations.end());
      const bool duplicateName = fault == Spec196ProbeResponseFault::DuplicateDataName;
      observations.push_back(NativeJson{
        {"observer", observer}, {"target", target},
        {"kind", "active_probe_goodput"}, {"value", 0.25},
        {"observed_at_ms", observedAt}, {"expires_at_ms", expiresAt},
        {"peer_boot_epoch", peerBoot},
        {"data_name", duplicateName ? dataName : dataName + "/partial-goodput"},
        {"train_complete", duplicateName}, {"probe_profile_validated", true},
        {"target_signature_validated", true}, {"received_segments", std::uint64_t{4}},
        {"sent_segments", std::uint64_t{4}},
        {"profile_digest", nativePlanningDigest("spec196-probe-profile")},
        {"payload_bytes", std::uint64_t{8192}}, {"wire_bytes", std::uint64_t{8448}},
        {"elapsed_ms", 8.192}});
      if (!duplicateName)
        observations.back()["received_segments"] = std::uint64_t{3};
      value["omitted_goodput_count"] = std::uint64_t{0};
      break;
    }
    case Spec196ProbeResponseFault::OversizedResponse:
      value["padding"] = std::string(5000, 'x');
      break;
    case Spec196ProbeResponseFault::None:
      return false;
  }

  const auto encoded = nativeCanonicalJson(value);
  ndn::Buffer rewritten(encoded.begin(), encoded.end());
  response.setPayload(rewritten, rewritten.size());
  return true;
}

struct Spec196ProbePlacementTrace
{
  std::atomic<unsigned> probeIntents{0};
  std::atomic<unsigned> finalPlans{0};
  std::mutex mutex;
  std::map<std::string, std::string> baselineProviders;
  std::map<std::string, std::string> finalProviders;
  std::string snapshotFallbackReason;
  std::size_t snapshotRows = 0;
  std::string firstSnapshotKind;
  bool finalSawAuthenticatedRtt = false;
};

class Spec196ProbeFeedbackPlacement final : public CooperativePlacementStrategy
{
public:
  explicit Spec196ProbeFeedbackPlacement(
    std::shared_ptr<Spec196ProbePlacementTrace> trace, bool requestGoodput = false)
    : m_trace(std::move(trace)), m_requestGoodput(requestGoodput)
  {}

  NativeStrategyIdentity identity() const override
  {
    return {"spec196-probe-feedback-fixture", "1",
            nativePlanningDigest("spec196-probe-feedback-fixture")};
  }

  NativeRolePlacementProposalV3 proposeRoles(
    const NativeOfferBindingContext& context, const std::string& ackClosedDigest,
    const std::vector<NativeSelectionRoleV3>& roles,
    const std::vector<NativeAdmittedOfferV3>& offers,
    std::uint64_t nowMs, const ExtensionControl& control) const override
  {
    if (!context.placementProbeRoundCompleted) {
      if (context.candidateProviders.size() != 2 || context.allowedRttPairs.empty())
        throw std::invalid_argument("Spec196 fixture requires two allowed Providers");
      const auto& observer = context.candidateProviders.front();
      const auto& target = context.candidateProviders.back();
      const auto allowed = std::find_if(context.allowedRttPairs.begin(),
        context.allowedRttPairs.end(), [&observer, &target] (const auto& pair) {
          return pair.is_object() && pair.value("src_provider", std::string{}) == observer &&
                 pair.value("dst_provider", std::string{}) == target;
        });
      if (allowed == context.allowedRttPairs.end())
        throw std::invalid_argument("Spec196 fixture RTT edge is not allowlisted");

      NativePlacementProbeIntentV1 intent;
      NativePlacementProbeObserverV1 request;
      request.observerProvider = observer;
      request.rttPairs.push_back({observer, target});
      if (m_requestGoodput)
        request.goodputEdges.push_back({target, observer});
      intent.observers.push_back(std::move(request));
      NativeRolePlacementProposalV3 deferred{
        context, ackClosedDigest, identity(), {}, {}, {}, std::nullopt, std::nullopt};
      deferred.placementProbeIntent = std::move(intent);
      const auto baseline = NativePreSplitFirstPlacement(identity()).proposeRoles(
        context, ackClosedDigest, roles, offers, nowMs, control);
      {
        std::lock_guard<std::mutex> lock(m_trace->mutex);
        m_trace->baselineProviders = baseline.providerByRole;
      }
      ++m_trace->probeIntents;
      return deferred;
    }

    bool sawAuthenticatedRtt = false;
    std::string selectedProbeTarget;
    const auto snapshotRows = context.placementObservationSnapshot.is_object() &&
        context.placementObservationSnapshot.contains("eligible_link_observations") &&
        context.placementObservationSnapshot.at("eligible_link_observations").is_array()
      ? context.placementObservationSnapshot.at("eligible_link_observations").size() : 0;
    std::string firstSnapshotKind;
    if (snapshotRows != 0) {
      const auto& first = context.placementObservationSnapshot.at(
        "eligible_link_observations").front();
      if (first.is_object() && first.contains("row") && first.at("row").is_object())
        firstSnapshotKind = first.at("row").value("kind", std::string{});
    }
    if (context.placementObservationSnapshot.is_object() &&
        context.placementObservationSnapshot.contains("eligible_link_observations") &&
        context.placementObservationSnapshot.at("eligible_link_observations").is_array()) {
      for (const auto& item : context.placementObservationSnapshot.at(
             "eligible_link_observations")) {
        if (!item.is_object() || !item.contains("row") || !item.at("row").is_object())
          continue;
        const auto& row = item.at("row");
        if (row.value("kind", std::string{}) == "ACTIVE_PROBE_RTT" &&
            row.value("src_peer", std::string{}) == context.candidateProviders.front() &&
            row.value("dst_peer", std::string{}) == context.candidateProviders.back() &&
            row.contains("rtt_ms") && row.at("rtt_ms").is_number() &&
            std::isfinite(row.at("rtt_ms").get<double>()) &&
            row.at("rtt_ms").get<double>() > 0) {
          sawAuthenticatedRtt = true;
          selectedProbeTarget = row.at("dst_peer").get<std::string>();
          break;
        }
      }
    }
    auto candidates = offers;
    if (sawAuthenticatedRtt) {
      candidates.erase(std::remove_if(candidates.begin(), candidates.end(),
        [&selectedProbeTarget] (const auto& offer) {
          return offer.observation().provider != selectedProbeTarget;
        }), candidates.end());
    }
    auto final = NativePreSplitFirstPlacement(identity()).proposeRoles(
      context, ackClosedDigest, roles, candidates, nowMs, control);
    {
      std::lock_guard<std::mutex> lock(m_trace->mutex);
      m_trace->finalSawAuthenticatedRtt = sawAuthenticatedRtt;
      m_trace->snapshotFallbackReason = context.placementObservationFallbackReason;
      m_trace->snapshotRows = snapshotRows;
      m_trace->firstSnapshotKind = firstSnapshotKind;
      m_trace->finalProviders = final.providerByRole;
    }
    ++m_trace->finalPlans;
    return final;
  }

private:
  std::shared_ptr<Spec196ProbePlacementTrace> m_trace;
  bool m_requestGoodput;
};

enum class Spec231DiFault
{
  NONE,
  HOLD_NEXT_INPUT,
  MISSING_NEXT_INPUT,
  WRONG_MANIFEST_SIGNER,
  WRONG_TENSOR_CIPHERTEXT,
  WRONG_REGISTERED_ROLE,
  WRONG_GRANT_REQUEST,
  WRONG_GRANT_DIGEST,
  UNAUTHORIZED_SIGNED_MODEL,
  MISSING_EXECUTION_LEASE,
  STALE_EXECUTION_LEASE_BOOT,
  HOST_MEMORY_LEASE_LIMIT,
  CGROUP_MEMORY_LEASE_LIMIT,
  PROVIDER_NIC_UNAVAILABLE,
  PROVIDER_NIC_BUDGET,
  CGROUP_PENDING_MEMORY_LIMIT,
  STAGING_LEASE_LIMIT,
  STAGING_FILESYSTEM_LIMIT,
  REVOKE_NEXT_INPUT,
  CANCEL_INITIAL_INPUT,
  CANCEL_NEXT_INPUT,
  COMMIT_THEN_CANCEL,
  RESTART_AFTER_CANCEL,
};

/** One test owns the observations; only the actual ORT run increments completed. */
struct Spec231DiAdmissionControl
{
  explicit Spec231DiAdmissionControl(Spec231DiFault selected)
    : fault(selected)
  {
    for (auto& role : entered) for (auto& count : role) count.store(0);
    for (auto& role : completed) for (auto& count : role) count.store(0);
  }

  bool holdsNextInput() const
  {
    return fault == Spec231DiFault::HOLD_NEXT_INPUT ||
           fault == Spec231DiFault::MISSING_NEXT_INPUT ||
           fault == Spec231DiFault::REVOKE_NEXT_INPUT ||
           fault == Spec231DiFault::CANCEL_INITIAL_INPUT ||
           fault == Spec231DiFault::CANCEL_NEXT_INPUT ||
           fault == Spec231DiFault::RESTART_AFTER_CANCEL;
  }

  Spec231DiFault fault;
  bool colocated = false;
  bool singleRole = false;
  bool earlyEos = false;
  bool useExecutionLeases = false;
  unsigned onnxCpuThreads = 1;
  static constexpr unsigned SEGMENT_BYTES = 1400;
  std::uint64_t retentionBudget = 0;
  bool offerGroupMac = false;
  bool legacySecond = false;
  size_t tensorPackets = 0;
  size_t macPackets = 0;
  size_t directionalPackets = 0;
  std::array<bool, 2> retentionScope{};
  bool observeDependencyRoute = false;
  std::size_t handlerThreads = 2;
  std::array<std::shared_ptr<const std::vector<CollaborationRole>>, 2> dispatchRoles;
  std::array<std::size_t, 2> dispatchHandlerThreads{};
  std::array<std::optional<NativeWorkStatisticsSnapshot>, 2> dependencyStatistics;
  std::atomic<std::size_t> dependencyInterests{0};
  std::atomic<std::size_t> dependencyData{0};
  std::atomic<std::size_t> dependencyWireBytes{0};
  std::atomic<std::size_t> tokenizerLoads{0};
  std::array<std::array<std::atomic<size_t>, 2>, 2> entered;
  std::array<std::array<std::atomic<size_t>, 2>, 2> completed;
  struct TimedStep
  {
    size_t role;
    std::uint64_t epoch;
    std::string requestId;
    std::uint64_t attempt;
    NativeBackendExecutionTiming timing;
  };
  std::vector<TimedStep> timings;
  std::mutex selectionEvidenceMutex;
  std::array<std::map<std::string, std::string>, 2> selectionDigestsByRequest;
  std::array<std::function<ProviderDecodeStateSnapshot()>, 2> stateSnapshots;
  std::array<std::uint64_t, 2> fencedStateCommits{};
  std::array<std::uint64_t, 2> drainedStateCommits{};
  std::atomic<bool> restartRequested{false};
  std::atomic<bool> restartHeld{false};
  std::atomic<bool> releaseRestart{false};
  std::string restartRequestId; // Face-thread observation only.
  bool restartManifestRequested = false;
  std::atomic<bool> held{false};
  std::atomic<bool> release{false};
  std::atomic<bool> missingOutputDiscarded{false};
  bool initialManifestRequested = false;
  bool currentManifestRequested = false;
  bool remoteCancellationConfirmed = false;
  bool closeScopedHosts = false;
  bool scopedHostsDrained = false;
  bool restartCompleted = false;
  bool oldPacketReplayed = false;
  bool revokedStatusInstalled = false;
  bool drained = false;
  std::atomic<size_t> malformedGrantsPublished{0};
  std::atomic<size_t> grantsFetched{0};
  size_t signerReplacements = 0;
  size_t tensorCorruptions = 0;
  std::optional<ndn::Data> corruptedTensorPacket;
  size_t nextManifestsPublished = 0;
  std::vector<ndn::Data> oldPackets;
};

class Spec231ObservedRunner final : public NativeModelRunner
{
public:
  Spec231ObservedRunner(std::shared_ptr<NativeModelRunner> inner,
                        Spec231DiAdmissionControl& control, size_t role)
    : m_inner(std::move(inner)), m_control(control), m_role(role)
  {
  }

  std::map<std::string, TensorBundle>
  run(const RoleExecutionContext& context) override
  {
    if (context.inferenceEpoch >= 2) throw std::runtime_error("unexpected third fixture epoch");
    ++m_control.entered[m_role][context.inferenceEpoch];
    auto result = m_inner->run(context);
    const auto metrics = m_inner->runtimeMetricsSnapshot();
    if (!metrics || !metrics->lastBackendExecution ||
        !metrics->lastBackendExecution->completed || !metrics->lastBackendExecution->matches(context))
      throw std::runtime_error("actual ORT execution timing is absent or belongs to another epoch");
    {
      std::lock_guard<std::mutex> lock(m_control.selectionEvidenceMutex);
      m_control.timings.push_back({m_role, context.inferenceEpoch, context.requestId,
                                  context.attemptEpoch, *metrics->lastBackendExecution});
    }
    ++m_control.completed[m_role][context.inferenceEpoch];
    if (m_role == 0 && context.inferenceEpoch == 0 && m_control.restartRequested.load()) {
      m_control.restartHeld.store(true);
      const auto deadline = std::chrono::steady_clock::now() + 30s;
      while (!m_control.releaseRestart.load() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(1ms);
      if (!m_control.releaseRestart.load()) throw std::runtime_error("fixture restart hold deadline");
    }
    const auto heldEpoch = m_control.fault == Spec231DiFault::CANCEL_INITIAL_INPUT ? 0U : 1U;
    if (m_role == 0 && context.inferenceEpoch == heldEpoch && m_control.holdsNextInput()) {
      m_control.held.store(true);
      const auto deadline = std::chrono::steady_clock::now() + 30s;
      while (!m_control.release.load() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(1ms);
      if (!m_control.release.load()) throw std::runtime_error("fixture output hold deadline");
      if (m_control.fault == Spec231DiFault::MISSING_NEXT_INPUT) {
        m_control.missingOutputDiscarded.store(true);
        throw std::runtime_error("fixture intentionally withholds current activation");
      }
    }
    return result;
  }

  const std::optional<ExecutionEvidence>&
  executionEvidence() const override
  {
    return m_inner->executionEvidence();
  }

  std::optional<ExecutionEvidence>
  executionEvidenceSnapshot() const override
  {
    return m_inner->executionEvidenceSnapshot();
  }

  std::optional<NativeRuntimeMetrics>
  runtimeMetricsSnapshot() const override
  {
    return m_inner->runtimeMetricsSnapshot();
  }

  bool supportsOpaqueStateHandles() const override
  {
    return m_inner->supportsOpaqueStateHandles();
  }

  std::optional<NativeOpaqueStateHandleV1>
  stateHandleSnapshot(const std::string& session) const override
  {
    return m_inner->stateHandleSnapshot(session);
  }

  void releaseSessionState(const std::string& session) override
  {
    m_inner->releaseSessionState(session);
  }

private:
  std::shared_ptr<NativeModelRunner> m_inner;
  Spec231DiAdmissionControl& m_control;
  size_t m_role;
};

/** Private operator configuration, removed only after Client/Provider drain. */
class Spec231GrantFiles
{
public:
  Spec231GrantFiles(const std::shared_ptr<EVP_PKEY>& authority,
                    const std::shared_ptr<EVP_PKEY>& recipient,
                    const std::vector<std::string>& providers, bool singleRole)
  {
    char pattern[] = "/tmp/ndnsf-spec231-grants-XXXXXX";
    const auto* made = ::mkdtemp(pattern);
    if (!made) throw std::runtime_error("cannot create fixture grant root");
    m_root = made;
    try {
      const auto directory = m_root / "keys";
      std::filesystem::create_directory(directory);
      for (size_t role = 0; role < (singleRole ? 1U : 2U); ++role) {
        const auto staged = modelPath(role);
        std::filesystem::create_directory(staged.parent_path());
        std::filesystem::copy_file(singleRole ? findSpec175TinyOneRoleFixture() :
          findSpec175TinyTwoRoleFixture() /
          ("role-" + std::to_string(role) + ".onnx"), staged);
      }
      const auto publicPem = r4B6PublicPem(authority);
      std::ofstream(directory / "authority.pub") << publicPem;
      std::unique_ptr<BIO, decltype(&BIO_free)> pem(BIO_new(BIO_s_mem()), BIO_free);
      if (!pem || PEM_write_bio_PrivateKey(pem.get(), recipient.get(), nullptr, nullptr,
                                          0, nullptr, nullptr) != 1)
        throw std::runtime_error("cannot encode fixture recipient key");
      char* bytes = nullptr;
      const auto length = BIO_get_mem_data(pem.get(), &bytes);
      const auto keyPath = directory / "recipient.pem";
      std::ofstream(keyPath).write(bytes, length);
      std::filesystem::permissions(keyPath, std::filesystem::perms::owner_read |
                                           std::filesystem::perms::owner_write);
      NativeJson mapping = NativeJson::object();
      for (const auto& provider : providers) mapping[provider] = keyPath.string();
      std::ofstream(directory / "recipients.json") << mapping.dump();
      const NativeJson registry = {{"schemaVersion", 1}, {"status", "CONFIGURED"},
        {"artifactPolicyAuthority", {{"publicKeyAlgorithm", "ed25519"},
          {"signatureAlgorithm", "ed25519"}, {"grantSchema", "ndnsf-di-key-grant-v1"},
          {"acceptedModelFamilies", {"r4-b6-model"}},
          {"protectionEpochs", {"protected-r4-b6"}},
          {"publicKeyPath", "keys/authority.pub"},
          {"publicKeySha256", nativePlanningDigest(publicPem)},
          {"authorityId", "/r4-b6/authority"}, {"keyId", "r4-b6-grant-key"}}}};
      std::ofstream(directory / "trust-root-registry-v1.json") << registry.dump();
      set("SPEC181_GRANT_AUTHORITY_PUBLIC_KEY", (directory / "authority.pub").string());
      set("SPEC181_PROVIDER_RECIPIENT_KEY_MAP", (directory / "recipients.json").string());
    }
    catch (...) {
      cleanup();
      throw;
    }
  }

  std::filesystem::path modelPath(size_t role) const
  {
    return m_root / ("role-" + std::to_string(role)) / "model.onnx";
  }

  Spec231GrantFiles(const Spec231GrantFiles&) = delete;
  Spec231GrantFiles& operator=(const Spec231GrantFiles&) = delete;

  ~Spec231GrantFiles()
  {
    cleanup();
  }

private:
  void cleanup() noexcept
  {
    for (const auto& [key, value] : m_previous) {
      if (value) ::setenv(key.c_str(), value->c_str(), 1);
      else ::unsetenv(key.c_str());
    }
    std::error_code ignored;
    std::filesystem::remove_all(m_root, ignored);
  }

  void set(const std::string& key, const std::string& value)
  {
    const auto* old = std::getenv(key.c_str());
    m_previous[key] = old ? std::optional<std::string>(old) : std::nullopt;
    if (::setenv(key.c_str(), value.c_str(), 1) != 0)
      throw std::runtime_error("cannot configure fixture grant environment");
  }

  std::filesystem::path m_root;
  std::map<std::string, std::optional<std::string>> m_previous;
};

struct Spec231DiScopeExit
{
  std::function<void()> close;
  ~Spec231DiScopeExit()
  {
    if (!close) return;
    try { close(); }
    catch (...) { std::terminate(); }
  }
};

std::optional<ndn::Name>
spec231TensorSuffix(const ndn::Name& name, const ndn::Name& producer)
{
  const auto parsed = ndn_service_framework::parseProducerDataName(name, producer);
  if (!parsed || parsed->nameSpace != "NDNSF-DI" || parsed->category != "tensor" ||
      parsed->suffix.empty() || parsed->suffix.get(-1) != ndn::name::Component("MANIFEST"))
    return std::nullopt;
  const auto& suffix = parsed->suffix;
  const bool legacy = suffix.size() == 19 && suffix.get(0) == ndn::name::Component("REQUEST") &&
                      suffix.get(4) == ndn::name::Component("ROUND");
  const bool n5 = suffix.size() == 26 && suffix.get(0) == ndn::name::Component("request") &&
                  suffix.get(4) == ndn::name::Component("round") &&
                  suffix.get(23) == ndn::name::Component("rep");
  return legacy || n5 ? std::optional(suffix) : std::nullopt;
}

std::vector<ndn::signal::ScopedConnection>
spec231ConnectPeers(ndn_service_framework::test::NdnsfIntegrationEnvironment& environment,
                     Spec231DiAdmissionControl& control)
{
  environment.disconnectProviderPeerTransportForTest();
  std::vector<ndn::signal::ScopedConnection> bridges;
  for (size_t source = 0; source < 2; ++source) {
    const size_t destination = 1 - source;
    bridges.emplace_back(environment.providerFace(source).onSendInterest.connect(
      [&, source, destination](const ndn::Interest& interest) {
        if (source == 1) {
          const auto suffix = spec231TensorSuffix(interest.getName(), environment.provider(0).getName());
          if (suffix && suffix->get(5) == ndn_service_framework::makeNamingDecimalComponent(0))
            control.initialManifestRequested = true;
          if (suffix && suffix->get(5) == ndn_service_framework::makeNamingDecimalComponent(0) &&
              !control.restartRequestId.empty()) {
            const ndn::Name requestId(control.restartRequestId);
            const auto expected = suffix->get(0) == ndn::name::Component("request") ?
              requestId.get(-1) : ndn_service_framework::makeNamingLabelComponent(
                requestId.toUri(ndn::name::UriFormat::CANONICAL));
            if (suffix->get(1) == expected)
              control.restartManifestRequested = true;
          }
          if (suffix && suffix->get(5) == ndn_service_framework::makeNamingDecimalComponent(1))
            control.currentManifestRequested = true;
        }
        boost::asio::post(environment.providerFace(destination).getIoContext(),
          [&, destination, interest] { environment.providerFace(destination).receive(interest); });
      }));
    bridges.emplace_back(environment.providerFace(source).onSendData.connect(
      [&, source, destination](const ndn::Data& original) {
        ndn::Data packet(original);
        if (control.offerGroupMac) {
          const auto parsed = ndn_service_framework::parseProducerDataName(
            packet.getName(), environment.provider(source).getName());
          if (parsed && parsed->nameSpace == "NDNSF-DI" && parsed->category == "tensor") {
            ++control.tensorPackets;
            if (packet.getSignatureType() == ndn::tlv::SignatureHmacWithSha256)
              ++control.macPackets;
          }
        }
        if (source == 0 && packet.getSignatureType() == ndn::tlv::SignatureHmacWithSha256) {
          const auto name = ndn_service_framework::parseProducerDataName(
            packet.getName(), environment.provider(source).getName());
          if (name && name->nameSpace == "NDNSF-DI" && name->category == "tensor" &&
              packet.getName().get(-1).isSegment())
            ++control.directionalPackets;
        }
        if (source == 0) {
          const auto suffix = spec231TensorSuffix(packet.getName(), environment.provider(0).getName());
          if (suffix && suffix->get(5) == ndn_service_framework::makeNamingDecimalComponent(0)) {
            if (control.oldPackets.empty()) control.oldPackets.push_back(packet);
            if (control.fault == Spec231DiFault::WRONG_MANIFEST_SIGNER) {
              if (control.signerReplacements >= 64) return;
              const auto certificate = environment.keyChain().getPib()
                .getIdentity(environment.provider(1).getName()).getDefaultKey().getDefaultCertificate();
              environment.keyChain().sign(packet, ndn::security::signingByCertificate(certificate));
              BOOST_REQUIRE(ndn::security::verifySignature(packet, certificate));
              ++control.signerReplacements;
            }
          }
          if (control.fault == Spec231DiFault::WRONG_TENSOR_CIPHERTEXT) {
            const auto& packetName = packet.getName();
            std::optional<ndn::Name> externalManifest;
            if (packetName.size() >= 2 && packetName.get(-2) == ndn::name::Component("DATA") &&
                packetName.get(-1).isSegment() && packetName.get(-1).toSegment() == 0) {
              externalManifest = spec231TensorSuffix(
                ndn::Name(packetName.getPrefix(-2)).append("MANIFEST"),
                environment.provider(0).getName());
            }
            const bool external = externalManifest && externalManifest->get(5) ==
              ndn_service_framework::makeNamingDecimalComponent(0);
            const bool firstManifest = suffix &&
              suffix->get(5) == ndn_service_framework::makeNamingDecimalComponent(0);
            if (external || firstManifest) {
              std::vector<std::uint8_t> content(packet.getContent().value_begin(),
                                            packet.getContent().value_end());
              bool corrupt = external;
              if (firstManifest) {
                auto framed = decodeTensorManifestWithFirstSegment(
                  content, ndn::MAX_NDN_PACKET_SIZE);
                if (!framed.second.empty()) {
                  framed.second.back() ^= 1;
                  content = encodeTensorManifestWithFirstSegment(
                    framed.first, framed.second, ndn::MAX_NDN_PACKET_SIZE);
                  const auto checked = decodeTensorManifestWithFirstSegment(
                    content, ndn::MAX_NDN_PACKET_SIZE);
                  BOOST_REQUIRE(checked.first == framed.first);
                  BOOST_REQUIRE(checked.second == framed.second);
                  corrupt = true;
                }
              }
              else {
                BOOST_REQUIRE(!content.empty());
                content.back() ^= 1;
              }
              if (corrupt) {
                // Retries must never restore an unmodified alternative packet.
                if (control.tensorCorruptions >= 64) return;
                if (control.corruptedTensorPacket &&
                    control.corruptedTensorPacket->getName() != packet.getName()) return;
                const auto certificate = environment.keyChain().getPib()
                  .getIdentity(environment.provider(0).getName())
                  .getDefaultKey().getDefaultCertificate();
                BOOST_REQUIRE(ndn::security::verifySignature(original, certificate));
                if (!control.corruptedTensorPacket) {
                  packet.setContent(content);
                  environment.keyChain().sign(
                    packet, ndn::security::signingByCertificate(certificate));
                  BOOST_REQUIRE(ndn::security::verifySignature(packet, certificate));
                  control.corruptedTensorPacket = packet;
                  std::cout << "SPEC231_DI_TENSOR_CORRUPTION mode="
                            << (external ? "external" : "inline")
                            << " name=" << packet.getName() << std::endl;
                }
                else packet = *control.corruptedTensorPacket;
                ++control.tensorCorruptions;
              }
            }
          }
          if (suffix && suffix->get(5) == ndn_service_framework::makeNamingDecimalComponent(1))
            ++control.nextManifestsPublished;
        }
        boost::asio::post(environment.providerFace(destination).getIoContext(),
          [&, destination, packet] { environment.providerFace(destination).receive(packet); });
      }));
  }
  return bridges;
}

void
spec231ConfigureNativeProvider(NativeProviderHandlerConfig& config,
                                ndn_service_framework::ServiceProvider& provider,
                                ndn_service_framework::test::NdnsfIntegrationEnvironment& environment,
                                Spec231DiAdmissionControl& control,
                                std::map<std::string, std::pair<std::size_t, std::string>> models)
{
  using Context = ndn_service_framework::ServiceProvider::CollaborationContext;
  const auto roleModels = std::make_shared<const decltype(models)>(std::move(models));
  auto realFactory = std::make_shared<RegistryNativeModelRunnerFactory>();
  registerOnnxRuntimeBackend(*realFactory);
  auto observedFactory = std::make_shared<RegistryNativeModelRunnerFactory>();
  observedFactory->registerBackend("onnxruntime-cpu", [realFactory, &control, roleModels]
    (const NativeModelRunnerSpec& spec) {
      return std::make_shared<Spec231ObservedRunner>(
        realFactory->create(spec), control, roleModels->at(spec.role).first);
    });
  config.runnerFactory = observedFactory;
  config.workerCount = 1;
  config.enableNativeEpochCoordinator = true;
  config.maxGenerationEpochs = 2;
  config.generationStateInputNames = {"attention_kv_in", "recurrent_state_in", "convolution_state_in"};
  config.generationStateOutputNames = {"attention_kv_out", "recurrent_state_out", "convolution_state_out"};
  config.generationEosTokenIds = {control.earlyEos ? 4 : 2};
  config.requireGenerationTextOutput = true;
  config.generationDecodersFactory = [&control](const std::string& digest) {
    ++control.tokenizerLoads;
    NativeStandaloneTokenizerOptions options;
    options.tokenizerPath = findSpec175TinyStandaloneTokenizer().string();
    return makeNativeStandaloneTokenizerDecoders(std::move(options), digest);
  };
  config.fetchTimeoutMs = 6000;
  config.dependencyFetchTimeoutMs = 6000;
  config.maxSegmentSize = Spec231DiAdmissionControl::SEGMENT_BYTES;
  config.runnerPreparationFactory = [roleModels, boot = config.providerBootId,
                                     singleRole = control.singleRole]
    (Context& context, const NativeSelectionProjectionV3& projection,
     const std::shared_ptr<ProtectedRuntime>& protectedRuntime) {
      if (!protectedRuntime || protectedRuntime->state() != ProtectedRuntimeState::GrantVerified)
        throw std::runtime_error("fixture preparation requires actual verified grant");
      const auto& [roleIndex, modelPath] = roleModels->at(context.role());
      NativeModelRunnerSpec spec;
      spec.role = context.role();
      spec.kind = "spec231-tiny-cpu-onnx";
      spec.backend = projection.assemblyContract().backend;
      spec.path = modelPath;
      spec.metadata = parseNativeProviderAssignmentFields(
        context.assignment().assignmentPayload, context.role(), &projection);
      spec.metadata["executionProvider"] = "cpu";
      spec.metadata["statefulModel"] = "true";
      spec.metadata["inputNames"] = roleIndex == 0
        ? "input_ids,attention_kv_in,recurrent_state_in,convolution_state_in"
        : "hidden_in,attention_kv_in,recurrent_state_in,convolution_state_in";
      spec.metadata["outputNames"] = roleIndex == 0 && !singleRole
        ? "hidden_out,attention_kv_out,recurrent_state_out,convolution_state_out"
        : "logits,attention_kv_out,recurrent_state_out,convolution_state_out";
      spec.metadata["stateInputNames"] = "attention_kv_in,recurrent_state_in,convolution_state_in";
      spec.metadata["stateOutputNames"] = "attention_kv_out,recurrent_state_out,convolution_state_out";
      spec.metadata["inputScope.input_ids"] = "request-input";
      spec.metadata["inputScope.hidden_in"] = "spec231-activation";
      if (!singleRole) spec.metadata["outputAlias.hidden_out"] = "hidden_in";
      spec.metadata["evidence.providerName"] = context.localProvider().toUri();
      spec.metadata["evidence.providerBootId"] = boot;
      spec.metadata["evidence.epoch"] = "1";
      spec.metadata["evidence.modelDigest"] = projection.planDigest;
      spec.metadata["evidence.planDigest"] = projection.planDigest;
      spec.metadata["evidence.artifactDigest"] = projection.selectedRoleContract().artifactDigest;
      spec.metadata["evidence.createdAtMs"] = "1";
      return spec;
    };
  // This slot is borrowed only while the production grant factory synchronously
  // verifies its exact Data. Core owns validation, deadline and current-work checks.
  static thread_local Context* active = nullptr;
  config.protectedGrantFetcher = [&control]
    (const std::string& name, int timeout, const std::function<bool()>& cancelled) {
      if (active == nullptr) throw std::runtime_error("grant fetch has no current fixture context");
      const auto bytes = active->fetchSignedExactData("spec231-grant", ndn::Name(name),
        active->requesterName(), timeout, cancelled);
      if (!bytes) throw std::runtime_error("actual signed grant Data fetch failed");
      ++control.grantsFetched;
      return std::string(bytes->begin(), bytes->end());
    };
  installNativeProtectedGrantFactory(config);
  auto protectedFactory = config.protectedRuntimeFactory;
  config.protectedRuntimeFactory = [protectedFactory, &control, roleModels]
    (Context& context, const NativeSelectionProjectionV3& projection,
     const std::shared_ptr<ProviderGroupCoordinator>& group,
     const std::shared_ptr<NativeWorkStatistics>& statistics) {
      if (active != nullptr) throw std::runtime_error("overlapping fixture grant contexts");
      const auto roleIndex = roleModels->at(context.role()).first;
      {
        std::lock_guard<std::mutex> lock(control.selectionEvidenceMutex);
        control.selectionDigestsByRequest[roleIndex][context.sessionId()] =
          context.assignment().selectionDigest;
        control.retentionScope[roleIndex] =
          context.assignment().scopeKeys.count(detail::NATIVE_EXACT_RETENTION_SCOPE) != 0;
        if (control.observeDependencyRoute) {
          control.dispatchRoles[roleIndex] = context.assignment().localDispatchRoles;
          control.dispatchHandlerThreads[roleIndex] =
            context.assignment().localDispatchHandlerThreads;
        }
      }
      active = &context;
      Spec231DiScopeExit clear{[] { active = nullptr; }};
      return protectedFactory(context, projection, group, statistics);
    };
  if (control.observeDependencyRoute) {
    config.requestStatisticsObserver =
      std::make_shared<std::function<void(const NativeRequestStatistics&)>>(
        [&control, roleModels](const NativeRequestStatistics& statistics) {
          if (!statistics.workStatistics) return;
          auto snapshot = statistics.workStatistics->snapshot();
          std::lock_guard<std::mutex> lock(control.selectionEvidenceMutex);
          control.dependencyStatistics[roleModels->at(statistics.role).first] = std::move(snapshot);
        });
  }
  installNativeProviderGroupCoordinatorFactory(config, provider.getName().toUri(),
    provider.getSigningCertificateName().toUri(), &environment.keyChain());
}

void
runR4B6RealProviderConversationCase(bool exerciseReplacement = false,
                                    bool alternateProvider = false,
                                    bool repositoryInput = false,
                                    bool unaryRequest = false,
                                    bool conversationRequest = true,
                                    bool nativeConfigQwen = false,
                                    bool dynamicConversationPlacement = false,
                                    bool exerciseFinalizeRace = false,
                                    bool failConversationCommit = false,
                                    bool spec196TargetedPlacement = false,
                                    bool spec196RejectProbeResponse = false,
                                    Spec196ProbeResponseFault spec196ProbeResponseFault =
                                      Spec196ProbeResponseFault::None,
                                    bool spec199CacheHit = false,
                                    Spec196ProbeResponseFault spec199CacheFault =
                                      Spec196ProbeResponseFault::None,
                                    Spec231DiAdmissionControl* spec231 = nullptr)
{
  using namespace ndn_service_framework;
  const bool colocated = spec231 && spec231->colocated;
  const bool singleRole = spec231 && spec231->singleRole;
  const bool twoRolePipeline = spec196TargetedPlacement || (spec231 && !singleRole);
  const std::int64_t stateLayers = singleRole ? 4 : 2;
  std::unique_ptr<Spec231GrantFiles> spec231GrantFiles;
  test::BootstrapProfile profile;
  profile.groupPrefix = ndn::Name("/ndnsf/spec182/r4-b6");
  profile.syncPrefix = ndn::Name("/ndnsf/spec182/r4-b6/sync");
  profile.userIdentity = ndn::Name("/spec182/r4-b6/user");
  profile.providerIdentity = ndn::Name("/spec182/r4-b6/provider");
  profile.userNode = profile.userIdentity;
  profile.userNode.append("user");
  profile.providerNode = profile.providerIdentity;
  profile.providerNode.append("provider");
  profile.attributeAuthority = ndn::Name("/spec182/r4-b6/aa");
  profile.serviceName = ndn::Name("/Spec182/R4B6/Conversation");
  profile.providerCount = alternateProvider ? 2 : 1;
  if (spec196TargetedPlacement) {
    profile.userAdditionalServices = {ndn::Name(NETWORK_PROBE_SERVICE)};
    profile.providerAdditionalServices = {ndn::Name(NETWORK_PROBE_SERVICE)};
  }
  if (spec231) {
    profile.validateSvsPackets = true;
    profile.useProductionSvsTransportOptions = true;
    profile.deferBridgeDelivery = true;
    profile.providerRoles = {"/LLM/Pipeline/Stage/0", "/LLM/Pipeline/Stage/0/successor"};
    if (spec231->useExecutionLeases) {
      profile.userAdditionalServices.emplace_back(EXECUTION_LEASE_SERVICE_NAME);
      profile.providerAdditionalServices.emplace_back(EXECUTION_LEASE_SERVICE_NAME);
    }
  }
  test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  std::vector<std::unique_ptr<NativeInferenceProvider>> spec231Hosts;
  std::vector<NativeServiceRegistration> spec231Registrations;
  std::vector<ndn::signal::ScopedConnection> spec231Bridges;
  if (spec231) {
    BOOST_REQUIRE_EQUAL(environment.providerCount(), colocated ? 1U : 2U);
    const auto version = installSignedFixtureStatus(environment);
    if (spec231->useExecutionLeases)
      installSignedFixtureStatus(environment, std::nullopt, ndn::Name(EXECUTION_LEASE_SERVICE_NAME), version);
    if (!colocated) spec231Bridges = spec231ConnectPeers(environment, *spec231);
    if (spec231->observeDependencyRoute) {
      const auto isDependencyPacket = [&environment](const ndn::Name& name) {
        for (std::size_t index = 0; index < environment.providerCount(); ++index) {
          const auto parsed = parseProducerDataName(name, environment.provider(index).getName());
          if (parsed && parsed->nameSpace == "NDNSF-DI" && parsed->category == "tensor") {
            return true;
          }
        }
        return false;
      };
      for (std::size_t index = 0; index < environment.providerCount(); ++index) {
        spec231Bridges.emplace_back(environment.providerFace(index).onSendInterest.connect(
          [spec231, isDependencyPacket](const ndn::Interest& interest) {
            if (isDependencyPacket(interest.getName())) {
              ++spec231->dependencyInterests;
              spec231->dependencyWireBytes += interest.wireEncode().size();
            }
          }));
        spec231Bridges.emplace_back(environment.providerFace(index).onSendData.connect(
          [spec231, isDependencyPacket](const ndn::Data& data) {
            if (isDependencyPacket(data.getName())) {
              ++spec231->dependencyData;
              spec231->dependencyWireBytes += data.wireEncode().size();
            }
          }));
      }
    }
    environment.user().setUseTokens(true);
    for (size_t i = 0; i < environment.providerCount(); ++i) {
      environment.provider(i).setUseTokens(true);
      environment.provider(i).setHandlerThreads(spec231->handlerThreads);
    }
    environment.user().fetchPermissionsFromController(profile.attributeAuthority);
    BOOST_REQUIRE(environment.user().hasRequestScopedDefault());
    environment.pumpUntilWithAttributeAuthority([&] {
      if (!environment.user().isNacProducerReadyForTest() ||
          !environment.user().isNacConsumerReadyForTest()) return false;
      for (size_t i = 0; i < environment.providerCount(); ++i) {
        if (!environment.provider(i).isRequestDecryptionReady() ||
            !environment.provider(i).isNacProducerReadyForTest()) return false;
      }
      return true;
    });
  }

  const auto finalizeEntered = std::make_shared<std::atomic<bool>>(false);
  const auto finalizeRelease = std::make_shared<std::atomic<bool>>(!exerciseFinalizeRace);
  const auto cancelAttempted = std::make_shared<std::atomic<bool>>(false);

  const auto serviceName = environment.profile().serviceName.toUri();
  const auto requesterName = environment.user().getName().toUri();
  const auto providerName = environment.provider().getName().toUri();
  const auto alternateProviderName = alternateProvider ?
    environment.provider(1).getName().toUri() : std::string{};
  const std::string role = "/LLM/Pipeline/Stage/0";
  const std::string roleB = role + "/successor";
  const std::string protectionEpoch = "protected-r4-b6";
  const std::string policyDigest = nativePlanningDigest("r4-b6-policy");
  const std::string graphDigest = nativePlanningDigest("r4-b6-graph");
  const std::string contentDigest = nativePlanningDigest("r4-b6-content");
  const std::string semanticsDigest = nativePlanningDigest("r4-b6-semantics");
  const std::string manifestDigest = nativePlanningDigest("r4-b6-manifest");
  const std::string recipeDigest = nativePlanningDigest("r4-b6-recipe");
  const std::string artifactDigest = nativePlanningDigest("r4-b6-artifact");
  const std::string artifactDigestB = nativePlanningDigest("r4-b6-artifact-successor");
  const std::string artifactProfileDigest = nativePlanningDigest("r4-b6-profile");
  const std::string tokenizerDigest = spec231
    ? "sha256:bf0f0fa65dc5aafe690ee497b4c8e2abe408fb4788c5ef035964dc94f15ca5a6"
    : nativePlanningDigest("r4-b6-tokenizer");
  auto conversationRoleMap = NativeJson::array({NativeJson::array({role, providerName})});
  if (spec231 && !singleRole) {
    conversationRoleMap.push_back(NativeJson::array({roleB,
      colocated ? providerName : alternateProviderName}));
  }
  const std::string roleMapDigest = nativePlanningDigest(nativeCanonicalJson(conversationRoleMap));

  NativeModelDescriptor model{
    "r4-b6-model", contentDigest, semanticsDigest, graphDigest, "onnx", "fp32",
    "r4-b6-adapter", "1"};
  model = fixture::completeModel(std::move(model));
  NativeGraphSnapshot graph;
  graph.graphDigest = graphDigest;
  graph.nodes = {{"node", "Identity", 0}};
  graph.topologicalOrder = {"node"};
  if (twoRolePipeline) {
    graph.nodes.push_back({"node-successor", "Identity", 1});
    graph.topologicalOrder.push_back("node-successor");
    graph.edges.push_back({"activation-tensor", "node", {"node-successor"},
      NativeTensorContract{"activation-tensor", "float32",
        {std::int64_t{1}}, std::uint64_t{1024}}});
    graph.legalCutEdges.push_back("activation-tensor");
  }
  graph.modelInputs = {
    {"input_ids", "int64", {std::int64_t(1), std::int64_t(1)}, std::nullopt},
    {"attention_kv_in", "float32", {std::int64_t(1)}, std::nullopt},
    {"recurrent_state_in", "float32", {std::int64_t(1)}, std::nullopt},
    {"convolution_state_in", "float32", {std::int64_t(1)}, std::nullopt}};
  graph.modelOutputs = {
    {"logits", "float32", {std::int64_t(1)}, std::nullopt},
    {"attention_kv_out", "float32", {std::int64_t(1)}, std::nullopt},
    {"recurrent_state_out", "float32", {std::int64_t(1)}, std::nullopt},
    {"convolution_state_out", "float32", {std::int64_t(1)}, std::nullopt}};
  if (spec231 && !singleRole) {
    graph.edges[0].id = "hidden_in";
    graph.edges[0].tensor = {"hidden_in", "float32",
      {std::int64_t(1), std::string("sequence"), std::int64_t(8)}, std::uint64_t(4096)};
    graph.legalCutEdges = {"hidden_in"};
  }
  if (spec231) {
    graph.modelInputs[0].shape = {std::int64_t(1), std::string("sequence")};
    graph.modelOutputs[0].shape = {std::int64_t(1), std::string("sequence"), std::int64_t(32)};
    for (size_t i = 1; i < graph.modelInputs.size(); ++i) {
      graph.modelInputs[i].shape = {stateLayers, std::int64_t(8)};
      graph.modelOutputs[i].shape = {stateLayers, std::int64_t(8)};
    }
  }
  NativeInspectedModel inspected{
    model, graph, "/r4-b6/catalog/model", nativePlanningDigest("r4-b6-source"),
    manifestDigest, graphDigest};
  inspected.validate();

  NativeSelectionRoleV3 preparedRole;
  preparedRole.role = preparedRole.selectedRole = role;
  preparedRole.layerEnd = 1;
  preparedRole.backend = "onnxruntime-cpu";
  preparedRole.artifactDigest = artifactDigest;
  preparedRole.recipeDigest = recipeDigest;
  preparedRole.roleKind = "PIPELINE_RANGE";
  preparedRole.adapterId = model.adapterId;
  preparedRole.adapterVersion = model.adapterVersion;
  preparedRole.modelManifestDigest = manifestDigest;
  preparedRole.artifactProfileDigest = artifactProfileDigest;
  preparedRole.graphDigest = graphDigest;
  preparedRole.canonicalInitializerDigest = nativePlanningDigest("r4-b6-initializers");
  preparedRole.adapterDescriptorDigest = nativePlanningDigest("fixture-adapter");
  preparedRole.assemblerDescriptorDigest = nativePlanningDigest("r4-b6-assembler");
  preparedRole.backendAbi = "onnxruntime-cpu-v1";
  preparedRole.nodeIndices = {0};
  preparedRole.expectedInputs = {
    {"input_ids", "int64", {std::int64_t(1), std::int64_t(1)}},
    {"attention_kv_in", "float32", {std::int64_t(1)}},
    {"recurrent_state_in", "float32", {std::int64_t(1)}},
    {"convolution_state_in", "float32", {std::int64_t(1)}}};
  preparedRole.expectedOutputs = {
    {"logits", "float32", {std::int64_t(1)}},
    {"attention_kv_out", "float32", {std::int64_t(1)}},
    {"recurrent_state_out", "float32", {std::int64_t(1)}},
    {"convolution_state_out", "float32", {std::int64_t(1)}}};
  preparedRole.precision = "fp32";
  preparedRole.quantization = "none";
  preparedRole.layout = "native";
  preparedRole.padding = "none";
  preparedRole.protectionEpoch = protectionEpoch;
  preparedRole.maxSourceBytes = 4096;
  preparedRole.maxAssembledBytes = 8192;
  preparedRole.maxNodes = 16;

  if (spec231) {
    if (spec231->fault == Spec231DiFault::HOST_MEMORY_LEASE_LIMIT)
      preparedRole.requiredDeviceMemoryMb = 1;
    preparedRole.layerEnd = stateLayers;
    preparedRole.expectedInputs[0].shape = {std::int64_t(1), std::string("sequence")};
    preparedRole.expectedOutputs[0] = {singleRole ? "logits" : "hidden_in", "float32",
      {std::int64_t(1), std::string("sequence"), std::int64_t(singleRole ? 32 : 8)}};
    for (size_t i = 1; i < preparedRole.expectedInputs.size(); ++i) {
      preparedRole.expectedInputs[i].shape = {stateLayers, std::int64_t(8)};
      preparedRole.expectedOutputs[i].shape = {stateLayers, std::int64_t(8)};
    }
  }
  auto preparedRoleB = preparedRole;
  preparedRoleB.role = preparedRoleB.selectedRole = roleB;
  preparedRoleB.artifactDigest = artifactDigestB;
  preparedRoleB.nodeIndices = {1};
  if (spec231) {
    preparedRoleB.layerBegin = 2;
    preparedRoleB.layerEnd = 4;
    preparedRoleB.expectedInputs[0] = {"hidden_in", "float32",
      {std::int64_t(1), std::string("sequence"), std::int64_t(8)}};
    preparedRoleB.expectedOutputs[0] = {"logits", "float32",
      {std::int64_t(1), std::string("sequence"), std::int64_t(32)}};
  }

  NativeSplitCandidate candidate;
  candidate.source = "PRE_SPLIT";
  candidate.splitter = {"r4-b6-fixture", "1", nativePlanningDigest("r4-b6-split")};
  candidate.model = model;
  candidate.graphDigest = graphDigest;
  candidate.executionPlan.serviceName = serviceName;
  candidate.executionPlan.modelName = model.modelName;
  candidate.executionPlan.roles = {role};
  candidate.fragmentsByRole[role] = nativePlanningDigest("r4-b6-fragment");
  candidate.artifactsByRole[role] = {artifactDigest};
  candidate.requirementsByRole[role] = { {"onnxruntime-cpu"}, 0, 0, 0, 0, 0, 1.0 };
  candidate.tensorDegreesByRole[role] = 1;
  candidate.rankArtifactDigestsByRole[role] = {artifactDigest};
  candidate.nodeRoles["node"] = role;
  candidate.inputIngressRole = role;
  candidate.resultEgressRole = role;
  candidate.candidateDigest = candidate.computedDigest();
  if (twoRolePipeline) {
    candidate.executionPlan.roles.push_back(roleB);
    candidate.executionPlan.dependencies.emplace_back(
      std::vector<std::string>{role}, std::vector<std::string>{roleB},
      "spec196-test", "/spec196/test", "activation", 1, 1024,
      std::vector<std::string>{"activation-tensor"});
    candidate.fragmentsByRole[roleB] = nativePlanningDigest("r4-b6-fragment-successor");
    candidate.artifactsByRole[roleB] = {artifactDigestB};
    candidate.requirementsByRole[roleB] = { {"onnxruntime-cpu"}, 0, 0, 0, 0, 0, 1.0 };
    candidate.tensorDegreesByRole[roleB] = 1;
    candidate.rankArtifactDigestsByRole[roleB] = {artifactDigestB};
    candidate.nodeRoles["node-successor"] = roleB;
    candidate.crossPartitionTensors = {"activation-tensor"};
    candidate.resultEgressRole = roleB;
    candidate.candidateDigest = candidate.computedDigest();
  }
  if (spec231 && !singleRole) {
    candidate.crossPartitionTensors = {"hidden_in"};
    auto& activation = candidate.executionPlan.dependencies.front();
    activation.keyScope = "spec231-activation";
    activation.topicPrefix = "/spec231/activation";
    activation.objectNameTemplate = "{producerProvider}/NDNSF-DI/{sessionId}/{producerRole}/{role}/{sequence}";
    activation.tensors = {"hidden_in"};
    activation.operationKind = "ACTIVATION";
    activation.useNdnsfDataV1 = true;
    activation.collectiveOperationIndex = 0;
    activation.collectiveProducerRank = "0";
    activation.collectiveSourceLayoutDigest = nativePlanningDigest("spec231-layout");
    activation.collectiveTargetLayoutDigest = activation.collectiveSourceLayoutDigest;
    activation.collectiveTensorDigest = nativePlanningDigest("spec231-hidden");
    candidate.candidateDigest = candidate.computedDigest();
  }
  candidate.validate(graph);

  auto registry = std::make_shared<NativeAdapterRegistry>();
  registry->registerAdapter(std::make_shared<NativeCatalogModelAdapter>(
    std::vector<NativeModelDescriptor>{model}, NativeCatalogModelAdapter::Format::OpaqueBytes, 4096));
  registry->freeze();
  NativeArtifactBinding binding;
  binding.artifactNameByRole[role] = "/r4-b6/catalog/artifact";
  binding.artifactDigestByRole[role] = artifactDigest;
  if (twoRolePipeline) {
    binding.artifactNameByRole[roleB] = "/r4-b6/catalog/artifact-successor";
    binding.artifactDigestByRole[roleB] = artifactDigestB;
  }
  binding.manifestDigest = manifestDigest;
  binding.recipeDigest = recipeDigest;
  const std::vector<std::uint8_t> catalogRootPayload = {
    'r', '4', '-', 'b', '6', '-', 'c', 'a', 't', 'a', 'l', 'o', 'g', '-', 'r', 'o', 'o', 't'};
  const auto catalogContext = environment.user().prepareServiceRequest(serviceName);
  const auto catalogPublished = environment.user().publishEncryptedLargeData(
      catalogContext, catalogRootPayload, "catalog-root",
      ndn::time::milliseconds(60000));
  BOOST_REQUIRE_MESSAGE(catalogPublished.success,
                        catalogPublished.errorMessage);
  if (spec231) {
    binding.artifactNameByRole[role] = catalogPublished.encryptedDataName.toUri();
    if (!singleRole) binding.artifactNameByRole[roleB] = catalogPublished.encryptedDataName.toUri();
  }
  binding.sourceByRole[role] = catalogPublished.encryptedDataName.toUri();
  if (twoRolePipeline)
    binding.sourceByRole[roleB] = catalogPublished.encryptedDataName.toUri();
  auto preparation = std::make_shared<NativeRequestPreparation>(
    registry,
    [inspected] (const auto&, const auto&) { return inspected; },
    [binding] (const auto&, const auto&, const auto&, const auto&) { return binding; },
    [preparedRole, preparedRoleB, twoRolePipeline] (
        const auto&, const auto&, const auto&) {
      if (twoRolePipeline)
        return std::vector<NativeSelectionRoleV3>{preparedRole, preparedRoleB};
      return std::vector<NativeSelectionRoleV3>{preparedRole};
    });

  // The maintained native-config Qwen path uses the same real Core/Provider
  // harness, but obtains its model/split/runtime owners from the strict native
  // catalog and runtime JSON loaders.  The fixture is a small source-bound ONNX
  // graph with symbolic Qwen state shapes, so canonical preparation remains a
  // real source identity check rather than a mock transport shortcut.
  std::shared_ptr<NativeRequestCatalog> configuredCatalog;
  std::shared_ptr<const CooperativeModelSplitStrategy> configuredSplitter;
  std::shared_ptr<const NativeAdapterRegistry> configuredRegistry;
  std::string configuredSourceDigest;
  if (nativeConfigQwen) {
    NativeCanonicalSource qwenSource;
    const auto sourceBytes = fixture::makeQwenNativeConfigOnnxSource();
    qwenSource.modelBytes.assign(sourceBytes.begin(), sourceBytes.end());
    NativeAssemblyControl qwenControl{std::chrono::steady_clock::now() + std::chrono::seconds(30),
      [] {}, 1U << 20, 1U << 20};
    const auto sourceIdentity = canonicalOnnxSourceIdentity(qwenSource, qwenControl);
    // This is the canonical digest for QwenFixture/pinned-r1, layer range
    // [0,2], and the native Qwen semantic graph.  It is independent of the
    // source ONNX identity below and is checked again by the splitter.
    const auto qwenGraphDigest = std::string(
      "sha256:8f901f484f07440aef844373c95d64b6462bcbc90c0070087b4c85c78a0de2b2");
    model = fixture::completeModel({"QwenFixture", nativePlanningDigest("qwen-native-config-content"),
      nativePlanningDigest("qwen-native-config-semantics"), qwenGraphDigest, "onnx", "float32", "qwen", "1"});
    model.sourceRevision = "pinned-r1";
    qwenSource.modelBytes.shrink_to_fit();
    const auto qwenArtifactDigest = nativePlanningDigest("qwen-native-config-artifact");
    const NativeJson stateInputs = {{role, {{"attention_kv_in", {"attention_kv_in"}},
      {"recurrent_state_in", {"recurrent_state_in"}},
      {"convolution_state_in", {"convolution_state_in"}}}}};
    const NativeJson stateOutputs = {{role, {{"attention_kv_out", {"attention_kv_out"}},
      {"recurrent_state_out", {"recurrent_state_out"}},
      {"convolution_state_out", {"convolution_state_out"}}}}};
    configuredSourceDigest = nativePlanningDigest(qwenSource.modelBytes.data(), qwenSource.modelBytes.size());
    const NativeJson catalogConfiguration{
      {"schema", "ndnsf-di-native-request-catalog-v1"},
      {"model", nativeParseJson(model.canonicalJson())},
      {"source", {{"data_name", "/r4-b6/qwen/model"},
        {"digest", configuredSourceDigest},
        {"model_manifest_digest", manifestDigest},
        {"canonical_graph_digest", sourceIdentity.graphDigest}}},
      {"recipe", {{"artifact_profile_digest", artifactProfileDigest},
        {"assembler_descriptor_digest", nativePlanningDigest("qwen-native-config-assembler")},
        {"backend_abi", "onnxruntime-cpu-v1"}, {"precision", "float32"},
        {"quantization", "none"}, {"layout", "native"}, {"padding", "none"},
        {"protection_epoch", protectionEpoch}, {"max_source_bytes", 1U << 20},
        {"max_assembled_bytes", 1U << 20}, {"max_nodes", 64}}},
      {"publication", {{"artifact_root", "/r4-b6/qwen/artifacts"}}},
      {"input_format", "OPAQUE"}, {"max_payload_bytes", 4096},
      {"splitter", {{"kind", "QWEN"}, {"layer_ranges", NativeJson::array({NativeJson::array({0, 2})})},
        {"artifact_digests_by_role", {{role, qwenArtifactDigest}}},
        {"weight_bytes_by_role", {{role, 1}}}, {"roles", {role}}, {"tensor_degrees", {1}},
        {"resources_by_role", {{role, nativeParseJson(NativeRoleResourceRequirement{
          {"onnxruntime"}, 1U << 20, 0, 0, 0, 0, 1.0}.canonicalJson())}}}}},
      {"node_mapping", {{"embedding", {0}}, {"layer-00", {1}}, {"layer-01", {2}},
        {"final-norm-head", {3, 4, 5, 6, 7, 8, 9}}}},
      {"state_inputs", stateInputs}, {"state_outputs", stateOutputs}};
    configuredCatalog = std::make_shared<NativeRequestCatalog>(NativeRequestCatalog::load(
      nativeCanonicalJson(catalogConfiguration), std::move(qwenSource), qwenControl));
    model = configuredCatalog->model.descriptor;
    graph = configuredCatalog->model.graph;
    inspected = configuredCatalog->model;
    candidate = configuredCatalog->cooperativeSplitter->enumerate(
      model, graph, NativeCandidateBudget{1, 1000, 1},
      ExtensionControl{std::chrono::steady_clock::time_point::max(), {}}).front();
    configuredRegistry = configuredCatalog->preparation->adapters();
    configuredSplitter = configuredCatalog->cooperativeSplitter;
  }

  std::string repositoryReference;
  std::string repositoryPlaintext;
  if (repositoryInput) {
    const NativeJson reference = {
      {"source", "repo-manifest"},
      {"dataName", catalogPublished.encryptedDataName.toUri()},
      {"manifestDigest", catalogPublished.manifestDigest},
      {"plaintextSize", catalogPublished.plaintextSize},
      {"ciphertextDigest", catalogPublished.contentDigest},
      {"authorizationScope", catalogPublished.authorizationScope},
      {"protectionEpoch", catalogPublished.protectionEpoch},
      {"encrypted", true},
      {"objectType", "DI_INPUT"},
      {"objectId", catalogPublished.objectId},
    };
    repositoryReference = nativeCanonicalJson(reference);
    repositoryPlaintext.assign(catalogRootPayload.begin(), catalogRootPayload.end());
  }

  const auto offerKey = makeR4B6Ed25519Key(0x31);
  std::array<unsigned char, 32> offerPublic{};
  std::size_t offerPublicSize = offerPublic.size();
  if (EVP_PKEY_get_raw_public_key(offerKey.get(), offerPublic.data(), &offerPublicSize) != 1 ||
      offerPublicSize != offerPublic.size()) {
    throw std::runtime_error("R4-B6 offer public key extraction failed");
  }
  const auto offerKeyId = nativePlanningDigest(std::string(
    reinterpret_cast<const char*>(offerPublic.data()), offerPublic.size()));
  NativeProviderOfferV3Config offerConfig;
  offerConfig.provider = providerName;
  offerConfig.service = serviceName;
  offerConfig.bootEpoch = providerName + ":" + environment.provider().getProviderBootEpoch();
  offerConfig.signerKeyId = offerKeyId;
  offerConfig.acceptedRoles = {role};
  if (spec196TargetedPlacement || (colocated && !singleRole))
    offerConfig.acceptedRoles.push_back(roleB);
  offerConfig.backends = {"onnxruntime-cpu"};
  if (spec231) {
    offerConfig.capabilities.emplace_back(detail::NATIVE_EXACT_RETENTION_SCOPE);
    offerConfig.tensorRetentionBytes = NATIVE_EXACT_MEMORY_BYTES;
    offerConfig.onnxCpuThreads = spec231->onnxCpuThreads;
    if (spec231->offerGroupMac)
      offerConfig.capabilities.emplace_back(NATIVE_GROUP_TENSOR_MAC_V1);
    if (spec231->retentionBudget) {
      if (!spec231->offerGroupMac)
        offerConfig.capabilities.emplace_back(NATIVE_DIRECTIONAL_TENSOR_V1);
      offerConfig.tensorRetentionBytes = spec231->retentionBudget;
    }
  }
  const bool selectionProvisionedRoles =
    spec231 && (spec231->fault == Spec231DiFault::MISSING_EXECUTION_LEASE ||
                spec231->fault == Spec231DiFault::UNAUTHORIZED_SIGNED_MODEL ||
                spec231->useExecutionLeases);
  if (selectionProvisionedRoles) {
    offerConfig.acceptedRoles.clear();
    offerConfig.canProvision = true;
    offerConfig.capabilities.emplace_back(NATIVE_SELECTION_ROLE_PREPARATION_V1);
    if (spec231->useExecutionLeases)
      offerConfig.capabilities.emplace_back(NATIVE_EXECUTION_LEASE_CAPABILITY);
  }
  offerConfig.signDigest = [offerKey] (const std::string& value) {
    return r4B6SignDigest(offerKey, value);
  };
  auto policyJson = nativeCanonicalJson(NativeJson{
    {"schema", "spec180-provider-offer-trust-v1"},
    {"candidateId", "r4-b6"}, {"candidateDigest", nativePlanningDigest("r4-b6-candidate-policy")},
    {"trustSchema", "/r4-b6/trust"},
    {"entries", NativeJson::array({NativeJson{
      {"provider", providerName}, {"service", serviceName},
      {"keyLocatorPrefix", environment.provider().getSigningKeyName().toUri()},
      {"signerKeyId", offerKeyId},
      {"certificateName", environment.provider().getSigningCertificateName().toUri()}}})}});
  if (alternateProvider) {
    auto policy = nativeParseJson(policyJson);
    policy.at("entries").push_back(NativeJson{
      {"provider", alternateProviderName}, {"service", serviceName},
      {"keyLocatorPrefix", environment.provider(1).getSigningKeyName().toUri()},
      {"signerKeyId", offerKeyId},
      {"certificateName", environment.provider(1).getSigningCertificateName().toUri()}});
    policyJson = nativeCanonicalJson(policy);
  }
  const auto candidatePolicyDigest = nativeParseJson(policyJson).at("candidateDigest").get<std::string>();
  auto admission = std::make_shared<NativeOfferAdmission>(
    policyJson, std::map<std::string, std::string>{{offerKeyId, r4B6PublicPem(offerKey)}},
    candidatePolicyDigest);

  const auto requesterKey = makeR4B6Ed25519Key(0x41);
  const auto authorityKey = makeR4B6Ed25519Key(0x51);
  const auto recipientKey = makeR4B6Ed25519Key(0x61);
  std::array<unsigned char, 32> authorityPublic{};
  std::size_t authorityPublicSize = authorityPublic.size();
  if (EVP_PKEY_get_raw_public_key(authorityKey.get(), authorityPublic.data(),
                                  &authorityPublicSize) != 1 ||
      authorityPublicSize != authorityPublic.size()) {
    throw std::runtime_error("R4-B6 authority public key extraction failed");
  }
  NativeGrantIssuerConfig issuerConfig;
  issuerConfig.authorityIdentity = "/r4-b6/authority";
  issuerConfig.requesterIdentity = requesterName;
  issuerConfig.protectionEpoch = protectionEpoch;
  issuerConfig.keyId = "r4-b6-grant-key";
  issuerConfig.authorityPrivateKey = authorityKey;
  issuerConfig.requesterPublicKey = requesterKey;
  issuerConfig.allowedModelManifests = {manifestDigest};
  if (configuredCatalog || selectionProvisionedRoles) {
    const auto signedModel = spec231 && spec231->fault == Spec231DiFault::UNAUTHORIZED_SIGNED_MODEL
      ? "excluded-model" : model.modelName;
    issuerConfig.publicationSources.emplace(manifestDigest,
      NativeGrantPublicationSource{signedModel, model.contentDigest,
        configuredCatalog ? configuredSourceDigest : model.contentDigest,
        {}, artifactProfileDigest});
  }
  issuerConfig.recipientPublicKeys = {{providerName, recipientKey}};
  if (alternateProvider)
    issuerConfig.recipientPublicKeys.emplace(alternateProviderName, recipientKey);
  issuerConfig.contentKey = [] (const auto&, const auto&) {
    return std::vector<std::uint8_t>(32, 0x77);
  };
  NativeAuthenticatedGrantClient::Publish publishGrant =
    [] (const std::string& name, const std::string&, const NativeGrantControl&) {
      return name;
    };
  const auto authorityIdentity = issuerConfig.authorityIdentity;
  if (spec231) {
    auto grantProviders = std::vector<std::string>{providerName};
    if (alternateProvider) grantProviders.push_back(alternateProviderName);
    spec231GrantFiles = std::make_unique<Spec231GrantFiles>(
      authorityKey, recipientKey, grantProviders, singleRole);
    publishGrant = NativeAuthenticatedGrantClient::publishThroughCore(
      std::shared_ptr<ServiceUser>(&environment.user(), [](ServiceUser*) {}));
    const auto realPublish = publishGrant;
    publishGrant = [realPublish, spec231](const std::string& name, const std::string& wire,
                                        const NativeGrantControl& control) {
      if (spec231->fault != Spec231DiFault::WRONG_GRANT_REQUEST &&
          spec231->fault != Spec231DiFault::WRONG_GRANT_DIGEST)
        return realPublish(name, wire, control);
      auto document = nativeParseJson(wire);
      if (spec231->fault == Spec231DiFault::WRONG_GRANT_REQUEST)
        document["requestId"] = "/foreign-execution";
      else document["grantDigest"] = nativePlanningDigest("foreign-grant");
      ++spec231->malformedGrantsPublished;
      return realPublish(name, nativeCanonicalJson(document), control);
    };
  }
  auto grantIssuer = std::make_shared<NativeArtifactGrantIssuer>(std::move(issuerConfig));
  BOOST_TEST_MESSAGE("R4-B6 grant requester=" << requesterName
                    << " authority=" << authorityIdentity
                    << " requesterKeyId=" << EVP_PKEY_id(requesterKey.get())
                    << " authorityPublicBytes=" << authorityPublicSize
                    << " publish=" << static_cast<bool>(publishGrant));
  auto grants = std::make_shared<NativeAuthenticatedGrantClient>(
    requesterName, requesterKey, authorityIdentity,
    std::string(reinterpret_cast<const char*>(authorityPublic.data()), authorityPublic.size()),
    grantIssuer,
    std::move(publishGrant));

  auto user = std::shared_ptr<ServiceUser>(&environment.user(), [] (ServiceUser*) {});
  if (configuredCatalog) {
    preparation = configuredCatalog->preparation->makePreparation(user, serviceName);
  }
  auto ackCalls = std::make_shared<std::atomic<unsigned>>(0);
  auto collaborationCalls = std::make_shared<std::atomic<unsigned>>(0);
  auto conversationAttempts = std::make_shared<std::atomic<unsigned>>(0);
  auto repositoryReferenceObserved = std::make_shared<std::atomic<bool>>(false);
  auto observedRequestWireSize = std::make_shared<std::atomic<std::size_t>>(0);
  auto targetedHandlerCalls = std::make_shared<std::atomic<unsigned>>(0);
  auto cachedProbeCalls = std::make_shared<std::atomic<unsigned>>(0);
  auto probeGrantCalls = std::make_shared<std::atomic<unsigned>>(0);
  auto probeMeasureCalls = std::make_shared<std::atomic<unsigned>>(0);
  auto cacheFaultMutations = std::make_shared<std::atomic<unsigned>>(0);
  auto probeRefillCalls = std::make_shared<std::atomic<unsigned>>(0);
  auto targetedFaultMutations = std::make_shared<std::atomic<unsigned>>(0);
  auto v4OfferCalls = std::make_shared<std::atomic<unsigned>>(0);
  auto selectedProviderMutex = std::make_shared<std::mutex>();
  auto executedProviderByRole =
    std::make_shared<std::map<std::string, std::string>>();
  std::vector<ServiceProvider::ServiceRegistration> providerRegistrations;
  const auto expectedReferenceDataName = catalogPublished.encryptedDataName.toUri();
  const auto expectedReferenceManifestDigest = catalogPublished.manifestDigest;
  NativeProviderOfferV3Config alternateOfferConfig;
  if (alternateProvider) {
    alternateOfferConfig = offerConfig;
    if (spec231 && spec231->legacySecond) {
      auto& caps = alternateOfferConfig.capabilities;
      caps.erase(std::remove(caps.begin(), caps.end(), NATIVE_GROUP_TENSOR_MAC_V1), caps.end());
    }
    alternateOfferConfig.provider = alternateProviderName;
    if (spec231 && !selectionProvisionedRoles) alternateOfferConfig.acceptedRoles = {roleB};
    alternateOfferConfig.bootEpoch = alternateProviderName + ":" +
      environment.provider(1).getProviderBootEpoch();
  }
  const auto installProviderHandler = [&] (
    ServiceProvider& provider, const NativeProviderOfferV3Config& localOfferConfig,
    bool failFirst) {
    const auto localProviderBootId = localOfferConfig.provider + "-boot";
    const auto localProviderBootEpoch = provider.getProviderBootEpoch();
    const auto cert = environment.keyChain().getPib().getIdentity(provider.getName())
      .getDefaultKey().getDefaultCertificate();
    const auto& certificateWire = cert.wireEncode();
    const auto recipient = selectionGatedHex(
      ndn::span<const uint8_t>(certificateWire.data(), certificateWire.size()));
    auto ackHandler = [localOfferConfig, ackCalls, repositoryReferenceObserved, recipient,
       observedRequestWireSize, expectedReferenceDataName,
       expectedReferenceManifestDigest, spec196TargetedPlacement, v4OfferCalls,
       localProviderBootEpoch]
      (const RequestMessage& request) {
      ackCalls->fetch_add(1, std::memory_order_relaxed);
      const auto payload = request.getPayload();
      observedRequestWireSize->store(payload.size(), std::memory_order_relaxed);
      if (!payload.empty()) {
        const std::string requestWire(payload.begin(), payload.end());
        try {
          const auto root = nativeParseJson(requestWire);
          std::string dataName;
          std::string manifestDigest;
          if (root.contains("input_reference") && root.at("input_reference").is_object())
          {
            dataName = root.at("input_reference").value("dataName", std::string{});
            manifestDigest = root.at("input_reference").value("manifestDigest", std::string{});
          }
          if (root.value("input_transport", std::string{}) == "REPO_REF" &&
              root.value("input_payload_b64", std::string{}).empty() &&
              dataName == expectedReferenceDataName &&
              manifestDigest == expectedReferenceManifestDigest)
            repositoryReferenceObserved->store(true, std::memory_order_relaxed);
        }
        catch (...) {
          // The offer issuer below remains the authoritative request parser;
          // this is a narrow observation oracle and must not alter it.
        }
      }
      ServiceProvider::AckDecision decision;
      if (spec196TargetedPlacement && !payload.empty()) {
        try {
          const auto probe = nativeParseJson(std::string(payload.begin(), payload.end()));
          if (probe.value("schema", std::string{}) ==
                "ndnsf-di-placement-probe-request-v1") {
            decision.status = true;
            decision.message = "ready";
            return decision;
          }
        }
        catch (const std::exception&) {
          // Fall through to the regular V3 request admission below.
        }
      }
      const auto nowMs = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch()).count());
      const auto issued = issueNativeProviderOfferV3(
        std::vector<std::uint8_t>(payload.begin(), payload.end()), localOfferConfig,
        nowMs, request.isInvocationV3() && request.hasRequestCapabilities() &&
          request.getRequestCapabilities().hasField(NATIVE_TENSOR_RECIPIENT_V1)
          ? recipient : std::string{});
      if (!issued || !issued->status) {
        decision.message = issued ? issued->message : "DI_V3_REQUEST_NOT_SELECTED";
        return decision;
      }
      decision.status = true;
      decision.message = issued->message;
      decision.payload = ndn::Buffer(issued->payload.begin(), issued->payload.end());
      decision.pendingStateTtlMs = issued->pendingStateTtlMs;
      if (localOfferConfig.tensorRetentionBytes &&
          localOfferConfig.tensorRetentionBytes != NATIVE_EXACT_MEMORY_BYTES) {
        decision.providerCapabilityFields[NATIVE_PROVIDER_TENSOR_TRANSPORT_V1_FIELD] =
          nativeCanonicalJson(NativeJson{{"schema", "ndnsf-di-tensor-transport-v1"},
            {"boot_epoch", localOfferConfig.bootEpoch}, {"segment_payload_bytes",
              Spec231DiAdmissionControl::SEGMENT_BYTES}});
        if (std::find(localOfferConfig.capabilities.begin(), localOfferConfig.capabilities.end(),
                      NATIVE_DIRECTIONAL_TENSOR_V1) != localOfferConfig.capabilities.end())
          decision.providerCapabilityFields[NATIVE_PROVIDER_SEGMENT_MANIFEST_V1_FIELD] =
            NATIVE_GENERATION_SEGMENT_MANIFEST_CAPABILITY;
      }
      if (spec196TargetedPlacement) {
        NativeProviderOfferV4Config config;
        config.provider = localOfferConfig.provider;
        config.service = localOfferConfig.service;
        config.bootEpoch = localProviderBootEpoch;
        config.signerKeyId = localOfferConfig.signerKeyId;
        config.signDigest = localOfferConfig.signDigest;
        NativeProviderTelemetrySnapshot telemetry;
        telemetry.sampledAtMs = static_cast<std::int64_t>(nowMs);
        telemetry.sequence = 1;
        telemetry.capacity.workerCount = 1;
        telemetry.capacity.readyQueueCapacity = 1;
        const auto observed = issueNativeProviderOfferV4(
          std::vector<std::uint8_t>(payload.begin(), payload.end()), config,
          telemetry, nowMs);
        if (observed) {
          v4OfferCalls->fetch_add(1, std::memory_order_relaxed);
          decision.providerCapabilityFields[NATIVE_PROVIDER_OFFER_V4_FIELD] =
            observed->capabilityFieldValue;
          for (const auto& fallback : observed->fallbackCapabilityFieldValues) {
            decision.providerCapabilityFieldFallbacks.push_back({
              {NATIVE_PROVIDER_OFFER_V4_FIELD, fallback}});
          }
          decision.providerCapabilityFieldFallbacks.emplace_back();
          if (observed->pendingStateTtlMs != 0) {
            decision.pendingStateTtlMs = decision.pendingStateTtlMs == 0
              ? observed->pendingStateTtlMs
              : std::min(decision.pendingStateTtlMs,
                         observed->pendingStateTtlMs);
          }
        }
      }
      return decision;
    };
    if (spec231) {
      const size_t roleIndex = localOfferConfig.provider == providerName ? 0 : 1;
      NativeProviderHandlerConfig config;
      config.selectionProvisionedRoles = selectionProvisionedRoles;
      if (!selectionProvisionedRoles) {
        config.plan = candidate.executionPlan;
      }
      config.localProviderName = provider.getName().toUri();
      config.providerBootId = localOfferConfig.bootEpoch;
      config.onnxCpuThreads = spec231->onnxCpuThreads;
      config.exactPacketDiskBudget = spec231->retentionBudget;
      if (spec231->fault == Spec231DiFault::STALE_EXECUTION_LEASE_BOOT && roleIndex == 1)
        config.providerBootId += "-replacement";
      config.planDigest = candidate.candidateDigest;
      const auto& localRole = roleIndex == 0 ? role : roleB;
      std::map<std::string, std::pair<std::size_t, std::string>> models = {
        {localRole, {roleIndex, spec231GrantFiles->modelPath(roleIndex).string()}}};
      if (selectionProvisionedRoles)
        models.emplace(role, std::make_pair(0U, spec231GrantFiles->modelPath(0).string()));
      if ((colocated && !singleRole) || selectionProvisionedRoles) models.emplace(roleB, std::make_pair(1U,
        spec231GrantFiles->modelPath(1).string()));
      spec231ConfigureNativeProvider(config, provider, environment, *spec231, std::move(models));
      const bool holdPendingMemory = spec231->fault == Spec231DiFault::CGROUP_PENDING_MEMORY_LIMIT;
      const bool testNicBudget = spec231->fault == Spec231DiFault::PROVIDER_NIC_BUDGET;
      const bool holdExecutingMemory = spec231->useExecutionLeases &&
                                       spec231->fault == Spec231DiFault::HOLD_NEXT_INPUT;
      if (spec231->fault == Spec231DiFault::HOST_MEMORY_LEASE_LIMIT ||
          holdPendingMemory || holdExecutingMemory || testNicBudget)
        config.workerCount = 2;
      if (selectionProvisionedRoles)
        config.executionLeaseTargetService = serviceName;
      NativeServiceDefinition definition;
      if (holdExecutingMemory) {
        config.workerCount = 4;
        definition.executionDeviceSampler = std::make_shared<const NativeLeaseDeviceSampler>(
          [](std::uint64_t now) {
            return std::vector<NativeDeviceResourceObservationV3>{
              {"cuda:0", 20, 8, 0, 1, now, {}}, {"cuda:1", 20, 12, 0, 1, now, {}}};
          });
      }
      definition.serviceName = serviceName;
      if (spec231->useExecutionLeases) {
        auto hostLimit = (holdPendingMemory || holdExecutingMemory) ? 16384U : 12288U;
        if (spec231->fault == Spec231DiFault::HOST_MEMORY_LEASE_LIMIT) {
          // One CPU role fits exactly until a reservation takes one more byte.
          hostLimit = 1024U * 1024U;
        }
        definition.executionLeaseLimits = {hostLimit, 8192};
        if (holdExecutingMemory || spec231->onnxCpuThreads == 4)
          definition.executionLeaseLimits.cpuMillicores = 4000;
      }
      if (selectionProvisionedRoles) {
        ProviderResourceProbeConfig probeConfig;
        probeConfig.providerName = config.localProviderName;
        probeConfig.providerBootId = config.providerBootId;
        probeConfig.maximumAge = std::chrono::seconds(30);
        const bool nicUnavailable = roleIndex == 1 &&
          spec231->fault == Spec231DiFault::PROVIDER_NIC_UNAVAILABLE;
        if (nicUnavailable) {
          probeConfig.networkInterface = "ndnsf-absent";
          probeConfig.limits.nicBytesPerSecond = 125'000'000;
        }
        if (testNicBudget) {
          probeConfig.networkInterface = "lo";
          probeConfig.limits.nicBytesPerSecond = 1000;
          definition.executionLeaseLimits.nicBytesPerSecond = 1000;
        }
        const bool reject = roleIndex == 1 &&
          spec231->fault == Spec231DiFault::CGROUP_MEMORY_LEASE_LIMIT;
        const bool testsCpuRuntimeLimit =
          spec231->fault == Spec231DiFault::HOST_MEMORY_LEASE_LIMIT;
        auto probe = std::make_shared<LinuxProviderResourceProbe>(probeConfig,
          [reject, testsCpuRuntimeLimit, holdExecutingMemory,
           threads = spec231->onnxCpuThreads](
              const std::string& path, std::chrono::milliseconds)
              -> ResourceTextRead {
            std::string value;
            if (path == "/proc/meminfo")
              value = "MemTotal: 8192 kB\nMemAvailable: 8192 kB\n";
            else if (path == "/proc/self/status")
              value = "VmRSS: 1 kB\n";
            else if (path == "/proc/self/cgroup")
              value = "0::/job\n";
            else if (path == "/proc/self/mountinfo")
              value = "33 24 0:33 / /sys/fs/cgroup rw - cgroup2 cgroup rw\n";
            else if (path == "/sys/fs/cgroup/job/memory.max")
              value = testsCpuRuntimeLimit ? "2097152\n" : "16384\n";
            else if (path == "/sys/fs/cgroup/job/memory.current")
              value = reject ? "16384\n" : "1024\n";
            else if (path == "/sys/fs/cgroup/job/cpu.max")
              value = threads == 4 ? "400000 100000\n" :
                (holdExecutingMemory ? "300000 100000\n" : "200000 100000\n");
            else
              return {};
            return {ResourceProbeStatus::Measured, std::move(value), ""};
          });
        auto snapshot = probe->sample(std::chrono::milliseconds(250));
        if (nicUnavailable) {
          BOOST_REQUIRE(!snapshot.isMeasured());
          BOOST_CHECK_EQUAL(snapshot.errorCode, "configured-nic-unavailable");
        }
        else {
          BOOST_REQUIRE(snapshot.isMeasured());
        }
        if (!nicUnavailable)
          BOOST_CHECK_EQUAL(snapshot.effectiveCpuMillicores(),
                            spec231->onnxCpuThreads == 4 ? 4000U :
                            (holdExecutingMemory ? 3000U : 2000U));
        definition.executionResourceProbe = std::move(probe);
        if (roleIndex == 1 && spec231->fault == Spec231DiFault::STAGING_FILESYSTEM_LIMIT) {
          struct FixedResourceProbe final : ProviderResourceProbe
          {
            void start() override {}
            void stop() noexcept override {}
            ProviderResourceSnapshot sample(std::chrono::milliseconds) override { return value; }
            ProviderResourceSnapshot latest() const override { return value; }
            ProviderResourceSnapshot value;
          };
          auto fullFilesystem = std::make_shared<FixedResourceProbe>();
          snapshot.stagingAvailableBytes = 0;
          fullFilesystem->value = std::move(snapshot);
          definition.executionResourceProbe = std::move(fullFilesystem);
        }
      }
      if (roleIndex == 1 && spec231->fault == Spec231DiFault::STAGING_LEASE_LIMIT)
        definition.executionLeaseLimits.stagingBytes = 4095;
      definition.allowedRoles = {roleIndex == 0 &&
          spec231->fault != Spec231DiFault::WRONG_REGISTERED_ROLE ? role : roleB};
      if (colocated && !singleRole) {
        definition.allowedRoles = {role};
        if (spec231->fault != Spec231DiFault::WRONG_REGISTERED_ROLE)
          definition.allowedRoles.push_back(roleB);
      }
      if (selectionProvisionedRoles) definition.allowedRoles.clear();
      definition.runtimeObserver = [spec231, roleIndex, colocated](
          const NativeProviderCollaborationRuntime& value) {
        spec231->stateSnapshots[roleIndex] = value.decodeStateSnapshot;
        if (colocated) spec231->stateSnapshots[1] = value.decodeStateSnapshot;
      };
      definition.ackHandler = std::move(ackHandler);
      auto host = std::make_unique<NativeInferenceProvider>(
        std::shared_ptr<ServiceProvider>(&provider, [](ServiceProvider*) {}), registry);
      spec231Registrations.push_back(host->serve(definition, config));
      spec231Hosts.push_back(std::move(host));
      return;
    }
    auto collaborationHandler = [model, policyDigest, protectionEpoch, role,
     serviceName, localProviderBootId, localOfferConfig, collaborationCalls,
     conversationAttempts, failFirst, repositoryInput, unaryRequest, conversationRequest,
     failConversationCommit, roleB, spec196TargetedPlacement,
     expectedReferenceDataName, repositoryPlaintext, executedProviderByRole,
     selectedProviderMutex] (
      ServiceProvider::CollaborationContext& ctx, const RequestMessage& request) {
      try {
        {
          std::lock_guard<std::mutex> lock(*selectedProviderMutex);
          (*executedProviderByRole)[ctx.role()] = localOfferConfig.provider;
        }
        collaborationCalls->fetch_add(1, std::memory_order_relaxed);
        conversationAttempts->fetch_add(1, std::memory_order_relaxed);
        if (repositoryInput) {
          const auto requestPayload = request.getPayload();
          const auto requestRoot = nativeParseJson(std::string(
            requestPayload.begin(), requestPayload.end()));
          if (requestRoot.value("input_transport", std::string{}) != "REPO_REF" ||
              !requestRoot.contains("input_reference") ||
              !requestRoot.at("input_reference").is_object())
            throw std::runtime_error("R4-B6 repository reference missing at Provider");
          const auto dataName = requestRoot.at("input_reference").value(
            "dataName", std::string{});
          if (dataName != expectedReferenceDataName)
            throw std::runtime_error("R4-B6 repository reference identity changed");
          const auto fetched = ctx.fetchEncryptedLargeData(
            ndn::Name(dataName), ndn::Name(serviceName));
          if (!fetched || std::string(fetched->begin(), fetched->end()) != repositoryPlaintext)
            throw std::runtime_error("R4-B6 repository reference fetch mismatch");
        }
        if (unaryRequest) {
          if (spec196TargetedPlacement && ctx.role() != roleB)
            return;
          const std::string responseText = "native-unary-response";
          const ndn::Buffer responsePayload(
            reinterpret_cast<const uint8_t*>(responseText.data()), responseText.size());
          ctx.publishFinalResponse(responsePayload);
          return;
        }
        const auto assignment = ctx.assignment().assignmentPayload;
        const std::string assignmentWire(assignment.begin(), assignment.end());
        const auto assignmentRoot = nativeParseJson(assignmentWire);
        std::istringstream input(assignmentWire);
        NativeSelectionProjectionV3 projection;
        const auto assignmentSchema = assignmentRoot.value("schema", std::string{});
        if (assignmentSchema == "ndnsf-di-selection-invocation-v1" ||
            assignmentSchema == "ndnsf-di-selection-invocation-v2" ||
            assignmentSchema == "ndnsf-di-selection-invocation-v3") {
          const auto& source = assignmentRoot.at("fixed_role_source");
          const auto dataName = source.at("data_name").get<std::string>();
          const auto digest = source.at("plaintext_digest").get<std::string>();
          const auto size = source.at("plaintext_size").get<std::uint64_t>();
          const auto fixedBytes = ctx.fetchEncryptedLargeData(
            ndn::Name(dataName), ndn::Name(serviceName));
          if (!fixedBytes || fixedBytes->size() != size ||
              nativePlanningDigest(fixedBytes->data(), fixedBytes->size()) != digest) {
            throw std::runtime_error("R4-B6 fixed role source fetch or digest mismatch");
          }
          std::istringstream fixedInput(std::string(fixedBytes->begin(), fixedBytes->end()));
          const auto fixedOwner = nativeFixedRoleAssignmentV1FromJson(fixedInput);
          projection = nativeSelectionInvocationV1FromJson(input, role, *fixedOwner);
        }
        else {
          projection = nativeSelectionProjectionV3FromJson(input, role);
        }
        if (!ctx.isStreamed()) {
          throw std::runtime_error("R4-B6 stream projection missing");
        }
        if (conversationRequest && !projection.conversationTurnBinding) {
          throw std::runtime_error("R4-B6 conversation projection missing");
        }
        if (failFirst && projection.attempt == 1) {
          if (!ctx.failStream(StreamedInvocationErrorCode::ProviderFailure,
                              "R4-B6 injected provider failure before first event")) {
            throw std::runtime_error("R4-B6 replacement failure injection rejected");
          }
          return;
        }
        const auto publishToken = [&ctx, &projection] (std::int64_t token,
                                                        std::uint64_t epoch,
                                                        const std::string& prefix,
                                                        const std::string& delta,
                                                        const std::string& hint) {
          const auto wire = nativeCanonicalJson(NativeJson{
            {"schema", "GenerationTokenEventV1"}, {"tokenId", token},
            {"tokenEpoch", epoch}, {"acceptedPrefixDigest", nativePlanningDigest(prefix)},
            {"textDelta", delta}, {"finishHint", hint},
            {"generationId", projection.generationContract.generationId},
            {"samplingDigest", projection.generationContract.samplingDigest}});
          if (!ctx.publishStreamEvent(ndn::Buffer(wire.begin(), wire.end()))) {
            throw std::runtime_error("R4-B6 stream event publication failed");
          }
        };
        if (!conversationRequest) {
          publishToken(1, 1, "1", "a", "NONE");
          publishToken(2, 2, "1,2", "b", "EOS");
          const auto final = nativeCanonicalJson(NativeJson{
            {"schema", "NDNSF-DI-FINAL-V1"}, {"tokenIds", NativeJson::array({1, 2})},
            {"text", "ab"}, {"finishHint", "EOS"}, {"finishReason", "eos"},
            {"generationId", projection.generationContract.generationId}});
          if (!ctx.finishStream(ndn::Buffer(final.begin(), final.end()),
                                StreamFinishReason::ApplicationComplete)) {
            throw std::runtime_error("R4-B6 stream-only final publication failed");
          }
          return;
        }
        const auto binding = *projection.conversationTurnBinding;
        ctx.subscribe("ndnsf-di-conversation-state-v1",
                      ndn::Name("/ndnsf-di/conversation/control"),
                      [] (const ServiceProvider::CollaborationData&) {});
        const bool append = binding.parentContextEpoch != 0;
        const std::vector<std::int64_t> fullTokens = append
          // The continuation carries the reconstructed context [1,2,3];
          // the streamed delta contributes token 3 as the next generated
          // token, so the coordinator's completed prefix is [1,2,3,3].
          ? std::vector<std::int64_t>{1, 2, 3, 3}
          : std::vector<std::int64_t>{1, 2};
        if (append) {
          publishToken(3, 1, "3", "c", "EOS");
        }
        else {
          publishToken(1, 1, "1", "a", "NONE");
          publishToken(2, 2, "1,2", "b", "EOS");
        }
        const auto text = append ? std::string("c") : std::string("ab");
        const auto deltaTokens = append ? std::vector<std::int64_t>{3} :
          std::vector<std::int64_t>{1, 2};
        const auto final = nativeCanonicalJson(NativeJson{
          {"schema", "NDNSF-DI-FINAL-V1"}, {"tokenIds", deltaTokens},
          {"text", text}, {"finishHint", "EOS"}, {"finishReason", "eos"},
          {"generationId", projection.generationContract.generationId}});
        ProviderConversationStateReceiptV1 receipt;
        receipt.conversationId = binding.conversationId;
        receipt.parentContextEpoch = binding.parentContextEpoch;
        receipt.successorContextEpoch = binding.successorContextEpoch;
        receipt.originRequestId = ctx.sessionId();
        receipt.originGenerationId = projection.generationContract.generationId;
        receipt.serviceName = binding.serviceName;
        receipt.requesterIdentity = ctx.requesterName().toUri();
        receipt.securityDomainDigest = policyDigest;
        receipt.modelDigest = model.intentDigest();
        receipt.graphSemanticDigest = model.semanticsDigest;
        receipt.adapterDigest = model.adapter.descriptorDigest();
        receipt.roleName = role;
        receipt.roleSplitDigest = projection.selectedRoleContract().recipeDigest;
        receipt.layoutDigest = projection.selectedRoleContract().artifactProfileDigest;
        receipt.planRoleMapDigest = binding.planRoleMapDigest;
        receipt.providerIdentity = ctx.localProvider().toUri();
        receipt.providerBootId = localProviderBootId;
        receipt.cacheEpoch = append ? 2 : 1;
        receipt.prefixDigest = nativeConversationPrefixDigest(fullTokens);
        receipt.prefixTokenCount = static_cast<std::uint32_t>(fullTokens.size());
        receipt.positionDigest = nativePlanningDigest("r4-b6-position");
        receipt.stateSchemaDigest = nativePlanningDigest("r4-b6-state-schema");
        receipt.stateComponentDigests = {nativePlanningDigest("r4-b6-state")};
        receipt.expiresAtMs = binding.retentionDeadlineMs;
        receipt.validate();
        const auto receiptJson = receipt.toJson();
        ctx.publish("ndnsf-di-conversation-state-v1",
                    ndn::Name("/ndnsf-di/conversation/receipt").append(ndn::Name(role)),
                    ndn::Buffer(receiptJson.begin(), receiptJson.end()));

        const auto controlTopic = ndn::Name("/ndnsf-di/conversation/control");
        const auto commitTopic = ndn::Name("/ndnsf-di/conversation/commit");
        // A failed test must not leave the collaboration worker waiting
        // forever for a control message after the requester has aborted.
        std::size_t controlsRead = 0;
        for (int rounds = 0; rounds < 30; ++rounds) {
          const auto controls = ctx.waitFor("ndnsf-di-conversation-state-v1",
                                             controlTopic, controlsRead + 1, 1000);
          for (; controlsRead < controls.size(); ++controlsRead) {
            const auto& controlData = controls[controlsRead];
            if (controlData.producer != ctx.requesterName() ||
                controlData.producerRole != "user-control-v1") {
              continue;
            }
            const auto control = nativeParseJson(std::string(
              controlData.payload.begin(), controlData.payload.end()));
            if (control.value("conversationId", std::string{}) != binding.conversationId ||
                control.value("successorContextEpoch", std::uint64_t{0}) != binding.successorContextEpoch ||
                control.value("roleName", std::string{}) != role) {
              continue;
            }
            const auto action = control.value("action", std::string{});
            if (action == "ROLLBACK") return;
            if (action == "FINALIZE") {
              // Core retires the role's collaboration input when End is sent.
              // Keep that input live through the authenticated commit exchange.
              if (!ctx.finishStream(ndn::Buffer(final.begin(), final.end()),
                                    StreamFinishReason::ApplicationComplete)) {
                throw std::runtime_error("R4-B6 stream final publication failed");
              }
              return;
            }
            if (action != "COMMIT") continue;
            const auto ack = nativeCanonicalJson(NativeJson{
              {"schema", "ndnsf-di-provider-conversation-commit-ack-v1"},
              {"requestId", ctx.sessionId()}, {"attemptEpoch", projection.attempt},
              {"generationId", projection.generationContract.generationId},
              {"planDigest", projection.planDigest}, {"conversationId", binding.conversationId},
              {"parentContextEpoch", binding.parentContextEpoch},
              {"successorContextEpoch", binding.successorContextEpoch},
              {"serviceName", binding.serviceName}, {"planRoleMapDigest", binding.planRoleMapDigest},
              {"roleName", role}, {"receiptDigest", receipt.computedDigest()},
              {"checkpointDigest", control.value("checkpointDigest", std::string{})},
              {"providerIdentity", ctx.localProvider().toUri()},
              {"providerBootId", localProviderBootId}, {"cacheEpoch", receipt.cacheEpoch},
              {"committed", !failConversationCommit}});
            ctx.publish("ndnsf-di-conversation-state-v1", commitTopic,
                        ndn::Buffer(ack.begin(), ack.end()));
          }
        }
        throw std::runtime_error("R4-B6 conversation control timeout");
      }
      catch (const std::exception& error) {
        ctx.fail(std::string("R4-B6 handler failure: ") + error.what());
      }
    };
    if (spec196TargetedPlacement) {
      auto measurementHandler = makeNativePlacementMeasurementTargetedHandler(provider);
      ServiceProvider::AsyncTargetedRequestHandler targetedHandler =
        [measurementHandler = std::move(measurementHandler), targetedHandlerCalls,
         targetedFaultMutations, spec196RejectProbeResponse, spec196ProbeResponseFault,
         cachedProbeCalls, probeGrantCalls, probeMeasureCalls,
         cacheFaultMutations, spec199CacheFault, probeRefillCalls]
        (const ndn::Name& requester, const ndn::Name& providerName,
         const ndn::Name& requestedService, const ndn::Name& requestId,
         const RequestMessage& request,
         ServiceProvider::AsyncTargetedCompletion complete) mutable {
          targetedHandlerCalls->fetch_add(1, std::memory_order_relaxed);
          bool isMeasureRequest = false;
          bool isCacheRequest = false;
          if (request.getPayload().empty() &&
              request.getTokens().count("targeted.refill") &&
              request.getTokens().at("targeted.refill") == "1")
            ++*probeRefillCalls;
          try {
            const auto payload = request.getPayload();
            const auto probe = nativeParseJson(std::string(payload.begin(), payload.end()));
            BOOST_TEST_MESSAGE("SPEC199_TARGETED_HANDLER schema=" << probe.value("schema", std::string{})
              << " action=" << probe.value("action", std::string{})
              << " target=" << providerName.toUri());
            isMeasureRequest = probe.value("schema", std::string{}) ==
                  "ndnsf-di-placement-probe-request-v1" &&
                probe.value("action", std::string{}) == "measure";
            isCacheRequest = probe.value("action", std::string{}) == "cache";
            if (isCacheRequest) ++*cachedProbeCalls;
            if (isMeasureRequest) ++*probeMeasureCalls;
            if (probe.value("action", std::string{}) == "authorize") ++*probeGrantCalls;
          }
          catch (const std::exception&) {
            // Malformed fixture input follows the production handler below.
            BOOST_TEST_MESSAGE("SPEC199_TARGETED_HANDLER unparsed target=" << providerName.toUri()
              << " payloadBytes=" << request.getPayload().size());
          }
          if (spec196RejectProbeResponse) {
            if (isMeasureRequest) {
              ResponseMessage unavailable;
              unavailable.setStatus(false);
              unavailable.setErrorInfo("Spec196 fixture rejected measurement");
              complete(std::move(unavailable));
              return;
            }
          }
          auto mutateCompletion = [complete = std::move(complete), isMeasureRequest, isCacheRequest,
                                   spec196ProbeResponseFault, targetedFaultMutations,
                                   spec199CacheFault, cacheFaultMutations]
            (ResponseMessage response) mutable {
              if (isMeasureRequest && response.getStatus() &&
                  spec196ProbeResponseFault != Spec196ProbeResponseFault::None) {
                try {
                  if (rewriteSpec196ProbeResponse(response, spec196ProbeResponseFault))
                    targetedFaultMutations->fetch_add(1, std::memory_order_relaxed);
                }
                catch (const std::exception&) {
                  // The assertion after the request reports a fault not injected.
                }
              }
              if (isCacheRequest && response.getStatus() &&
                  spec199CacheFault != Spec196ProbeResponseFault::None &&
                  rewriteSpec196ProbeResponse(response, spec199CacheFault))
                ++*cacheFaultMutations;
              complete(std::move(response));
            };
          measurementHandler(requester, providerName, requestedService, requestId,
                             request, std::move(mutateCompletion));
        };
      providerRegistrations.push_back(provider.addScopedCollaborationHandler(
        ndn::Name(serviceName), {}, ackHandler,
        ServiceProvider::AsyncAckStrategyHandler{}, collaborationHandler));
      providerRegistrations.push_back(provider.addScopedTargetedService(
        ndn::Name(NETWORK_PROBE_SERVICE), std::move(targetedHandler)));
    }
    else {
      provider.addCollaborationHandler(ndn::Name(serviceName), ackHandler,
                                       collaborationHandler);
    }
  };
  installProviderHandler(environment.provider(), offerConfig,
                         exerciseReplacement);
  if (alternateProvider)
    installProviderHandler(environment.provider(1), alternateOfferConfig, false);

  std::atomic<unsigned> cachePeerInterests{0};
  auto cachePeerConnection = environment.providerFace(0).onSendInterest.connect(
    [&](const ndn::Interest& interest) {
      const auto name = interest.getName().toUri();
      if (name.find("/NDNSF/PEER-PROBE/") != std::string::npos ||
          name.find("/NDNSF/PEER-PROBE-READY/") != std::string::npos)
        ++cachePeerInterests;
    });
  if (spec199CacheHit)
    ServiceProviderTestAccess::seedCachedRtt(environment.provider(0), environment.provider(1));

  if (spec196TargetedPlacement) {
    environment.user().setUseTokens(true);
    for (std::size_t index = 0; index < environment.providerCount(); ++index)
      environment.provider(index).setUseTokens(true);
  }

  if (!environment.user().getControllerVersion(environment.profile().serviceName))
    installSignedFixtureStatus(environment);
  environment.enableProductionIngressForTest();
  for (std::size_t index = 0; index < environment.providerCount(); ++index) {
    auto& provider = environment.provider(index);
    if (spec231) continue;
    provider.markHybridResponseKeyWrappedForTest(serviceName);
    const auto ackKey = provider.prepareHybridSendKeyForTest(serviceName, "ACK");
    const auto responseKey = provider.prepareHybridSendKeyForTest(serviceName, "RESPONSE");
    environment.user().cacheHybridReceiveKeyForTest(
      ackKey.keyId, ackKey.epochId, ackKey.key);
    environment.user().cacheHybridReceiveKeyForTest(
      responseKey.keyId, responseKey.epochId, responseKey.key);
  }
  if (!spec231) {
  const auto selectionKey = environment.user().prepareHybridSendKeyForTest(
    serviceName, "SELECTION");
  for (std::size_t index = 0; index < environment.providerCount(); ++index)
    environment.provider(index).cacheHybridReceiveKeyForTest(
      selectionKey.keyId, selectionKey.epochId, selectionKey.key);
  }

  NativeRequestRuntime runtime;
  if (configuredCatalog) {
    const NativeJson runtimeConfiguration{
      {"schema", "ndnsf-di-native-request-runtime-v1"},
      {"contract", {{"service_name", serviceName}, {"task_name", "task"},
        {"adapter_name", model.adapterId},
        {"adapter_descriptor_digest", model.adapter.descriptorDigest()},
        {"adapter_composition_digest", nativePlanningDigest("qwen-native-config-composition")},
        {"task_descriptor_digest", nativePlanningDigest("qwen-native-config-task")},
        {"generation_mode", "TOKEN_STREAMING"}, {"tokenizer_digest", tokenizerDigest}}},
      {"requester_identity", requesterName}, {"protection_epoch", protectionEpoch},
      {"input_layout_digest", nativePlanningDigest("qwen-native-config-input-layout")},
      {"security", {{"policy_digest", policyDigest}, {"require_protected_artifacts", true}}},
      {"budget", {{"max_candidates", 1}, {"max_policy_ms", 1000}, {"max_reentries", 1}}},
      {"state_mapping", {{"inputs", configuredCatalog->stateMapping.inputs},
                          {"outputs", configuredCatalog->stateMapping.outputs}}},
      {"no_progress_ms", 5000}, {"max_segments", 64}};
    runtime = nativeRequestRuntimeFromJson(nativeCanonicalJson(runtimeConfiguration),
                                           *configuredCatalog, grants);
  }
  else {
    runtime.contract = {serviceName, "task", model.adapterId,
      model.adapter.descriptorDigest(), nativePlanningDigest("r4-b6-composition"),
      nativePlanningDigest("r4-b6-task"),
      unaryRequest ? "TOKEN_DIAGNOSTIC" : spec231 ? "TOKEN_FINAL" : "TOKEN_STREAMING",
      unaryRequest ? std::string{} : tokenizerDigest};
    runtime.requesterIdentity = requesterName;
    runtime.protectionEpoch = protectionEpoch;
    runtime.inputLayoutDigest = nativePlanningDigest("r4-b6-input-layout");
    runtime.security = {policyDigest, true};
    runtime.budget = {1, 1000, 1};
    runtime.grants = grants;
    runtime.noProgressMs = 5000;
    runtime.maxSegments = 64;
    if (spec196TargetedPlacement) {
      auto planningCache = std::make_shared<NativePreparedPlanningCache>();
      planningCache->splitter = candidate.splitter;
      planningCache->candidates.push_back({candidate,
        {preparedRole, preparedRoleB}});
      runtime.planningCache = std::move(planningCache);
    }
  }

  if (spec231) {
    runtime.stateMapping.inputs = {
      {role, {{"attention_kv_in", {"attention_kv_in"}},
              {"recurrent_state_in", {"recurrent_state_in"}},
              {"convolution_state_in", {"convolution_state_in"}}}},
      {roleB, {{"attention_kv_in", {"attention_kv_in"}},
               {"recurrent_state_in", {"recurrent_state_in"}},
               {"convolution_state_in", {"convolution_state_in"}}}}};
    runtime.stateMapping.outputs = {
      {role, {{"attention_kv_out", {"attention_kv_out"}},
              {"recurrent_state_out", {"recurrent_state_out"}},
              {"convolution_state_out", {"convolution_state_out"}}}},
      {roleB, {{"attention_kv_out", {"attention_kv_out"}},
               {"recurrent_state_out", {"recurrent_state_out"}},
               {"convolution_state_out", {"convolution_state_out"}}}}};
    if (singleRole) {
      runtime.stateMapping.inputs.erase(roleB);
      runtime.stateMapping.outputs.erase(roleB);
    }
  }
  NativeModelRef modelRef;
  static_cast<NativeModelDescriptor&>(modelRef) = model;
  NativeApplicationInput application;
  application.taskName = "task";
  application.inputSchemaDigest = model.adapter.inputSchemaDigest;
  application.optionsSchemaDigest = model.adapter.optionsSchemaDigest;
  if (repositoryInput) {
    application.transportMode = NativeInputTransportMode::RepositoryReference;
    application.repositoryReference = repositoryReference;
  }
  else {
    if (spec231) {
      const auto input = makeSpec175TinyRequestPayload();
      application.payload.assign(input.begin(), input.end());
    }
    else application.payload = {1, 2, 3};
  }
  const auto generationOptions = nativeCanonicalJson(NativeJson{
    {"useCache", true}, {"outputMode", spec231 ? "FULL" : "TOKEN_STREAMING"}, {"maxNewTokens", 2},
    {"eosTokenIds", NativeJson::array({spec231 && spec231->earlyEos ? 4 : 2})},
    {"tokenizerDigest", tokenizerDigest}, {"tokenInputName", "input_ids"},
    {"stateInputNames", NativeJson::array({"attention_kv_in", "recurrent_state_in", "convolution_state_in"})},
    {"stateOutputNames", NativeJson::array({"attention_kv_out", "recurrent_state_out", "convolution_state_out"})},
    {"greedy", true}});
  application.options.assign(generationOptions.begin(), generationOptions.end());
  NativeRequestOptions options;
  options.taskName = "task";
  if (spec231) options.workStatistics = std::make_shared<NativeWorkStatistics>();
  options.timeoutMs = 20000;
  options.ackTimeoutMs = 3000;
  if (exerciseReplacement)
    options.workStatistics = std::make_shared<NativeWorkStatistics>();
  if (spec196TargetedPlacement) {
    options.providerNames = {ndn::Name(providerName), ndn::Name(alternateProviderName)};
    std::sort(options.providerNames.begin(), options.providerNames.end());
  }
  if (spec231) {
    options.generation = nativeGenerationFromOptions(application.options, std::string(32, '1'));
  }
  else if (!unaryRequest) {
    options.stream = StreamRequestOptions{};
    options.stream->generationId.fill(0x11);
    options.stream->maxEvents = 8;
    options.stream->interestWindow = 4;
    options.stream->retentionMs = 5000;
    options.stream->allowReplacement = exerciseReplacement;
    options.stream->maxReplacements = exerciseReplacement ? 1 : 0;
    options.generation = nativeGenerationFromOptions(application.options,
                                                       std::string(32, '1'));
    if (conversationRequest) {
      const auto retentionDeadlineMs = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch()).count()) + 60000;
      options.conversation = NativeConversationContinuation{
        "r4-b6-conversation-001", 0, serviceName,
        dynamicConversationPlacement ? std::string{} : roleMapDigest, {}, {},
        retentionDeadlineMs, "FULL_CONTEXT", {}, std::string(32, '1'), {},
        dynamicConversationPlacement ? std::vector<std::string>{}
          : (spec231 ? std::vector<std::string>{role, roleB} : std::vector<std::string>{role})};
    }
  }

  NativeConversationConfig conversationConfig;
  conversationConfig.authenticationKeys = {std::vector<std::uint8_t>(32, 0x5a)};
  conversationConfig.requesterIdentity = requesterName;
  conversationConfig.serviceName = serviceName;
  conversationConfig.securityDomainDigest = policyDigest;
  if (exerciseFinalizeRace) {
    conversationConfig.afterDurableCommit = [finalizeEntered, finalizeRelease] {
      finalizeEntered->store(true, std::memory_order_release);
      while (!finalizeRelease->load(std::memory_order_acquire))
        std::this_thread::yield();
    };
  }
  auto conversations = std::make_shared<NativeConversationCoordinator>(
    std::move(conversationConfig));
  const std::shared_ptr<const NativeAdapterRegistry> requestRegistry =
    configuredRegistry ? configuredRegistry : registry;
  NativeInferenceClient client(user, requestRegistry, runtime, conversations,
                               preparation, admission);
  class R4B6Splitter final : public CooperativeModelSplitStrategy {
  public:
    explicit R4B6Splitter(NativeSplitCandidate value) : m_value(std::move(value)) {}
    NativeStrategyIdentity identity() const override { return m_value.splitter; }
    std::vector<NativeSplitCandidate> enumerate(const NativeModelDescriptor&, const NativeGraphSnapshot&,
                                                const NativeCandidateBudget&,
                                                const ExtensionControl& control) const override
    {
      control.requireActive();
      return {m_value};
    }
  private:
    NativeSplitCandidate m_value;
  };
  std::shared_ptr<const CooperativeModelSplitStrategy> splitter = configuredSplitter ?
    configuredSplitter : std::make_shared<R4B6Splitter>(candidate);
  auto probeTrace = spec196TargetedPlacement
    ? std::make_shared<Spec196ProbePlacementTrace>() : nullptr;
  std::shared_ptr<const CooperativePlacementStrategy> placement;
  if (spec196TargetedPlacement) {
    const bool requestGoodput =
      spec196ProbeResponseFault == Spec196ProbeResponseFault::DuplicateDataName ||
      spec196ProbeResponseFault == Spec196ProbeResponseFault::PartialGoodputTrain;
    placement = std::make_shared<Spec196ProbeFeedbackPlacement>(probeTrace, requestGoodput);
  }
  else
    placement = std::make_shared<NativePreSplitFirstPlacement>();
  Spec231DiScopeExit cleanup{spec231 ? std::function<void()>([&] {
    client.close();
    for (auto& host : spec231Hosts) host->stop();
    // Stop admission before unblocking workers. The missing-input operator
    // discards its held output; registration close alone is not our oracle.
    spec231->release.store(true);
    spec231->releaseRestart.store(true);
    auto drain = std::async(std::launch::async, [&] {
      bool ok = client.drain(10000ms);
      for (auto& host : spec231Hosts) ok = host->drain(10000ms) && ok;
      return ok;
    });
    const auto deadline = std::chrono::steady_clock::now() + 35s;
    while (drain.wait_for(0ms) != std::future_status::ready &&
           std::chrono::steady_clock::now() < deadline)
      environment.pumpUntilWithAttributeAuthority([&] { return drain.wait_for(0ms) == std::future_status::ready; });
    if (drain.wait_for(0ms) != std::future_status::ready || !drain.get()) std::terminate();
    for (size_t i = 0; i < 2; ++i) {
      if (spec231->stateSnapshots[i])
        spec231->drainedStateCommits[i] = spec231->stateSnapshots[i]().commits;
      // Snapshot closures retain the real handler Runtime. Release them while
      // Core faces and the host are still alive, before host/environment exit.
      spec231->stateSnapshots[i] = {};
    }
    spec231Registrations.clear();
    spec231Hosts.clear();
    spec231->drained = true;
  }) : std::function<void()>()};
  const auto sendLease = [&](const LeaseOperationRequest& request) {
    auto response = std::make_shared<std::optional<LeaseOperationResponse>>();
    auto timedOut = std::make_shared<bool>(false);
    const auto wire = encodeLeaseOperationRequest(request);
    RequestMessage message;
    ndn::Buffer payload(wire.begin(), wire.end());
    message.setPayload(payload, payload.size());
    RequestCapabilities capabilities;
    capabilities.setField("RequestScopedConfidentialityV1", "required");
    message.setRequestCapabilities(std::move(capabilities));
    const auto sent = environment.user().RequestServiceTargeted(
      ndn::Name(alternateProviderName), ndn::Name(EXECUTION_LEASE_SERVICE_NAME),
      std::move(message), 5000, [timedOut](const ndn::Name&) { *timedOut = true; },
      [response](const ResponseMessage& result) {
        const auto bytes = result.getPayload();
        *response = decodeLeaseOperationResponse(std::string(bytes.begin(), bytes.end()));
      });
    BOOST_REQUIRE(!sent.empty());
    environment.pumpUntilWithAttributeAuthority([&] { return response->has_value() || *timedOut; });
    BOOST_REQUIRE(response->has_value());
    return response->value();
  };
  const auto makeMemoryReservation = [&](std::string key, NativeLeaseResourceCharge charge) {
    LeaseOperationRequest request;
    request.requestId = "/spec236/" + key;
    request.targetServiceName = serviceName;
    request.planDigest = nativePlanningDigest(key);
    request.idempotencyKey = key + "-prepare";
    request.providerEpoch = alternateOfferConfig.bootEpoch;
    request.resourceBindingSchema = NATIVE_EXECUTION_RESOURCE_SCHEMA;
    request.roles = {"held-role"};
    request.expiresAtMs = static_cast<std::uint64_t>(std::chrono::duration_cast<
      std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count()) +
      30000;
    const auto binding = nativeExecutionLeaseProof(requesterName, alternateProviderName, serviceName,
      request.requestId, request.planDigest, request.providerEpoch, request.roles);
    const auto wire = NativeLeaseResourceProof{binding, {{"held-role", std::move(charge)}}}.encode();
    request.resourceBindingProof = ndn::Buffer(wire.begin(), wire.end());
    return request;
  };
  std::optional<LeaseOperationRequest> heldReservation;
  std::optional<LeaseOperationRequest> competingReservation;
  const bool commitHeldReservation = spec231 &&
    spec231->fault == Spec231DiFault::CGROUP_PENDING_MEMORY_LIMIT;
  if (spec231 && (spec231->fault == Spec231DiFault::HOST_MEMORY_LEASE_LIMIT ||
                  commitHeldReservation)) {
    auto& request = heldReservation.emplace(makeMemoryReservation(
      "held-memory-reservation", {commitHeldReservation ? 4096U : 1U, 0, {}}));
    const auto prepared = sendLease(request);
    BOOST_REQUIRE_MESSAGE(prepared.status, prepared.reasonCode);
    request.leaseId = prepared.leaseId;
    if (commitHeldReservation) {
      request.operation = LeaseOperation::Commit;
      request.idempotencyKey = "spec236-held-memory-commit";
      const auto committed = sendLease(request);
      BOOST_REQUIRE_MESSAGE(committed.status, committed.reasonCode);
    }
  }
  if (spec231 && spec231->fault == Spec231DiFault::PROVIDER_NIC_BUDGET) {
    auto held = makeMemoryReservation("held-nic-reservation", {1, 0, {}, 0, 600});
    const auto prepared = sendLease(held);
    BOOST_REQUIRE_MESSAGE(prepared.status, prepared.reasonCode);
    held.leaseId = prepared.leaseId;
    auto additional = makeMemoryReservation("additional-nic-reservation", {1, 0, {}, 0, 401});
    const auto refused = sendLease(additional);
    BOOST_CHECK(!refused.status);
    BOOST_CHECK_EQUAL(refused.reasonCode, "LEASE_CAPACITY_REJECTED");
    held.operation = LeaseOperation::Abort;
    held.idempotencyKey += "-abort";
    BOOST_REQUIRE(sendLease(held).status);
    additional.idempotencyKey += "-retry";
    const auto retried = sendLease(additional);
    BOOST_REQUIRE_MESSAGE(retried.status, retried.reasonCode);
    additional.leaseId = retried.leaseId;
    additional.operation = LeaseOperation::Abort;
    additional.idempotencyKey += "-abort";
    BOOST_REQUIRE(sendLease(additional).status);
    const auto counters = spec231Registrations[1].executionLeaseCounters();
    BOOST_REQUIRE(counters);
    BOOST_CHECK_EQUAL(counters->activePrepared, 0U);
  }
  auto first = client.requestCooperative(modelRef, application,
                              splitter, placement, options);
  if (spec231) {
    auto callbacks = std::make_shared<std::atomic<unsigned>>(0);
    auto subscription = first.onCompletion([callbacks](auto, auto) { ++*callbacks; });
    const auto pending = first.progress();
    BOOST_CHECK(!pending.completed);
    BOOST_REQUIRE(pending.total);
    BOOST_CHECK_EQUAL(*pending.total, 2U);
    const auto await = [&](const std::function<bool()>& ready,
                           const char* boundary = "native-progression") {
      const auto deadline = std::chrono::steady_clock::now() + 30s;
      const auto done = [&] { return ready() || std::chrono::steady_clock::now() >= deadline; };
      while (!done()) environment.pumpUntilWithAttributeAuthority(done);
      const auto receipt = first.diagnostics();
      BOOST_REQUIRE_MESSAGE(ready(), "Spec231 native client barrier deadline; boundary=" << boundary
        << " status=" << static_cast<int>(first.status())
        << " fenced=" << receipt.cancellationFencedRoles
        << " executionDrained=" << receipt.cancellationDrainedRoles
        << " unconfirmed=" << receipt.cancellationUnconfirmed
        << " release=" << spec231->release.load()
        << " grants=" << spec231->grantsFetched.load()
        << " held=" << spec231->held.load() << " currentInterest="
        << spec231->currentManifestRequested);
    };
    const bool cancellationCase = spec231->fault == Spec231DiFault::CANCEL_INITIAL_INPUT ||
      spec231->fault == Spec231DiFault::CANCEL_NEXT_INPUT ||
      spec231->fault == Spec231DiFault::RESTART_AFTER_CANCEL;
    if (colocated && cancellationCase) {
      await([&] { return spec231->held.load() || first.status() != NativeRequestStatus::Pending; },
            "local-producer-held");
      BOOST_REQUIRE_MESSAGE(spec231->held.load(), "local producer never entered the real ORT path");
      BOOST_REQUIRE_EQUAL(spec231->completed[0][0].load(), 1U);
      BOOST_CHECK_EQUAL(spec231->entered[1][0].load(), 0U);
      first.cancel();
      BOOST_REQUIRE(first.status() == NativeRequestStatus::Cancelled);
      await([&] { return first.diagnostics().cancellationFencedRoles == 2; }, "local-cancel-fence");
      spec231->release.store(true);
      await([&] {
        const auto receipt = first.diagnostics();
        return receipt.cancellationDrainedRoles == 2 && !receipt.cancellationUnconfirmed;
      }, "local-cancel-drain");
    }
    else if (spec231->holdsNextInput()) {
      const bool initial = spec231->fault == Spec231DiFault::CANCEL_INITIAL_INPUT;
      await([&] { return (spec231->held.load() &&
                         (initial ? spec231->initialManifestRequested :
                                    spec231->currentManifestRequested)) ||
                         first.status() != NativeRequestStatus::Pending; });
      if (!spec231->held.load() && first.status() != NativeRequestStatus::Pending) {
        try {
          (void)first.result(0ms);
        }
        catch (const NativeDiError& error) {
          BOOST_TEST_MESSAGE("SPEC231_PRE_HOLD_FAILURE code=" << error.code()
            << " domain=" << error.domain() << " boundary=" << error.boundary()
            << " message=" << error.what());
        }
      }
      BOOST_REQUIRE_MESSAGE(spec231->held.load(), "upstream actual ORT output was never held");
      BOOST_REQUIRE(initial ? spec231->initialManifestRequested : spec231->currentManifestRequested);
      BOOST_REQUIRE_EQUAL(spec231->completed[1][0].load(), initial ? 0U : 1U);
      BOOST_CHECK_EQUAL(spec231->entered[1][1].load(), 0U);
      BOOST_CHECK_EQUAL(spec231->completed[1][1].load(), 0U);
      BOOST_CHECK_EQUAL(spec231->nextManifestsPublished, 0U);
      if (spec231->closeScopedHosts) {
        // These are local owner stop calls, not a new remote conversation
        // cancellation protocol. One actual ORT output is still held while
        // the sibling waits for its current, exact upstream object.
        BOOST_REQUIRE(first.status() == NativeRequestStatus::Pending);
        BOOST_REQUIRE_EQUAL(spec231Hosts.size(), 2U);
        for (auto& host : spec231Hosts) { host->stop(); }
        // Only the explicitly held producer must remain busy. The waiting
        // consumer may correctly cancel and drain immediately after stop.
        BOOST_CHECK(!spec231Hosts.front()->drain(0ms));
        spec231->release.store(true);
        auto drained = std::async(std::launch::async, [&] {
          bool ok = true;
          for (auto& host : spec231Hosts) { ok = host->drain(3000ms) && ok; }
          return ok;
        });
        await([&] { return drained.wait_for(0ms) == std::future_status::ready; },
              "scoped-host-drain");
        BOOST_REQUIRE(drained.get());
        spec231->scopedHostsDrained = true;
        BOOST_CHECK_EQUAL(spec231->entered[1][0].load(), 0U);
        BOOST_CHECK_EQUAL(spec231->entered[1][1].load(), 0U);
        BOOST_CHECK_EQUAL(spec231->nextManifestsPublished, 0U);
        if (first.status() == NativeRequestStatus::Pending) { first.cancel(); }
        BOOST_CHECK(first.status() != NativeRequestStatus::Succeeded);
        std::cout << "SPEC231_DI_SCOPED_HOST_DRAIN roles=2 pendingInputCancelled=1"
                     " targetedOnly=0 remoteCancellationProof=not-claimed\n";
        return;
      }
      if (cancellationCase) {
        BOOST_REQUIRE(first.status() == NativeRequestStatus::Pending);
        first.cancel();
        BOOST_REQUIRE(first.status() == NativeRequestStatus::Cancelled);
        BOOST_REQUIRE(first.diagnostics().cancellationRequested);
        BOOST_REQUIRE_EQUAL(first.diagnostics().cancellationExpectedRoles, 2U);
        // Both actual native handlers remain live: one holds ORT output and
        // the other waits for that exact current input. ACK is not drain.
        await([&] { return first.diagnostics().cancellationFencedRoles == 2; }, "cancel-fence");
        BOOST_CHECK_LT(first.diagnostics().cancellationDrainedRoles, 2U);
        for (size_t i = 0; i < 2; ++i) {
          BOOST_REQUIRE(spec231->stateSnapshots[i]);
          spec231->fencedStateCommits[i] = spec231->stateSnapshots[i]().commits;
          BOOST_CHECK_LE(spec231->fencedStateCommits[i], 1U);
          if (initial) BOOST_CHECK_EQUAL(spec231->fencedStateCommits[i], 0U);
        }
        BOOST_CHECK_EQUAL(spec231->entered[1][1].load(), 0U);
        BOOST_CHECK_EQUAL(spec231->nextManifestsPublished, 0U);
        spec231->release.store(true);
        await([&] { const auto receipt = first.diagnostics();
          return receipt.cancellationDrainedRoles == 2 && !receipt.cancellationUnconfirmed;
        }, "execution-drain");
        BOOST_CHECK(first.status() == NativeRequestStatus::Cancelled);
        BOOST_CHECK_EQUAL(spec231->entered[1][1].load(), 0U);
        BOOST_CHECK_EQUAL(spec231->nextManifestsPublished, 0U);
        for (size_t i = 0; i < 2; ++i)
          BOOST_CHECK_EQUAL(spec231->stateSnapshots[i]().commits, spec231->fencedStateCommits[i]);
        await([&] {
          for (size_t i = 0; i < 2; ++i) {
            if (environment.provider(i).getPendingRequestCountForTesting() != 0 ||
                environment.provider(i).getSelectedOutstandingRequestCountForTesting() != 0)
              return false;
          }
          return true;
        });
        for (size_t i = 0; i < 2; ++i) {
          std::string digest;
          {
            std::lock_guard<std::mutex> lock(spec231->selectionEvidenceMutex);
            const auto at = spec231->selectionDigestsByRequest[i].find(first.requestId());
            BOOST_REQUIRE(at != spec231->selectionDigestsByRequest[i].end());
            digest = at->second;
          }
          const auto selected = environment.provider(i).getSelectionExecutionStatus(digest);
          BOOST_REQUIRE(selected);
          BOOST_CHECK(selected->state == SelectionExecutionState::Failed ||
                      selected->state == SelectionExecutionState::Cancelled);
          const auto lifecycle = environment.provider(i).getProviderRequestStatus(ndn::Name(first.requestId()));
          BOOST_REQUIRE(lifecycle);
          BOOST_CHECK_GT(lifecycle->executionDoneTimestampUs, 0U);
          BOOST_CHECK_EQUAL(lifecycle->responsePublishedTimestampUs, 0U);
        }
        spec231->remoteCancellationConfirmed = true;
        std::cout << "SPEC231_DI_CANCELLATION fenced=2 executionDrained=2 local=Cancelled"
                  << std::endl;
      }
      else if (spec231->fault == Spec231DiFault::HOLD_NEXT_INPUT) {
        if (spec231->useExecutionLeases) {
          const auto before = spec231Registrations.at(1).executionLeaseCounters();
          BOOST_REQUIRE(before);
          BOOST_REQUIRE_EQUAL(before->activeExecuting, 1U);
          // The 12 KiB active charge and 4 KiB contender fit the 16 KiB
          // ceiling but exceed 15 KiB sampled headroom. The other slot is free.
          auto& next = competingReservation.emplace(
            makeMemoryReservation("competing-memory-reservation", {4096, 0, {}}));
          const auto rejected = sendLease(next);
          BOOST_CHECK(!rejected.status);
          BOOST_CHECK_EQUAL(rejected.reasonCode, "LEASE_CAPACITY_REJECTED");
          const auto after = spec231Registrations.at(1).executionLeaseCounters();
          BOOST_REQUIRE(after);
          BOOST_CHECK_EQUAL(after->prepared, before->prepared);
          BOOST_CHECK_EQUAL(after->activeExecuting, 1U);
          // Keep the oracle from leaking a reservation even when the old
          // implementation incorrectly accepted it.
          if (rejected.status) {
            auto abort = next;
            abort.operation = LeaseOperation::Abort;
            abort.idempotencyKey += "-unexpected-abort";
            abort.leaseId = rejected.leaseId;
            BOOST_REQUIRE(sendLease(abort).status);
          }
          const auto reserveDevice = [&](const char* key, const char* device, std::uint64_t mib) {
            NativeSelectionRoleV3 role;
            role.backend = "onnxruntime-cuda";
            role.maxSourceBytes = 1;
            role.deviceSet = {device};
            role.requiredDeviceMemoryMb = mib;
            return makeMemoryReservation(key, nativeLeaseResourceCharge(role));
          };
          const auto releaseReservation = [&](LeaseOperationRequest request, const auto& lease) {
            request.operation = LeaseOperation::Abort;
            request.leaseId = lease.leaseId;
            request.idempotencyKey += "-abort";
            BOOST_REQUIRE(sendLease(request).status);
          };
          auto firstDevice = reserveDevice("first-device", "cuda:0", 6);
          const auto firstLease = sendLease(firstDevice);
          BOOST_REQUIRE_MESSAGE(firstLease.status, firstLease.reasonCode);
          auto sameDevice = reserveDevice("same-device", "cuda:0", 3);
          const auto overlap = sendLease(sameDevice);
          BOOST_CHECK(!overlap.status);
          BOOST_CHECK_EQUAL(overlap.reasonCode, "LEASE_CAPACITY_REJECTED");
          if (overlap.status) releaseReservation(sameDevice, overlap);

          const auto absent = sendLease(reserveDevice("absent-device", "cuda:2", 1));
          BOOST_CHECK(!absent.status);
          BOOST_CHECK_EQUAL(absent.reasonCode, "LEASE_CAPACITY_REJECTED");
          auto otherDevice = reserveDevice("other-device", "cuda:1", 12);
          const auto otherLease = sendLease(otherDevice);
          BOOST_REQUIRE_MESSAGE(otherLease.status, otherLease.reasonCode);
          // The executing CPU role and the two CUDA reservations consume the
          // measured three cores. A fourth worker slot is still free.
          auto cpu = makeMemoryReservation("competing-cpu", {1, 0, {}, 1000});
          const auto busyCpu = sendLease(cpu);
          BOOST_CHECK(!busyCpu.status);
          BOOST_CHECK_EQUAL(busyCpu.reasonCode, "LEASE_CAPACITY_REJECTED");
          if (busyCpu.status) releaseReservation(cpu, busyCpu);
          releaseReservation(otherDevice, otherLease);
          releaseReservation(firstDevice, firstLease);
          cpu.idempotencyKey += "-after-release";
          const auto availableCpu = sendLease(cpu);
          BOOST_REQUIRE_MESSAGE(availableCpu.status, availableCpu.reasonCode);
          releaseReservation(cpu, availableCpu);

          sameDevice.idempotencyKey += "-after-release";
          const auto retry = sendLease(sameDevice);
          BOOST_REQUIRE_MESSAGE(retry.status, retry.reasonCode);
          releaseReservation(sameDevice, retry);
        }
        BOOST_REQUIRE_EQUAL(spec231->oldPackets.size(), 1U);
        environment.providerFace(1).receive(spec231->oldPackets.front());
        bool delivered = false;
        boost::asio::post(environment.providerFace(1).getIoContext(), [&] { delivered = true; });
        await([&] { return delivered; });
        spec231->oldPacketReplayed = true;
        BOOST_CHECK_EQUAL(spec231->entered[1][1].load(), 0U);
        spec231->release.store(true);
      }
      else if (spec231->fault == Spec231DiFault::REVOKE_NEXT_INPUT) {
        installSignedFixtureStatus(environment, 0);
        spec231->revokedStatusInstalled = true;
        spec231->release.store(true);
      }
    }
    await([&] { return first.status() != NativeRequestStatus::Pending; });
    await([&] { return callbacks->load() != 0; }, "terminal-callback");
    BOOST_CHECK_EQUAL(callbacks->load(), 1U);
    if (spec231->retentionBudget == 1) {
      BOOST_CHECK_EXCEPTION(first.result(0ms), NativeDiError, [](const NativeDiError& error) {
        return std::string(error.what()).find("DI_SELECTION_RETENTION_CAPACITY") != std::string::npos;
      });
      BOOST_CHECK_EQUAL(spec231->grantsFetched.load(), 0U);
      return;
    }
    const bool lowCapacity = colocated && spec231->handlerThreads < 2;
    const bool successExpected = !lowCapacity &&
      (spec231->fault == Spec231DiFault::NONE ||
       spec231->fault == Spec231DiFault::PROVIDER_NIC_BUDGET ||
       spec231->fault == Spec231DiFault::HOLD_NEXT_INPUT ||
       spec231->fault == Spec231DiFault::COMMIT_THEN_CANCEL);
    if (successExpected) {
      NativeInferenceResult outcome;
      try { outcome = first.result(0ms); }
      catch (const NativeDiError& error) {
        BOOST_FAIL("actual joined native pipeline failed: " << error.code() << " / " << error.what());
      }
      BOOST_REQUIRE(first.status() == NativeRequestStatus::Succeeded);
      const auto document = nativeParseJson(std::string(outcome.payload.begin(), outcome.payload.end()));
      const auto expected = spec231->earlyEos ? NativeJson::array({4}) : NativeJson::array({4, 5});
      const auto done = first.progress();
      BOOST_REQUIRE(done.phase == RequestPhase::SUCCEEDED);
      BOOST_REQUIRE(done.completed);
      BOOST_CHECK_EQUAL(*done.completed, expected.size());
      BOOST_CHECK(document.at("tokenIds") == expected);
      BOOST_CHECK(document.at("text") == (spec231->earlyEos ? "token-4" : "token-4 token-5"));
      BOOST_CHECK(document.at("generatedTokens") == expected.size());
      BOOST_CHECK(document.at("generationId") == std::string(32, '1'));
      BOOST_CHECK(document.at("finishReason") == (spec231->earlyEos ? "eos" : "max_tokens"));
      for (size_t actor = 0; actor < 2; ++actor) {
        for (size_t epoch = 0; epoch < 2; ++epoch) {
          const auto runs = (actor == 0 || !singleRole) && epoch < expected.size() ? 1U : 0U;
          BOOST_CHECK_EQUAL(spec231->entered[actor][epoch].load(), runs);
          BOOST_CHECK_EQUAL(spec231->completed[actor][epoch].load(), runs);
        }
      }
      if (spec231->fault == Spec231DiFault::COMMIT_THEN_CANCEL) {
        first.cancel();
        BOOST_REQUIRE(first.status() == NativeRequestStatus::Succeeded);
        BOOST_CHECK(first.result(0ms).payload == outcome.payload);
        BOOST_CHECK(!first.diagnostics().cancellationRequested);
      }
      BOOST_CHECK_GE(spec231->grantsFetched.load(), singleRole ? 1U : 2U);
      BOOST_CHECK_GT(spec231->tokenizerLoads.load(), 0U);
      if (spec231->useExecutionLeases) {
        await([&] {
          for (std::size_t index = 0; index < environment.providerCount(); ++index) {
            if (environment.provider(index).getSelectedOutstandingRequestCountForTesting() != 0)
              return false;
          }
          return true;
        }, "leased-roles-drained");
        if (competingReservation) {
          auto& next = *competingReservation;
          next.idempotencyKey += "-after-release";
          const auto admitted = sendLease(next);
          BOOST_REQUIRE_MESSAGE(admitted.status, admitted.reasonCode);
          next.leaseId = admitted.leaseId;
          next.operation = LeaseOperation::Abort;
          next.idempotencyKey += "-abort";
          BOOST_REQUIRE(sendLease(next).status);
        }
        auto nextOptions = options;
        nextOptions.workStatistics = std::make_shared<NativeWorkStatistics>();
        BOOST_REQUIRE(!nextOptions.stream);
        nextOptions.generation = nativeGenerationFromOptions(application.options, std::string(32, '2'));
        auto next = client.requestCooperative(modelRef, application, splitter, placement, nextOptions);
        await([&] { return next.status() != NativeRequestStatus::Pending; }, "reuse-released-slot");
        BOOST_REQUIRE_NE(next.requestId(), first.requestId());
        NativeInferenceResult nextOutcome;
        try { nextOutcome = next.result(0ms); }
        catch (const NativeDiError& error) { BOOST_FAIL("released slot was not reusable: " << error.what()); }
        const auto nextDocument = nativeParseJson(std::string(
          nextOutcome.payload.begin(), nextOutcome.payload.end()));
        BOOST_CHECK(nextDocument.at("tokenIds") == NativeJson::array({4, 5}));
      }
      if (spec231->fault == Spec231DiFault::HOLD_NEXT_INPUT)
        BOOST_CHECK(spec231->oldPacketReplayed);
    }
    else {
      BOOST_REQUIRE(first.status() != NativeRequestStatus::Succeeded);
      std::string reason;
      try { (void)first.result(0ms); }
      catch (const NativeDiError& error) { reason = error.what(); }
      BOOST_REQUIRE_MESSAGE(!reason.empty(), "failed operation lacks its native error");
      std::cout << "SPEC231_DI_REJECTION " << reason << std::endl;
      if (lowCapacity) {
        BOOST_CHECK_MESSAGE(reason.find("DI_LOCAL_DEPENDENCY_HANDLER_CAPACITY") !=
                            std::string::npos, reason);
        BOOST_CHECK_EQUAL(spec231->entered[0][0].load(), 0U);
        BOOST_CHECK_EQUAL(spec231->entered[1][0].load(), 0U);
      }
      else if (spec231->fault == Spec231DiFault::WRONG_MANIFEST_SIGNER) {
        BOOST_CHECK_GT(spec231->signerReplacements, 0U);
        BOOST_CHECK_EQUAL(spec231->entered[1][0].load(), 0U);
      }
      else if (spec231->fault == Spec231DiFault::WRONG_TENSOR_CIPHERTEXT) {
        BOOST_CHECK_GT(spec231->tensorCorruptions, 0U);
        BOOST_CHECK_MESSAGE(reason.find("TensorObjectManifestV1 ciphertext commitment mismatch") !=
                            std::string::npos, reason);
        BOOST_CHECK_EQUAL(spec231->entered[1][0].load(), 0U);
      }
      else if (spec231->fault == Spec231DiFault::WRONG_REGISTERED_ROLE) {
        BOOST_CHECK_MESSAGE(reason.find("role") != std::string::npos, reason);
        BOOST_CHECK_EQUAL(spec231->entered[0][0].load(), 0U);
        BOOST_CHECK_EQUAL(spec231->entered[1][0].load(), 0U);
      }
      else if (spec231->fault == Spec231DiFault::MISSING_EXECUTION_LEASE) {
        BOOST_CHECK_GT(spec231->grantsFetched.load(), 0U);
        BOOST_CHECK_MESSAGE(reason.find("LEASE_BINDING_MISMATCH") != std::string::npos, reason);
      }
      else if (spec231->fault == Spec231DiFault::STALE_EXECUTION_LEASE_BOOT ||
               spec231->fault == Spec231DiFault::HOST_MEMORY_LEASE_LIMIT ||
               spec231->fault == Spec231DiFault::CGROUP_MEMORY_LEASE_LIMIT ||
               spec231->fault == Spec231DiFault::PROVIDER_NIC_UNAVAILABLE ||
               spec231->fault == Spec231DiFault::CGROUP_PENDING_MEMORY_LIMIT ||
               spec231->fault == Spec231DiFault::STAGING_LEASE_LIMIT ||
               spec231->fault == Spec231DiFault::STAGING_FILESYSTEM_LIMIT) {
        const auto expected = spec231->fault == Spec231DiFault::STALE_EXECUTION_LEASE_BOOT
          ? "LEASE_STALE_EPOCH" : "LEASE_CAPACITY_REJECTED";
        BOOST_CHECK_MESSAGE(reason.find(expected) != std::string::npos, reason);
        BOOST_REQUIRE_EQUAL(spec231Registrations.size(), 2U);
        await([&] {
          const auto counters = spec231Registrations[0].executionLeaseCounters();
          return counters && counters->aborted == 1;
        }, "abort-first-provider-after-second-prepare-rejection");
        const auto firstProvider = spec231Registrations[0].executionLeaseCounters();
        const auto secondProvider = spec231Registrations[1].executionLeaseCounters();
        BOOST_REQUIRE(firstProvider);
        BOOST_REQUIRE(secondProvider);
        BOOST_CHECK_EQUAL(firstProvider->prepared, 1U);
        BOOST_CHECK_EQUAL(firstProvider->activePrepared, 0U);
        BOOST_CHECK_EQUAL(firstProvider->committed, 0U);
        BOOST_CHECK_EQUAL(firstProvider->activated, 0U);
        BOOST_CHECK_EQUAL(firstProvider->expired, 0U);
        BOOST_CHECK_EQUAL(secondProvider->prepared, heldReservation ? 1U : 0U);
        if (heldReservation) {
          BOOST_CHECK_EQUAL(secondProvider->activePrepared, commitHeldReservation ? 0U : 1U);
          BOOST_CHECK_EQUAL(secondProvider->activeCommitted, commitHeldReservation ? 1U : 0U);
          heldReservation->operation = LeaseOperation::Abort;
          heldReservation->idempotencyKey = "spec236-held-memory-abort";
          BOOST_REQUIRE(sendLease(*heldReservation).status);
          const auto released = spec231Registrations[1].executionLeaseCounters();
          BOOST_REQUIRE(released);
          BOOST_CHECK_EQUAL(released->activePrepared, 0U);
          BOOST_CHECK_EQUAL(released->activeCommitted, 0U);
        }
        BOOST_CHECK_EQUAL(spec231->grantsFetched.load(), 0U);
      }
      else if (spec231->fault == Spec231DiFault::UNAUTHORIZED_SIGNED_MODEL) {
        BOOST_CHECK_GT(spec231->grantsFetched.load(), 0U);
        BOOST_CHECK_MESSAGE(reason.find("signed model is not allowed by Provider policy") !=
                            std::string::npos, reason);
      }
      else if (spec231->fault == Spec231DiFault::WRONG_GRANT_REQUEST ||
               spec231->fault == Spec231DiFault::WRONG_GRANT_DIGEST) {
        BOOST_CHECK_GT(spec231->malformedGrantsPublished.load(), 0U);
        BOOST_CHECK_GT(spec231->grantsFetched.load(), 0U);
        if (spec231->fault == Spec231DiFault::WRONG_GRANT_REQUEST) {
          BOOST_CHECK_MESSAGE(reason.find("DI_PROTECTED_RUNTIME_BINDING_MISMATCH") !=
                              std::string::npos, reason);
        }
        else {
          BOOST_CHECK_MESSAGE(reason.find("sealed grant reference or authority mismatch") !=
                              std::string::npos, reason);
        }
        BOOST_CHECK_EQUAL(spec231->entered[0][0].load(), 0U);
        BOOST_CHECK_EQUAL(spec231->entered[1][0].load(), 0U);
      }
      else {
        BOOST_CHECK_EQUAL(spec231->entered[1][1].load(), 0U);
        BOOST_CHECK_EQUAL(spec231->nextManifestsPublished, 0U);
        if (spec231->fault == Spec231DiFault::REVOKE_NEXT_INPUT)
          BOOST_CHECK(spec231->revokedStatusInstalled);
      }
    }
    if (spec231->fault == Spec231DiFault::RESTART_AFTER_CANCEL) {
      BOOST_REQUIRE(spec231->remoteCancellationConfirmed);
      BOOST_REQUIRE_EQUAL(spec231->oldPackets.size(), 1U);
      spec231->restartRequested.store(true);
      auto second = client.requestCooperative(modelRef, application, splitter, placement, options);
      BOOST_REQUIRE(first.requestId() != second.requestId());
      spec231->restartRequestId = second.requestId();
      await([&] { return spec231->restartHeld.load() && spec231->restartManifestRequested; });
      BOOST_REQUIRE(second.status() == NativeRequestStatus::Pending);
      BOOST_CHECK_EQUAL(spec231->entered[1][0].load(), 1U);
      // The new exact Interest is already outstanding while its legitimate
      // activation is held. An original old-name packet cannot satisfy it.
      environment.providerFace(1).receive(spec231->oldPackets.front());
      const auto delivered = std::make_shared<std::atomic<bool>>(false);
      boost::asio::post(environment.providerFace(1).getIoContext(),
        [delivered] { delivered->store(true); });
      await([delivered] { return delivered->load(); });
      BOOST_CHECK_EQUAL(spec231->entered[1][0].load(), 1U);
      BOOST_CHECK_EQUAL(spec231->entered[1][1].load(), 0U);
      BOOST_CHECK(second.status() == NativeRequestStatus::Pending);
      spec231->releaseRestart.store(true);
      await([&] { return second.status() != NativeRequestStatus::Pending; });
      BOOST_REQUIRE(second.status() == NativeRequestStatus::Succeeded);
      const auto outcome = second.result(0ms);
      const auto document = nativeParseJson(std::string(outcome.payload.begin(), outcome.payload.end()));
      BOOST_CHECK(document.at("tokenIds") == NativeJson::array({4, 5}));
      BOOST_REQUIRE(first.status() == NativeRequestStatus::Cancelled);
      BOOST_CHECK_EQUAL(spec231->completed[0][0].load(), 2U);
      BOOST_CHECK_EQUAL(spec231->completed[0][1].load(), 2U);
      BOOST_CHECK_EQUAL(spec231->completed[1][0].load(), 2U);
      BOOST_CHECK_EQUAL(spec231->completed[1][1].load(), 1U);
      spec231->restartCompleted = true;
    }
    std::cout << "SPEC231_DI_ACTUAL_ORT role0=" << spec231->completed[0][0].load()
              << ',' << spec231->completed[0][1].load() << " role1="
              << spec231->completed[1][0].load() << ',' << spec231->completed[1][1].load()
              << " scopedGrants=" << spec231->grantsFetched.load() << std::endl;
    return;
  }

  std::thread finalizeCanceller;
  if (exerciseFinalizeRace) {
    finalizeCanceller = std::thread([&first, finalizeEntered, finalizeRelease, cancelAttempted] {
      for (int i = 0; i < 10000 &&
           !finalizeEntered->load(std::memory_order_acquire); ++i)
        std::this_thread::sleep_for(1ms);
      if (finalizeEntered->load(std::memory_order_acquire)) {
        cancelAttempted->store(true, std::memory_order_release);
        first.cancel();
      }
      finalizeRelease->store(true, std::memory_order_release);
    });
  }
  for (int i = 0; i < 20 && first.status() == NativeRequestStatus::Pending; ++i) {
    environment.pumpUntil([&] { return first.status() != NativeRequestStatus::Pending; });
  }
  if (finalizeCanceller.joinable()) {
    finalizeCanceller.join();
    BOOST_CHECK(finalizeEntered->load(std::memory_order_acquire));
    BOOST_CHECK(cancelAttempted->load(std::memory_order_acquire));
  }
  if (first.status() != NativeRequestStatus::Succeeded) {
    try { (void)first.result(std::chrono::milliseconds(0)); }
    catch (const NativeDiError& error) {
      BOOST_TEST_MESSAGE("R4-B6 first failed code=" << error.code()
                        << " domain=" << error.domain()
                        << " boundary=" << error.boundary()
                        << " message=" << error.what()
                        << " ackCalls=" << ackCalls->load()
                        << " requestWireBytes=" << observedRequestWireSize->load()
                        << " collaborationCalls=" << collaborationCalls->load());
    }
  }
  if (unaryRequest) {
    BOOST_REQUIRE(first.status() == NativeRequestStatus::Succeeded);
    const auto result = first.result(std::chrono::milliseconds(0));
    BOOST_CHECK_EQUAL(std::string(result.payload.begin(), result.payload.end()),
                      "native-unary-response");
    if (spec196TargetedPlacement) {
      BOOST_CHECK_EQUAL(v4OfferCalls->load(), 2U);
      const bool cacheHit = spec199CacheHit &&
        spec199CacheFault == Spec196ProbeResponseFault::None;
      // The unprotected fixture also executes Core's empty token-refill call.
      // Count it explicitly so it cannot masquerade as a second probe/grant.
      BOOST_CHECK_EQUAL(targetedHandlerCalls->load(),
        cachedProbeCalls->load() + probeGrantCalls->load() +
        probeMeasureCalls->load() + probeRefillCalls->load());
      BOOST_CHECK_LE(probeRefillCalls->load(), 1U);
      if (cacheHit) BOOST_CHECK_EQUAL(probeRefillCalls->load(), 0U);
      BOOST_CHECK_EQUAL(cachedProbeCalls->load(), 1U);
      BOOST_CHECK_EQUAL(probeGrantCalls->load(), cacheHit ? 0U : 1U);
      BOOST_CHECK_EQUAL(probeMeasureCalls->load(), cacheHit ? 0U : 1U);
      BOOST_CHECK_EQUAL(cacheFaultMutations->load(),
        spec199CacheFault == Spec196ProbeResponseFault::None ? 0U : 1U);
      if (cacheHit) BOOST_CHECK_EQUAL(cachePeerInterests.load(), 0U);
      const bool expectedProbeAccepted = !spec196RejectProbeResponse &&
        spec196ProbeResponseFault == Spec196ProbeResponseFault::None;
      BOOST_CHECK_EQUAL(targetedFaultMutations->load(),
        spec196ProbeResponseFault == Spec196ProbeResponseFault::None ? 0U : 1U);
      BOOST_CHECK_EQUAL(probeTrace->probeIntents.load(), 1U);
      BOOST_CHECK_EQUAL(probeTrace->finalPlans.load(), 1U);
      std::map<std::string, std::string> baselineProviders;
      std::map<std::string, std::string> finalProviders;
      std::map<std::string, std::string> executedProviders;
      std::string snapshotFallbackReason;
      std::string firstSnapshotKind;
      std::size_t snapshotRows = 0;
      bool sawAuthenticatedRtt = false;
      {
        std::lock_guard<std::mutex> lock(probeTrace->mutex);
        baselineProviders = probeTrace->baselineProviders;
        finalProviders = probeTrace->finalProviders;
        sawAuthenticatedRtt = probeTrace->finalSawAuthenticatedRtt;
        snapshotFallbackReason = probeTrace->snapshotFallbackReason;
        snapshotRows = probeTrace->snapshotRows;
        firstSnapshotKind = probeTrace->firstSnapshotKind;
      }
      BOOST_TEST_MESSAGE("Spec196 client final placement baselineRoles="
        << baselineProviders.size() << " finalRoles=" << finalProviders.size()
        << " rows=" << snapshotRows
        << " kind=" << firstSnapshotKind << " fallback=" << snapshotFallbackReason);
      BOOST_CHECK_EQUAL(sawAuthenticatedRtt, expectedProbeAccepted);
      BOOST_REQUIRE(!baselineProviders.empty());
      BOOST_REQUIRE_EQUAL(finalProviders.size(), baselineProviders.size());
      if (!expectedProbeAccepted) {
        BOOST_CHECK(finalProviders == baselineProviders);
        BOOST_CHECK_EQUAL(snapshotRows, 0U);
      }
      else {
        const auto expectedProbeTarget = options.providerNames.back().toUri();
        BOOST_CHECK(finalProviders != baselineProviders);
        BOOST_CHECK(std::all_of(finalProviders.begin(), finalProviders.end(),
          [&expectedProbeTarget] (const auto& assignment) {
            return assignment.second == expectedProbeTarget;
          }));
      }
      {
        std::lock_guard<std::mutex> lock(*selectedProviderMutex);
        executedProviders = *executedProviderByRole;
      }
      BOOST_CHECK(executedProviders == finalProviders);
    }
    // The closure runner consumes this marker as an independent business
    // oracle. Emit it only after the unary native result assertion succeeds.
    std::cout << "SPEC182_NATIVE_DI_REQUEST_RESULT_OK\n" << std::flush;
    client.close();
    return;
  }
  if (!conversationRequest) {
    BOOST_REQUIRE(first.status() == NativeRequestStatus::Succeeded);
    const auto result = first.result(std::chrono::milliseconds(0));
    const auto resultJson = nativeParseJson(
      std::string(result.payload.begin(), result.payload.end()));
    BOOST_CHECK_EQUAL(resultJson.at("text").get<std::string>(), "ab");
    BOOST_CHECK(!conversations->find("r4-b6-conversation-001").has_value());
    // The closure runner consumes this marker as an independent business
    // oracle. Emit it only after the stream-only native result assertions.
    std::cout << "SPEC182_NATIVE_DI_REQUEST_RESULT_OK\n" << std::flush;
    client.close();
    return;
  }
  if (failConversationCommit) {
    BOOST_REQUIRE(first.status() == NativeRequestStatus::Failed);
    try {
      (void)first.result(std::chrono::milliseconds(0));
      BOOST_FAIL("conversation commit acknowledgement failure unexpectedly succeeded");
    }
    catch (const NativeDiError& error) {
      BOOST_CHECK_EQUAL(error.code(), "NATIVE_CONVERSATION_COMMIT_ACK_BINDING");
      BOOST_CHECK_EQUAL(error.boundary(), "commit");
    }
    BOOST_CHECK(!conversations->find("r4-b6-conversation-001").has_value());
    client.close();
    return;
  }
  if (exerciseReplacement && !alternateProvider) {
    // This fixture deliberately has one Provider.  A failed Provider is
    // excluded from the recovery ACK, so the native client must reject the
    // replacement before publishing a conversation checkpoint.
    BOOST_REQUIRE(first.status() == NativeRequestStatus::Failed);
    try {
      (void)first.result(std::chrono::milliseconds(0));
      BOOST_FAIL("single-provider replacement unexpectedly succeeded");
    }
    catch (const NativeDiError& error) {
      BOOST_CHECK_EQUAL(error.code(), "NATIVE_REQUEST_STAGE_FAILED");
      BOOST_CHECK(error.what() != nullptr);
      BOOST_CHECK(std::string(error.what()).find("DI_NATIVE_NO_ADMITTED_PROVIDER") !=
                  std::string::npos);
      BOOST_CHECK_EQUAL(error.boundary(), "ACK_CLOSED");
    }
    BOOST_CHECK_EQUAL(conversationAttempts->load(std::memory_order_relaxed), 1U);
    BOOST_CHECK(!conversations->find("r4-b6-conversation-001").has_value());
    client.close();
    return;
  }

  const auto firstResult = first.result(std::chrono::milliseconds(0));
  BOOST_REQUIRE(first.status() == NativeRequestStatus::Succeeded);
  if (repositoryInput)
    BOOST_REQUIRE(repositoryReferenceObserved->load(std::memory_order_relaxed));
  if (exerciseReplacement) {
    const auto counts = options.workStatistics->snapshot().counts;
    BOOST_CHECK_EQUAL(counts.at("core.controlInventoryComplete"), 1U);
    BOOST_CHECK_EQUAL(counts.at("core.requestPreparedCalls"), 2U);
    BOOST_CHECK_GT(counts.at("core.requestPreparedBytes"), 0U);
  }
  const auto firstJson = nativeParseJson(
    std::string(firstResult.payload.begin(), firstResult.payload.end()));
  BOOST_CHECK_EQUAL(firstJson.at("text").get<std::string>(), "ab");
  const auto record = conversations->find("r4-b6-conversation-001");
  BOOST_REQUIRE(record.has_value());
  const auto nativeCheckpoint = first.conversationCheckpoint();
  BOOST_REQUIRE(nativeCheckpoint.has_value());
  BOOST_CHECK_EQUAL(*nativeCheckpoint, record->checkpoint.wire);
  if (nativeConfigQwen) {
    BOOST_REQUIRE(record->checkpoint.transcript.is_object());
    BOOST_REQUIRE(record->checkpoint.transcript.contains("tokenizerDigest"));
    // The persisted transcript must carry the operator runtime contract's
    // tokenizer identity; model semantics are a separate authority.
    BOOST_CHECK_EQUAL(record->checkpoint.transcript.at("tokenizerDigest").get<std::string>(),
                      tokenizerDigest);
    BOOST_CHECK_NE(tokenizerDigest, model.semanticsDigest);
  }
  if (alternateProvider) {
    const auto replacementRoleMapDigest = nativePlanningDigest(nativeCanonicalJson(
      NativeJson::array({NativeJson::array({role, alternateProviderName})})));
    BOOST_CHECK_EQUAL(conversationAttempts->load(std::memory_order_relaxed), 2U);
    BOOST_CHECK_EQUAL(record->planRoleMapDigest, replacementRoleMapDigest);
    BOOST_CHECK(record->checkpoint.requestId.find(first.requestId() + "/recovery/") == 0);
    BOOST_CHECK_NE(record->checkpoint.requestId, first.requestId());
    // The closure runner consumes this marker as an independent business
    // oracle for the alternate-provider replacement path.
    std::cout << "SPEC182_NATIVE_DI_REPLACEMENT_RESULT_OK\n" << std::flush;
    client.close();
    return;
  }
  auto secondOptions = options;
  secondOptions.generation = nativeGenerationFromOptions(application.options,
                                                         std::string(32, '1'));
  secondOptions.conversation = NativeConversationContinuation{
    record->checkpoint.conversationId, record->checkpoint.successorContextEpoch,
    serviceName, roleMapDigest, record->checkpoint.checkpointDigest, {},
    record->retentionDeadlineMs,
    "APPEND_DELTA", record->checkpoint.wire, std::string(32, '1'), {1, 2, 3}, {role}};
  const auto second = client.requestCooperative(modelRef, application,
                                     std::make_shared<R4B6Splitter>(candidate), placement,
                                     secondOptions);
  for (int i = 0; i < 20 && second.status() == NativeRequestStatus::Pending; ++i) {
    environment.pumpUntil([&] { return second.status() != NativeRequestStatus::Pending; });
  }
  if (second.status() != NativeRequestStatus::Succeeded) {
    try { (void)second.result(std::chrono::milliseconds(0)); }
    catch (const NativeDiError& error) {
      BOOST_TEST_MESSAGE("R4-B6 second failed code=" << error.code()
                        << " domain=" << error.domain()
                        << " boundary=" << error.boundary()
                        << " message=" << error.what());
    }
  }
  BOOST_REQUIRE(second.status() == NativeRequestStatus::Succeeded);
  const auto secondResult = second.result(std::chrono::milliseconds(0));
  const auto secondJson = nativeParseJson(
    std::string(secondResult.payload.begin(), secondResult.payload.end()));
  BOOST_CHECK_EQUAL(secondJson.at("text").get<std::string>(), "c");
  // The closure runner consumes this marker as an independent business oracle.
  // Emit it only after the second native result assertion has completed.
  std::cout << "SPEC182_NATIVE_DI_REQUEST_RESULT_OK\n" << std::flush;
  client.close();
}

void
emitSpec231DiBackendTimings(const Spec231DiAdmissionControl& control)
{
  try {
    for (const auto& step : control.timings) {
      const auto& timing = step.timing;
      const auto row = nativeCanonicalJson(NativeJson{
        {"role", step.role}, {"epoch", step.epoch}, {"requestId", step.requestId},
        {"attempt", step.attempt}, {"completed", timing.completed},
        {"wallNs", timing.finishedSteadyNs - timing.startedSteadyNs},
        {"processCpuNs", timing.startedProcessCpuNs < 0 || timing.finishedProcessCpuNs < 0
          ? -1 : timing.finishedProcessCpuNs - timing.startedProcessCpuNs},
        {"threadCpuNs", timing.startedThreadCpuNs < 0 || timing.finishedThreadCpuNs < 0
          ? -1 : timing.finishedThreadCpuNs - timing.startedThreadCpuNs}});
      std::cout << "SPEC231_DI_BACKEND_TIMING " + row + "\n";
    }
  }
  catch (...) {
    // Reporting must preserve the original assertion/cleanup boundary.
    try { std::cerr << "SPEC231_DI_BACKEND_TIMING_UNAVAILABLE reporting-error\n"; }
    catch (...) {}
  }
}

void
runSpec231DiAdmissionCase(Spec231DiFault fault, bool useExecutionLeases = false,
                          unsigned onnxCpuThreads = 1)
{
  Spec231DiAdmissionControl control(fault);
  control.useExecutionLeases = useExecutionLeases;
  control.onnxCpuThreads = onnxCpuThreads;
  Spec231DiScopeExit emitTimings{[&control] { emitSpec231DiBackendTimings(control); }};
  runR4B6RealProviderConversationCase(false, true, false, false, false, false, false,
    false, false, false, false, Spec196ProbeResponseFault::None,
    false, Spec196ProbeResponseFault::None, &control);
  BOOST_REQUIRE(control.drained);
  // Check rejection invariants after all workers have finished. Releasing a held
  // output during cleanup must not permit late publication or execution.
  if (fault == Spec231DiFault::CANCEL_INITIAL_INPUT ||
      fault == Spec231DiFault::CANCEL_NEXT_INPUT) {
    BOOST_REQUIRE(control.remoteCancellationConfirmed);
    for (size_t i = 0; i < 2; ++i)
      BOOST_CHECK_EQUAL(control.drainedStateCommits[i], control.fencedStateCommits[i]);
    BOOST_CHECK_EQUAL(control.entered[1][0].load(),
      fault == Spec231DiFault::CANCEL_INITIAL_INPUT ? 0U : 1U);
    BOOST_CHECK_EQUAL(control.entered[1][1].load(), 0U);
    BOOST_CHECK_EQUAL(control.completed[1][1].load(), 0U);
    BOOST_CHECK_EQUAL(control.nextManifestsPublished, 0U);
  }
  else if (fault == Spec231DiFault::RESTART_AFTER_CANCEL) {
    BOOST_REQUIRE(control.remoteCancellationConfirmed);
    BOOST_REQUIRE(control.restartCompleted);
    BOOST_CHECK_EQUAL(control.completed[0][0].load(), 2U);
    BOOST_CHECK_EQUAL(control.completed[0][1].load(), 2U);
    BOOST_CHECK_EQUAL(control.completed[1][0].load(), 2U);
    BOOST_CHECK_EQUAL(control.completed[1][1].load(), 1U);
  }
  else if (fault == Spec231DiFault::MISSING_NEXT_INPUT ||
      fault == Spec231DiFault::REVOKE_NEXT_INPUT) {
    BOOST_CHECK_EQUAL(control.entered[1][1].load(), 0U);
    BOOST_CHECK_EQUAL(control.completed[1][1].load(), 0U);
    BOOST_CHECK_EQUAL(control.nextManifestsPublished, 0U);
    if (fault == Spec231DiFault::MISSING_NEXT_INPUT)
      BOOST_CHECK(control.missingOutputDiscarded.load());
    if (fault == Spec231DiFault::REVOKE_NEXT_INPUT)
      BOOST_CHECK(control.revokedStatusInstalled);
  }
  else if (fault == Spec231DiFault::WRONG_MANIFEST_SIGNER ||
           fault == Spec231DiFault::WRONG_TENSOR_CIPHERTEXT) {
    if (fault == Spec231DiFault::WRONG_TENSOR_CIPHERTEXT) {
      BOOST_CHECK_GT(control.tensorCorruptions, 0U);
      BOOST_CHECK_EQUAL(control.completed[0][0].load(), 1U);
    }
    for (size_t epoch = 0; epoch < 2; ++epoch) {
      BOOST_CHECK_EQUAL(control.entered[1][epoch].load(), 0U);
      BOOST_CHECK_EQUAL(control.completed[1][epoch].load(), 0U);
    }
  }
  else if (fault == Spec231DiFault::WRONG_REGISTERED_ROLE ||
           fault == Spec231DiFault::WRONG_GRANT_REQUEST ||
           fault == Spec231DiFault::WRONG_GRANT_DIGEST ||
           fault == Spec231DiFault::UNAUTHORIZED_SIGNED_MODEL ||
           fault == Spec231DiFault::STALE_EXECUTION_LEASE_BOOT ||
           fault == Spec231DiFault::HOST_MEMORY_LEASE_LIMIT ||
           fault == Spec231DiFault::CGROUP_MEMORY_LEASE_LIMIT ||
           fault == Spec231DiFault::PROVIDER_NIC_UNAVAILABLE ||
           fault == Spec231DiFault::CGROUP_PENDING_MEMORY_LIMIT ||
           fault == Spec231DiFault::STAGING_LEASE_LIMIT ||
           fault == Spec231DiFault::STAGING_FILESYSTEM_LIMIT ||
           fault == Spec231DiFault::MISSING_EXECUTION_LEASE) {
    BOOST_CHECK_EQUAL(control.tokenizerLoads.load(), 0U);
    for (size_t role = 0; role < 2; ++role) {
      for (size_t epoch = 0; epoch < 2; ++epoch) {
        BOOST_CHECK_EQUAL(control.entered[role][epoch].load(), 0U);
        BOOST_CHECK_EQUAL(control.completed[role][epoch].load(), 0U);
      }
    }
  }
  else {
    const auto expectedRuns = useExecutionLeases ? 2U : 1U;
    for (size_t role = 0; role < 2; ++role) {
      for (size_t epoch = 0; epoch < 2; ++epoch) {
        BOOST_CHECK_EQUAL(control.entered[role][epoch].load(), expectedRuns);
        BOOST_CHECK_EQUAL(control.completed[role][epoch].load(), expectedRuns);
      }
    }
  }

}

void
runAuthenticatedPipelineRouteCase(Spec231DiAdmissionControl& control)
{
  control.observeDependencyRoute = true;
  runR4B6RealProviderConversationCase(false, !control.colocated, false, false, false,
    false, false, false, false, false, false, Spec196ProbeResponseFault::None,
    false, Spec196ProbeResponseFault::None, &control);
  BOOST_REQUIRE(control.drained);
}

BOOST_AUTO_TEST_CASE(Spec293FinalGenerationRejectsInsufficientRetentionBeforeSelection)
{
  Spec231DiAdmissionControl control(Spec231DiFault::NONE);
  control.retentionBudget = 1;
  runAuthenticatedPipelineRouteCase(control);
  BOOST_CHECK(!control.retentionScope[0] && !control.retentionScope[1]);
  BOOST_CHECK_EQUAL(control.entered[0][0].load(), 0U);
  BOOST_CHECK_EQUAL(control.entered[1][0].load(), 0U);
}

BOOST_AUTO_TEST_CASE(Spec293GroupMacRequiresBothOffersAndCoversFeedback)
{
  for (bool legacy : {false, true}) {
    Spec231DiAdmissionControl control(Spec231DiFault::NONE);
    // Retention must use sealed byte counts even without manifest support.
    control.retentionBudget = 1ULL << 20;
    control.offerGroupMac = true;
    control.legacySecond = legacy;
    runAuthenticatedPipelineRouteCase(control);
    BOOST_REQUIRE_GT(control.tensorPackets, 0U);
    BOOST_CHECK_EQUAL(control.macPackets, legacy ? 0U : control.tensorPackets);
    for (size_t role = 0; role < 2; ++role)
      for (size_t epoch = 0; epoch < 2; ++epoch)
        BOOST_CHECK_EQUAL(control.completed[role][epoch].load(), 1U);
  }
}

BOOST_AUTO_TEST_CASE(Spec293FinalGenerationReleasesPairedPackets)
{
  Spec231DiAdmissionControl control(Spec231DiFault::NONE);
  control.retentionBudget = 1ULL << 20;
  runAuthenticatedPipelineRouteCase(control);
  BOOST_CHECK_GT(control.directionalPackets, 0U);
  BOOST_CHECK(control.retentionScope[0] && control.retentionScope[1]);
  for (size_t role = 0; role < 2; ++role)
    for (size_t epoch = 0; epoch < 2; ++epoch)
      BOOST_CHECK_EQUAL(control.completed[role][epoch].load(), 1U);
}

BOOST_AUTO_TEST_CASE(AuthenticatedSingleRoleGenerationUsesOnlySelfFeedback)
{
  Spec231DiAdmissionControl control(Spec231DiFault::NONE);
  control.colocated = true;
  control.singleRole = true;
  runAuthenticatedPipelineRouteCase(control);
  // Only a multi-role dispatch has a shared local dispatch table.
  BOOST_CHECK(!control.dispatchRoles[0]);
  BOOST_CHECK_EQUAL(control.selectionDigestsByRequest[0].size(), 1U);
  BOOST_CHECK(control.selectionDigestsByRequest[1].empty());
  BOOST_CHECK_EQUAL(control.dependencyInterests.load(), 0U);
  BOOST_CHECK_EQUAL(control.dependencyData.load(), 0U);
}

BOOST_AUTO_TEST_CASE(AuthenticatedTwoStageGenerationStopsAtFirstEos)
{
  Spec231DiAdmissionControl control(Spec231DiFault::NONE);
  control.earlyEos = true;
  runAuthenticatedPipelineRouteCase(control);
}

BOOST_AUTO_TEST_CASE(AuthenticatedTwoStageGenerationUsesLocalDependencies)
{
  Spec231DiAdmissionControl control(Spec231DiFault::NONE);
  control.colocated = true;
  runAuthenticatedPipelineRouteCase(control);
  BOOST_REQUIRE(control.dispatchRoles[0]);
  BOOST_CHECK(control.dispatchRoles[0] == control.dispatchRoles[1]);
  const std::vector<CollaborationRole> roles = {
    "/LLM/Pipeline/Stage/0", "/LLM/Pipeline/Stage/0/successor"};
  BOOST_CHECK_EQUAL_COLLECTIONS(control.dispatchRoles[0]->begin(), control.dispatchRoles[0]->end(),
                                roles.begin(), roles.end());
  for (std::size_t role = 0; role < roles.size(); ++role) {
    BOOST_CHECK_EQUAL(control.dispatchHandlerThreads[role], 2U);
    BOOST_REQUIRE(control.dependencyStatistics[role]);
    const auto& stats = *control.dependencyStatistics[role];
    BOOST_CHECK_GT(stats.counts.at("dependency.localPut"), 0U);
    BOOST_CHECK_GT(stats.counts.at("dependency.localTake"), 0U);
    BOOST_CHECK_GT(stats.counts.at("dependency.localPutBytes"), 0U);
    BOOST_CHECK_GT(stats.counts.at("dependency.localTakeBytes"), 0U);
  }
  BOOST_CHECK_EQUAL(control.dependencyInterests.load(), 0U);
  BOOST_CHECK_EQUAL(control.dependencyData.load(), 0U);
  BOOST_CHECK_EQUAL(control.dependencyWireBytes.load(), 0U);
}

BOOST_AUTO_TEST_CASE(AuthenticatedTwoStageGenerationKeepsRemoteDependencies)
{
  Spec231DiAdmissionControl control(Spec231DiFault::NONE);
  runAuthenticatedPipelineRouteCase(control);
  for (std::size_t role = 0; role < control.dispatchRoles.size(); ++role) {
    BOOST_CHECK(!control.dispatchRoles[role]);
    BOOST_REQUIRE(control.dependencyStatistics[role]);
    const auto& counts = control.dependencyStatistics[role]->counts;
    BOOST_CHECK_EQUAL(counts.count("dependency.localPut"), 0U);
    BOOST_CHECK_EQUAL(counts.count("dependency.localTake"), 0U);
  }
  BOOST_CHECK_GT(control.dependencyInterests.load(), 0U);
  BOOST_CHECK_GT(control.dependencyData.load(), 0U);
  BOOST_CHECK_GT(control.dependencyWireBytes.load(), 0U);
}

BOOST_AUTO_TEST_CASE(ColocatedPipelineRejectsStaleOrUnadmittedDependency)
{
  LocalDependencyAttempt attempt("current-attempt", 2, 256);
  const auto deadline = LocalDependencyAttempt::Clock::now() + 1s;
  attempt.attach("front", "current-attempt", true, deadline);
  BOOST_CHECK_EXCEPTION(attempt.attach("tail", "old-attempt", true, deadline),
                        std::invalid_argument, [](const std::invalid_argument& error) {
    return std::string_view(error.what()) == "DI_LOCAL_DEPENDENCY_DISPATCH_MISMATCH";
  });
  BOOST_CHECK_EXCEPTION(attempt.awaitRoute([] { return true; }), std::runtime_error,
                        [](const std::runtime_error& error) {
    return std::string_view(error.what()) == "DI_LOCAL_DEPENDENCY_ATTEMPT_ENDED";
  });

  Spec231DiAdmissionControl control(Spec231DiFault::WRONG_REGISTERED_ROLE);
  control.colocated = true;
  runAuthenticatedPipelineRouteCase(control);
  BOOST_CHECK_EQUAL(control.entered[0][0].load(), 0U);
  BOOST_CHECK_EQUAL(control.entered[1][0].load(), 0U);
  BOOST_CHECK_EQUAL(control.dependencyWireBytes.load(), 0U);
}

BOOST_AUTO_TEST_CASE(ColocatedPipelineReleasesFailedOrCancelledRoles)
{
  Spec231DiAdmissionControl insufficientCapacity(Spec231DiFault::NONE);
  insufficientCapacity.colocated = true;
  insufficientCapacity.handlerThreads = 1;
  runAuthenticatedPipelineRouteCase(insufficientCapacity);
  BOOST_CHECK_EQUAL(insufficientCapacity.dependencyWireBytes.load(), 0U);

  Spec231DiAdmissionControl cancelled(Spec231DiFault::CANCEL_INITIAL_INPUT);
  cancelled.colocated = true;
  runAuthenticatedPipelineRouteCase(cancelled);
  BOOST_CHECK_EQUAL(cancelled.completed[0][0].load(), 1U);
  BOOST_CHECK_EQUAL(cancelled.entered[0][1].load(), 0U);
  BOOST_CHECK_EQUAL(cancelled.entered[1][0].load(), 0U);
  BOOST_CHECK_EQUAL(cancelled.dependencyWireBytes.load(), 0U);
}

BOOST_AUTO_TEST_CASE(ColocatedPipelineSharesOneLeaseActivationDeadline)
{
  LocalDependencyAttempt attempt("shared-lease-attempt", 2, 256);
  const auto deadline = LocalDependencyAttempt::Clock::now() + 5s;
  attempt.attach("front", "shared-lease-attempt", true, deadline);
  attempt.attach("tail", "shared-lease-attempt", true, deadline);

  GenericExecutionLease lease;
  lease.providerName = "/provider";
  lease.requesterName = "/user";
  lease.requestId = "shared-lease-attempt";
  lease.serviceName = "/pipeline";
  lease.planDigest = nativePlanningDigest("local-pipeline-lease-plan");
  lease.resourceBindingSchema = "ndnsf-di-binding-v1";
  lease.resourceBindingProof = ndn::Buffer{1};
  lease.conflictKeys = {"cpu-slot"};
  lease.expiresAtMs = 2000;
  lease.idempotencyKey = "prepare";
  ProviderExecutionLeaseTable table("provider-boot");
  const auto prepared = table.prepare(lease, 1000);
  BOOST_REQUIRE(prepared.status);
  const auto& leaseId = prepared.lease.leaseId;
  BOOST_REQUIRE(table.commit(leaseId, "provider-boot", "/user", "commit", 1100).status);
  const ExecutionLeaseBinding binding{lease.requesterName, lease.requestId, lease.serviceName,
    lease.planDigest, lease.resourceBindingSchema, lease.resourceBindingProof};
  const auto first = table.validateAndActivate(leaseId, "provider-boot", binding,
    "activate", 1200, attempt.leaseDeadline(3000));
  BOOST_REQUIRE(first.status);
  const auto second = table.validateAndActivate(leaseId, "provider-boot", binding,
    "activate", 1201, attempt.leaseDeadline(3001));
  BOOST_REQUIRE(second.status);
  BOOST_CHECK(second.idempotentReplay);
  BOOST_CHECK_EQUAL(second.lease.executionDeadlineMs, 3000U);
  BOOST_CHECK_EQUAL(table.counters(1201).activated, 1U);
  const auto divergent = table.validateAndActivate(leaseId, "provider-boot", binding,
    "activate", 1202, 3002);
  BOOST_CHECK_EQUAL(divergent.reasonCode, "LEASE_IDEMPOTENCY_CONFLICT");

  ExecutionAttemptAuthority authority;
  const ExecutionAttemptKey stale{"/shared-lease-attempt", 1};
  const ExecutionAttemptKey current{"/shared-lease-attempt", 2};
  BOOST_REQUIRE_EQUAL(authority.admit(current), ExecutionAttemptAdmission::Accepted);
  BOOST_REQUIRE_EQUAL(authority.admit(current), ExecutionAttemptAdmission::Accepted);
  BOOST_CHECK_EQUAL(authority.admit(stale), ExecutionAttemptAdmission::Stale);
  BOOST_CHECK(!authority.complete(stale));
  attempt.markComputed("front");
  BOOST_CHECK_EXCEPTION(attempt.markComputed("stale-peer"), std::runtime_error,
                        [](const std::runtime_error& error) {
    return std::string_view(error.what()) == "DI_LOCAL_DEPENDENCY_COMPUTE_ROLE_MISMATCH";
  });
  int polls = 0;
  BOOST_CHECK_EXCEPTION(attempt.awaitComputed([&] { return ++polls < 2; }), std::runtime_error,
                        [](const std::runtime_error& error) {
    return std::string_view(error.what()) == "DI_LOCAL_DEPENDENCY_WORK_EXPIRED";
  });
  BOOST_CHECK_EQUAL(polls, 2);
  attempt.markComputed("tail");
  BOOST_CHECK_NO_THROW(attempt.awaitComputed([&] { return authority.isAuthoritative(current); }));
  BOOST_CHECK(authority.complete(current));
  BOOST_CHECK(!authority.complete(current));
  BOOST_CHECK_EQUAL(authority.admit(current), ExecutionAttemptAdmission::DuplicateTerminal);
}

BOOST_AUTO_TEST_CASE(ColocatedPipelineStoreChecksOrderingAndBounds)
{
  const std::string provider = "/local-pipeline/provider";
  const std::string requester = "/local-pipeline/user";
  const std::string session = "/local-pipeline/request";
  const std::string groupId = "local-pipeline-group";
  const std::string planDigest = nativePlanningDigest("local-pipeline-plan");
  const std::string layout = nativePlanningDigest("local-pipeline-layout");
  const std::string tensorDigest = nativePlanningDigest("local-pipeline-hidden");
  const auto bundle = makeEncodedTensorBundle("hidden", {NamedTensor{
    "hidden", TensorElementType::Float32, {1}, float32Payload({3.0f})}});

  std::vector<GroupOperationV1> operations;
  std::vector<DependencyEdge> edges;
  for (std::uint64_t round = 0; round != 4; ++round) {
    GroupOperationV1 operation;
    operation.operationIndex = round;
    operation.kind = "ACTIVATION";
    operation.producerRanks = {"0"};
    operation.consumerRanks = {"0"};
    operation.tensorLayoutDigest = layout;
    operation.maxBytes = bundle.payload.size();
    operation.maxSegments = 1;
    operations.push_back(operation);

    NativeTensorEndpointV3 endpoint;
    endpoint.producerNamespace = provider;
    endpoint.requester = requester;
    endpoint.requestId = session;
    endpoint.attempt = 1;
    endpoint.planDigest = planDigest;
    endpoint.groupId = groupId;
    endpoint.groupEpoch = "1";
    endpoint.operation = operation.kind;
    endpoint.round = round;
    endpoint.sourceKind = "ROLE";
    endpoint.producerRole = "front";
    endpoint.consumerRole = "tail";
    endpoint.consumerRoles = {"tail"};
    endpoint.tensorId = "hidden";
    endpoint.tensorDigest = tensorDigest;
    endpoint.layoutDigest = layout;
    endpoint.targetLayoutDigest = layout;
    endpoint.segmentCount = 1;
    endpoint.manifestDigest = nativePlanningDigest("local-pipeline-manifest");
    endpoint.securityProfile = "NDNSF_DATA_V1";
    endpoint.noProgressDeadlineMs = 1000;
    endpoint.hardDeadlineMs = 5000;
    auto identity = nativeEndpointJson(endpoint);
    identity.erase("endpoint_digest");
    identity.erase("consumer_role");
    endpoint.endpointDigest = nativePlanningDigest(nativeCanonicalJson(identity));

    DependencyEdge edge{"activation", "front", "tail", tensorObjectNamePrefix(endpoint),
      1, bundle.payload.size(), {"hidden"}};
    edge.consumerRoles = endpoint.consumerRoles;
    edge.requestId = session;
    edge.attemptEpoch = endpoint.attempt;
    edge.useNdnsfDataV1 = true;
    edge.collectiveOperationIndex = round;
    edge.collectiveProducerRank = "0";
    edge.collectiveSourceLayoutDigest = layout;
    edge.collectiveTargetLayoutDigest = layout;
    edge.collectiveTensorDigest = tensorDigest;
    edge.producerProvider = provider;
    edge.declaredByV3 = true;
    edge.manifestDataName = tensorObjectManifestName(endpoint);
    edge.maxSegments = 1;
    edge.endpointDigest = endpoint.endpointDigest;
    edge.executionObjectDigest = computeTensorExecutionObjectDigest(endpoint);
    edge.planDigest = planDigest;
    edge.manifestContractDigest = endpoint.manifestDigest;
    edge.tensorDigest = tensorDigest;
    edge.layoutDigest = layout;
    edge.securityProfile = endpoint.securityProfile;
    edge.operationKind = operation.kind;
    edge.round = round;
    edges.push_back(std::move(edge));
  }
  auto group = std::make_shared<ProviderGroupCoordinator>(makeD2bCoordinatorOptions());
  const auto capability = group->createCapability(session, "attempt-1", planDigest, groupId, 1,
    {{provider, 0, "local-pipeline-offer", provider}}, operations,
    bundle.payload.size(), 1000, 5000);

  const auto authority = makeR4B6Ed25519Key(0x51);
  const auto user = makeR4B6Ed25519Key(0x41);
  const auto recipient = makeR4B6Ed25519Key(0x61);
  const auto manifest = nativePlanningDigest("local-pipeline-model");
  const auto now = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::system_clock::now().time_since_epoch()).count());
  NativeGrantIssuerConfig policy;
  policy.authorityIdentity = "/local-pipeline/authority";
  policy.requesterIdentity = requester;
  policy.protectionEpoch = "local-pipeline-protection";
  policy.keyId = "local-pipeline-key";
  policy.authorityPrivateKey = authority;
  policy.requesterPublicKey = user;
  policy.allowedModelManifests = {manifest};
  policy.recipientPublicKeys = {{provider, recipient}};
  policy.contentKey = [](const auto&, const auto&) { return std::vector<std::uint8_t>(32, 7); };
  NativeSignedGrantRequest request;
  request.providerIdentity = provider;
  request.requesterIdentity = requester;
  request.requestId = session;
  request.attempt = 1;
  request.planCoreDigest = nativePlanningDigest("local-pipeline-core");
  request.grantViewDigest = nativePlanningDigest("local-pipeline-grant-view");
  request.modelManifestDigest = manifest;
  request.protectionEpoch = policy.protectionEpoch;
  request.issuedAtMs = now;
  const auto grant = NativeArtifactGrantIssuer(policy).issue(request.sign(*user), now, now + 5000);
  NativeProtectedGrantConfig grantConfig;
  grantConfig.publicationIdentity = requester;
  grantConfig.authorityIdentity = policy.authorityIdentity;
  grantConfig.authorityPublicKeyRaw.resize(32);
  auto publicKeySize = grantConfig.authorityPublicKeyRaw.size();
  BOOST_REQUIRE_EQUAL(EVP_PKEY_get_raw_public_key(authority.get(),
    reinterpret_cast<unsigned char*>(grantConfig.authorityPublicKeyRaw.data()), &publicKeySize), 1);
  BOOST_REQUIRE_EQUAL(publicKeySize, 32U);
  grantConfig.recipientKey.material = std::string(32, 0x61);
  grantConfig.modelManifestDigest = manifest;
  grantConfig.fetchGrant = [&](const std::string& name) {
    BOOST_REQUIRE_EQUAL(name, grant.grantName);
    return grant.wireJson;
  };
  const auto makeProtection = [&](const std::string& role) {
    ProtectedRuntimeBindingV1 binding;
    binding.provider = provider;
    binding.role = role;
    binding.requestId = session;
    binding.attempt = 1;
    binding.planCoreDigest = request.planCoreDigest;
    binding.planDigest = planDigest;
    binding.securityPolicySnapshotDigest = nativePlanningDigest("local-pipeline-security");
    binding.protectionEpoch = policy.protectionEpoch;
    binding.grantName = grant.grantName;
    binding.grantDigest = grant.grantDigest;
    binding.providerBootId = "local-pipeline-boot";
    binding.fencingToken = "local-pipeline-fence";
    binding.expiresAtMs = now + 5000;
    for (const auto& edge : edges) {
      if (role == edge.producerRole) {
        binding.mayPublishEndpointDigests.insert(edge.endpointDigest);
        binding.mayPublishConsumerByEndpoint.emplace(edge.endpointDigest, edge.consumerRole);
      }
      else {
        binding.mustFetchEndpointDigests.insert(edge.endpointDigest);
        binding.mustFetchProducerByEndpoint.emplace(edge.endpointDigest, edge.producerRole);
      }
    }
    auto protection = std::make_shared<ProtectedRuntime>(binding, grantConfig);
    protection->verifyGrant(binding, now);
    return protection;
  };

  class NoNetwork final : public DependencyIo
  {
  public:
    std::future<TensorBundle> prefetchInput(const std::string&, const DependencyEdge&) override
    { throw std::logic_error("local fixture unexpectedly fetched from network"); }
    void publishOutput(const std::string&, const DependencyEdge&, const TensorBundle&) override
    { throw std::logic_error("local fixture unexpectedly published to network"); }
  };
  auto store = std::make_shared<LocalDependencyAttempt>("local-pair", 3, bundle.payload.size());
  const auto deadline = LocalDependencyAttempt::Clock::now() + 5s;
  store->attach("front", "local-pair", true, deadline);
  store->attach("tail", "local-pair", true, deadline);
  const auto current = [] { return true; };
  BOOST_REQUIRE(store->awaitRoute(current));
  auto network = std::make_shared<NoNetwork>();
  LocalPipelineDependencyIo producer(store, network, makeProtection("front"), group,
    session, "front", provider, current, {});
  LocalPipelineDependencyIo consumer(store, network, makeProtection("tail"), group,
    session, "tail", provider, current, {});

  auto pending = consumer.prefetchInputWithFirstReadBarrier(session, edges[0]);
  BOOST_REQUIRE(pending.firstReadStarted.wait_for(0ms) == std::future_status::ready);
  BOOST_CHECK(pending.result.wait_for(0ms) == std::future_status::timeout);
  auto malformed = bundle;
  ++malformed.expectedBytes;
  BOOST_CHECK_EXCEPTION(producer.publishOutput(session, edges[0], malformed), std::runtime_error,
                        [](const std::runtime_error& error) {
    return std::string_view(error.what()).find("tensor bundle byte count") == 0;
  });
  BOOST_CHECK(pending.result.wait_for(0ms) == std::future_status::timeout);
  producer.publishOutput(session, edges[0], bundle);
  BOOST_REQUIRE(pending.result.wait_for(0ms) == std::future_status::ready);
  const auto delivered = pending.result.get();
  BOOST_CHECK(delivered.payload == bundle.payload);
  BOOST_CHECK_NO_THROW(validateAdmittedTensorBundleForEdge(edges[0], delivered));

  producer.publishOutput(session, edges[1], bundle);
  auto stale = edges[1];
  stale.executionObjectDigest = nativePlanningDigest("local-pipeline-stale-peer-object");
  BOOST_CHECK_EXCEPTION(consumer.prefetchInput(session, stale), std::invalid_argument,
                        [](const std::invalid_argument& error) {
    return std::string_view(error.what()) == "DI_LOCAL_DEPENDENCY_SLOT_MISMATCH";
  });
  BOOST_CHECK_EXCEPTION(producer.publishOutput(session, edges[2], bundle), std::length_error,
                        [](const std::length_error& error) {
    return std::string_view(error.what()) == "DI_LOCAL_DEPENDENCY_BYTE_LIMIT";
  });
  auto available = consumer.prefetchInput(session, edges[1]);
  BOOST_REQUIRE(available.wait_for(0ms) == std::future_status::ready);
  BOOST_CHECK(available.get().payload == bundle.payload);
  producer.publishOutput(session, edges[2], bundle);
  available = consumer.prefetchInput(session, edges[2]);
  BOOST_REQUIRE(available.wait_for(0ms) == std::future_status::ready);
  BOOST_CHECK(available.get().payload == bundle.payload);
  BOOST_CHECK_EXCEPTION(consumer.prefetchInput(session, edges[3]), std::length_error,
                        [](const std::length_error& error) {
    return std::string_view(error.what()) == "DI_LOCAL_DEPENDENCY_SLOT_LIMIT";
  });
}

BOOST_AUTO_TEST_CASE(Spec231DiScopedHostStopCancelsBlockedConversationDependency)
{
  Spec231DiAdmissionControl control(Spec231DiFault::CANCEL_INITIAL_INPUT);
  control.closeScopedHosts = true;
  Spec231DiScopeExit emitTimings{[&control] { emitSpec231DiBackendTimings(control); }};
  runR4B6RealProviderConversationCase(false, true, false, false, true, false, false,
    false, false, false, false, Spec196ProbeResponseFault::None,
    false, Spec196ProbeResponseFault::None, &control);
  BOOST_REQUIRE(control.scopedHostsDrained);
  BOOST_REQUIRE(control.drained);
  BOOST_CHECK_EQUAL(control.completed[0][0].load(), 1U);
  BOOST_CHECK_EQUAL(control.entered[0][1].load(), 0U);
  for (size_t epoch = 0; epoch < 2; ++epoch) {
    BOOST_CHECK_EQUAL(control.entered[1][epoch].load(), 0U);
    BOOST_CHECK_EQUAL(control.completed[1][epoch].load(), 0U);
  }
  for (size_t role = 0; role < 2; ++role) {
    BOOST_CHECK_EQUAL(control.drainedStateCommits[role], 0U);
  }
}

BOOST_AUTO_TEST_CASE(Spec231DiTerminalControlCodecRejectsWrongBindingsAndMalformedProof)
{
  const detail::NativeCancellationBinding expected{"/request/current", 1, "role-A",
    "sha256:" + std::string(64, 'a')};
  const auto wire = detail::nativeCancellationWire(expected, "fenced");
  BOOST_CHECK_EQUAL(detail::nativeCancellationPhase(wire, expected), "fenced");
  for (const auto& field : {"requestId", "role", "planDigest", "schema", "phase"}) {
    auto value = nativeParseJson(wire);
    value[field] = "wrong-binding";
    BOOST_CHECK(detail::nativeCancellationPhase(nativeCanonicalJson(value), expected).empty());
  }
  auto value = nativeParseJson(wire);
  value["attempt"] = 2;
  BOOST_CHECK(detail::nativeCancellationPhase(nativeCanonicalJson(value), expected).empty());
  value["attempt"] = "1";
  BOOST_CHECK(detail::nativeCancellationPhase(nativeCanonicalJson(value), expected).empty());
  // A floating representation is not the contract's unsigned attempt integer.
  auto floating = wire;
  const auto at = floating.find("\"attempt\":1");
  BOOST_REQUIRE(at != std::string::npos);
  floating.replace(at, std::string("\"attempt\":1").size(), "\"attempt\":1.0");
  BOOST_CHECK(detail::nativeCancellationPhase(floating, expected).empty());
  BOOST_CHECK(detail::nativeCancellationPhase("{", expected).empty());
  BOOST_CHECK(detail::nativeCancellationPhase(std::string(16385, 'x'), expected).empty());
  value = nativeParseJson(wire);
  value["extra"] = true;
  BOOST_CHECK(detail::nativeCancellationPhase(nativeCanonicalJson(value), expected).empty());

  const auto* scope = detail::NATIVE_EXACT_RETENTION_SCOPE;
  for (const auto* phase : {"ready", "release", "released"}) {
    const auto proof = detail::nativeCancellationWire(expected, phase, scope);
    BOOST_CHECK_EQUAL(detail::nativeCancellationPhase(proof, expected, scope), phase);
    BOOST_CHECK(detail::nativeCancellationPhase(proof, expected).empty());
    for (const auto* field : {"requestId", "role", "planDigest", "phase"}) {
      auto stale = nativeParseJson(proof);
      stale[field] = "stale";
      BOOST_CHECK(detail::nativeCancellationPhase(nativeCanonicalJson(stale), expected,
                                                 scope).empty());
    }
    auto stale = nativeParseJson(proof);
    stale["attempt"] = 2;
    BOOST_CHECK(detail::nativeCancellationPhase(nativeCanonicalJson(stale), expected,
                                               scope).empty());
  }
  BOOST_CHECK(detail::nativeCancellationPhase(wire, expected, scope).empty());
}

BOOST_AUTO_TEST_CASE(Spec231DiTerminalCancelWhileDownstreamWaitsForInitialInput)
{
  runSpec231DiAdmissionCase(Spec231DiFault::CANCEL_INITIAL_INPUT);
}

BOOST_AUTO_TEST_CASE(Spec231DiTerminalCancelAfterOrtCannotPublishNextEpoch)
{
  runSpec231DiAdmissionCase(Spec231DiFault::CANCEL_NEXT_INPUT);
}

BOOST_AUTO_TEST_CASE(Spec231DiTerminalAcceptedResultWinsLateCancel)
{
  runSpec231DiAdmissionCase(Spec231DiFault::COMMIT_THEN_CANCEL);
}

BOOST_AUTO_TEST_CASE(Spec231DiTerminalDrainedRequestCannotPolluteNewRequest)
{
  runSpec231DiAdmissionCase(Spec231DiFault::RESTART_AFTER_CANCEL);
}

BOOST_AUTO_TEST_CASE(Spec231DiAdmissionTwoRolesCompleteTwoEpochs)
{
  runSpec231DiAdmissionCase(Spec231DiFault::NONE);
}

BOOST_AUTO_TEST_CASE(Spec293FourThreadCpuLeaseMatchesTheSignedOffer)
{
  runSpec231DiAdmissionCase(Spec231DiFault::NONE, true, 4);
}

BOOST_AUTO_TEST_CASE(Spec236NativeRequesterCommitsExecutionLeasesBeforeSelection)
{
  runSpec231DiAdmissionCase(Spec231DiFault::NONE, true);
}

BOOST_AUTO_TEST_CASE(Spec236NativeRequesterAbortsPreparedLeaseAfterSecondProviderRejects)
{
  runSpec231DiAdmissionCase(Spec231DiFault::STALE_EXECUTION_LEASE_BOOT, true);
}

BOOST_AUTO_TEST_CASE(Spec236ProviderRejectsLeaseAboveHostMemoryLimit)
{
  runSpec231DiAdmissionCase(Spec231DiFault::HOST_MEMORY_LEASE_LIMIT, true);
}

BOOST_AUTO_TEST_CASE(Spec236ProviderRejectsLeaseWhenCgroupHasNoMemoryHeadroom)
{
  runSpec231DiAdmissionCase(Spec231DiFault::CGROUP_MEMORY_LEASE_LIMIT, true);
}

#ifdef __linux__
BOOST_AUTO_TEST_CASE(Spec236ProviderRejectsLeaseWhenConfiguredNicIsMissing)
{
  runSpec231DiAdmissionCase(Spec231DiFault::PROVIDER_NIC_UNAVAILABLE, true);
}

BOOST_AUTO_TEST_CASE(Spec236ProviderReleasesNicReservations)
{
  runSpec231DiAdmissionCase(Spec231DiFault::PROVIDER_NIC_BUDGET, true);
}
#endif

BOOST_AUTO_TEST_CASE(Spec236ProviderAccountsForCommittedMemoryBeforeMaterialization)
{
  runSpec231DiAdmissionCase(Spec231DiFault::CGROUP_PENDING_MEMORY_LIMIT, true);
}

BOOST_AUTO_TEST_CASE(Spec236ProviderRetainsExecutingMemoryCommitmentUntilRelease)
{
  runSpec231DiAdmissionCase(Spec231DiFault::HOLD_NEXT_INPUT, true);
}

BOOST_AUTO_TEST_CASE(Spec236ProviderRejectsLeaseAboveStagingLimit)
{
  runSpec231DiAdmissionCase(Spec231DiFault::STAGING_LEASE_LIMIT, true);
}

BOOST_AUTO_TEST_CASE(Spec236ProviderRejectsLeaseWhenStagingFilesystemIsFull)
{
  runSpec231DiAdmissionCase(Spec231DiFault::STAGING_FILESYSTEM_LIMIT, true);
}

BOOST_AUTO_TEST_CASE(Spec231DiAdmissionCurrentEpochWaitsForItsInputDespiteOldReplay)
{
  runSpec231DiAdmissionCase(Spec231DiFault::HOLD_NEXT_INPUT);
}

BOOST_AUTO_TEST_CASE(Spec231DiAdmissionMissingCurrentEpochCannotCommitSuccess)
{
  runSpec231DiAdmissionCase(Spec231DiFault::MISSING_NEXT_INPUT);
}

BOOST_AUTO_TEST_CASE(Spec231DiAdmissionTrustedOtherSignerCannotOwnProducerManifest)
{
  runSpec231DiAdmissionCase(Spec231DiFault::WRONG_MANIFEST_SIGNER);
}

BOOST_AUTO_TEST_CASE(Spec231DiAdmissionCorrectSignerCannotAlterTensorCiphertext)
{
  runSpec231DiAdmissionCase(Spec231DiFault::WRONG_TENSOR_CIPHERTEXT);
}

BOOST_AUTO_TEST_CASE(Spec231DiAdmissionMisadvertisedRoleCannotDispatchUnregisteredRole)
{
  runSpec231DiAdmissionCase(Spec231DiFault::WRONG_REGISTERED_ROLE);
}

BOOST_AUTO_TEST_CASE(Spec231DiAdmissionCurrentGrantCannotClaimAnotherRequest)
{
  runSpec231DiAdmissionCase(Spec231DiFault::WRONG_GRANT_REQUEST);
}

BOOST_AUTO_TEST_CASE(Spec231DiAdmissionCurrentGrantMustMatchSealedDigest)
{
  runSpec231DiAdmissionCase(Spec231DiFault::WRONG_GRANT_DIGEST);
}

BOOST_AUTO_TEST_CASE(Spec231DiAdmissionRequiresExecutionLeaseBeforeLoadingTokenizer)
{
  runSpec231DiAdmissionCase(Spec231DiFault::MISSING_EXECUTION_LEASE);
}

BOOST_AUTO_TEST_CASE(Spec236RoleFreeProviderRejectsUnauthorizedSignedModel)
{
  runSpec231DiAdmissionCase(Spec231DiFault::UNAUTHORIZED_SIGNED_MODEL);
}

BOOST_AUTO_TEST_CASE(Spec231DiAdmissionRevokedUpstreamCannotPublishNextEpoch)
{
  runSpec231DiAdmissionCase(Spec231DiFault::REVOKE_NEXT_INPUT);
}

// Keep the Di entry points outside the legacy Boost suite namespace so
// the separate integration translation unit can link them by stable names.
BOOST_AUTO_TEST_SUITE_END()

void
diRunRealProviderUnary()
{
  Spec170NdnsfDiCoreFlow::runR4B6RealProviderConversationCase(
    false, false, false, true, false);
}

void
diRunRealProviderCancellationRace()
{
  Spec170NdnsfDiCoreFlow::runR4B6RealProviderConversationCase(
    false, false, false, false, true, false, false, true);
}

void
diRunRealProviderCommitFailure()
{
  Spec170NdnsfDiCoreFlow::runR4B6RealProviderConversationCase(
    false, false, false, false, true, false, false, false, true);
}

BOOST_AUTO_TEST_SUITE(Spec170NdnsfDiCoreFlow)

Spec175NativeTinyStreamResult
runSpec175NativeTinyFourProviderCase(bool permuteRoleProviders)
{
  Spec175NativeTinyCaseOptions options;
  options.caseId = permuteRoleProviders ? "i15" : "i03";
  options.permuteRoleProviders = permuteRoleProviders;
  return runSpec175NativeTinyMultiProviderCase(4, std::move(options));
}

BOOST_AUTO_TEST_CASE(ProductionNativeHandlersRunD2bRequestToFinalResponse)
{
  runProductionNativeD2bCase(false);
}

BOOST_AUTO_TEST_CASE(ProductionNativeHandlersRunStreamedD2bRequestToFinalResponse)
{
  runProductionNativeD2bCase(false, true);
}

BOOST_AUTO_TEST_CASE(ProductionNativeHandlersPrepareRolesAfterSelection)
{
  runProductionNativeD2bCase(false, false, true);
}

BOOST_AUTO_TEST_CASE(Spec182R4B6RealProviderConversation)
{
  runR4B6RealProviderConversationCase();
}

BOOST_AUTO_TEST_CASE(Spec182R4B6RealProviderConversationReplacement)
{
  runR4B6RealProviderConversationCase(true);
}

BOOST_AUTO_TEST_CASE(Spec182R4B6RealProviderConversationAlternateReplacement)
{
  runR4B6RealProviderConversationCase(true, true);
}

BOOST_AUTO_TEST_CASE(Spec182R4B6RealProviderRepositoryReference)
{
  runR4B6RealProviderConversationCase(false, false, true);
}

BOOST_AUTO_TEST_CASE(Spec182R10B31RealProviderUnaryRequest)
{
  runR4B6RealProviderConversationCase(false, false, false, true);
}

BOOST_AUTO_TEST_CASE(Spec196NativeClientJoinsCoreProbeIntoFinalPlacement)
{
  runR4B6RealProviderConversationCase(
    false, true, false, true, false, false, false, false, false, true);
}

BOOST_AUTO_TEST_CASE(Spec199NativeClientCacheHitSkipsPeerAuthorizationAndMeasurement)
{
  runR4B6RealProviderConversationCase(false, true, false, true, false, false,
    false, false, false, true, false, Spec196ProbeResponseFault::None, true);
}

BOOST_AUTO_TEST_CASE(Spec199NativeClientInvalidCacheFallsBackExactlyOnce)
{
  for (const auto fault : {Spec196ProbeResponseFault::ReplayedNonce,
                          Spec196ProbeResponseFault::StaleObservation,
                          Spec196ProbeResponseFault::WrongTargetBoot})
    runR4B6RealProviderConversationCase(false, true, false, true, false, false,
      false, false, false, true, false, Spec196ProbeResponseFault::None, true, fault);
}

BOOST_AUTO_TEST_CASE(Spec196NativeClientFallsBackWhenCoreProbeIsUnavailable)
{
  runR4B6RealProviderConversationCase(
    false, true, false, true, false, false, false, false, false, true, true);
}

void
runSpec196NativeClientRejectsProbeFault(Spec196ProbeResponseFault fault)
{
  runR4B6RealProviderConversationCase(
    false, true, false, true, false, false, false, false, false, true, false, fault);
}

BOOST_AUTO_TEST_CASE(Spec196NativeClientFallsBackOnReplayedProbeNonce)
{
  runSpec196NativeClientRejectsProbeFault(Spec196ProbeResponseFault::ReplayedNonce);
}

BOOST_AUTO_TEST_CASE(Spec196NativeClientFallsBackOnStaleProbeObservation)
{
  runSpec196NativeClientRejectsProbeFault(Spec196ProbeResponseFault::StaleObservation);
}

BOOST_AUTO_TEST_CASE(Spec196NativeClientFallsBackOnWrongProbeRequestIdentity)
{
  runSpec196NativeClientRejectsProbeFault(Spec196ProbeResponseFault::WrongRequestIdentity);
}

BOOST_AUTO_TEST_CASE(Spec196NativeClientFallsBackOnWrongProbeRequesterIdentity)
{
  runSpec196NativeClientRejectsProbeFault(Spec196ProbeResponseFault::WrongRequesterIdentity);
}

BOOST_AUTO_TEST_CASE(Spec196NativeClientFallsBackOnWrongProbeAttempt)
{
  runSpec196NativeClientRejectsProbeFault(Spec196ProbeResponseFault::WrongAttempt);
}

BOOST_AUTO_TEST_CASE(Spec196NativeClientFallsBackOnWrongProbeObserverIdentity)
{
  runSpec196NativeClientRejectsProbeFault(Spec196ProbeResponseFault::WrongObserverIdentity);
}

BOOST_AUTO_TEST_CASE(Spec196NativeClientFallsBackOnWrongProbeObserverBoot)
{
  runSpec196NativeClientRejectsProbeFault(Spec196ProbeResponseFault::WrongObserverBoot);
}

BOOST_AUTO_TEST_CASE(Spec196NativeClientFallsBackOnWrongProbeTargetBoot)
{
  runSpec196NativeClientRejectsProbeFault(Spec196ProbeResponseFault::WrongTargetBoot);
}

BOOST_AUTO_TEST_CASE(Spec196NativeClientFallsBackOnWrongProbeScope)
{
  runSpec196NativeClientRejectsProbeFault(Spec196ProbeResponseFault::WrongScope);
}

BOOST_AUTO_TEST_CASE(Spec196NativeClientFallsBackOnWrongDirectedProbeEdge)
{
  runSpec196NativeClientRejectsProbeFault(Spec196ProbeResponseFault::WrongDirectedEdge);
}

BOOST_AUTO_TEST_CASE(Spec196NativeClientFallsBackOnDuplicateProbeDataName)
{
  runSpec196NativeClientRejectsProbeFault(Spec196ProbeResponseFault::DuplicateDataName);
}

BOOST_AUTO_TEST_CASE(Spec196NativeClientFallsBackOnPartialGoodputTrain)
{
  runSpec196NativeClientRejectsProbeFault(Spec196ProbeResponseFault::PartialGoodputTrain);
}

BOOST_AUTO_TEST_CASE(Spec196NativeClientFallsBackOnOversizedProbeResponse)
{
  runSpec196NativeClientRejectsProbeFault(Spec196ProbeResponseFault::OversizedResponse);
}

BOOST_AUTO_TEST_CASE(Spec182R10B33RealProviderUnaryRepositoryReferenceRequest)
{
  runR4B6RealProviderConversationCase(false, false, true, true);
}

BOOST_AUTO_TEST_CASE(Spec182R10B37RealProviderNativeStreamRequest)
{
  runR4B6RealProviderConversationCase(false, false, false, false, false);
}

BOOST_AUTO_TEST_CASE(Spec182R10B73NativeConfigQwenRealProviderStream)
{
  runR4B6RealProviderConversationCase(false, false, false, false, false, true);
}

BOOST_AUTO_TEST_CASE(Spec182R10B80NativeConfigQwenRealProviderConversation)
{
  runR4B6RealProviderConversationCase(false, false, false, false, true, true);
}

BOOST_AUTO_TEST_CASE(Spec182R11B8G3RealProviderDynamicConversationPlacement)
{
  runR4B6RealProviderConversationCase(false, false, false, false, true, false, true);
}

BOOST_AUTO_TEST_CASE(Spec184DurableOutcome)
{
  // The Provider blocks in FINALIZE after the coordinator has published the
  // checkpoint.  A concurrent handle cancel must not downgrade that durable
  // commit; the native handle must still report one successful outcome and
  // expose the same authenticated checkpoint.
  runR4B6RealProviderConversationCase(false, false, false, false, true, false, false, true);
}

BOOST_AUTO_TEST_CASE(Spec175NativeTinyOnnxI01OneProvider)
{
  const auto result = runSpec175NativeTinyOneRoleCase();
  BOOST_TEST_MESSAGE("Spec175 I01 ackCandidates=" << result.ackCandidates
                    << " ackProvider=" << result.ackProvider
                    << " ackService=" << result.ackService
                    << " requestObserved=" << result.requestObserved
                    << " ackPublicationObserved=" << result.ackPublicationObserved
                    << " requestName=" << result.requestPublicationName
                    << " ackName=" << result.ackPublicationName
                    << " ackClosed=" << result.ackClosed
                    << " planCommitted=" << result.planCommitted
                    << " streamedContext=" << result.streamedContext
                    << " completed=" << result.completed
                    << " failed=" << result.failed
                    << " timedOut=" << result.timedOut
                    << " events=" << result.events.size()
                    << " oracleFinal=" << result.finalPayload
                    << " oracleFirstEvent="
                    << (result.events.empty() ? std::string() : result.events.front())
                    << " oracleLastEvent="
                    << (result.events.empty() ? std::string() : result.events.back())
                    << " oracleEvents=" << spec175EventOracle(result.events)
                    << " error=" << result.error);
  BOOST_REQUIRE(result.ackClosed);
  BOOST_REQUIRE(result.planCommitted);
  BOOST_REQUIRE(result.streamedContext);
  BOOST_REQUIRE(!result.failed);
  BOOST_REQUIRE(!result.timedOut);
  BOOST_REQUIRE(result.completed);
  BOOST_REQUIRE_EQUAL(result.requestStatistics.size(), 1U);
  BOOST_CHECK(!result.requestStatisticsBeforeEpochCompletion);
  const auto& statistics = result.requestStatistics.front();
  BOOST_CHECK(statistics.completionAdmitted);
  BOOST_CHECK(statistics.hasEpochStatistics);
  BOOST_CHECK(statistics.failureReason.empty());
  BOOST_CHECK_EQUAL(statistics.epochsExecuted, 8U);
  BOOST_CHECK_EQUAL(statistics.eventsPublished, 8U);
  BOOST_REQUIRE_EQUAL(statistics.runtimeMetrics.size(), 8U);
  BOOST_CHECK_EQUAL(statistics.cacheObservations.size(), 8U);
  BOOST_CHECK_EQUAL(statistics.provider, result.ackProvider);
  BOOST_CHECK_GE(statistics.finishedSteadyNs, statistics.startedSteadyNs);
  for (const auto& observation : statistics.runtimeMetrics) {
    BOOST_REQUIRE(observation.metrics.lastBackendExecution);
    const auto& timing = *observation.metrics.lastBackendExecution;
    BOOST_REQUIRE(timing.identity);
    BOOST_CHECK(timing.completed);
    BOOST_CHECK_EQUAL(timing.identity->requestId, statistics.requestId);
    BOOST_CHECK_EQUAL(timing.identity->role, statistics.role);
    BOOST_CHECK_EQUAL(timing.identity->attemptEpoch, statistics.attemptEpoch);
    BOOST_CHECK_GE(timing.startedSteadyNs, statistics.startedSteadyNs);
    BOOST_CHECK_LE(timing.finishedSteadyNs, statistics.finishedSteadyNs);
  }
  BOOST_REQUIRE_EQUAL(result.events.size(), 8U);
  BOOST_REQUIRE_EQUAL(result.decodeStateSnapshots.size(), 1U);
  const auto& state = result.decodeStateSnapshots.front();
  BOOST_CHECK_EQUAL(state.commits, 8U);
  BOOST_CHECK_EQUAL(state.hits, 7U);
  BOOST_CHECK_EQUAL(state.misses, 0U);
  BOOST_CHECK_EQUAL(state.entries, 0U);
  BOOST_CHECK_EQUAL(state.pinnedEntries, 0U);
  BOOST_CHECK_EQUAL(state.candidates, 0U);
  BOOST_CHECK_EQUAL(state.cleanups, 1U);
  BOOST_CHECK(result.events.front().find("\"tokenId\":4") != std::string::npos);
  BOOST_CHECK(result.events.back().find("\"tokenId\":2") != std::string::npos);
  BOOST_CHECK(result.events.back().find("\"finishHint\":\"EOS\"") !=
              std::string::npos);
  BOOST_CHECK(result.finalPayload.find(
    "\"tokenIds\":[4,5,6,7,8,9,10,2]") != std::string::npos);
  BOOST_CHECK(result.events.front().find(
    "\"textDelta\":\"token-4\"") != std::string::npos);
  BOOST_CHECK(result.finalPayload.find(
    "\"text\":\"token-4 token-5 token-6 token-7 token-8 token-9 token-10 token-2\"") !=
              std::string::npos);

  const std::vector<std::int64_t> expectedTokens{4, 5, 6, 7, 8, 9, 10, 2};
  std::vector<std::int64_t> cachedTokens;
  for (const auto& event : result.events) {
    const auto marker = event.find("\"tokenId\":");
    BOOST_REQUIRE(marker != std::string::npos);
    const auto begin = marker + std::string("\"tokenId\":").size();
    const auto end = event.find(',', begin);
    BOOST_REQUIRE(end != std::string::npos);
    cachedTokens.push_back(std::stoll(event.substr(begin, end - begin)));
  }
  BOOST_CHECK(cachedTokens == expectedTokens);

  BOOST_REQUIRE_EQUAL(result.cacheObservations.size(), expectedTokens.size());
  std::size_t totalPrefixWorkAvoided = 0;
  for (std::size_t epoch = 0; epoch < result.cacheObservations.size(); ++epoch) {
    const auto& observation = result.cacheObservations[epoch];
    BOOST_CHECK_EQUAL(observation.inferenceEpoch, epoch);
    BOOST_CHECK_EQUAL(observation.actualNewInputExtent, 1U);
    BOOST_CHECK_EQUAL(observation.representedPrefixTokenCount, epoch + 1);
    BOOST_CHECK_EQUAL(observation.prefixWorkAvoided, epoch);
    BOOST_CHECK_EQUAL(observation.decodeStateHit, epoch > 0);
    totalPrefixWorkAvoided += observation.prefixWorkAvoided;
  }
  BOOST_CHECK_EQUAL(totalPrefixWorkAvoided, 28U);

  const auto tokenText = [] (const std::vector<std::int64_t>& tokens) {
    std::ostringstream value;
    for (const auto token : tokens) {
      if (value.tellp() > 0) value << ',';
      value << token;
    }
    return value.str();
  };
  BOOST_TEST_MESSAGE("Spec175 CPU cache control cached=" << tokenText(cachedTokens)
                    << " fullPrefix=" << tokenText(result.fullPrefixControlTokens));
  BOOST_REQUIRE_EQUAL(result.fullPrefixControlTokens.size(), cachedTokens.size());
  BOOST_CHECK_EQUAL_COLLECTIONS(result.fullPrefixControlTokens.begin(),
                                result.fullPrefixControlTokens.end(),
                                cachedTokens.begin(), cachedTokens.end());
  BOOST_CHECK(result.fullPrefixControlInputExtents ==
              std::vector<std::size_t>({1, 2, 3, 4, 5, 6, 7, 8}));
}

BOOST_AUTO_TEST_CASE(Spec216RequestStatisticsObserverFailureDoesNotChangeInference)
{
  const auto result = runSpec175NativeTinyOneRoleCase(RequestStatisticsFault::OBSERVER);
  BOOST_REQUIRE(result.completed);
  BOOST_CHECK(!result.failed);
  BOOST_CHECK(!result.timedOut);
  BOOST_REQUIRE_EQUAL(result.requestStatistics.size(), 1U);
  BOOST_CHECK(result.requestStatistics.front().completionAdmitted);
  BOOST_CHECK(!result.requestStatisticsBeforeEpochCompletion);
  BOOST_CHECK_EQUAL(result.events.size(), 8U);
}

BOOST_AUTO_TEST_CASE(Spec216FailedNativeRequestRetainsStatistics)
{
  const auto result = runSpec175NativeTinyOneRoleCase(RequestStatisticsFault::EXECUTION);
  BOOST_CHECK(!result.completed);
  BOOST_CHECK(result.failed);
  BOOST_CHECK(!result.timedOut);
  BOOST_REQUIRE_EQUAL(result.requestStatistics.size(), 1U);
  const auto& statistics = result.requestStatistics.front();
  BOOST_CHECK(!statistics.completionAdmitted);
  BOOST_CHECK(!statistics.hasEpochStatistics);
  BOOST_CHECK(statistics.runtimeMetrics.empty());
  BOOST_CHECK_EQUAL(statistics.failureReason, "intentional native execution failure");
  BOOST_CHECK(!statistics.requestId.empty());
  BOOST_CHECK(!statistics.planDigest.empty());
  BOOST_CHECK_GE(statistics.finishedSteadyNs, statistics.startedSteadyNs);
}

BOOST_AUTO_TEST_CASE(Spec175NativeTinyOnnxI02TwoProviderEpochCoordinator)
{
  const auto result = runSpec175NativeTinyTwoProviderCase();
  BOOST_TEST_MESSAGE("Spec175 I02 ackCandidates=" << result.ackCandidates
                    << " ackClosed=" << result.ackClosed
                    << " planCommitted=" << result.planCommitted
                    << " streamedContext=" << result.streamedContext
                    << " completed=" << result.completed
                    << " failed=" << result.failed
                    << " timedOut=" << result.timedOut
                    << " providerCompletions="
                    << result.providerCoordinatorCompletions
                    << " providerFailures=" << result.providerFailures
                    << " events=" << result.events.size()
                    << " error=" << result.error
                    << " providerError=" << result.providerFailureError);
  BOOST_REQUIRE(result.ackClosed);
  BOOST_REQUIRE(result.planCommitted);
  BOOST_REQUIRE(result.streamedContext);
  BOOST_REQUIRE(!result.failed);
  BOOST_REQUIRE(!result.timedOut);
  BOOST_REQUIRE(result.completed);
  BOOST_REQUIRE_EQUAL(result.providerCoordinatorCompletions, 2U);
  BOOST_REQUIRE_EQUAL(result.providerFailures, 0U);
  BOOST_REQUIRE_EQUAL(result.events.size(), 4U);
  BOOST_REQUIRE_EQUAL(result.decodeStateSnapshots.size(), 2U);
  for (const auto& state : result.decodeStateSnapshots) {
    BOOST_CHECK_EQUAL(state.commits, 4U);
    BOOST_CHECK_EQUAL(state.hits, 3U);
    BOOST_CHECK_EQUAL(state.misses, 0U);
    BOOST_CHECK_EQUAL(state.entries, 0U);
    BOOST_CHECK_EQUAL(state.pinnedEntries, 0U);
    BOOST_CHECK_EQUAL(state.candidates, 0U);
    BOOST_CHECK_EQUAL(state.cleanups, 1U);
  }
  BOOST_CHECK(result.events.front().find("\"tokenId\":4") != std::string::npos);
  BOOST_CHECK(result.events.back().find("\"tokenId\":7") != std::string::npos);
  BOOST_CHECK(result.finalPayload.find(
    "\"tokenIds\":[4,5,6,7]") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(Spec175NativeTinyOnnxI03FourProviderEpochCoordinator)
{
  const auto result = runSpec175NativeTinyFourProviderCase(false);
  BOOST_TEST_MESSAGE("Spec175 I03 ackCandidates=" << result.ackCandidates
                    << " ackClosed=" << result.ackClosed
                    << " planCommitted=" << result.planCommitted
                    << " streamedContext=" << result.streamedContext
                    << " completed=" << result.completed
                    << " failed=" << result.failed
                    << " timedOut=" << result.timedOut
                    << " providerCompletions="
                    << result.providerCoordinatorCompletions
                    << " providerFailures=" << result.providerFailures
                    << " events=" << result.events.size()
                    << " oracleFinal=" << result.finalPayload
                    << " oracleFirstEvent="
                    << (result.events.empty() ? std::string() : result.events.front())
                    << " oracleLastEvent="
                    << (result.events.empty() ? std::string() : result.events.back())
                    << " oracleEvents=" << spec175EventOracle(result.events)
                    << " error=" << result.error);
  BOOST_REQUIRE_EQUAL(result.ackCandidates, 4U);
  BOOST_REQUIRE(result.ackClosed);
  BOOST_REQUIRE(result.planCommitted);
  BOOST_REQUIRE(result.streamedContext);
  BOOST_REQUIRE(!result.failed);
  BOOST_REQUIRE(!result.timedOut);
  BOOST_REQUIRE(result.completed);
  BOOST_REQUIRE_EQUAL(result.providerCoordinatorCompletions, 4U);
  BOOST_REQUIRE_EQUAL(result.providerFailures, 0U);
  BOOST_REQUIRE_EQUAL(result.events.size(), 8U);
  BOOST_REQUIRE_EQUAL(result.decodeStateSnapshots.size(), 4U);
  for (const auto& state : result.decodeStateSnapshots) {
    BOOST_CHECK_EQUAL(state.commits, 8U);
    BOOST_CHECK_EQUAL(state.hits, 7U);
    BOOST_CHECK_EQUAL(state.misses, 0U);
    BOOST_CHECK_EQUAL(state.entries, 0U);
    BOOST_CHECK_EQUAL(state.pinnedEntries, 0U);
    BOOST_CHECK_EQUAL(state.candidates, 0U);
    BOOST_CHECK_EQUAL(state.cleanups, 1U);
  }
  BOOST_CHECK(result.events.front().find("\"tokenId\":4") != std::string::npos);
  BOOST_CHECK(result.events.back().find("\"tokenId\":2") != std::string::npos);
  BOOST_CHECK(result.finalPayload.find(
    "\"tokenIds\":[4,5,6,7,8,9,10,2]") != std::string::npos);
  BOOST_CHECK(result.events.front().find(
    "\"textDelta\":\"token-4\"") != std::string::npos);
  BOOST_CHECK(result.finalPayload.find(
    "\"text\":\"token-4 token-5 token-6 token-7 token-8 token-9 token-10 token-2\"") !=
              std::string::npos);
}

BOOST_AUTO_TEST_CASE(Spec175NativeTinyOnnxI04ReordersEventThreeAfterFour)
{
  Spec175NativeTinyCaseOptions options;
  options.caseId = "i04";
  options.fault = Spec175NativeTinyFault::ReorderEvent3After4;
  const auto result = runSpec175NativeTinyMultiProviderCase(4, std::move(options));
  BOOST_TEST_MESSAGE("Spec175 I04 completed=" << result.completed
                    << " failed=" << result.failed
                    << " publicationReorders="
                    << result.publicationReorders
                    << " events=" << result.events.size()
                    << " error=" << result.error);
  BOOST_REQUIRE(result.ackClosed);
  BOOST_REQUIRE(result.planCommitted);
  BOOST_REQUIRE(!result.failed);
  BOOST_REQUIRE(!result.timedOut);
  BOOST_REQUIRE(result.completed);
  BOOST_REQUIRE_EQUAL(result.ackCandidates, 4U);
  BOOST_REQUIRE_EQUAL(result.providerCoordinatorCompletions, 4U);
  BOOST_REQUIRE_EQUAL(result.providerFailures, 0U);
  BOOST_REQUIRE_EQUAL(result.publicationSuppressions, 1U);
  BOOST_REQUIRE_EQUAL(result.publicationReorders, 1U);
  BOOST_REQUIRE_EQUAL(result.completionCallbacks, 1U);
  BOOST_REQUIRE_EQUAL(result.events.size(), 8U);
  const std::vector<std::uint64_t> expectedTokens{4, 5, 6, 7, 8, 9, 10, 2};
  for (std::size_t index = 0; index < result.events.size(); ++index) {
    const auto event = nativeParseJson(result.events[index]);
    BOOST_CHECK_EQUAL(event.at("tokenEpoch").get<std::uint64_t>(), index + 1);
    BOOST_CHECK_EQUAL(event.at("tokenId").get<std::uint64_t>(), expectedTokens[index]);
  }
  BOOST_CHECK(nativeParseJson(result.finalPayload).at("tokenIds") == expectedTokens);
  BOOST_REQUIRE_EQUAL(result.decodeStateSnapshots.size(), 4U);
  for (const auto& state : result.decodeStateSnapshots) {
    BOOST_CHECK_EQUAL(state.commits, 8U);
    BOOST_CHECK_EQUAL(state.hits, 7U);
    BOOST_CHECK_EQUAL(state.misses, 0U);
    BOOST_CHECK_EQUAL(state.entries, 0U);
    BOOST_CHECK_EQUAL(state.pinnedEntries, 0U);
    BOOST_CHECK_EQUAL(state.candidates, 0U);
    BOOST_CHECK_EQUAL(state.cleanups, 1U);
  }
}

BOOST_AUTO_TEST_CASE(Spec175NativeTinyOnnxI05SuppressesDuplicateEventFour)
{
  const auto result = runSpec175NativeTinyTwoProviderCase(
    "i05", Spec175NativeTinyFault::DuplicateEvent4);
  BOOST_TEST_MESSAGE("Spec175 I05 completed=" << result.completed
                    << " failed=" << result.failed
                    << " publicationDuplicates="
                    << result.publicationDuplicates
                    << " events=" << result.events.size()
                    << " error=" << result.error);
  BOOST_REQUIRE(result.ackClosed);
  BOOST_REQUIRE(result.planCommitted);
  BOOST_REQUIRE(!result.failed);
  BOOST_REQUIRE(!result.timedOut);
  BOOST_REQUIRE(result.completed);
  BOOST_REQUIRE_EQUAL(result.publicationDuplicates, 1U);
  BOOST_REQUIRE_EQUAL(result.events.size(), 8U);
}

BOOST_AUTO_TEST_CASE(Spec175DataV1ExactDependencySurvivesSuppressedSvsUpdates)
{
  Spec175NativeTinyCaseOptions options;
  options.caseId = "data-v1-exact-without-peer-sync";
  options.suppressProviderPeerSyncAfterCommit = true;
  const auto result = runSpec175NativeTinyMultiProviderCase(
    2, std::move(options));
  BOOST_TEST_MESSAGE("Spec175 exact dependency completed=" << result.completed
                    << " failed=" << result.failed
                    << " events=" << result.events.size()
                    << " error=" << result.error);
  BOOST_REQUIRE(result.ackClosed);
  BOOST_REQUIRE(result.planCommitted);
  BOOST_REQUIRE(!result.failed);
  BOOST_REQUIRE(!result.timedOut);
  BOOST_REQUIRE(result.completed);
  BOOST_REQUIRE_EQUAL(result.events.size(), 8U);
}

BOOST_AUTO_TEST_CASE(Spec217NativeRoleFailureTerminatesRequesterStream)
{
  for (const auto fault : {Spec175NativeTinyFault::NativeFirstRoleFailure,
                           Spec175NativeTinyFault::NativeFinalRoleFailure}) {
    BOOST_TEST_CONTEXT(static_cast<int>(fault)) {
      const auto caseId = "spec217-native-failure-" +
        std::to_string(static_cast<int>(fault));
      const auto result = runSpec175NativeTinyTwoProviderCase(
        caseId, fault);
      BOOST_REQUIRE(result.ackClosed);
      BOOST_REQUIRE(result.planCommitted);
      BOOST_REQUIRE(!result.completed);
      BOOST_REQUIRE(!result.timedOut);
      BOOST_REQUIRE(!result.cancelled);
      // Failure observers also populate result.failed. Only the real Core
      // error callback proves that the requester received a terminal failure.
      BOOST_REQUIRE_EQUAL(result.streamErrorCallbacks, 1U);
      BOOST_CHECK(result.errorCode == StreamedInvocationErrorCode::ProviderFailure);
      BOOST_CHECK(result.error.find("SPEC217_NATIVE_COORDINATOR_FAILURE") !=
                  std::string::npos);
      BOOST_CHECK(result.errorRequestId == ndn::Name("/spec175-native-tiny-" + caseId));
      BOOST_REQUIRE(!result.injectedFailureProviderName.empty());
      BOOST_CHECK(result.errorProviderName == result.injectedFailureProviderName);
      BOOST_CHECK(result.events.empty());
      BOOST_CHECK(result.finalPayload.empty());
      BOOST_CHECK_GE(result.providerFailures, 1U);
    }
  }
}

BOOST_AUTO_TEST_CASE(Spec175NativeTinyOnnxI06RetriesFirstLostEventFive)
{
  const auto result = runSpec175NativeTinyTwoProviderCase(
    "i06", Spec175NativeTinyFault::DropFirstEvent5Data);
  BOOST_TEST_MESSAGE("Spec175 I06 completed=" << result.completed
                    << " failed=" << result.failed
                    << " droppedData="
                    << result.bridgeStats.droppedStreamDataPackets
                    << " events=" << result.events.size()
                    << " error=" << result.error);
  BOOST_REQUIRE(result.ackClosed);
  BOOST_REQUIRE(result.planCommitted);
  BOOST_REQUIRE(!result.failed);
  BOOST_REQUIRE(!result.timedOut);
  BOOST_REQUIRE(result.completed);
  BOOST_REQUIRE_EQUAL(result.publicationSuppressions, 1U);
  BOOST_REQUIRE_EQUAL(result.bridgeStats.droppedStreamDataPackets, 1U);
  BOOST_REQUIRE_EQUAL(result.events.size(), 8U);
  BOOST_CHECK(result.finalPayload.find(
    "\"tokenIds\":[4,5,6,7,8,9,10,2]") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(Spec175NativeTinyOnnxI07FailsEveryUnavailableEventFiveMode)
{
  const auto verifyFailure = [] (const Spec175NativeTinyStreamResult& result,
                                 const std::string& subcase) {
    BOOST_TEST_CONTEXT(subcase) {
      BOOST_REQUIRE(result.ackClosed);
      BOOST_REQUIRE(result.planCommitted);
      BOOST_REQUIRE(!result.completed);
      BOOST_REQUIRE(!result.timedOut);
      BOOST_REQUIRE(result.failed);
      BOOST_CHECK(result.errorCode == StreamedInvocationErrorCode::EventTimeout);
      BOOST_CHECK_EQUAL(result.errorExpectedCursor, 5U);
      BOOST_CHECK(!result.errorRequestId.empty());
      BOOST_CHECK(!result.errorProviderName.empty());
      BOOST_CHECK(result.errorProviderName.toUri().front() == '/');
      BOOST_CHECK(result.error.find("gap exceeded retry budget") !=
                  std::string::npos);
    }
  };

  const auto neverRetained = runSpec175NativeTinyTwoProviderCase(
    "i07-never-retained", Spec175NativeTinyFault::NeverRetainedEvent5);
  BOOST_TEST_MESSAGE("Spec175 I07 never-retained suppressions="
                    << neverRetained.retentionSuppressions
                    << " error=" << neverRetained.error);
  verifyFailure(neverRetained, "never-retained");
  BOOST_REQUIRE_EQUAL(neverRetained.retentionSuppressions, 1U);

  const auto retentionExpired = runSpec175NativeTinyTwoProviderCase(
    "i07-retention-expired", Spec175NativeTinyFault::RetentionExpiredEvent5);
  BOOST_TEST_MESSAGE("Spec175 I07 retention-expired publicationSuppressions="
                    << retentionExpired.publicationSuppressions
                    << " retentionExpirations="
                    << retentionExpired.retentionExpirations
                    << " droppedInterests="
                    << retentionExpired.bridgeStats.droppedStreamInterests
                    << " error=" << retentionExpired.error);
  verifyFailure(retentionExpired, "retention-expired");
  BOOST_REQUIRE_EQUAL(retentionExpired.publicationSuppressions, 1U);
  BOOST_REQUIRE_EQUAL(retentionExpired.retentionExpirations, 1U);
  BOOST_REQUIRE_GE(retentionExpired.bridgeStats.droppedStreamInterests, 1U);

  const auto endBeforeGap = runSpec175NativeTinyTwoProviderCase(
    "i07-end-before-gap", Spec175NativeTinyFault::EndBeforeGapEvent5);
  BOOST_TEST_MESSAGE("Spec175 I07 end-before-gap droppedData="
                    << endBeforeGap.bridgeStats.droppedStreamDataPackets
                    << " error=" << endBeforeGap.error);
  verifyFailure(endBeforeGap, "end-before-gap");
  BOOST_REQUIRE_EQUAL(endBeforeGap.publicationSuppressions, 1U);
  BOOST_REQUIRE_GE(endBeforeGap.bridgeStats.droppedStreamDataPackets, 1U);
}

BOOST_AUTO_TEST_CASE(Spec175NativeTinyOnnxI08CancelsAfterThirdEvent)
{
  const auto result = runSpec175NativeTinyTwoProviderCase(
    "i08", Spec175NativeTinyFault::CancelAfterThirdEvent);
  BOOST_TEST_MESSAGE("Spec175 I08 cancelled=" << result.cancelled
                    << " completed=" << result.completed
                    << " failed=" << result.failed
                    << " events=" << result.events.size());
  BOOST_REQUIRE(result.ackClosed);
  BOOST_REQUIRE(result.planCommitted);
  BOOST_REQUIRE(result.cancelled);
  BOOST_REQUIRE(!result.completed);
  BOOST_REQUIRE(!result.failed);
  BOOST_REQUIRE(!result.timedOut);
  BOOST_REQUIRE_GE(result.providerCoordinatorCompletions + result.providerFailures,
                   2U);
  // Cancellation is issued synchronously when the third event is delivered;
  // no fourth event may cross the terminal guard.
  BOOST_REQUIRE_EQUAL(result.events.size(), 3U);
  BOOST_REQUIRE_EQUAL(result.decodeStateSnapshots.size(), 2U);
  for (const auto& state : result.decodeStateSnapshots) {
    BOOST_CHECK_EQUAL(state.entries, 0U);
    BOOST_CHECK_EQUAL(state.pinnedEntries, 0U);
    BOOST_CHECK_EQUAL(state.candidates, 0U);
    BOOST_CHECK_EQUAL(state.cleanups, 1U);
  }
}

BOOST_AUTO_TEST_CASE(Spec175NativeTinyOnnxExpiredDeadlineCleansProviderState)
{
  const auto result = runSpec175NativeTinyTwoProviderCase(
    "expired-deadline", Spec175NativeTinyFault::ExpiredDeadline);
  BOOST_TEST_MESSAGE("Spec175 expired deadline ackClosed=" << result.ackClosed
                    << " planCommitted=" << result.planCommitted
                    << " timedOut=" << result.timedOut
                    << " failed=" << result.failed
                    << " providerFailures=" << result.providerFailures
                    << " events=" << result.events.size()
                    << " error=" << result.error);
  BOOST_REQUIRE(result.ackClosed);
  BOOST_REQUIRE(result.planCommitted);
  BOOST_REQUIRE(!result.completed);
  BOOST_REQUIRE(result.timedOut || result.failed);
  BOOST_REQUIRE_EQUAL(result.providerFailures, 0U);
  BOOST_REQUIRE_EQUAL(result.providerCoordinatorCompletions, 0U);
  BOOST_REQUIRE(result.error.find("REQUEST_DEADLINE") != std::string::npos);
  BOOST_REQUIRE(result.coreDeadlineFailures.empty());
  BOOST_REQUIRE(result.events.empty());
  BOOST_REQUIRE_EQUAL(result.decodeStateSnapshots.size(), 2U);
  for (const auto& state : result.decodeStateSnapshots) {
    BOOST_CHECK_EQUAL(state.commits, 0U);
    BOOST_CHECK_EQUAL(state.entries, 0U);
    BOOST_CHECK_EQUAL(state.pinnedEntries, 0U);
    BOOST_CHECK_EQUAL(state.candidates, 0U);
  }
}

BOOST_AUTO_TEST_CASE(Spec175NativeTinyOnnxI09RejectsTamperAndWithholdsUnselectedGrant)
{
  Spec175NativeTinyCaseOptions options;
  options.caseId = "i09";
  options.extraUnselectedProvider = true;
  options.fault = Spec175NativeTinyFault::TamperEventOneSignature;
  const auto result = runSpec175NativeTinyMultiProviderCase(2, std::move(options));
  BOOST_TEST_MESSAGE("Spec175 I09 ackCandidates=" << result.ackCandidates
                    << " streamedProviders=" << result.streamedProviderCount
                    << " unselectedExecutions="
                    << result.unselectedProviderExecutions
                    << " tamperedPublications=" << result.tamperedPublications
                    << " providerCompletions="
                    << result.providerCoordinatorCompletions
                    << " providerFailures=" << result.providerFailures
                    << " error=" << result.error);
  BOOST_REQUIRE_EQUAL(result.ackCandidates, 3U);
  BOOST_REQUIRE(result.ackClosed);
  BOOST_REQUIRE(result.planCommitted);
  BOOST_REQUIRE(!result.completed);
  BOOST_REQUIRE(!result.timedOut);
  BOOST_REQUIRE(result.failed);
  BOOST_REQUIRE_EQUAL(result.providerCoordinatorCompletions, 2U);
  BOOST_REQUIRE_EQUAL(result.providerFailures, 0U);
  BOOST_REQUIRE_EQUAL(result.streamedProviderCount, 1U);
  BOOST_REQUIRE(result.streamedContext);
  BOOST_REQUIRE_EQUAL(result.unselectedProviderExecutions, 0U);
  BOOST_REQUIRE_EQUAL(result.tamperedPublications, 1U);
  BOOST_REQUIRE(result.events.empty());
  BOOST_CHECK(result.errorCode == StreamedInvocationErrorCode::InvalidSignature);
  BOOST_CHECK_EQUAL(result.errorExpectedCursor, 1U);
  BOOST_CHECK_EQUAL(result.errorRequestId, ndn::Name("/spec175-native-tiny-i09"));
}

BOOST_AUTO_TEST_CASE(Spec175NativeTinyOnnxI10ContainsThirdCallbackFailure)
{
  const auto result = runSpec175NativeTinyTwoProviderCase(
    "i10", Spec175NativeTinyFault::CallbackThrowsAtThirdEvent);
  BOOST_TEST_MESSAGE("Spec175 I10 completed=" << result.completed
                    << " failed=" << result.failed
                    << " events=" << result.events.size()
                    << " error=" << result.error);
  BOOST_REQUIRE(result.ackClosed);
  BOOST_REQUIRE(result.planCommitted);
  BOOST_REQUIRE(!result.completed);
  BOOST_REQUIRE(!result.timedOut);
  BOOST_REQUIRE(result.failed);
  BOOST_REQUIRE_EQUAL(result.providerCoordinatorCompletions, 2U);
  BOOST_REQUIRE_EQUAL(result.events.size(), 3U);
  BOOST_CHECK(result.errorCode ==
              StreamedInvocationErrorCode::ApplicationCallbackFailed);
  BOOST_CHECK_EQUAL(result.errorExpectedCursor, 4U);
  BOOST_CHECK_EQUAL(result.errorRequestId, ndn::Name("/spec175-native-tiny-i10"));
}

BOOST_AUTO_TEST_CASE(Spec175NativeTinyOnnxI11BoundsCapacityOneSlowConsumer)
{
  const auto result = runSpec175NativeTinyTwoProviderCase(
    "i11", Spec175NativeTinyFault::SlowConsumerCapacityOne);
  BOOST_TEST_MESSAGE("Spec175 I11 completed=" << result.completed
                    << " events=" << result.events.size()
                    << " publisherHighWater="
                    << result.publisherQueueHighWater
                    << " callbackQueueHighWater="
                    << result.callbackQueueHighWater
                    << " callbackConcurrencyHighWater="
                    << result.callbackConcurrencyHighWater
                    << " error=" << result.error);
  BOOST_REQUIRE(result.ackClosed);
  BOOST_REQUIRE(result.planCommitted);
  BOOST_REQUIRE(!result.failed);
  BOOST_REQUIRE(!result.timedOut);
  BOOST_REQUIRE(result.completed);
  BOOST_REQUIRE_EQUAL(result.providerCoordinatorCompletions, 2U);
  BOOST_REQUIRE_EQUAL(result.events.size(), 8U);
  BOOST_REQUIRE_EQUAL(result.publisherQueueHighWater, 1U);
  BOOST_REQUIRE_EQUAL(result.callbackQueueHighWater, 1U);
  BOOST_REQUIRE_EQUAL(result.callbackConcurrencyHighWater, 1U);
  BOOST_CHECK(result.finalPayload.find(
    "\"tokenIds\":[4,5,6,7,8,9,10,2]") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(Spec175NativeTinyOnnxI12ProviderUnavailableAfterEvent3WithReplacement)
{
  const auto result = runSpec175NativeTinyReplacementCase();
  BOOST_TEST_MESSAGE("Spec175 I12 requests=" << result.requestPublicationCount
                    << " completed=" << result.completed
                    << " failed=" << result.failed
                    << " events=" << result.events.size()
                    << " replacementExecutions="
                    << result.replacementProviderExecutions
                    << " replacementEventsPublished="
                    << result.replacementEventsPublished
                    << " coordinators=" << result.providerCoordinatorCompletions
                    << " suppressed=" << result.publicationSuppressions
                    << " errorCode=" << static_cast<int>(result.errorCode)
                    << " expectedCursor=" << result.errorExpectedCursor
                    << " errorRequest=" << result.errorRequestId
                    << " errorProvider=" << result.errorProviderName
                    << " error=" << result.error);
  BOOST_REQUIRE_EQUAL(result.requestPublicationCount, 2U);
  BOOST_REQUIRE(result.ackClosed);
  BOOST_REQUIRE(result.recoveryAckClosed);
  BOOST_REQUIRE(result.planCommitted);
  BOOST_REQUIRE(!result.failed);
  BOOST_REQUIRE(!result.timedOut);
  BOOST_REQUIRE(result.completed);
  // The first consumer is fenced when the terminal Provider disappears;
  // require a delivered post-reselection event without claiming that the
  // pre-failure callback prefix was replayed to the application.
  BOOST_REQUIRE_GE(result.events.size(), 1U);
  BOOST_REQUIRE_EQUAL(result.replacementProviderExecutions, 1U);
  BOOST_REQUIRE_EQUAL(result.providerTransportDetachments, 1U);
  BOOST_REQUIRE_GE(result.providerCoordinatorCompletions, 2U);
  BOOST_REQUIRE_GE(result.publicationSuppressions, 1U);
  BOOST_CHECK(result.finalPayload.find(
    "\"tokenIds\":[4,5,6,7]") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(Spec175NativeTinyOnnxI16SeededUnicodeAndSplitStop)
{
  Spec175NativeTinyCaseOptions options;
  options.caseId = "i16-seeded-unicode-stop";
  options.samplingMode = "SeededTopKTopP";
  options.samplingTemperature = 1.0;
  options.samplingTopK = 3;
  options.samplingTopP = 0.95;
  options.samplingRepetitionPenalty = 1.0;
  options.samplingSeed = 42;
  options.stopStrings = {"好🙂"};
  options.tokenizerPath = findSpec175TinyUnicodeTokenizer();
  options.tokenizerDigest =
    "sha256:90db6ef1a0f74a22133269b170a5a4c08a5a4c0d5a76a746614f779e5b2f2404";
  BOOST_REQUIRE(!options.tokenizerPath.empty());

  const auto result = runSpec175NativeTinyMultiProviderCase(4, std::move(options));
  BOOST_TEST_MESSAGE("Spec175 I16 seeded-unicode-stop completed=" << result.completed
                    << " failed=" << result.failed
                    << " timedOut=" << result.timedOut
                    << " providerCompletions="
                    << result.providerCoordinatorCompletions
                    << " providerFailures=" << result.providerFailures
                    << " events=" << result.events.size()
                    << " oracleFinal=" << result.finalPayload
                    << " oracleFirstEvent="
                    << (result.events.empty() ? std::string() : result.events.front())
                    << " oracleLastEvent="
                    << (result.events.empty() ? std::string() : result.events.back())
                    << " oracleEvents=" << spec175EventOracle(result.events)
                    << " error=" << result.error);
  BOOST_REQUIRE(result.ackClosed);
  BOOST_REQUIRE(result.planCommitted);
  BOOST_REQUIRE(result.streamedContext);
  BOOST_REQUIRE(!result.failed);
  BOOST_REQUIRE(!result.timedOut);
  BOOST_REQUIRE(result.completed);
  BOOST_REQUIRE_EQUAL(result.providerCoordinatorCompletions, 4U);
  BOOST_REQUIRE_EQUAL(result.providerFailures, 0U);
  BOOST_REQUIRE_EQUAL(result.events.size(), 3U);
  BOOST_CHECK(result.events[0].find("\"tokenId\":4") != std::string::npos);
  BOOST_CHECK(result.events[0].find("\"textDelta\":\"你\"") !=
              std::string::npos);
  BOOST_CHECK(result.events[1].find("\"tokenId\":5") != std::string::npos);
  BOOST_CHECK(result.events[1].find("\"textDelta\":\"好\"") !=
              std::string::npos);
  BOOST_CHECK(result.events[2].find("\"tokenId\":6") != std::string::npos);
  BOOST_CHECK(result.events[2].find("\"textDelta\":\"🙂\"") !=
              std::string::npos);
  BOOST_CHECK(result.events[2].find("\"finishHint\":\"STOP_SEQUENCE\"") !=
              std::string::npos);
  BOOST_CHECK(result.finalPayload.find(
    "\"tokenIds\":[4,5,6]") != std::string::npos);
  BOOST_CHECK(result.finalPayload.find(
    "\"finishReason\":\"stop_sequence\"") != std::string::npos);
  BOOST_CHECK(result.finalPayload.find("\"text\":\"你好🙂\"") !=
              std::string::npos);
}

BOOST_AUTO_TEST_CASE(Spec175NativeTinyOnnxI13ProviderUnavailableAfterEvent3NoReplacement)
{
  const auto result = runSpec175NativeTinyTwoProviderCase(
    "i13", Spec175NativeTinyFault::ProviderUnavailableAfterEvent3);
  BOOST_TEST_MESSAGE("Spec175 I13 requests=" << result.requestPublicationCount
                    << " completed=" << result.completed
                    << " failed=" << result.failed
                    << " events=" << result.events.size()
                    << " transportDetachments="
                    << result.providerTransportDetachments
                    << " suppressed=" << result.publicationSuppressions
                    << " droppedData=" << result.bridgeStats.droppedStreamDataPackets
                    << " droppedInterests=" << result.bridgeStats.droppedStreamInterests
                    << " error=" << result.error);
  BOOST_REQUIRE_EQUAL(result.requestPublicationCount, 1U);
  BOOST_REQUIRE(result.ackClosed);
  BOOST_REQUIRE(result.planCommitted);
  BOOST_REQUIRE(!result.completed);
  BOOST_REQUIRE(result.failed || result.timedOut);
  BOOST_REQUIRE_EQUAL(result.providerTransportDetachments, 1U);
  BOOST_REQUIRE_EQUAL(result.events.size(), 3U);
  if (result.failed) {
    BOOST_CHECK(result.errorCode == StreamedInvocationErrorCode::EventTimeout);
    BOOST_CHECK_EQUAL(result.errorExpectedCursor, 4U);
    BOOST_CHECK_EQUAL(result.errorRequestId,
                      ndn::Name("/spec175-native-tiny-i13"));
    BOOST_CHECK(!result.errorProviderName.empty());
  }
}

BOOST_AUTO_TEST_CASE(Spec175NativeTinyOnnxI15PermutedRoleProviderMap)
{
  const auto result = runSpec175NativeTinyFourProviderCase(true);
  BOOST_TEST_MESSAGE("Spec175 I15 ackCandidates=" << result.ackCandidates
                    << " ackClosed=" << result.ackClosed
                    << " planCommitted=" << result.planCommitted
                    << " streamedContext=" << result.streamedContext
                    << " completed=" << result.completed
                    << " failed=" << result.failed
                    << " timedOut=" << result.timedOut
                    << " providerCompletions="
                    << result.providerCoordinatorCompletions
                    << " providerFailures=" << result.providerFailures
                    << " permutedRoleProviderMap="
                    << result.permutedRoleProviderMap
                    << " events=" << result.events.size()
                    << " error=" << result.error);
  BOOST_REQUIRE_EQUAL(result.ackCandidates, 4U);
  BOOST_REQUIRE(result.ackClosed);
  BOOST_REQUIRE(result.planCommitted);
  BOOST_REQUIRE(result.streamedContext);
  BOOST_REQUIRE(!result.failed);
  BOOST_REQUIRE(!result.timedOut);
  BOOST_REQUIRE(result.completed);
  BOOST_REQUIRE_EQUAL(result.providerCoordinatorCompletions, 4U);
  BOOST_REQUIRE_EQUAL(result.providerFailures, 0U);
  BOOST_REQUIRE(result.permutedRoleProviderMap);
  BOOST_REQUIRE_EQUAL(result.events.size(), 8U);
  BOOST_CHECK(result.events.front().find("\"tokenId\":4") != std::string::npos);
  BOOST_CHECK(result.events.back().find("\"tokenId\":2") != std::string::npos);
  BOOST_CHECK(result.finalPayload.find(
    "\"tokenIds\":[4,5,6,7,8,9,10,2]") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(ProductionNativeHandlersRejectTamperedD2bCapability)
{
  runProductionNativeD2bCase(true);
}

BOOST_AUTO_TEST_CASE(ProductionNativeHandlersRunD2h121ToOracleResponse)
{
  test::BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Inference/D2h121NativeE2e");
  profile.providerCount = 2;
  test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();

  std::vector<ndn::signal::ScopedConnection> providerPeerBridges;
  for (size_t source = 0; source < environment.providerCount(); ++source) {
    for (size_t destination = 0; destination < environment.providerCount(); ++destination) {
      if (source == destination) {
        continue;
      }
      providerPeerBridges.emplace_back(
        environment.providerFace(source).onSendInterest.connect(
          [&environment, destination] (const ndn::Interest& interest) {
            environment.providerFace(destination).receive(interest);
          }));
      providerPeerBridges.emplace_back(
        environment.providerFace(source).onSendData.connect(
          [&environment, destination] (const ndn::Data& data) {
            environment.providerFace(destination).receive(data);
          }));
    }
  }

  const auto serviceName = environment.profile().serviceName;
  const auto requesterName = environment.user().getName();
  const std::array<ndn::Name, 2> providerNames{{
    environment.provider(0).getName(), environment.provider(1).getName(),
  }};
  auto provider0Prefix = environment.provider(0).getName();
  provider0Prefix.append("provider").append("0");
  auto provider1Prefix = environment.provider(1).getName();
  provider1Prefix.append("provider").append("0");
  const ndn::Name requestId("/d2h-121-native-e2e");
  const auto planDigest = "sha256:" + std::string(64, '1');
  const auto layout0 = "sha256:" + std::string(64, '2');
  const auto layout1 = "sha256:" + std::string(64, '3');
  const auto layout2 = "sha256:" + std::string(64, '4');
  const auto tensor0 = "sha256:" + std::string(64, '5');
  const auto tensor1 = "sha256:" + std::string(64, '6');

  const std::array<std::vector<std::string>, 2> localRoles{{
    {"S0R0", "S1R0"}, {"S1R1", "S2R0"},
  }};
  // This legacy D2h compatibility case intentionally colocates dependent
  // rank roles on each Provider.  The current placement baseline assigns one
  // role per Provider, but the compatibility gate must still avoid creating
  // an artificial single-worker deadlock when external assignment fetches
  // complete out of order.
  for (size_t provider = 0; provider < localRoles.size(); ++provider) {
    environment.provider(provider).setHandlerThreads(
      localRoles[provider].size());
  }
  NativeProviderAssignment assignment;
  for (size_t provider = 0; provider < localRoles.size(); ++provider) {
    for (const auto& role : localRoles[provider]) {
      assignment.providerByRole[role] = providerNames[provider].toUri();
    }
  }

  auto redistribution = [&] (std::vector<std::uint64_t> producers,
                              std::vector<std::uint64_t> consumers,
                              std::string tensor,
                              std::string operation,
                              std::string sourceLayout,
                              std::string targetLayout,
                              std::string integrity) {
    RedistributionSpec value;
    value.producerRanks = std::move(producers);
    value.consumerRanks = std::move(consumers);
    value.tensor = std::move(tensor);
    value.operation = std::move(operation);
    value.epoch = "epoch-1";
    value.integrityDigest = std::move(integrity);
    value.sourceLayoutDigest = std::move(sourceLayout);
    value.targetLayoutDigest = std::move(targetLayout);
    value.axis = 1;
    value.temporaryMemoryBytes = 64U * 1024U;
    value.completeOutput = true;
    return value;
  };

  NativeDependencySpec scatter(
    {"S0R0"}, {"S1R0", "S1R1"}, "boundary-0", "/activation",
    "{producerProvider}/NDNSF/DI/DATA/{sessionId}/{keyScope}/{producerRole}");
  scatter.expectedSegments = 0;
  scatter.tensors = {"activation-0"};
  scatter.useNdnsfDataV1 = true;
  scatter.collectiveOperationIndex = 0;
  scatter.collectiveSourceLayoutDigest = layout0;
  scatter.collectiveTargetLayoutDigest = layout1;
  scatter.collectiveTensorDigest = tensor0;
  scatter.redistributions = {redistribution(
    {0}, {1, 2}, "activation-0", "SCATTER", layout0, layout1, tensor0)};

  NativeDependencySpec gather(
    {"S1R0", "S1R1"}, {"S2R0"}, "boundary-1", "/activation",
    "{producerProvider}/NDNSF/DI/DATA/{sessionId}/{keyScope}/{producerRole}");
  gather.expectedSegments = 0;
  gather.tensors = {"activation-1"};
  gather.useNdnsfDataV1 = true;
  gather.collectiveOperationIndex = 1;
  gather.collectiveSourceLayoutDigest = layout1;
  gather.collectiveTargetLayoutDigest = layout2;
  gather.collectiveTensorDigest = tensor1;
  gather.redistributions = {redistribution(
    {1, 2}, {3}, "activation-1", "GATHER", layout1, layout2, tensor1)};

  NativeExecutionPlan plan;
  plan.serviceName = serviceName.toUri();
  plan.modelName = "d2h-121-native-e2e";
  plan.executionPolicy = "DATA_DRIVEN_V2";
  plan.roles = {"S0R0", "S1R0", "S1R1", "S2R0"};
  plan.dependencies = {scatter, gather};

  GroupOperationV1 scatterOperation;
  scatterOperation.operationIndex = 0;
  scatterOperation.kind = "SCATTER";
  scatterOperation.producerRanks = {"0"};
  scatterOperation.consumerRanks = {"0", "1"};
  scatterOperation.tensorLayoutDigest = layout1;
  scatterOperation.maxBytes = 64U * 1024U;
  scatterOperation.maxSegments = 16;
  GroupOperationV1 gatherOperation;
  gatherOperation.operationIndex = 1;
  gatherOperation.kind = "GATHER";
  gatherOperation.producerRanks = {"0", "1"};
  gatherOperation.consumerRanks = {"1"};
  gatherOperation.tensorLayoutDigest = layout2;
  gatherOperation.maxBytes = 64U * 1024U;
  gatherOperation.maxSegments = 16;
  ProviderGroupCoordinator capabilitySealer(makeD2bCoordinatorOptions());
  const auto capability = capabilitySealer.createCapability(
    requestId.toUri(), "attempt-1", planDigest, "group-d2h-121", 1,
    {{providerNames[0].toUri(), 0, "offer-p0", providerNames[0].toUri()},
     {providerNames[1].toUri(), 1, "offer-p1", providerNames[1].toUri()}},
    {scatterOperation, gatherOperation}, 128U * 1024U, 3000, 12000);
  const auto capabilityHex = bytesToHex(
    ProviderGroupCoordinator::encodeCapability(capability));

  auto observedMutex = std::make_shared<std::mutex>();
  auto observedRoles = std::make_shared<std::set<std::string>>();
  auto runnerFactory = makeHybridRedistributionRunnerFactory(
    observedMutex, observedRoles);
  std::array<std::atomic<bool>, 2> handlerEntered{};
  std::array<std::atomic<size_t>, 2> coordinatorFactoryCalls{};
  std::atomic<size_t> responsePublications{0};
  std::atomic<bool> timedOut{false};
  std::atomic<bool> responseCallback{false};
  std::string responseText;
  std::string responseError;
  std::mutex responseMutex;

  const auto artifactDigest = [] (size_t provider) {
    return "sha256:" + std::string(64, provider == 0 ? '7' : '8');
  };
  for (size_t provider = 0; provider < environment.providerCount(); ++provider) {
    auto& serviceProvider = environment.provider(provider);
    const auto responseKey = serviceProvider.prepareHybridSendKeyForTest(
      serviceName, "RESPONSE");
    environment.user().cacheHybridReceiveKeyForTest(
      responseKey.keyId, responseKey.epochId, responseKey.key);
    serviceProvider.markHybridResponseKeyWrappedForTest(serviceName);
    std::vector<NativeModelRunnerSpec> runnerSpecs;
    for (const auto& role : localRoles[provider]) {
      NativeModelRunnerSpec spec;
      spec.role = role;
      spec.kind = "hybrid-test";
      spec.backend = "onnxruntime";
      spec.path = "/integration-test/d2h-121";
      spec.metadata["test.providerName"] = providerNames[provider].toUri();
      spec.metadata["test.providerBootId"] =
        "d2h-121-boot-" + std::to_string(provider);
      spec.metadata["test.planDigest"] = planDigest;
      spec.metadata["test.artifactDigest"] = artifactDigest(provider);
      runnerSpecs.push_back(std::move(spec));
    }
    NativeProviderHandlerConfig config;
    config.plan = plan;
    config.assignment = assignment;
    config.runnerFactory = runnerFactory;
    config.runnerSpecs = runnerSpecs;
    config.finalResponseScope = "final-response";
    config.localProviderName = providerNames[provider].toUri();
    config.providerBootId = "d2h-121-boot-" + std::to_string(provider);
    config.planDigest = planDigest;
    config.fetchTimeoutMs = 5000;
    config.maxSegmentSize = 4096;
    config.freshnessMs = 60000;
    config.allowPreassembledV3Compatibility = true;
    config.groupCoordinatorFactory =
      [&, provider, localProvider = providerNames[provider].toUri()] (
          ServiceProvider::CollaborationContext& context,
          const std::map<std::string, std::string>& fields,
          const std::shared_ptr<NativeWorkStatistics>& statistics) {
        ++coordinatorFactoryCalls[provider];
        auto decoded = ProviderGroupCoordinator::decodeCapability(
          bytesFromHex(fields.at("groupCapabilityV1")));
        if (decoded.requestId != context.sessionId() ||
            decoded.planDigest != planDigest) {
          throw std::runtime_error("D2h group capability binding mismatch");
        }
        auto options = makeD2bCoordinatorOptions();
        options.workStatistics = statistics;
        options.localProvider = localProvider;
        auto coordinator = std::make_shared<ProviderGroupCoordinator>(
          std::move(options));
        coordinator->installCapability(std::move(decoded), {}, true);
        return coordinator;
      };
    auto runtime = makeNativeProviderCollaborationRuntime(std::move(config));
    auto nativeHandler = std::move(runtime.handler);
    serviceProvider.addCollaborationHandler(
      serviceName,
      [&, provider, nativeHandler = std::move(nativeHandler)] (
          ServiceProvider::CollaborationContext& context,
          const RequestMessage& request) mutable {
        handlerEntered[provider] = true;
        nativeHandler(context, request);
      });
  }

  if (!environment.user().getControllerVersion(environment.profile().serviceName))
    installSignedFixtureStatus(environment);
  environment.enableProductionIngressForTest();
  const auto assignmentKey = environment.user().prepareHybridSendKeyForTest(
    serviceName, "REQUEST-LARGE");
  for (size_t provider = 0; provider < environment.providerCount(); ++provider) {
    environment.provider(provider).cacheHybridReceiveKeyForTest(
      assignmentKey.keyId, assignmentKey.epochId, assignmentKey.key);
  }
  environment.userPubSub().subscribeToProducer(
    provider0Prefix,
    [&] (const ndn::svs::SVSPubSub::SubscriptionData& publication) {
      const auto response = parseResponseNameV2(publication.name);
      if (response && response->serviceName.equals(serviceName) &&
          response->requestId.equals(requestId)) {
        ++responsePublications;
      }
    },
    true);
  environment.userPubSub().subscribeToProducer(
    provider1Prefix,
    [&] (const ndn::svs::SVSPubSub::SubscriptionData& publication) {
      const auto response = parseResponseNameV2(publication.name);
      if (response && response->serviceName.equals(serviceName) &&
          response->requestId.equals(requestId)) {
        ++responsePublications;
      }
    },
    true);

  environment.user().setRequestPublisher(
    [&] (const ndn::Name&, const ndn::Name& requestName,
         const std::vector<ndn::Name>&, const ndn::Name&,
         const RequestMessage& request, size_t) {
      const auto requestBlock = request.WireEncode();
      const auto encrypted = makeTestHybridPublication(
        requestName, serviceName, requestId, requesterName, "REQUEST",
        ndn::Buffer(requestBlock.data(), requestBlock.size()));
      for (size_t provider = 0; provider < environment.providerCount(); ++provider) {
        environment.provider(provider).cacheHybridReceiveKeyForTest(
          encrypted.key.keyId, encrypted.key.epochId, encrypted.key.key);
      }
      environment.userPubSub().publish(
        requestName,
        ndn::span<const uint8_t>(encrypted.wire.data(), encrypted.wire.size()));
    });

  const auto redistributionJson = [&] (
      const std::string& producers,
      const std::string& consumers,
      const std::string& tensor,
      const std::string& operation,
      const std::string& sourceLayout,
      const std::string& targetLayout,
      const std::string& integrity) {
    return std::string("{\"producerRanks\":[") + producers +
      "],\"consumerRanks\":[" + consumers + "],\"tensor\":\"" + tensor +
      "\",\"operation\":\"" + operation +
      "\",\"epoch\":\"epoch-1\",\"integrityDigest\":\"" + integrity +
      "\",\"sourceLayoutDigest\":\"" + sourceLayout +
      "\",\"targetLayoutDigest\":\"" + targetLayout +
      "\",\"axis\":1,\"temporaryMemoryBytes\":65536," +
      "\"completeOutput\":true}";
  };
  const auto dependenciesJson =
    std::string("[{\"consumers\":[\"S1R0\",\"S1R1\"],") +
    "\"expected_segments\":0,\"key_scope\":\"boundary-0\"," +
    "\"object_name_template\":\"{producerProvider}/NDNSF/DI/DATA/{sessionId}/{keyScope}/{producerRole}\"," +
    "\"producers\":[\"S0R0\"],\"required\":true," +
    "\"tensors\":[\"activation-0\"],\"topic_prefix\":\"/activation\"," +
    "\"transportProfile\":\"NDNSF_DATA_V1\"," +
    "\"collectiveOperationIndex\":0,\"collectiveProducerRank\":\"0\"," +
    "\"collectiveSourceLayoutDigest\":\"" + layout0 +
    "\",\"collectiveTargetLayoutDigest\":\"" + layout1 +
    "\",\"collectiveTensorDigest\":\"" + tensor0 +
    "\",\"redistributions\":[" + redistributionJson(
      "0", "1,2", "activation-0", "SCATTER", layout0, layout1, tensor0) +
    "]},{\"consumers\":[\"S2R0\"],\"expected_segments\":0," +
    "\"key_scope\":\"boundary-1\"," +
    "\"object_name_template\":\"{producerProvider}/NDNSF/DI/DATA/{sessionId}/{keyScope}/{producerRole}\"," +
    "\"producers\":[\"S1R0\",\"S1R1\"],\"required\":true," +
    "\"tensors\":[\"activation-1\"],\"topic_prefix\":\"/activation\"," +
    "\"transportProfile\":\"NDNSF_DATA_V1\"," +
    "\"collectiveOperationIndex\":1,\"collectiveProducerRank\":\"0\"," +
    "\"collectiveSourceLayoutDigest\":\"" + layout1 +
    "\",\"collectiveTargetLayoutDigest\":\"" + layout2 +
    "\",\"collectiveTensorDigest\":\"" + tensor1 +
    "\",\"redistributions\":[" + redistributionJson(
      "1,2", "3", "activation-1", "GATHER", layout1, layout2, tensor1) + "]}]";

  const auto providerPrefixForRole = [&] (const std::string& role) {
    return (role == "S0R0" || role == "S1R0") ?
      providerNames[0].toUri() : providerNames[1].toUri();
  };
  const auto endpointFor = [&] (const std::string& producerRole,
                               std::uint64_t producerRank,
                               const std::string& consumerRole,
                               const std::string& consumerRoles,
                               const std::string& tensorId,
                               const std::string& tensorDigest,
                               const std::string& sourceLayout,
                               const std::string& targetLayout,
                               const std::string& operation,
                               char endpointTag) {
    const auto manifestDigest = "sha256:" + std::string(64, endpointTag + 1);
    return makeV3TensorEndpointJson(
      providerPrefixForRole(producerRole), requesterName.toUri(),
      requestId.toUri(), planDigest,
      operation == "SCATTER" ? "boundary-0" : "boundary-1",
      operation == "SCATTER" ? 0 : 1, producerRole, producerRank,
      consumerRole, consumerRoles, tensorId, tensorDigest, sourceLayout,
      targetLayout, operation, manifestDigest);
  };
  const auto makeDataflow = [&] (const std::string& role,
                                 const std::string& publish,
                                 const std::string& fetch,
                                 bool terminal) {
    return std::string("{\"attempt\":1,\"dataflow_digest\":\"") +
      planDigest + "\",\"may_publish\":[" + publish +
      "],\"must_fetch\":[" + fetch + "] ,\"plan_digest\":\"" +
      planDigest + "\",\"request_id\":\"" + requestId.toUri() +
      "\",\"role\":\"" + role + "\",\"terminal_response_owner\":" +
      (terminal ? "true" : "false") + ",\"wait_for\":[]}";
  };
  const auto makeSelectionAssignment = [&] (size_t provider) {
      const auto projectedCapability = capability.projectForProvider(
        providerNames[provider].toUri());
      const auto selectionCapabilityHex = bytesToHex(
        ProviderGroupCoordinator::encodeCapability(projectedCapability));
      std::vector<ndn::Buffer> assignmentItems;
      for (const auto& role : localRoles[provider]) {
        const auto roleRank = role.size() >= 2 &&
            role.substr(role.size() - 2) == "R1" ? 1 : 0;
        const auto roleJson = makeV3SelectionRoleJson(
          role, roleRank, artifactDigest(provider), artifactDigest(provider),
          "onnxruntime", "cpu:0", "TENSOR_RANK");
        const auto scatter0 = endpointFor(
          "S0R0", 0, "S1R0", "\"S1R0\",\"S1R1\"", "activation-0",
          tensor0, layout0, layout1, "SCATTER", 'a');
      const auto scatter1 = endpointFor(
        "S0R0", 0, "S1R1", "\"S1R0\",\"S1R1\"", "activation-0",
        tensor0, layout0, layout1, "SCATTER", 'a');
        const auto gather0 = endpointFor(
          "S1R0", 0, "S2R0", "\"S2R0\"", "activation-1", tensor1,
          layout1, layout2, "GATHER", 'c');
        const auto gather1 = endpointFor(
          "S1R1", 1, "S2R0", "\"S2R0\"", "activation-1", tensor1,
          layout1, layout2, "GATHER", 'd');
        std::string publish;
        std::string fetch;
        bool terminal = false;
        if (role == "S0R0") {
          publish = scatter0;
        }
        else if (role == "S1R0") {
          fetch = scatter0;
          publish = gather0;
        }
        else if (role == "S1R1") {
          fetch = scatter1;
          publish = gather1;
        }
        else if (role == "S2R0") {
          fetch = gather0 + "," + gather1;
          terminal = true;
        }
        const auto dataflow = makeDataflow(role, publish, fetch, terminal);
        const auto text = makeV3SelectionProjectionJson(
          roleJson, role, role, roleRank, providerNames[provider].toUri(),
          requestId.toUri(), planDigest, selectionCapabilityHex,
          dependenciesJson, role.rfind("S0R", 0) == 0
          ? withApplicationInput(dataflow, requesterName.toUri(), requestId.toUri(),
                                 planDigest, role) : dataflow,
        artifactDigest(provider), "cpu:0");
        CollaborationAssignmentEnvelope envelope;
        envelope.role = role;
        envelope.assignedArtifact = ndn::Name("/artifact").append(role);
        envelope.opaquePayload = ndn::Buffer(
          reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
        assignmentItems.push_back(
          encodeCollaborationAssignmentEnvelope(envelope));
      }
      return encodeOpaqueAssignmentSet(assignmentItems);
  };
  const std::array<ndn::Buffer, 2> selectionAssignments{{
    makeSelectionAssignment(0), makeSelectionAssignment(1)}};
  RequestMessage request;
  const std::string requestPayloadText = "d2h-121";
  ndn::Buffer requestPayload(
    reinterpret_cast<const std::uint8_t*>(requestPayloadText.data()),
    requestPayloadText.size());
  request.setPayload(requestPayload, requestPayload.size());
  request.setPolicyEpoch(environment.user().getCurrentPolicyEpoch());
  environment.user().RequestService(
    std::vector<ndn::Name>{providerNames[0], providerNames[1]},
    serviceName,
    request,
    200,
    ServiceUser::AckCandidatesHandler(
      [&] (const std::vector<AckSelectionCandidate>& candidates) {
        if (candidates.size() == 2) {
          for (size_t provider = 0; provider < providerNames.size(); ++provider) {
            BOOST_REQUIRE(
              environment.user().setSelectionAssignmentPayloadForRequest(
                requestId, providerNames[provider],
                selectionAssignments[provider]));
          }
        }
        return candidates;
      }),
    12000,
    [&] (const ndn::Name&) { timedOut = true; },
    [&] (const ResponseMessage& response) {
      const auto& payload = response.getPayload();
      std::lock_guard<std::mutex> lock(responseMutex);
      responseText.assign(payload.begin(), payload.end());
      responseError = response.getErrorInfo();
      responseCallback = true;
    },
    tlv::FirstResponding,
    requestId);

  environment.pumpUntil([&] {
    return (environment.provider(0).getPendingRequestCountForTesting() == 1 &&
            environment.provider(1).getPendingRequestCountForTesting() == 1) ||
           timedOut;
  });
  for (size_t provider = 0; provider < providerNames.size(); ++provider) {
    RequestAckMessage ack;
    ack.setStatus(true);
    ack.setMessage("d2h-121-ack-" + std::to_string(provider));
    const auto ackName = makeRequestAckNameV2(
      providerNames[provider], requesterName, serviceName, requestId);
    const auto ackBlock = ack.WireEncode();
    const auto encrypted = makeTestHybridPublication(
      ackName, serviceName, requestId, providerNames[provider], "ACK",
      ndn::Buffer(ackBlock.data(), ackBlock.size()));
    environment.user().cacheHybridReceiveKeyForTest(
      encrypted.key.keyId, encrypted.key.epochId, encrypted.key.key);
    environment.providerPubSub(provider).publish(
      ackName,
      ndn::span<const uint8_t>(encrypted.wire.data(), encrypted.wire.size()));
  }

  environment.pumpUntil([&] { return responseCallback || timedOut; });
  BOOST_CHECK(handlerEntered[0]);
  BOOST_CHECK(handlerEntered[1]);
  BOOST_CHECK_EQUAL(coordinatorFactoryCalls[0].load(), 2U);
  BOOST_CHECK_EQUAL(coordinatorFactoryCalls[1].load(), 2U);
  BOOST_CHECK(responseCallback);
  BOOST_CHECK(!timedOut);
  {
    std::lock_guard<std::mutex> lock(responseMutex);
    BOOST_CHECK_MESSAGE(responseText == "oracle:10.000000",
                        "unexpected native result payload=" << responseText
                        << " responseError=" << responseError);
  }
  {
    std::lock_guard<std::mutex> lock(*observedMutex);
    BOOST_CHECK_EQUAL(observedRoles->size(), 4U);
    for (const auto& role : plan.roles) {
      BOOST_CHECK(observedRoles->count(role) != 0);
    }
  }
  BOOST_CHECK_EQUAL(responsePublications.load(), 1U);
}

BOOST_AUTO_TEST_CASE(ProductionNativeHandlersRunD2h212ToCompleteOracleResponse)
{
  test::BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Inference/D2h212NativeE2e");
  profile.providerCount = 2;
  test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();

  std::vector<ndn::signal::ScopedConnection> providerPeerBridges;
  for (size_t source = 0; source < environment.providerCount(); ++source) {
    for (size_t destination = 0; destination < environment.providerCount(); ++destination) {
      if (source == destination) {
        continue;
      }
      providerPeerBridges.emplace_back(
        environment.providerFace(source).onSendInterest.connect(
          [&environment, destination] (const ndn::Interest& interest) {
            environment.providerFace(destination).receive(interest);
          }));
      providerPeerBridges.emplace_back(
        environment.providerFace(source).onSendData.connect(
          [&environment, destination] (const ndn::Data& data) {
            environment.providerFace(destination).receive(data);
          }));
    }
  }

  const auto serviceName = environment.profile().serviceName;
  const auto requesterName = environment.user().getName();
  const std::array<ndn::Name, 2> providerNames{{
    environment.provider(0).getName(), environment.provider(1).getName(),
  }};
  auto provider0Prefix = environment.provider(0).getName();
  provider0Prefix.append("provider").append("0");
  auto provider1Prefix = environment.provider(1).getName();
  provider1Prefix.append("provider").append("0");
  const ndn::Name requestId("/d2h-212-native-e2e");
  const auto planDigest = "sha256:" + std::string(64, 'a');
  const auto layout0 = "sha256:" + std::string(64, 'b');
  const auto layout1 = "sha256:" + std::string(64, 'c');
  const auto layout2 = "sha256:" + std::string(64, 'd');
  const auto tensor0 = "sha256:" + std::string(64, 'e');
  const auto tensor1 = "sha256:" + std::string(64, 'f');
  const auto tensor2 = "sha256:" + std::string(64, '9');

  const std::array<std::vector<std::string>, 2> localRoles{{
    {"S0R0", "S1R0", "S2R0"}, {"S0R1", "S2R1"},
  }};
  // See the D2h 1-2-1 case above: this retained compatibility topology
  // colocates dependent rank roles and therefore needs one worker per local
  // role.  Request-scoped one-role-per-Provider plans do not need this.
  for (size_t provider = 0; provider < localRoles.size(); ++provider) {
    environment.provider(provider).setHandlerThreads(
      localRoles[provider].size());
  }
  NativeProviderAssignment assignment;
  for (size_t provider = 0; provider < localRoles.size(); ++provider) {
    for (const auto& role : localRoles[provider]) {
      assignment.providerByRole[role] = providerNames[provider].toUri();
    }
  }

  auto makeRedistribution = [&] (std::vector<std::uint64_t> producers,
                                  std::vector<std::uint64_t> consumers,
                                  std::string tensor,
                                  std::string operation,
                                  std::string sourceLayout,
                                  std::string targetLayout,
                                  std::string integrity) {
    RedistributionSpec value;
    value.producerRanks = std::move(producers);
    value.consumerRanks = std::move(consumers);
    value.tensor = std::move(tensor);
    value.operation = std::move(operation);
    value.epoch = "epoch-1";
    value.integrityDigest = std::move(integrity);
    value.sourceLayoutDigest = std::move(sourceLayout);
    value.targetLayoutDigest = std::move(targetLayout);
    value.axis = 1;
    value.temporaryMemoryBytes = 64U * 1024U;
    value.completeOutput = true;
    return value;
  };

  NativeDependencySpec gather(
    {"S0R0", "S0R1"}, {"S1R0"}, "boundary-0", "/activation",
    "{producerProvider}/NDNSF/DI/DATA/{sessionId}/{keyScope}/{producerRole}");
  gather.expectedSegments = 0;
  gather.tensors = {"activation-0"};
  gather.useNdnsfDataV1 = true;
  gather.collectiveOperationIndex = 0;
  gather.collectiveSourceLayoutDigest = layout0;
  gather.collectiveTargetLayoutDigest = layout1;
  gather.collectiveTensorDigest = tensor0;
  gather.redistributions = {makeRedistribution(
    {0, 1}, {2}, "activation-0", "GATHER", layout0, layout1, tensor0)};

  NativeDependencySpec scatter(
    {"S1R0"}, {"S2R0", "S2R1"}, "boundary-1", "/activation",
    "{producerProvider}/NDNSF/DI/DATA/{sessionId}/{keyScope}/{producerRole}");
  scatter.expectedSegments = 0;
  scatter.tensors = {"activation-1"};
  scatter.useNdnsfDataV1 = true;
  scatter.collectiveOperationIndex = 1;
  scatter.collectiveSourceLayoutDigest = layout1;
  scatter.collectiveTargetLayoutDigest = layout2;
  scatter.collectiveTensorDigest = tensor1;
  scatter.redistributions = {makeRedistribution(
    {2}, {3, 4}, "activation-1", "SCATTER", layout1, layout2, tensor1)};

  NativeDependencySpec finalMerge(
    {"S2R1"}, {"S2R0"}, "boundary-2", "/partial",
    "{producerProvider}/NDNSF/DI/DATA/{sessionId}/{keyScope}/{producerRole}");
  finalMerge.expectedSegments = 0;
  finalMerge.tensors = {"partial-sum"};
  finalMerge.useNdnsfDataV1 = true;
  finalMerge.collectiveOperationIndex = 2;
  finalMerge.collectiveSourceLayoutDigest = layout2;
  finalMerge.collectiveTargetLayoutDigest = layout2;
  finalMerge.collectiveTensorDigest = tensor2;

  NativeExecutionPlan plan;
  plan.serviceName = serviceName.toUri();
  plan.modelName = "d2h-212-native-e2e";
  plan.executionPolicy = "DATA_DRIVEN_V2";
  plan.roles = {"S0R0", "S0R1", "S1R0", "S2R0", "S2R1"};
  plan.dependencies = {gather, scatter, finalMerge};

  auto operation = [] (std::uint64_t index,
                         std::string kind,
                         std::vector<std::string> producers,
                         std::vector<std::string> consumers,
                         const std::string& layout) {
    GroupOperationV1 value;
    value.operationIndex = index;
    value.kind = std::move(kind);
    value.producerRanks = std::move(producers);
    value.consumerRanks = std::move(consumers);
    value.tensorLayoutDigest = layout;
    value.maxBytes = 64U * 1024U;
    value.maxSegments = 16;
    return value;
  };
  const std::vector<GroupOperationV1> operations{
    operation(0, "GATHER", {"0", "1"}, {"0"}, layout1),
    operation(1, "SCATTER", {"0"}, {"0", "1"}, layout2),
    operation(2, "PIPELINE_TRANSFER", {"1"}, {"0"}, layout2),
  };
  ProviderGroupCoordinator capabilitySealer(makeD2bCoordinatorOptions());
  const auto capability = capabilitySealer.createCapability(
    requestId.toUri(), "attempt-1", planDigest, "group-d2h-212", 1,
    {{providerNames[0].toUri(), 0, "offer-p0", providerNames[0].toUri()},
     {providerNames[1].toUri(), 1, "offer-p1", providerNames[1].toUri()}},
    operations, 192U * 1024U, 3000, 12000);
  const auto capabilityHex = bytesToHex(
    ProviderGroupCoordinator::encodeCapability(capability));

  auto observedMutex = std::make_shared<std::mutex>();
  auto observedRoles = std::make_shared<std::set<std::string>>();
  auto runnerFactory = makeHybrid212RunnerFactory(observedMutex, observedRoles);
  std::array<std::atomic<bool>, 2> handlerEntered{};
  std::array<std::atomic<size_t>, 2> coordinatorFactoryCalls{};
  std::atomic<size_t> responsePublications{0};
  std::atomic<bool> timedOut{false};
  std::atomic<bool> responseCallback{false};
  std::string responseText;
  std::mutex responseMutex;

  const auto artifactDigest = [] (size_t provider) {
    return "sha256:" + std::string(64, provider == 0 ? '7' : '8');
  };
  for (size_t provider = 0; provider < environment.providerCount(); ++provider) {
    auto& serviceProvider = environment.provider(provider);
    const auto responseKey = serviceProvider.prepareHybridSendKeyForTest(
      serviceName, "RESPONSE");
    environment.user().cacheHybridReceiveKeyForTest(
      responseKey.keyId, responseKey.epochId, responseKey.key);
    serviceProvider.markHybridResponseKeyWrappedForTest(serviceName);
    std::vector<NativeModelRunnerSpec> runnerSpecs;
    for (const auto& role : localRoles[provider]) {
      NativeModelRunnerSpec spec;
      spec.role = role;
      spec.kind = "hybrid-212-test";
      spec.backend = "onnxruntime";
      spec.path = "/integration-test/d2h-212";
      spec.metadata["test.providerName"] = providerNames[provider].toUri();
      spec.metadata["test.providerBootId"] =
        "d2h-212-boot-" + std::to_string(provider);
      spec.metadata["test.planDigest"] = planDigest;
      spec.metadata["test.artifactDigest"] = artifactDigest(provider);
      runnerSpecs.push_back(std::move(spec));
    }
    NativeProviderHandlerConfig config;
    config.plan = plan;
    config.assignment = assignment;
    config.runnerFactory = runnerFactory;
    config.runnerSpecs = runnerSpecs;
    config.finalResponseScope = "final-response";
    config.localProviderName = providerNames[provider].toUri();
    config.providerBootId = "d2h-212-boot-" + std::to_string(provider);
    config.planDigest = planDigest;
    config.fetchTimeoutMs = 5000;
    config.maxSegmentSize = 4096;
    config.freshnessMs = 60000;
    config.allowPreassembledV3Compatibility = true;
    config.groupCoordinatorFactory =
      [&, provider, localProvider = providerNames[provider].toUri()] (
          ServiceProvider::CollaborationContext& context,
          const std::map<std::string, std::string>& fields,
          const std::shared_ptr<NativeWorkStatistics>& statistics) {
        ++coordinatorFactoryCalls[provider];
        auto decoded = ProviderGroupCoordinator::decodeCapability(
          bytesFromHex(fields.at("groupCapabilityV1")));
        if (decoded.requestId != context.sessionId() ||
            decoded.planDigest != planDigest) {
          throw std::runtime_error("D2h 212 group capability binding mismatch");
        }
        auto options = makeD2bCoordinatorOptions();
        options.workStatistics = statistics;
        options.localProvider = localProvider;
        auto coordinator = std::make_shared<ProviderGroupCoordinator>(
          std::move(options));
        coordinator->installCapability(std::move(decoded), {}, true);
        return coordinator;
      };
    auto runtime = makeNativeProviderCollaborationRuntime(std::move(config));
    auto nativeHandler = std::move(runtime.handler);
    serviceProvider.addCollaborationHandler(
      serviceName,
      [&, provider, nativeHandler = std::move(nativeHandler)] (
          ServiceProvider::CollaborationContext& context,
          const RequestMessage& request) mutable {
        handlerEntered[provider] = true;
        nativeHandler(context, request);
      });
  }

  if (!environment.user().getControllerVersion(environment.profile().serviceName))
    installSignedFixtureStatus(environment);
  environment.enableProductionIngressForTest();
  const auto assignmentKey = environment.user().prepareHybridSendKeyForTest(
    serviceName, "REQUEST-LARGE");
  for (size_t provider = 0; provider < environment.providerCount(); ++provider) {
    environment.provider(provider).cacheHybridReceiveKeyForTest(
      assignmentKey.keyId, assignmentKey.epochId, assignmentKey.key);
  }
  for (const auto& prefix : {provider0Prefix, provider1Prefix}) {
    environment.userPubSub().subscribeToProducer(
      prefix,
      [&] (const ndn::svs::SVSPubSub::SubscriptionData& publication) {
        const auto response = parseResponseNameV2(publication.name);
        if (response && response->serviceName.equals(serviceName) &&
            response->requestId.equals(requestId)) {
          ++responsePublications;
        }
      },
      true);
  }
  environment.user().setRequestPublisher(
    [&] (const ndn::Name&, const ndn::Name& requestName,
         const std::vector<ndn::Name>&, const ndn::Name&,
         const RequestMessage& request, size_t) {
      const auto requestBlock = request.WireEncode();
      const auto encrypted = makeTestHybridPublication(
        requestName, serviceName, requestId, requesterName, "REQUEST",
        ndn::Buffer(requestBlock.data(), requestBlock.size()));
      for (size_t provider = 0; provider < environment.providerCount(); ++provider) {
        environment.provider(provider).cacheHybridReceiveKeyForTest(
          encrypted.key.keyId, encrypted.key.epochId, encrypted.key.key);
      }
      environment.userPubSub().publish(
        requestName,
        ndn::span<const uint8_t>(encrypted.wire.data(), encrypted.wire.size()));
    });

  const auto redistributionJson = [&] (
      const std::string& producers,
      const std::string& consumers,
      const std::string& tensor,
      const std::string& operationName,
      const std::string& sourceLayout,
      const std::string& targetLayout,
      const std::string& integrity) {
    return std::string("{\"producerRanks\":[") + producers +
      "],\"consumerRanks\":[" + consumers + "],\"tensor\":\"" + tensor +
      "\",\"operation\":\"" + operationName +
      "\",\"epoch\":\"epoch-1\",\"integrityDigest\":\"" + integrity +
      "\",\"sourceLayoutDigest\":\"" + sourceLayout +
      "\",\"targetLayoutDigest\":\"" + targetLayout +
      "\",\"axis\":1,\"temporaryMemoryBytes\":65536," +
      "\"completeOutput\":true}";
  };
  const auto dependencyJson = [&] (
      const std::string& producers,
      const std::string& consumers,
      const std::string& scope,
      const std::string& tensor,
      std::uint64_t operationIndex,
      const std::string& sourceLayout,
      const std::string& targetLayout,
      const std::string& tensorDigest,
      const std::string& redistributions = {}) {
    return std::string("{\"consumers\":[") + consumers +
      "],\"expected_segments\":0,\"key_scope\":\"" + scope +
      "\",\"object_name_template\":\"{producerProvider}/NDNSF/DI/DATA/{sessionId}/{keyScope}/{producerRole}\"," +
      "\"producers\":[" + producers + "],\"required\":true," +
      "\"tensors\":[\"" + tensor + "\"],\"topic_prefix\":\"/activation\"," +
      "\"transportProfile\":\"NDNSF_DATA_V1\"," +
      "\"collectiveOperationIndex\":" + std::to_string(operationIndex) +
      ",\"collectiveProducerRank\":\"0\"," +
      "\"collectiveSourceLayoutDigest\":\"" + sourceLayout +
      "\",\"collectiveTargetLayoutDigest\":\"" + targetLayout +
      "\",\"collectiveTensorDigest\":\"" + tensorDigest + "\"" +
      (redistributions.empty() ? std::string() :
        ",\"redistributions\":[" + redistributions + "]") + "}";
  };
  const auto dependenciesJson = std::string("[") +
    dependencyJson(
      "\"S0R0\",\"S0R1\"", "\"S1R0\"", "boundary-0", "activation-0", 0,
      layout0, layout1, tensor0,
      redistributionJson("0,1", "2", "activation-0", "GATHER",
                         layout0, layout1, tensor0)) + "," +
    dependencyJson(
      "\"S1R0\"", "\"S2R0\",\"S2R1\"", "boundary-1", "activation-1", 1,
      layout1, layout2, tensor1,
      redistributionJson("2", "3,4", "activation-1", "SCATTER",
                         layout1, layout2, tensor1)) + "," +
    dependencyJson(
      "\"S2R1\"", "\"S2R0\"", "boundary-2", "partial-sum", 2,
      layout2, layout2, tensor2) + "]";

  const auto providerPrefixForRole = [&] (const std::string& role) {
    return (role == "S0R0" || role == "S1R0" || role == "S2R0") ?
      providerNames[0].toUri() : providerNames[1].toUri();
  };
  const auto endpointFor = [&] (const std::string& producerRole,
                               std::uint64_t producerRank,
                               const std::string& consumerRole,
                               const std::string& consumerRoles,
                               const std::string& groupId,
                               std::uint64_t round,
                               const std::string& tensorId,
                               const std::string& tensorDigest,
                               const std::string& sourceLayout,
                               const std::string& targetLayout,
                               const std::string& operationName,
                               char endpointTag) {
    const auto manifestDigest = "sha256:" + std::string(64, endpointTag + 1);
    return makeV3TensorEndpointJson(
      providerPrefixForRole(producerRole), requesterName.toUri(),
      requestId.toUri(), planDigest, groupId, round, producerRole,
      producerRank, consumerRole, consumerRoles, tensorId, tensorDigest,
      sourceLayout, targetLayout, operationName, manifestDigest);
  };
  const auto makeDataflow = [&] (const std::string& role,
                                 const std::string& publish,
                                 const std::string& fetch,
                                 bool terminal) {
    return std::string("{\"attempt\":1,\"dataflow_digest\":\"") +
      planDigest + "\",\"may_publish\":[" + publish +
      "],\"must_fetch\":[" + fetch + "],\"plan_digest\":\"" +
      planDigest + "\",\"request_id\":\"" + requestId.toUri() +
      "\",\"role\":\"" + role + "\",\"terminal_response_owner\":" +
      (terminal ? "true" : "false") + ",\"wait_for\":[]}";
  };
  const auto makeSelectionAssignment = [&] (size_t provider) {
    const auto projectedCapability = capability.projectForProvider(
      providerNames[provider].toUri());
    const auto selectionCapabilityHex = bytesToHex(
      ProviderGroupCoordinator::encodeCapability(projectedCapability));
    std::vector<ndn::Buffer> assignmentItems;
    for (const auto& role : localRoles[provider]) {
      const auto roleRank = role.size() >= 2 && role.substr(role.size() - 2) == "R1"
        ? 1 : 0;
      const auto roleJson = makeV3SelectionRoleJson(
        role, roleRank, artifactDigest(provider), artifactDigest(provider),
        "onnxruntime", "cpu:0", "TENSOR_RANK");
      const auto gather0 = endpointFor(
        "S0R0", 0, "S1R0", "\"S1R0\"", "boundary-0", 0,
        "activation-0", tensor0, layout0, layout1, "GATHER", 'a');
      const auto gather1 = endpointFor(
        "S0R1", 1, "S1R0", "\"S1R0\"", "boundary-0", 0,
        "activation-0", tensor0, layout0, layout1, "GATHER", 'b');
      const auto scatter0 = endpointFor(
        "S1R0", 0, "S2R0", "\"S2R0\",\"S2R1\"", "boundary-1", 1,
        "activation-1", tensor1, layout1, layout2, "SCATTER", 'c');
      const auto scatter1 = endpointFor(
        "S1R0", 0, "S2R1", "\"S2R0\",\"S2R1\"", "boundary-1", 1,
        "activation-1", tensor1, layout1, layout2, "SCATTER", 'c');
      const auto finalMerge = endpointFor(
        "S2R1", 1, "S2R0", "\"S2R0\"", "boundary-2", 2,
        "partial-sum", tensor2, layout2, layout2, "PIPELINE_TRANSFER", 'e');
      std::string publish;
      std::string fetch;
      bool terminal = false;
      if (role == "S0R0") {
        publish = gather0;
      }
      else if (role == "S0R1") {
        publish = gather1;
      }
      else if (role == "S1R0") {
        fetch = gather0 + "," + gather1;
        publish = scatter0;
      }
      else if (role == "S2R1") {
        fetch = scatter1;
        publish = finalMerge;
      }
      else if (role == "S2R0") {
        fetch = scatter0 + "," + finalMerge;
        terminal = true;
      }
      const auto dataflow = makeDataflow(role, publish, fetch, terminal);
      const auto text = makeV3SelectionProjectionJson(
        roleJson, role, role, roleRank, providerNames[provider].toUri(),
        requestId.toUri(), planDigest, selectionCapabilityHex,
        dependenciesJson, role.rfind("S0R", 0) == 0
          ? withApplicationInput(dataflow, requesterName.toUri(), requestId.toUri(),
                                 planDigest, role) : dataflow,
        artifactDigest(provider), "cpu:0");
      CollaborationAssignmentEnvelope envelope;
      envelope.role = role;
      envelope.assignedArtifact = ndn::Name("/artifact").append(role);
      envelope.opaquePayload = ndn::Buffer(
        reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
      assignmentItems.push_back(encodeCollaborationAssignmentEnvelope(envelope));
    }
    return encodeOpaqueAssignmentSet(assignmentItems);
  };
  const std::array<ndn::Buffer, 2> selectionAssignments{{
    makeSelectionAssignment(0), makeSelectionAssignment(1)}};
  RequestMessage request;
  const std::string requestPayloadText = "d2h-212";
  ndn::Buffer requestPayload(
    reinterpret_cast<const std::uint8_t*>(requestPayloadText.data()),
    requestPayloadText.size());
  request.setPayload(requestPayload, requestPayload.size());
  request.setPolicyEpoch(environment.user().getCurrentPolicyEpoch());
  const auto returnedRequestId = environment.user().RequestService(
    std::vector<ndn::Name>{providerNames[0], providerNames[1]},
    serviceName,
    request,
    200,
    ServiceUser::AckCandidatesHandler(
      [&] (const std::vector<AckSelectionCandidate>& candidates) {
        if (candidates.size() == 2) {
          for (size_t provider = 0; provider < providerNames.size(); ++provider) {
            BOOST_REQUIRE(
              environment.user().setSelectionAssignmentPayloadForRequest(
                requestId, providerNames[provider],
                selectionAssignments[provider]));
          }
        }
        return candidates;
      }),
    12000,
    [&] (const ndn::Name&) { timedOut = true; },
    [&] (const ResponseMessage& response) {
      const auto& payload = response.getPayload();
      std::lock_guard<std::mutex> lock(responseMutex);
      responseText.assign(payload.begin(), payload.end());
      responseCallback = true;
    },
    tlv::FirstResponding,
    requestId);
  BOOST_REQUIRE_EQUAL(returnedRequestId, requestId);

  environment.pumpUntil([&] {
    return (environment.provider(0).getPendingRequestCountForTesting() == 1 &&
            environment.provider(1).getPendingRequestCountForTesting() == 1) ||
           timedOut;
  });
  for (size_t provider = 0; provider < providerNames.size(); ++provider) {
    RequestAckMessage ack;
    ack.setStatus(true);
    ack.setMessage("d2h-212-ack-" + std::to_string(provider));
    const auto ackName = makeRequestAckNameV2(
      providerNames[provider], requesterName, serviceName, requestId);
    const auto ackBlock = ack.WireEncode();
    const auto encrypted = makeTestHybridPublication(
      ackName, serviceName, requestId, providerNames[provider], "ACK",
      ndn::Buffer(ackBlock.data(), ackBlock.size()));
    environment.user().cacheHybridReceiveKeyForTest(
      encrypted.key.keyId, encrypted.key.epochId, encrypted.key.key);
    environment.providerPubSub(provider).publish(
      ackName,
      ndn::span<const uint8_t>(encrypted.wire.data(), encrypted.wire.size()));
  }

  environment.pumpUntil([&] { return responseCallback || timedOut; });

  BOOST_CHECK(handlerEntered[0]);
  BOOST_CHECK(handlerEntered[1]);
  BOOST_CHECK_EQUAL(coordinatorFactoryCalls[0].load(), 3U);
  BOOST_CHECK_EQUAL(coordinatorFactoryCalls[1].load(), 2U);
  BOOST_CHECK(responseCallback);
  BOOST_CHECK(!timedOut);
  {
    std::lock_guard<std::mutex> lock(responseMutex);
    BOOST_CHECK_EQUAL(responseText, "oracle:10.000000");
  }
  {
    std::lock_guard<std::mutex> lock(*observedMutex);
    BOOST_CHECK_EQUAL(observedRoles->size(), 5U);
    for (const auto& role : plan.roles) {
      BOOST_CHECK(observedRoles->count(role) != 0);
    }
  }
  BOOST_CHECK_EQUAL(responsePublications.load(), 1U);
}

/**
 * D2h production-ingress gate for both frozen heterogeneous rank mappings.
 * Each Provider receives only its assigned ranks through Selection, executes
 * those ranks with the native async runtime, and the test reconstructs the
 * complete global role/rank map from the production callback observations.
 * The two-provider DATA_V1 transport is covered independently by D2b; this
 * gate focuses on exact heterogeneous assignment and local execution.
 */
BOOST_AUTO_TEST_CASE(ProductionIngressRunsD2hFrozenHeterogeneousMappings)
{
  using Mapping = std::array<std::vector<std::string>, 2>;
  const std::array<std::pair<const char*, Mapping>, 2> mappings{{
      {"[1,2,1]", Mapping{{{"S0R0", "S1R0"}, {"S1R1", "S2R0"}}}},
      {"[2,1,2]", Mapping{{{"S0R0", "S1R0", "S2R0"}, {"S0R1", "S2R1"}}}},
  }};

  for (const auto& [mappingLabel, mapping] : mappings) {
    const auto mappingCopy = mapping;
    const std::string mappingLabelCopy(mappingLabel);
    test::BootstrapProfile profile;
    profile.serviceName = ndn::Name("/Inference/D2hHybrid");
    profile.providerCount = 2;
    test::NdnsfIntegrationEnvironment environment(profile);
    environment.bootstrap();

    const auto serviceName = environment.profile().serviceName;
    const auto requesterName = environment.user().getName();
    const auto provider0Name = environment.provider(0).getName();
    const auto provider1Name = environment.provider(1).getName();
    const std::array<ndn::Name, 2> providerNames{{provider0Name, provider1Name}};
    const ndn::Name requestId(std::string("/d2h-production-") + mappingLabel);

    std::mutex observedMutex;
    std::map<std::string, std::string> observedRoleProviders;
    std::atomic<size_t> handlerCount{0};
    std::atomic<size_t> runtimeCount{0};
    std::atomic<size_t> runtimeOutputCount{0};
    std::atomic<bool> ackObserved{false};
    std::atomic<bool> timedOut{false};

    for (size_t index = 0; index < environment.providerCount(); ++index) {
      environment.provider(index).addCollaborationHandler(
          serviceName,
          [&, index, mappingCopy] (ServiceProvider::CollaborationContext& context,
                      const RequestMessage& request) {
            if (request.getPayload().size() != 11) {
              return;
            }
            const auto& localRoles = mappingCopy[index];
            const auto& roleProviders = context.assignment().roleProviders;
            {
              std::lock_guard<std::mutex> lock(observedMutex);
              for (const auto& role : localRoles) {
                const auto found = roleProviders.find(role);
                if (found == roleProviders.end() ||
                    found->second != providerNames[index]) {
                  return;
                }
                observedRoleProviders[role] = found->second.toUri();
              }
            }

            std::vector<RoleSpec> localSpecs;
            localSpecs.reserve(localRoles.size());
            for (const auto& role : localRoles) {
              const auto outputScope = role + "/output";
              localSpecs.emplace_back(
                  role, std::vector<DependencyEdge>{},
                  std::vector<DependencyEdge>{DependencyEdge{
                      outputScope, role, "", "/d2h/" + outputScope, 1, 4}});
            }
            AsyncDataflowRuntime runtime(2);
            const auto result = runtime.run(
                requestId.toUri(), localSpecs, {},
                [] (const RoleExecutionContext& execution) {
                  const auto outputScope = execution.role + "/output";
                  return std::map<std::string, TensorBundle>{
                      {outputScope, TensorBundle{outputScope, {1, 2, 3, 4}, 1, 4}}};
                });
            runtimeCount.fetch_add(result.roleTimings.size());
            runtimeOutputCount.fetch_add(result.outputsByScope.size());
            handlerCount.fetch_add(1);
          });
    }

    if (!environment.user().getControllerVersion(environment.profile().serviceName))
      installSignedFixtureStatus(environment);
    environment.enableProductionIngressForTest();
    environment.user().setRequestPublisher(
        [&] (const ndn::Name&, const ndn::Name& requestName,
             const std::vector<ndn::Name>& providers,
             const ndn::Name& publishedService,
             const RequestMessage& request, size_t strategy) {
          if (providers.size() != 2 || publishedService != serviceName ||
              strategy != tlv::FirstResponding) {
            return;
          }
          const auto requestBlock = request.WireEncode();
          const auto encrypted = makeTestHybridPublication(
              requestName, serviceName, requestId, requesterName, "REQUEST",
              ndn::Buffer(requestBlock.data(), requestBlock.size()));
          for (size_t index = 0; index < environment.providerCount(); ++index) {
            environment.provider(index).cacheHybridReceiveKeyForTest(
                encrypted.key.keyId, encrypted.key.epochId, encrypted.key.key);
          }
          environment.userPubSub().publish(
              requestName,
              ndn::span<const uint8_t>(encrypted.wire.data(), encrypted.wire.size()));
        });

    RequestMessage request;
    const std::string requestText = "d2h-payload";
    ndn::Buffer requestPayload(
        reinterpret_cast<const uint8_t*>(requestText.data()), requestText.size());
    request.setPayload(requestPayload, requestPayload.size());
    request.setPolicyEpoch(environment.user().getCurrentPolicyEpoch());
    const auto returnedRequestId = environment.user().RequestService(
        std::vector<ndn::Name>{provider0Name, provider1Name}, serviceName,
        request, 200,
        ServiceUser::AckCandidatesHandler(
            [&, mappingCopy, mappingLabelCopy] (const std::vector<AckSelectionCandidate>& candidates) {
              ackObserved = true;
              if (candidates.size() != 2) {
                return candidates;
              }
              for (size_t index = 0; index < environment.providerCount(); ++index) {
                std::vector<ndn::Buffer> assignmentItems;
                for (const auto& role : mappingCopy[index]) {
                  CollaborationAssignmentEnvelope assignment;
                  assignment.role = role;
                  assignment.assignedArtifact = ndn::Name("/artifact").append(role);
                  const std::string opaque = std::string("mapping=") +
                                             mappingLabelCopy + ";rank=" + role + ";";
                  assignment.opaquePayload = ndn::Buffer(
                      reinterpret_cast<const uint8_t*>(opaque.data()), opaque.size());
                  assignmentItems.push_back(
                      encodeCollaborationAssignmentEnvelope(assignment));
                }
                BOOST_REQUIRE(environment.user().setSelectionAssignmentPayloadForRequest(
                  requestId, providerNames[index], encodeOpaqueAssignmentSet(assignmentItems)));
              }
              return candidates;
            }),
        2000,
        [&] (const ndn::Name&) { timedOut = true; },
        [&] (const ResponseMessage&) {},
        tlv::FirstResponding,
        requestId);
    BOOST_REQUIRE_EQUAL(returnedRequestId, requestId);

    environment.pumpUntil([&] {
      bool pending = true;
      for (size_t index = 0; index < environment.providerCount(); ++index) {
        pending = pending &&
            environment.provider(index).getPendingRequestCountForTesting() == 1;
      }
      return pending || timedOut;
    });
    for (size_t index = 0; index < environment.providerCount(); ++index) {
      RequestAckMessage ack;
      ack.setStatus(true);
      ack.setMessage("d2h-ack-" + std::to_string(index));
      const auto ackName = makeRequestAckNameV2(
          environment.provider(index).getName(), requesterName,
          serviceName, requestId);
      const auto ackBlock = ack.WireEncode();
      const auto encrypted = makeTestHybridPublication(
          ackName, serviceName, requestId,
          environment.provider(index).getName(), "ACK",
          ndn::Buffer(ackBlock.data(), ackBlock.size()));
      environment.user().cacheHybridReceiveKeyForTest(
          encrypted.key.keyId, encrypted.key.epochId, encrypted.key.key);
      environment.providerPubSub(index).publish(
          ackName,
          ndn::span<const uint8_t>(encrypted.wire.data(), encrypted.wire.size()));
    }

    environment.pumpUntil([&] {
      return handlerCount == environment.providerCount() || timedOut;
    });

    std::map<std::string, std::string> expectedRoleProviders;
    for (size_t index = 0; index < mapping.size(); ++index) {
      for (const auto& role : mapping[index]) {
        expectedRoleProviders.emplace(role, providerNames[index].toUri());
      }
    }
    std::map<std::string, std::string> observed;
    {
      std::lock_guard<std::mutex> lock(observedMutex);
      observed = observedRoleProviders;
    }
    BOOST_CHECK(ackObserved);
    BOOST_CHECK_EQUAL(handlerCount.load(), environment.providerCount());
    BOOST_CHECK_EQUAL(runtimeCount.load(), expectedRoleProviders.size());
    BOOST_CHECK_EQUAL(runtimeOutputCount.load(), expectedRoleProviders.size());
    BOOST_CHECK(observed == expectedRoleProviders);
    BOOST_CHECK(!timedOut);
  }
}

/** Four-Provider production-ingress gate for the D0 role-split workload. */
BOOST_AUTO_TEST_CASE(ProductionIngressRunsFourProviderRoleSplitRequestSelectionResponse)
{
  test::BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Inference/NativeTracer");
  profile.providerCount = 4;
  test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();

  const auto serviceName = environment.profile().serviceName;
  std::vector<ndn::Name> providerNames;
  providerNames.reserve(environment.providerCount());
  for (size_t index = 0; index < environment.providerCount(); ++index) {
    providerNames.push_back(environment.provider(index).getName());
  }
  const auto requestId = ndn::Name("/production-four-provider-request");

  std::array<std::atomic<bool>, 4> handlerCalled{};
  std::array<std::atomic<bool>, 4> responseObserved{};
  std::atomic<bool> ackObserved{false};
  std::atomic<bool> selectionPublished{false};
  std::atomic<bool> timedOut{false};

  for (size_t index = 0; index < environment.providerCount(); ++index) {
    auto& provider = environment.provider(index);
    provider.addCollaborationHandler(
        serviceName,
        [&, index] (ServiceProvider::CollaborationContext& context,
                    const RequestMessage& request) {
          BOOST_CHECK_EQUAL(request.getPayload().size(), 13);
          const auto expectedRole = "role-" + std::to_string(index);
          BOOST_CHECK_EQUAL(context.assignment().role, expectedRole);
          const auto roleIt = context.assignment().roleProviders.find(expectedRole);
          if (roleIt == context.assignment().roleProviders.end()) {
            // Keep this asynchronous assertion failure non-fatal.  The old
            // code dereferenced ``roleIt`` after a failed CHECK and masked
            // the mapping defect with a process-wide segmentation fault.
            BOOST_ERROR("production assignment is missing the Provider role");
            return;
          }
          BOOST_CHECK_EQUAL(roleIt->second, providerNames[index].toUri());
          handlerCalled[index] = true;
          const auto reply = "d0-response-" + std::to_string(index);
          context.publishFinalResponse(ndn::Buffer(reply.begin(), reply.end()));
        });
  }
  // Service registration must precede production SVS subscription setup.
  if (!environment.user().getControllerVersion(environment.profile().serviceName))
    installSignedFixtureStatus(environment);
  environment.enableProductionIngressForTest();

  RequestMessage request;
  const std::string payload = "four-provider";
  ndn::Buffer requestPayload(
      reinterpret_cast<const uint8_t*>(payload.data()), payload.size());
  request.setPayload(requestPayload, requestPayload.size());
  request.setPolicyEpoch(environment.user().getCurrentPolicyEpoch());
  const auto returnedRequestId = environment.user().RequestService(
      providerNames, serviceName, request, 500,
      ServiceUser::AckCandidatesHandler(
          [&] (const std::vector<AckSelectionCandidate>& candidates) {
            ackObserved = true;
            BOOST_REQUIRE_EQUAL(candidates.size(), providerNames.size());
            for (size_t index = 0; index < candidates.size(); ++index) {
              const auto& candidate = candidates[index];
              // ACK arrival order is not a Provider identity.  The four
              // Providers can publish ACKs on different Face turns, so bind
              // the role to the candidate's Provider name rather than to the
              // vector position.
              const auto providerIt = std::find(
                  providerNames.begin(), providerNames.end(), candidate.providerName);
              BOOST_REQUIRE(providerIt != providerNames.end());
              const auto providerIndex = static_cast<size_t>(
                  std::distance(providerNames.begin(), providerIt));
              CollaborationAssignmentEnvelope assignment;
              assignment.role = "role-" + std::to_string(providerIndex);
              assignment.assignedArtifact = ndn::Name(
                  "/artifact/role-" + std::to_string(providerIndex));
              const std::string assignmentText =
                  "device=cpu;rank=" + std::to_string(providerIndex) + ";";
              assignment.opaquePayload = ndn::Buffer(
                  reinterpret_cast<const uint8_t*>(assignmentText.data()),
                  assignmentText.size());

              BOOST_REQUIRE(environment.user().setSelectionAssignmentPayloadForRequest(
                requestId, candidate.providerName,
                encodeCollaborationAssignmentEnvelope(assignment)));
            }
            selectionPublished = true;
            return candidates;
          }),
      3000,
      [&] (const ndn::Name&) { timedOut = true; },
      [&] (const ResponseMessage& response) {
        BOOST_REQUIRE(response.getStatus());
        const auto it = std::find(providerNames.begin(), providerNames.end(),
                                  ndn::Name(response.getProviderIdentity()));
        BOOST_REQUIRE(it != providerNames.end());
        const auto index = std::distance(providerNames.begin(), it);
        const auto bytes = response.getPayload();
        BOOST_CHECK_EQUAL(std::string(bytes.begin(), bytes.end()),
                          "d0-response-" + std::to_string(index));
        BOOST_CHECK(!responseObserved[index].exchange(true));
      },
      tlv::AllSelected,
      requestId);
  BOOST_REQUIRE_EQUAL(returnedRequestId, requestId);

  environment.pumpUntilWithAttributeAuthority([&] {
    bool allResponses = true;
    for (const auto& observed : responseObserved) {
      allResponses = allResponses && observed.load();
    }
    return allResponses || timedOut.load();
  });
  BOOST_CHECK(ackObserved);
  BOOST_CHECK(selectionPublished);
  for (const auto& called : handlerCalled)
    BOOST_CHECK(called);
  for (const auto& observed : responseObserved) {
    BOOST_CHECK(observed);
  }
  BOOST_CHECK(!timedOut);
}

BOOST_AUTO_TEST_CASE(PreconfiguredEnvironmentRunsFourProviderRoleSplitCollaboration)
{
  test::BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Inference/NativeTracer");
  profile.providerCount = 4;
  test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  auto scope = environment.beginRequest("four-provider-role-split");

  const auto serviceName = environment.profile().serviceName;
  const auto makeRole = [&] (const char* role, const char* artifact) {
    CollaborationRoleSpec spec;
    spec.role = role;
    spec.service = serviceName;
    spec.requiredArtifact = ndn::Name(artifact);
    return spec;
  };
  const std::vector<CollaborationRoleSpec> roles{
      makeRole("/Backbone", "/artifact/backbone"),
      makeRole("/Head/Shard/0", "/artifact/head-0"),
      makeRole("/Head/Shard/1", "/artifact/head-1"),
      makeRole("/Merge", "/artifact/merge")};

  std::array<std::atomic<bool>, 4> requestReceived{};
  std::array<std::atomic<bool>, 4> selectionObserved{};
  std::array<std::atomic<bool>, 4> handlerCalled{};
  std::array<std::atomic<bool>, 4> assignmentValid{};
  std::atomic<bool> responseReceived{false};
  std::atomic<bool> timedOut{false};
  std::atomic<size_t> observedAssignmentCount{0};

  for (size_t index = 0; index < environment.providerCount(); ++index) {
    auto& provider = environment.provider(index);
    const auto providerName = provider.getName();
    provider.addCollaborationHandler(
        serviceName,
        [&, index, providerName] (ServiceProvider::CollaborationContext& context,
                                  const RequestMessage& request) {
          BOOST_CHECK_EQUAL(request.getPayload().size(), 7);
          handlerCalled[index] = true;
          const auto& assignment = context.assignment();
          observedAssignmentCount.fetch_add(assignment.roleProviders.size());
          const auto roleIt = assignment.roleProviders.find(assignment.role);
          assignmentValid[index] =
              roleIt != assignment.roleProviders.end() &&
              roleIt->second == providerName.toUri();
          const std::string responseText =
              "role-ready-" + std::to_string(index);
          context.publishFinalResponse(ndn::Buffer(
              reinterpret_cast<const uint8_t*>(responseText.data()),
              responseText.size()));
          BOOST_TEST_MESSAGE("D0 handler provider=" << providerName.toUri());
        });

    provider.setProviderRequestLifecycleCallback([&, index](const auto& status) {
      using State = ServiceProvider::ProviderRequestLifecycleState;
      if (status.serviceName != serviceName || status.requestId != ndn::Name("/split-roles"))
        return;
      if (status.state == State::REQUEST_OBSERVED)
        requestReceived[index] = true;
      if (status.state == State::SELECTION_RECEIVED)
        selectionObserved[index] = true;
    });
  }

  if (!environment.user().getControllerVersion(serviceName))
    installSignedFixtureStatus(environment);
  environment.enableProductionIngressForTest();
  environment.user().setRequestLifecycleCallback([&](const auto& status) {
    if (status.state == ServiceUser::RequestLifecycleState::REQUEST_PUBLISHED &&
        status.requestId == ndn::Name("/split-roles"))
      environment.markRequestPublished(scope);
  });

  // Match the four-provider production-ingress control above. This is a
  // role-projection check. ACK deadline boundaries use the controlled clock.
  CollaborationPlan plan;
  plan.ackCollectionTimeMs = 500;
  plan.timeoutMs = 3000;
  plan.roles = roles;
  plan.participantSelector = std::make_shared<OneRolePerProviderSelection>();

  const std::string requestPayload = "payload";
  const auto requestId = environment.user().RequestCollaboration(
      serviceName,
      ndn::Buffer(reinterpret_cast<const uint8_t*>(requestPayload.data()),
                  requestPayload.size()),
      std::move(plan),
      [&] (const ResponseMessage& response) {
        responseReceived = response.getStatus() || responseReceived;
      },
      [&] (const ndn::Name&) { timedOut = true; }, ndn::Name("/split-roles"));
  BOOST_REQUIRE(!requestId.empty());

  environment.pumpUntilWithAttributeAuthority([&] {
    bool allRequests = true;
    bool allSelections = true;
    bool allHandlers = true;
    for (size_t index = 0; index < environment.providerCount(); ++index) {
      allRequests = allRequests && requestReceived[index].load();
      allSelections = allSelections && selectionObserved[index].load();
      allHandlers = allHandlers && handlerCalled[index].load();
    }
    return responseReceived && allRequests && allSelections && allHandlers;
  });

  for (size_t index = 0; index < environment.providerCount(); ++index) {
    BOOST_CHECK(requestReceived[index]);
    BOOST_CHECK(selectionObserved[index]);
    BOOST_CHECK(handlerCalled[index]);
    BOOST_CHECK(assignmentValid[index]);
  }
  BOOST_CHECK_EQUAL(observedAssignmentCount.load(),
                    roles.size() * environment.providerCount());
  BOOST_CHECK(responseReceived);
  BOOST_CHECK(!timedOut);
  environment.user().setRequestLifecycleCallback({});
  for (size_t index = 0; index < environment.providerCount(); ++index)
    environment.provider(index).setProviderRequestLifecycleCallback({});
  environment.updateRequestResidue(scope, {});
  environment.resetRequest(scope);
}

static void
runSharedScopeProjection(bool deferred, bool partialReference = false)
{
  class IdentitySelection final : public ParticipantSelectionPolicy
  {
  public:
    std::vector<SelectedParticipant>
    select(const std::vector<AckCandidate>& candidates,
           const std::vector<CollaborationRoleSpec>& roles) const override
    {
      if (roles.size() != 3)
        return {};
      std::vector<SelectedParticipant> selected;
      for (size_t i = 0; i < names.size(); ++i) {
        const auto& role = roles[i < 2 ? 0 : i - 1];
        const auto ack = std::find_if(candidates.begin(), candidates.end(),
          [&](const auto& candidate) {
            return candidate.providerName == names[i] && candidate.serviceName == role.service &&
                   candidate.ack.getStatus();
          });
        if (ack == candidates.end())
          return {};
        selected.push_back({role.role, role.service, names[i], role.requiredArtifact,
                            false, 0, role.assignmentPayload, *ack, {}});
      }
      complete = true;
      return selected;
    }

    mutable std::atomic<bool> complete{false};
    std::array<ndn::Name, 4> names;
  };

  const ndn::Name requestId(deferred ? "/deferred-shared-scope" : "/preplanned-shared-scope");
  const auto selector = std::make_shared<IdentitySelection>();
  CollaborationPlan plan;
  plan.ackCollectionTimeMs = 500;
  plan.timeoutMs = 3000;
  test::BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Inference/NativeTracer");
  profile.providerCount = selector->names.size();
  for (const std::string label : {"Source", "Relay", "Sink"}) {
    CollaborationRoleSpec role;
    role.role = label;
    role.service = profile.serviceName;
    role.requiredArtifact = ndn::Name("/artifact").append(label);
    role.minProviders = role.maxProviders = label == "Source" ? 2 : 1;
    const auto text = "roleProvider.Sink=/wrong;artifact=/wrong;label=" + label + ";";
    role.assignmentPayload = ndn::Buffer(text.begin(), text.end());
    plan.roles.push_back(std::move(role));
  }
  // Both edges contribute members to the implicit scope. Only Sink has a second grant.
  plan.dependencies = {{{"Source"}, {"Relay"}, "shared", ndn::Name("/features"), true},
                       {{"Relay"}, {"Sink"}, "shared", ndn::Name("/result"), true}};
  plan.keyScopes = {{"sink-only", {"Sink"}}};

  if (partialReference) {
    const std::string ref = "scopeKeyData.shared=/user/shared-key;";
    auto& bytes = plan.roles.back().assignmentPayload;
    bytes.insert(bytes.end(), ref.begin(), ref.end());
  }

  struct Observation
  {
    size_t calls = 0;
    bool v3 = false;
    bool matchedAssignment = false;
    bool completeBindings = false;
    bool singletonsOnly = false;
    bool emptyProfile = false;
    std::map<KeyScope, ndn::Buffer> keys;
  };
  std::array<Observation, 4> observations;
  std::mutex mutex;
  std::atomic<bool> selected{false};
  std::atomic<bool> committed{false};
  std::atomic<bool> validReply{false};
  std::atomic<bool> timedOut{false};
  test::RequestScope scope;
  test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  scope = environment.beginRequest(deferred ? "deferred-shared-scope" : "preplanned-shared-scope");
  auto& names = selector->names;
  for (size_t i = 0; i < names.size(); ++i)
    names[i] = environment.provider(i).getName();
  std::map<CollaborationRole, std::vector<ndn::Name>> bindings{
    {"Source", {names[0], names[1]}}, {"Relay", {names[2]}}, {"Sink", {names[3]}}};
  std::sort(bindings["Source"].begin(), bindings["Source"].end());
  const std::map<CollaborationRole, ndn::Name> singles{{"Relay", names[2]}, {"Sink", names[3]}};
  for (size_t i = 0; i < names.size(); ++i) {
    const auto& expected = plan.roles[i < 2 ? 0 : i - 1];
    environment.provider(i).addCollaborationHandler(profile.serviceName,
      [&, i, expected, bindings, singles](ServiceProvider::CollaborationContext& context,
                                         const RequestMessage& request) {
        const auto& assignment = context.assignment();
        context.publishFinalResponse(ndn::Buffer{static_cast<uint8_t>(i + 1)});
        std::lock_guard<std::mutex> lock(mutex);
        auto& seen = observations[i];
        ++seen.calls;
        seen.v3 = request.isInvocationV3();
        seen.matchedAssignment = assignment.role == expected.role &&
                                 assignment.assignedArtifact == expected.requiredArtifact &&
                                 assignment.assignmentPayload == expected.assignmentPayload;
        seen.completeBindings = assignment.selectedRoleProviders == bindings;
        seen.singletonsOnly = assignment.roleProviders == singles;
        seen.emptyProfile = assignment.inputAdmissionProfile.empty();
        seen.keys = assignment.scopeKeys;
      });
  }

  auto& user = environment.user();
  if (!user.getControllerVersion(profile.serviceName))
    installSignedFixtureStatus(environment);
  environment.enableProductionIngressForTest();
  BOOST_REQUIRE(user.usesInvocationV3());
  user.setRequestLifecycleCallback([&](const auto& status) {
    if (status.requestId == requestId &&
        status.state == ServiceUser::RequestLifecycleState::PROVIDER_SELECTED)
      selected = true;
    if (status.state == ServiceUser::RequestLifecycleState::REQUEST_PUBLISHED &&
        status.requestId == requestId)
      environment.markRequestPublished(scope);
  });
  const auto onResponse = [&](const ResponseMessage& response) {
    const ndn::Name sender(response.getProviderIdentity());
    const auto source = std::find(names.begin(), names.end(), sender);
    if (response.getStatus() && source != names.end() &&
        response.getPayload() == ndn::Buffer{static_cast<uint8_t>(source - names.begin() + 1)})
      validReply = true;
  };
  const auto onTimeout = [&](const ndn::Name&) { timedOut = true; };
  ndn::Name returned;
  if (deferred) {
    returned = user.BeginCollaboration(
      profile.serviceName, ndn::Buffer{1}, plan.ackCollectionTimeMs, plan.timeoutMs,
      [&](const CollaborationAckClosure& closure) {
        if (!closure.invocationV3 || closure.requestId != requestId)
          return;
        plan.setSelectedParticipants(selector->select(closure.candidates, plan.roles));
        committed = user.CommitCollaborationPlan(requestId, closure.digest, std::move(plan));
      }, onResponse, onTimeout, requestId);
  }
  else {
    plan.participantSelector = selector;
    returned = user.RequestCollaboration(profile.serviceName, ndn::Buffer{1}, std::move(plan),
                                         onResponse, onTimeout, requestId);
  }
  BOOST_REQUIRE_EQUAL(returned, requestId);
  environment.pumpUntilWithAttributeAuthority([&] {
    std::lock_guard<std::mutex> lock(mutex);
    return timedOut || (validReply && std::all_of(observations.begin(), observations.end(),
                                                  [](const auto& seen) { return seen.calls > 0; }));
  });
  user.setRequestLifecycleCallback({});
  user.CancelCollaboration(requestId);
  user.clearVerifiedCollaborationData(requestId, "shared");
  user.clearVerifiedCollaborationData(requestId, "sink-only");
  BOOST_CHECK_EQUAL(user.getPendingCallCount(), 0U);
  BOOST_CHECK(scope.requestPublished);
  if (scope.requestPublished) {
    environment.updateRequestResidue(scope, {});
    environment.resetRequest(scope);
  }
  BOOST_REQUIRE(selector->complete.load());
  if (partialReference) {
    BOOST_CHECK(timedOut);
    BOOST_CHECK(!selected);
    BOOST_CHECK(!validReply);
    std::lock_guard<std::mutex> lock(mutex);
    for (const auto& seen : observations)
      BOOST_CHECK_EQUAL(seen.calls, 0U);
    return;
  }
  BOOST_CHECK(selected);
  if (deferred)
    BOOST_CHECK(committed);
  BOOST_CHECK(!timedOut);
  BOOST_CHECK(validReply);
  std::lock_guard<std::mutex> lock(mutex);
  ndn::Buffer shared;
  for (size_t i = 0; i < observations.size(); ++i) {
    BOOST_TEST_CONTEXT("provider " << names[i]) {
      const auto& seen = observations[i];
      BOOST_CHECK_EQUAL(seen.calls, 1U);
      BOOST_CHECK(seen.v3);
      BOOST_CHECK(seen.matchedAssignment);
      BOOST_CHECK(seen.completeBindings);
      BOOST_CHECK(seen.singletonsOnly);
      BOOST_CHECK(seen.emptyProfile);
      BOOST_CHECK_EQUAL(seen.keys.size(), i == 3 ? 2U : 1U);
      const auto key = seen.keys.find("shared");
      BOOST_CHECK(key != seen.keys.end());
      if (key != seen.keys.end()) {
        BOOST_CHECK(!key->second.empty());
        if (i == 0)
          shared = key->second;
        BOOST_CHECK(key->second == shared);
      }
      const auto sink = seen.keys.find("sink-only");
      BOOST_CHECK_EQUAL(sink != seen.keys.end(), i == 3);
      if (sink != seen.keys.end())
        BOOST_CHECK(!sink->second.empty() && sink->second != shared);
    }
  }
}

BOOST_AUTO_TEST_CASE(PreplannedV3ProjectsSharedScopeAcrossRoles)
{
  runSharedScopeProjection(false);
}

BOOST_AUTO_TEST_CASE(DeferredV3ProjectsSharedScopeAcrossRoles)
{
  runSharedScopeProjection(true);
}

BOOST_AUTO_TEST_CASE(PreplannedV3RejectsPartialScopeReferences)
{
  runSharedScopeProjection(false, true);
}

BOOST_AUTO_TEST_CASE(PreplannedV3FetchesReferencedScopeWithLargeAssignment)
{
  const ndn::Name requestId("/preplanned-external-scope");
  std::atomic<bool> replied{false}, timedOut{false};
  std::mutex mutex;
  size_t calls = 0;
  bool v3 = false, noInlineKey = false;
  ndn::Buffer restored;
  std::map<KeyScope, ndn::Name> references;
  std::optional<ServiceProvider::CollaborationPreparationFetchReceipt> receipt;
  test::BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Inference/NativeTracer");
  profile.providerCount = 1;
  test::RequestScope scope;
  test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  scope = environment.beginRequest("preplanned-external-scope");
  environment.provider().addCollaborationHandler(profile.serviceName,
    [&](ServiceProvider::CollaborationContext& context, const RequestMessage& request) {
      const auto& assignment = context.assignment();
      {
        std::lock_guard<std::mutex> lock(mutex);
        ++calls;
        v3 = request.isInvocationV3();
        noInlineKey = assignment.scopeKeys.empty();
        restored = assignment.assignmentPayload;
        references = assignment.scopeKeyDataNames;
        receipt = assignment.preparationFetchReceipt;
      }
      context.publishFinalResponse(ndn::Buffer{0x42});
    });
  auto& user = environment.user();
  if (!user.getControllerVersion(profile.serviceName))
    installSignedFixtureStatus(environment);
  environment.enableProductionIngressForTest();
  BOOST_REQUIRE(user.usesInvocationV3());
  const auto publication = user.prepareServiceRequest(profile.serviceName.toUri());
  const std::vector<uint8_t> key(HybridMessageCrypto::MESSAGE_KEY_SIZE, 0x35);
  const auto published = user.publishEncryptedLargeData(
    publication, key, "scope-key-X", ndn::time::seconds(60));
  BOOST_REQUIRE_MESSAGE(published.success, published.errorMessage);
  BOOST_REQUIRE(!published.encryptedDataName.empty());

  // Put the legacy per-member reference beyond the inline assignment limit.
  const auto text = "padding=" + std::string(4096, 'x') +
                    ";scopeKeyData.X=" + published.encryptedDataName.toUri() + ";";
  const ndn::Buffer expected(text.begin(), text.end());
  CollaborationPlan plan;
  plan.ackCollectionTimeMs = 500;
  plan.timeoutMs = 3000;
  CollaborationRoleSpec role;
  role.role = "Sink";
  role.service = profile.serviceName;
  plan.roles = {role};
  plan.keyScopes = {{"X", {role.role}}};
  plan.participantSelector = std::make_shared<StreamedNativeD2bSelection>(
    std::map<std::string, ndn::Name>{{role.role, environment.provider().getName()}},
    std::map<std::string, ndn::Buffer>{{role.role, expected}});
  user.setRequestLifecycleCallback([&](const auto& status) {
    if (status.requestId == requestId &&
        status.state == ServiceUser::RequestLifecycleState::REQUEST_PUBLISHED)
      environment.markRequestPublished(scope);
  });
  const auto returned = user.RequestCollaboration(
    profile.serviceName, ndn::Buffer{1}, std::move(plan),
    [&](const ResponseMessage& response) {
      replied = response.getStatus() && response.getPayload() == ndn::Buffer{0x42};
    }, [&](const ndn::Name&) { timedOut = true; }, requestId);
  BOOST_REQUIRE_EQUAL(returned, requestId);
  environment.pumpUntilWithAttributeAuthority([&] { return replied || timedOut; });
  user.setRequestLifecycleCallback({});
  user.CancelCollaboration(requestId);
  user.clearVerifiedCollaborationData(requestId, "X");
  BOOST_CHECK_EQUAL(user.getPendingCallCount(), 0U);
  BOOST_REQUIRE(scope.requestPublished);
  environment.updateRequestResidue(scope, {});
  environment.resetRequest(scope);
  BOOST_CHECK(!timedOut);
  BOOST_CHECK(replied);
  std::lock_guard<std::mutex> lock(mutex);
  BOOST_CHECK_EQUAL(calls, 1U);
  BOOST_CHECK(v3);
  BOOST_CHECK(noInlineKey);
  BOOST_CHECK(restored == expected);
  const std::map<KeyScope, ndn::Name> expectedRefs{{"X", published.encryptedDataName}};
  BOOST_CHECK(references == expectedRefs);
  BOOST_REQUIRE(receipt);
  BOOST_CHECK(receipt->complete);
  BOOST_CHECK_EQUAL(receipt->assignmentObjects, 1U);
  BOOST_CHECK_EQUAL(receipt->assignmentBytes, expected.size());
  BOOST_CHECK_EQUAL(receipt->scopeKeyObjects, 1U);
  BOOST_CHECK_EQUAL(receipt->scopeKeyBytes, key.size());
}

BOOST_AUTO_TEST_CASE(PreconfiguredEnvironmentRunsSameProviderMultiRoleCollaboration)
{
  ndn_service_framework::test::BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Inference/NativeTracer");
  profile.providerCount = 1;
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  auto scope = environment.beginRequest("same-provider-multi-role");

  const auto serviceName = environment.profile().serviceName;
  const auto providerName = environment.provider().getName();
  const auto requesterName = environment.user().getName();
  const auto makeRole = [&] (const char* role, const char* artifact) {
    CollaborationRoleSpec spec;
    spec.role = role;
    spec.service = serviceName;
    spec.requiredArtifact = ndn::Name(artifact);
    return spec;
  };
  std::vector<CollaborationRoleSpec> roles{
      makeRole("/Backbone", "/artifact/backbone"),
      makeRole("/Head/Shard/0", "/artifact/head-0"),
      makeRole("/Head/Shard/1", "/artifact/head-1"),
      makeRole("/Merge", "/artifact/merge")};
  // Deliberately put non-terminal roles before the terminal role.  The same
  // Provider owns every role, so the user must scan the complete assignment
  // before binding the stream consumer to /Merge.
  roles.back().terminalResponseOwner = true;

  std::atomic<bool> requestReceived{false};
  std::atomic<bool> selectionObserved{false};
  std::atomic<bool> handlerCalled{false};
  std::atomic<size_t> handlerExecutionCount{0};
  std::atomic<bool> responseReceived{false};
  std::atomic<bool> timedOut{false};
  std::atomic<size_t> publishedEvents{0};
  std::atomic<bool> streamedComplete{false};
  std::atomic<bool> streamedError{false};
  std::atomic<size_t> observedAssignmentCount{0};

  environment.provider().addCollaborationHandler(
      serviceName,
      [&] (ServiceProvider::CollaborationContext& context,
           const RequestMessage& request) {
        BOOST_CHECK_EQUAL(request.getPayload().size(), 7);
        handlerCalled = true;
        handlerExecutionCount.fetch_add(1);
        observedAssignmentCount = context.assignment().roleProviders.size();
        const std::string responseText = "di-ready";
        context.publishFinalResponse(ndn::Buffer(
            reinterpret_cast<const uint8_t*>(responseText.data()), responseText.size()));
      });

  // The LocalMockTag runtime emits the framework-generated Selection and
  // Response through this boundary. The bytes then traverse real in-process
  // SVSPubSub, so this test does not hand-call the Provider selection parser.
  environment.user().setLocalPublicationHandler(
      [&] (const ndn::Name& messageName, const ndn::Buffer& wire) {
        const auto parsed = parseServiceSelectionNameV2(messageName);
        if (!parsed) {
          return;
        }
        environment.userPubSub().publish(
            messageName, ndn::span<const uint8_t>(wire.data(), wire.size()));
      });
  environment.provider().setLocalPublicationHandler(
      [&] (const ndn::Name& messageName, const ndn::Buffer& wire) {
        const auto parsedAck = parseRequestAckNameV2(messageName);
        const auto parsedResponse = parseResponseNameV2(messageName);
        if (const auto cursor = test::inspectEventCursorForTest(messageName, environment)) {
          const ndn::Data event{ndn::Block(wire)};
          BOOST_CHECK_EQUAL(*cursor, 1U);
          BOOST_CHECK_EQUAL(event.getName(), messageName);
          BOOST_CHECK_NE(environment.providerPubSub().publishPacket(event), 0U);
          ++publishedEvents;
          return;
        }
        if (!parsedAck && !parsedResponse) {
          return;
        }
        environment.providerPubSub().publish(
            messageName, ndn::span<const uint8_t>(wire.data(), wire.size()));
      });

  environment.providerPubSub().subscribeToProducer(
      environment.profile().userNode,
      [&] (const ndn::svs::SVSPubSub::SubscriptionData& publication) {
        if (const auto parsedRequest = parseRequestNameV2(publication.name)) {
          if (!parsedRequest->serviceName.equals(serviceName)) {
            return;
          }
          RequestMessage request;
          ndn::Block requestBlock(publication.data);
          BOOST_REQUIRE(request.WireDecode(requestBlock));
          requestReceived = true;
          const auto requestWire = request.WireEncode();
          const ndn::Buffer requestBuffer(requestWire.data(), requestWire.size());
          // This is the post-decryption entry point used by OnRequest. It
          // performs token validation, ACK admission, pending-request
          // storage, and ACK publication. Calling
          // handleDecryptedRequestByName here would intentionally reject
          // AllSelected before Selection and would skip the real pending
          // state required by the assignment path.
          environment.provider().OnRequestDecryptionSuccessCallbackV2(
              parsedRequest->requesterName, parsedRequest->serviceName,
              parsedRequest->requestId, requestBuffer);
          return;
        }

        const auto parsedSelection = parseServiceSelectionNameV2(publication.name);
        if (!parsedSelection ||
            !parsedSelection->serviceName.equals(serviceName) ||
            !parsedSelection->providerName.equals(providerName)) {
          return;
        }
        selectionObserved = true;
        ndn::Block selectionBlock(publication.data);
        ndn::Buffer selectionWire(selectionBlock.data(), selectionBlock.size());
        environment.provider().OnServiceSelectionMessageDecryptionSuccessCallbackV2(
            parsedSelection->requesterName, parsedSelection->providerName,
            parsedSelection->serviceName, parsedSelection->requestId,
            selectionWire);
      },
      true);

  environment.userPubSub().subscribeToProducer(
      environment.profile().providerNode,
      [&] (const ndn::svs::SVSPubSub::SubscriptionData& publication) {
        const auto parsedAck = parseRequestAckNameV2(publication.name);
        if (parsedAck && parsedAck->serviceName.equals(serviceName)) {
          ndn::Block ackBlock(publication.data);
          // A compact offer references the Provider security profile. Use
          // normal post-decryption processing to resolve it before selection.
          environment.user().OnRequestAckDecryptionSuccessCallback(
              parsedAck->providerName, parsedAck->serviceName, parsedAck->requestId,
              ndn::Buffer(ackBlock.data(), ackBlock.size()));
          return;
        }
        const auto parsedResponse = parseResponseNameV2(publication.name);
        if (!parsedResponse || !parsedResponse->serviceName.equals(serviceName)) {
          return;
        }
        ndn::Block responseBlock(publication.data);
        BOOST_CHECK(environment.user().handleDecryptedResponseByName(
            publication.name, responseBlock));
      },
      true);

  environment.user().setRequestPublisher(
      [&] (const ndn::Name&, const ndn::Name& requestName,
           const std::vector<ndn::Name>&, const ndn::Name& publishedService,
           const RequestMessage& request, size_t strategy) {
        BOOST_CHECK_EQUAL(publishedService, serviceName);
        BOOST_CHECK_EQUAL(strategy, tlv::AllSelected);
        const auto requestBlock = request.WireEncode();
        environment.userPubSub().publish(
            requestName,
            ndn::span<const uint8_t>(requestBlock.data(), requestBlock.size()));
        environment.markRequestPublished(scope);
      });

  // This stream contract uses the fixture's V2 callbacks on both sides.
  // Attaching the production V3 receiver would reject stream options before
  // publication. The test below checks that boundary separately.
  BOOST_REQUIRE(!environment.user().usesInvocationV3());
  environment.provider().installLocalMockDataIngressForTest();

  constexpr int ACK_COLLECTION_MS = 200;
  CollaborationPlan plan;
  plan.ackCollectionTimeMs = ACK_COLLECTION_MS;
  plan.timeoutMs = 1000;
  plan.roles = roles;
  plan.participantSelector = std::make_shared<SameProviderMultiRoleSelection>();

  const std::string requestPayload = "payload";
  StreamRequestOptions streamOptions;
  streamOptions.maxEvents = 1;
  streamOptions.interestWindow = 1;
  streamOptions.reorderCapacity = 1;
  streamOptions.publisherQueueCapacity = 1;
  streamOptions.retentionMs = 3000;
  streamOptions.maxEventWireBytes = 4096;
  const auto requestId = environment.user().BeginCollaboration(
      serviceName,
      ndn::Buffer(reinterpret_cast<const uint8_t*>(requestPayload.data()),
                  requestPayload.size()),
      ACK_COLLECTION_MS,
      1000,
      [&] (const CollaborationAckClosure& closure) {
        BOOST_REQUIRE(environment.user().CommitCollaborationPlan(
            closure.requestId, closure.digest, std::move(plan)));
      },
      [&] (const ResponseMessage& response) {
        responseReceived = response.getStatus() &&
                           std::string(reinterpret_cast<const char*>(response.getPayload().data()),
                                       response.getPayload().size()) == "di-ready";
      },
      [&] (const ndn::Name&) { timedOut = true; },
      ndn::Name("/same-provider-multi-role-stream"),
      CollaborationAckCoverageHandler(),
      RequestCapabilities(),
      std::optional<StreamRequestOptions>(streamOptions),
      [] (const ndn::Buffer&) {},
      [&] (const ndn::Buffer& bytes) {
        streamedComplete = std::string(bytes.begin(), bytes.end()) == "di-ready";
      },
      [&] (const StreamedInvocationError&) { streamedError = true; });
  BOOST_REQUIRE(!requestId.empty());

  // A Response can arrive while the consumer is still validating End.
  // Check both callbacks and the bytes delivered by each of them.
  environment.pumpUntil([&] {
    return (responseReceived && streamedComplete) || streamedError || timedOut;
  });
  BOOST_CHECK(requestReceived);
  BOOST_CHECK(selectionObserved);
  BOOST_CHECK(handlerCalled);
  BOOST_CHECK_EQUAL(handlerExecutionCount.load(), 1U);
  BOOST_CHECK_EQUAL(observedAssignmentCount.load(), roles.size());
  BOOST_CHECK(responseReceived);
  BOOST_CHECK_EQUAL(publishedEvents.load(), 1U);
  BOOST_CHECK(streamedComplete);
  BOOST_CHECK(!streamedError);
  BOOST_CHECK(!timedOut);
  environment.updateRequestResidue(scope, {});
  environment.resetRequest(scope);
}

BOOST_AUTO_TEST_CASE(ProductionIngressRejectsLegacyCollaborationStreamBeforePublication)
{
  test::BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Inference/NativeTracer");
  test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  if (!environment.user().getControllerVersion(profile.serviceName))
    installSignedFixtureStatus(environment);
  environment.enableProductionIngressForTest();
  auto& user = environment.user();
  BOOST_REQUIRE(user.usesInvocationV3());
  const auto before = user.getPendingCallCount();
  bool published = false;
  user.setRequestLifecycleCallback([&](const auto& status) {
    if (status.state == ServiceUser::RequestLifecycleState::REQUEST_PUBLISHED)
      published = true;
  });
  BOOST_CHECK_EXCEPTION(
    user.BeginCollaboration(profile.serviceName, ndn::Buffer{1}, 200, 1000,
      [](const CollaborationAckClosure&) {}, [](const ResponseMessage&) {},
      [](const ndn::Name&) {}, ndn::Name("/no-v3-stream"), {}, {}, StreamRequestOptions{},
      [](const ndn::Buffer&) {}, [](const ndn::Buffer&) {}, [](const StreamedInvocationError&) {}),
    std::invalid_argument, [](const auto& error) {
      return std::string(error.what()) == "UNSUPPORTED_FEATURE: incompatible invocation contract";
    });
  user.setRequestLifecycleCallback({});
  BOOST_CHECK(!published);
  BOOST_CHECK_EQUAL(user.getPendingCallCount(), before);
}

BOOST_AUTO_TEST_CASE(CoreCommitAssignmentSizeBoundariesRoundTrip)
{
  // One table drives the real deferred commit and Provider preparation path.
  // In particular, the selector supplies raw bytes, never a hand-built reference.
  struct Case {
    const char* name;
    size_t bytes;
    bool secondOversize = false;
    bool revoke = false;
    bool failPublication = false;
  };
  constexpr size_t MiB = 1024 * 1024;
  const Case cases[] = {
    {"small-inline", 128}, {"exact-inline", 4096},
    {"large-reference", 13 * MiB / 4}, {"exact-external", 4 * MiB},
    {"oversize", 4 * MiB + 1},
    {"second-role-oversize", 13 * MiB / 4, true},
    {"revoked-before-commit", 13 * MiB / 4, false, true},
    {"publication-failure-cancels", 13 * MiB / 4, false, false, true}
  };
  class PayloadSelection final : public ParticipantSelectionPolicy {
  public:
    explicit PayloadSelection(std::vector<ndn::Buffer> values)
      : payloads(std::move(values)) {}
    std::vector<SelectedParticipant> select(
        const std::vector<AckCandidate>& candidates,
        const std::vector<CollaborationRoleSpec>& roles) const override
    {
      if (candidates.size() != 1 || roles.size() != payloads.size()) return {};
      std::vector<SelectedParticipant> selected;
      for (size_t i = 0; i < roles.size(); ++i) {
        const auto& role = roles[i];
        selected.push_back({role.role, role.service, candidates.front().providerName,
          role.requiredArtifact, false, 0, payloads[i], candidates.front(), {}});
      }
      return selected;
    }
    std::vector<ndn::Buffer> payloads;
  };
  // Preflight failures must not even begin a publication, including one later
  // rolled back. Their first payloads exceed the production file threshold.
  // The injected publication failure must reach this trap exactly once, then
  // cancel the invocation. Positive cases use the production store/fetch path.
  class ForbiddenPublicationStore final : public EncryptedLargeDataRangeStore {
  public:
    size_t calls = 0;
    std::shared_ptr<const EncryptedLargeDataRangeSource> commitFile(
        const std::string&, const std::filesystem::path&, std::uint64_t,
        const std::function<void()>&) override
    {
      ++calls;
      throw std::runtime_error("unexpected assignment publication before rejection");
    }
  };
  for (const auto& test : cases) {
    BOOST_TEST_CONTEXT(test.name) {
      const bool rejected = test.bytes > 4 * MiB || test.secondOversize || test.revoke || test.failPublication;
      const ndn::Name serviceName("/Inference/NativeTracer");
      const ndn::Name requestId(std::string("/core-assignment-") + test.name);
      // Callback state precedes the environment: Faces, schedulers and runtime
      // owners are destroyed before anything captured by their callbacks.
      struct State {
        bool ackClosed = false, committed = false, threw = false;
        bool retryThrew = false, retryCommitted = false, timedOut = false;
        bool completed = false;
        size_t selections = 0, handlers = 0;
        size_t requestBytes = 0, selectionBytes = 0, referenceBytes = 0;
        std::string retryError;
        size_t preparedSelectionBytes = 0;
        ndn::Buffer expected;
      } state;
      state.expected.resize(test.bytes);
      for (size_t i = 0; i < state.expected.size(); ++i)
        state.expected[i] = static_cast<uint8_t>((i * 131 + 17) % 251);
      auto forbiddenStore = std::make_shared<ForbiddenPublicationStore>();
      ndn_service_framework::test::BootstrapProfile profile;
      profile.serviceName = serviceName;
      profile.providerCount = 1;
      ndn_service_framework::test::RequestScope scope;
      ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
      environment.bootstrap();
      scope = environment.beginRequest(test.name);
      if (rejected) environment.user().setEncryptedLargeDataRangeStore(forbiddenStore);

      environment.provider().addCollaborationHandler(serviceName,
        [&] (ServiceProvider::CollaborationContext& context, const RequestMessage& request) {
          ++state.handlers;
          BOOST_CHECK(request.isInvocationV3());
          BOOST_CHECK(request.getPayload() == ndn::Buffer{0x01});
          const auto& restored = context.assignment().assignmentPayload;
          BOOST_CHECK(restored == state.expected);
          BOOST_CHECK(!parseLargeDataReferencePayload(restored));
          const auto& receipt = context.assignment().preparationFetchReceipt;
          BOOST_REQUIRE(receipt);
          BOOST_CHECK(receipt->complete);
          BOOST_CHECK_EQUAL(receipt->assignmentBytes, test.bytes > 4096 ? test.bytes : 0U);
          BOOST_CHECK_EQUAL(receipt->assignmentObjects, test.bytes > 4096 ? 1U : 0U);
          BOOST_CHECK_EQUAL(receipt->inputBytes, 1U);
          BOOST_CHECK_EQUAL(receipt->inputObjects, 1U);
          BOOST_CHECK_EQUAL(receipt->inputPackets, 0U);
          BOOST_CHECK(receipt->inputNestedInSelection);
          BOOST_CHECK(!receipt->inputNestedInRequest);
          BOOST_CHECK(receipt->inputDisposition ==
            ServiceProvider::InputFetchDisposition::RETRIEVED);
          context.publishFinalResponse(ndn::Buffer{0x6f, 0x6b});
        });
      if (!environment.user().getControllerVersion(environment.profile().serviceName))
        installSignedFixtureStatus(environment);
      environment.enableProductionIngressForTest();
      // Measure the actual SVS publications. AES-GCM keeps the plaintext
      // length and the envelope carries its authentication tag separately.
      const auto requestName = makeRequestNameV2(profile.userIdentity, serviceName, requestId);
      const auto selectionName = makeServiceSelectionNameV2(
        profile.userIdentity, profile.providerIdentity, serviceName, requestId);
      const auto observer = environment.providerPubSub().subscribeToProducer(profile.userNode,
        [&, requestName, selectionName] (const ndn::svs::SVSPubSub::SubscriptionData& publication) {
          if (publication.name != requestName && publication.name != selectionName) return;
          HybridMessageEnvelope encrypted;
          BOOST_REQUIRE(encrypted.wireDecodeV3(ndn::Block(publication.data)));
          BOOST_REQUIRE_EQUAL(encrypted.getVersion(), 3U);
          BOOST_REQUIRE(!encrypted.getCipherText().empty());
          if (publication.name == requestName) {
            BOOST_CHECK_EQUAL(encrypted.getMessageType(), "REQUEST");
            state.requestBytes += encrypted.getCipherText().size();
            environment.markRequestPublished(scope);
          }
          else {
            BOOST_CHECK_EQUAL(encrypted.getMessageType(), "SELECTION");
            ++state.selections;
            state.selectionBytes += encrypted.getCipherText().size();
          }
        }, true, false);
      const auto inventory = std::make_shared<ControlByteStatistics>();
      const auto returnedId = environment.user().BeginCollaborationWithProviders(
        serviceName, ndn::Buffer{0x01}, 200, 10000,
        [&] (const CollaborationAckClosure& closure) {
          state.ackClosed = true;
          BOOST_REQUIRE(closure.invocationV3);
          BOOST_REQUIRE_EQUAL(closure.candidates.size(), 1U);
          BOOST_REQUIRE_EQUAL(closure.candidates.front().providerName, profile.providerIdentity);
          BOOST_REQUIRE(closure.candidates.front().authenticationEvidence.trustSchemaValidated);
          // Own the closure independently of the pending invocation. Most
          // cases follow DI's asynchronous commit; the publication failure
          // deliberately exercises Core's synchronous ACK callback protection.
          auto commit = [&, closure] {
            CollaborationPlan plan;
            plan.ackCollectionTimeMs = 200;
            plan.timeoutMs = 10000;
            CollaborationRoleSpec role;
            role.role = "/first";
            role.service = serviceName;
            role.requiredArtifact = ndn::Name("/artifact/first");
            role.terminalResponseOwner = true;
            plan.roles.push_back(role);
            std::vector<ndn::Buffer> payloads{state.expected};
            if (test.secondOversize) {
              role.role = "/second";
              role.requiredArtifact = ndn::Name("/artifact/second");
              role.terminalResponseOwner = false;
              plan.roles.push_back(role);
              payloads.emplace_back();
              payloads.back().resize(4 * MiB + 1);
              std::fill(payloads.back().begin(), payloads.back().end(), 0x5a);
            }
            plan.participantSelector = std::make_shared<PayloadSelection>(std::move(payloads));
            if (test.revoke) {
              const auto now = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count());
              const auto current = environment.user().getControllerVersion(serviceName);
              BOOST_REQUIRE(current);
              const ControllerVersion next{current->controllerGenerationTimestamp,
                                           current->controllerEpoch + 1};
              const auto certificate = environment.keyChain().getPib()
                .getIdentity(profile.attributeAuthority).getDefaultKey().getDefaultCertificate();
              PolicyStatusData status;
              status.setServiceName(serviceName);
              status.setControllerVersion(next);
              status.setValidity(now - 1000, now + 60000);
              status.setPolicyDigest("sha256:" + std::string(64, 'b'));
              status.setControllerCertificate(certificate.getName());
              status.setAbePublicParametersName(environment.attributeAuthorityPublicParametersName());
              status.setAbePublicParametersDigest(environment.attributeAuthorityPublicParametersDigest());
              RevocationTarget target;
              target.kind = RevocationKind::IDENTITY;
              target.targetIdentity = environment.user().getName();
              status.addRevocation(target);
              ndn::Data packet(makePolicyStatusName(certificate.getIdentity(), serviceName, next));
              packet.setContent(status.wireEncode());
              environment.keyChain().sign(packet, ndn::security::signingByCertificate(certificate));
              const bool verified = ndn::security::verifySignature(packet, certificate);
              BOOST_REQUIRE(verified);
              BOOST_REQUIRE(environment.user().installControllerStatus(status, verified));
            }
            try { state.committed = environment.user().CommitCollaborationPlan(closure.requestId, closure.digest, plan); }
            catch (const std::exception& error) {
              state.threw = true;
              if (!rejected) BOOST_ERROR("unexpected commit failure: " << error.what());
            }
            if (state.committed) {
              // Observe the exact prepared projection while the invocation is
              // live. The Provider independently decrypts and admits the wire.
              const auto selection = environment.user().getPreparedSelectionForTest(
                requestId, profile.providerIdentity);
              state.preparedSelectionBytes = selection.wireEncodeV3().size();
              CollaborationAssignmentEnvelope envelope;
              BOOST_REQUIRE(decodeCollaborationAssignmentEnvelope(
                selection.getAssignmentPayload(), envelope));
              BOOST_CHECK_EQUAL(envelope.role, "/first");
              const auto reference = parseLargeDataReferencePayload(envelope.opaquePayload);
              if (test.bytes <= 4096) {
                BOOST_CHECK(!reference);
                BOOST_CHECK(envelope.opaquePayload == state.expected);
              }
              else {
                BOOST_REQUIRE(reference);
                BOOST_CHECK(reference->encrypted);
                BOOST_CHECK_EQUAL(reference->keyScope, "request");
                BOOST_CHECK(profile.userIdentity.isPrefixOf(reference->dataName));
                BOOST_CHECK_EQUAL(reference->objectType,
                                  "application/vnd.ndnsf.collaboration-assignment-v1");
                BOOST_CHECK_EQUAL(reference->plaintextSize, state.expected.size());
                BOOST_CHECK_EQUAL(reference->digest, sha256TensorBytes(state.expected));
                BOOST_CHECK_LT(envelope.opaquePayload.size(), 4096U);
                state.referenceBytes += envelope.opaquePayload.size();
              }
            }
            if (rejected) {
              // A failed first commit must never become an idempotent success.
              try { state.retryCommitted = environment.user().CommitCollaborationPlan(closure.requestId, closure.digest, plan); }
              catch (const std::exception& error) {
                state.retryThrew = true;
                state.retryError = error.what();
              }
            }
          };
          if (test.failPublication)
            commit();
          else
            environment.user().postToIo(std::move(commit));
        },
        [&] (const ResponseMessage& response) {
          state.completed = response.getStatus() && response.getPayload() == ndn::Buffer{0x6f, 0x6b};
        },
        [&] (const ndn::Name&) { state.timedOut = true; }, requestId,
        {}, RequestCapabilities(), std::nullopt, {}, {}, {}, {}, inventory);
      BOOST_REQUIRE_EQUAL(returnedId, requestId);
      const auto done = [&] { return state.completed || state.threw || state.timedOut; };
      for (size_t round = 0; round < 8 && !done(); ++round)
        environment.pumpUntilWithAttributeAuthority(done);
      if (rejected) {
        // Pump queued Selection/handler work too; absence is not tested only
        // inside the synchronous throw boundary.
        environment.pumpUntilWithAttributeAuthority([] { return false; });
        BOOST_CHECK(state.threw);
        BOOST_CHECK(state.retryThrew);
        BOOST_CHECK(!state.committed);
        BOOST_CHECK(!state.retryCommitted);
        BOOST_CHECK_EQUAL(state.selections, 0U);
        BOOST_CHECK_EQUAL(state.handlers, 0U);
        BOOST_CHECK_EQUAL(forbiddenStore->calls, test.failPublication ? 1U : 0U);
        if (test.failPublication)
          BOOST_CHECK(state.retryError.find("invocation is unavailable") != std::string::npos);
        BOOST_CHECK_EQUAL(environment.user().getLargeDataServingMetricsForTest().publicationCount, 0U);
      }
      else {
        BOOST_CHECK(!state.threw);
        BOOST_CHECK(state.committed);
        BOOST_CHECK(state.completed);
        BOOST_CHECK(!state.timedOut);
        BOOST_CHECK_EQUAL(state.selections, 1U);
        BOOST_CHECK_EQUAL(state.handlers, 1U);
        if (test.bytes > 4096)
          BOOST_CHECK_GT(environment.user().getLargeDataServingMetricsForTest().segmentReadCount, 0U);
        else
          BOOST_CHECK_EQUAL(environment.user().getLargeDataServingMetricsForTest().publicationCount, 0U);
      }
      environment.providerPubSub().unsubscribe(observer);
      BOOST_CHECK(state.ackClosed);
      BOOST_CHECK_GT(state.requestBytes, 0U);
      BOOST_CHECK_EQUAL(state.preparedSelectionBytes, state.selectionBytes);
      const auto measured = inventory->seal();
      BOOST_CHECK(measured.complete);
      const auto entry = [&] (ControlByteKind kind) -> const ControlByteStatistics::Entry& {
        return measured.entries[static_cast<size_t>(kind)];
      };
      BOOST_CHECK_EQUAL(entry(ControlByteKind::REQUEST_PREPARED).calls, 1U);
      BOOST_CHECK_EQUAL(entry(ControlByteKind::REQUEST_PREPARED).bytes, state.requestBytes);
      BOOST_CHECK_GE(entry(ControlByteKind::ACK_DECODED).calls, 1U);
      BOOST_CHECK_EQUAL(entry(ControlByteKind::ACK_DECODE_FAILED).calls, 0U);
      BOOST_CHECK_EQUAL(entry(ControlByteKind::SELECTION_PREPARED).calls, state.selections);
      BOOST_CHECK_EQUAL(entry(ControlByteKind::SELECTION_PREPARED).bytes, state.selectionBytes);
      BOOST_CHECK_EQUAL(entry(ControlByteKind::ASSIGNMENT_EXTERNAL_PLAINTEXT).bytes,
                        !rejected && test.bytes > 4096 ? test.bytes : 0U);
      BOOST_CHECK_EQUAL(entry(ControlByteKind::ASSIGNMENT_EXTERNAL_REFERENCE).bytes,
                        state.referenceBytes);
      if (!rejected && test.bytes <= 4096) {
        // Plan preparation and final Selection preparation independently
        // inspect the same inline representation; these are decisions.
        BOOST_CHECK_EQUAL(entry(ControlByteKind::ASSIGNMENT_INLINE).calls, 2U);
        BOOST_CHECK_EQUAL(entry(ControlByteKind::ASSIGNMENT_INLINE).bytes, 2 * test.bytes);
      }
      environment.updateRequestResidue(scope, {});
      environment.resetRequest(scope);
    }
  }
}

BOOST_AUTO_TEST_CASE(Spec175DiWriterExposesCursorAndOneTerminal)
{
  std::uint64_t nextCursor = 0;
  std::vector<std::uint64_t> committed;
  bool responseFinished = false;
  auto core = std::make_shared<StreamedResponseWriterCore>(
    [&] (const ndn::Buffer&, std::uint64_t& cursor) {
      cursor = ++nextCursor;
      committed.push_back(cursor);
      return true;
    },
    [&] (const ndn::Buffer&, StreamFinishReason reason) {
      responseFinished = reason == StreamFinishReason::ApplicationComplete;
      return responseFinished;
    },
    [] (StreamedInvocationErrorCode, const std::string&) { return true; },
    [] { return false; },
    [] { return std::chrono::milliseconds(1000); });

  ndn::Buffer event(reinterpret_cast<const uint8_t*>("token"), 5);
  std::uint64_t cursor = 0;
  BOOST_CHECK(core->publish(event, cursor));
  BOOST_CHECK_EQUAL(cursor, 1U);
  BOOST_REQUIRE_EQUAL(committed.size(), 1U);
  BOOST_CHECK_EQUAL(committed.front(), 1U);
  BOOST_CHECK(core->finish(ndn::Buffer(), StreamFinishReason::ApplicationComplete));
  BOOST_CHECK(responseFinished);
  BOOST_CHECK(!core->publish(event, cursor));
  BOOST_CHECK(!core->finish(ndn::Buffer(), StreamFinishReason::ApplicationComplete));
}

BOOST_AUTO_TEST_CASE(Spec196CoreTargetedResponseMergesIntoPlacementSnapshot)
{
  using namespace ndn_service_framework;
  test::BootstrapProfile profile;
  profile.providerCount = 2;
  profile.userAdditionalServices = {ndn::Name(NETWORK_PROBE_SERVICE)};
  profile.providerAdditionalServices = {ndn::Name(NETWORK_PROBE_SERVICE)};
  test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE_MESSAGE(environment.status() == test::EnvironmentStatus::Ready,
                        environment.failureReason());
  environment.pumpUntilReady();
  if (!environment.user().getControllerVersion(environment.profile().serviceName))
    installSignedFixtureStatus(environment);
  environment.enableProductionIngressForTest();
  environment.pumpUntilReady();

  const auto service = environment.profile().serviceName;
  std::vector<ServiceProvider::ServiceRegistration> registrations;
  for (std::size_t i = 0; i < environment.providerCount(); ++i) {
    auto& provider = environment.provider(i);
    auto measurementHandler = makeNativePlacementMeasurementTargetedHandler(provider);
    registrations.push_back(provider.addScopedTargetedService(
      ndn::Name(NETWORK_PROBE_SERVICE),
      [measurementHandler = std::move(measurementHandler)] (
        const ndn::Name& requester, const ndn::Name& providerName,
        const ndn::Name& serviceName, const ndn::Name& requestId,
        const RequestMessage& request,
        ServiceProvider::AsyncTargetedCompletion complete) mutable {
        measurementHandler(requester, providerName, serviceName, requestId,
                           request, std::move(complete));
      }));
    provider.setUseTokens(true);
  }
  environment.user().setUseTokens(true);

  std::vector<ndn::Name> roster{
    environment.provider(0).getName(), environment.provider(1).getName()};
  std::sort(roster.begin(), roster.end());
  const auto observer = roster.front();
  const auto target = roster.back();
  const auto rosterUris = [&] {
    NativeJson values = NativeJson::array();
    for (const auto& provider : roster) values.push_back(provider.toUri());
    return values;
  }();
  const auto requester = environment.user().getName();
  const auto nowMs = static_cast<std::uint64_t>(
    std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count());
  const auto deadlineMs = nowMs + 8000;
  const std::string requestId = "/spec196/targeted-core-flow/request/one";
  const std::uint64_t attempt = 1;
  const auto nonce = nativePlanningDigest("spec196-core-flow-probe").substr(7, 32);
  const auto rosterDigest = nativePlanningDigest(nativeCanonicalJson(rosterUris));
  const auto observerUri = observer.toUri();
  const auto targetUri = target.toUri();
  const auto serviceUri = service.toUri();
  const NativeJson rttPairs = NativeJson::array({NativeJson{
    {"src_provider", observerUri}, {"dst_provider", targetUri}}});
  const NativeJson scope{
    {"schema", "ndnsf-di-placement-probe-scope-v1"},
    {"request_id", requestId}, {"attempt", attempt},
    {"requester_identity", requester.toUri()},
    {"observer_provider", observerUri}, {"service", serviceUri},
    {"provider_roster", rosterUris}, {"roster_digest", rosterDigest},
    {"rtt_pairs", rttPairs}, {"goodput_edges", NativeJson::array()},
    {"deadline_ms", deadlineMs}, {"intent_nonce", nonce}};
  const auto scopeDigest = nativePlanningDigest(nativeCanonicalJson(scope));
  const auto makeRequest = [&] (const std::string& action,
                                const ndn::Name& destination) {
    auto payload = scope;
    payload["action"] = action;
    payload["schema"] = "ndnsf-di-placement-probe-request-v1";
    payload["measurement_kinds"] = NativeJson::array({"active_probe_rtt"});
    payload["scope_digest"] = scopeDigest;
    const auto wire = nativeCanonicalJson(payload);
    ndn::Buffer bytes(reinterpret_cast<const std::uint8_t*>(wire.data()), wire.size());
    RequestMessage request;
    request.setTargetProvider(destination);
    request.setPayload(bytes, bytes.size());
    return request;
  };

  std::optional<ResponseMessage> authorizationResponse;
  bool authorizationTimedOut = false;
  const auto authorizationId = environment.user().RequestServiceTargeted(
    target, ndn::Name(NETWORK_PROBE_SERVICE), makeRequest("authorize", target), 4000,
    [&] (const ndn::Name&) { authorizationTimedOut = true; },
    [&] (const ResponseMessage& response) { authorizationResponse = response; });
  BOOST_REQUIRE(!authorizationId.empty());
  environment.pumpUntil([&] {
    return authorizationResponse.has_value() || authorizationTimedOut;
  });
  BOOST_REQUIRE_MESSAGE(authorizationResponse,
                        "Core targeted scope authorization timed out");
  BOOST_REQUIRE_MESSAGE(authorizationResponse->getStatus(),
                        authorizationResponse->getErrorInfo());

  auto measurementRequest = makeRequest("measure", observer);
  measurementRequest.setTokens({{"targeted.refill", "1"}});
  std::optional<ResponseMessage> measurementResponse;
  bool measurementTimedOut = false;
  const auto measurementId = environment.user().RequestServiceTargeted(
    observer, ndn::Name(NETWORK_PROBE_SERVICE), std::move(measurementRequest), 6000,
    [&] (const ndn::Name&) { measurementTimedOut = true; },
    [&] (const ResponseMessage& response) { measurementResponse = response; });
  BOOST_REQUIRE(!measurementId.empty());
  environment.pumpUntil([&] {
    return measurementResponse.has_value() || measurementTimedOut;
  });
  BOOST_REQUIRE_MESSAGE(measurementResponse,
                        "Core targeted measurement response timed out");
  BOOST_REQUIRE_MESSAGE(measurementResponse->getStatus(),
                        measurementResponse->getErrorInfo());
  const auto responsePayload = measurementResponse->getPayload();
  const auto response = nativeParseJson(std::string(
    reinterpret_cast<const char*>(responsePayload.data()), responsePayload.size()));
  BOOST_CHECK_EQUAL(response.at("schema").get<std::string>(),
                    "ndnsf-di-placement-probe-response-v1");
  BOOST_CHECK_EQUAL(response.at("observer_provider").get<std::string>(), observerUri);
  BOOST_CHECK_EQUAL(response.at("scope_digest").get<std::string>(), scopeDigest);
  BOOST_CHECK_EQUAL(response.at("requested_rtt_count").get<std::size_t>(), 1U);
  BOOST_REQUIRE_EQUAL(response.at("observations").size(), 1U);
  const auto& measuredRtt = response.at("observations").front();
  BOOST_CHECK_EQUAL(measuredRtt.at("observer").get<std::string>(), observerUri);
  BOOST_CHECK_EQUAL(measuredRtt.at("target").get<std::string>(), targetUri);
  BOOST_CHECK_EQUAL(measuredRtt.at("kind").get<std::string>(), "active_probe_rtt");
  BOOST_CHECK_GT(measuredRtt.at("value").get<double>(), 0.0);
  BOOST_CHECK(measuredRtt.at("target_signature_validated").get<bool>());
  BOOST_CHECK(!measuredRtt.at("data_name").get<std::string>().empty());
  BOOST_CHECK_EQUAL(measuredRtt.size(), 9U);
  BOOST_CHECK(!measuredRtt.contains("probe_rtt_ms"));
  BOOST_CHECK(!measuredRtt.contains("probe_profile_validated"));
  BOOST_CHECK(!measuredRtt.contains("payload_bytes"));
  BOOST_CHECK_LE(responsePayload.size(), 4096U);
  BOOST_CHECK_EQUAL(response.at("observations").size() +
                      response.at("omitted_rtt_count").get<std::size_t>(), 1U);

  NativeOfferBindingContext context;
  context.requestId = requestId;
  context.attempt = attempt;
  context.requesterIdentity = requester.toUri();
  context.serviceName = serviceUri;
  context.deadlineMs = deadlineMs;
  for (const auto& provider : roster) context.candidateProviders.push_back(provider.toUri());
  context.allowedRttPairs.push_back(NativeJson{
    {"src_provider", observerUri}, {"dst_provider", targetUri}});
  NativePlacementProbeObserverV1 probeObserver;
  probeObserver.observerProvider = observerUri;
  probeObserver.rttPairs.push_back({observerUri, targetUri});
  NativePlacementProbeRoundV1 round;
  round.intent.observers.push_back(probeObserver);
  round.intentNonceByObserver.emplace(observerUri, nonce);
  round.responseByObserver.emplace(observerUri, response);
  const auto providerBoot = [&] (const ndn::Name& name) {
    for (std::size_t i = 0; i < environment.providerCount(); ++i) {
      if (environment.provider(i).getName() == name)
        return environment.provider(i).getProviderBootEpoch();
    }
    return std::string{};
  };
  const auto mergeNowMs = static_cast<std::uint64_t>(
    std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count());
  NativeJson initialValue{
    {"eligible_link_observations", NativeJson::array()},
    {"provider_offers", NativeJson::array({
      NativeJson{{"provider", observerUri}, {"boot_epoch", providerBoot(observer)}},
      NativeJson{{"provider", targetUri}, {"boot_epoch", providerBoot(target)}}})}};
  NativePlacementObservationSnapshotV4 initialSnapshot{
    initialValue, nativePlanningDigest(nativeCanonicalJson(initialValue)),
    mergeNowMs, deadlineMs};
  const auto merged = mergeNativePlacementProbeRoundV1(
    initialSnapshot, round, context, mergeNowMs);
  BOOST_CHECK_NE(merged.digest, initialSnapshot.digest);
  BOOST_CHECK_EQUAL(merged.value.at("targeted_probe_round_completed_at_ms")
                      .get<std::uint64_t>(), mergeNowMs);
  BOOST_REQUIRE_EQUAL(merged.value.at("eligible_link_observations").size(), 1U);
  const auto& scoredRow = merged.value.at("eligible_link_observations").front();
  BOOST_CHECK_EQUAL(scoredRow.at("reported_by").get<std::string>(), observerUri);
  BOOST_CHECK_EQUAL(scoredRow.at("row").at("src_peer").get<std::string>(), observerUri);
  BOOST_CHECK_EQUAL(scoredRow.at("row").at("dst_peer").get<std::string>(), targetUri);
  BOOST_CHECK_EQUAL(scoredRow.at("row").at("kind").get<std::string>(),
                    "ACTIVE_PROBE_RTT");
  BOOST_CHECK_EQUAL(scoredRow.at("row").at("rtt_ms").get<double>(),
                    measuredRtt.at("value").get<double>());
}

BOOST_AUTO_TEST_CASE(Spec220CollaborationFacePublicationIsRequestObserved)
{
  using namespace ndn_service_framework;
  test::BootstrapProfile profile;
  profile.providerCount = 1;
  test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  BOOST_REQUIRE(environment.status() == test::EnvironmentStatus::Ready);

  auto& provider = environment.provider(0);
  struct ObserverState
  {
    std::shared_ptr<NativeWorkStatistics> statistics =
      std::make_shared<NativeWorkStatistics>();
    std::mutex mutex;
    std::condition_variable condition;
    std::thread::id observedThread;
    std::uint64_t completed = 0;
  };
  auto state = std::make_shared<ObserverState>();
  ndn_service_framework::CollaborationLocalWorkObserver observer;
  observer.owner = std::static_pointer_cast<void>(state);
  observer.observe = [] (const std::shared_ptr<void>& owner,
                         std::string_view phase,
                         ndn_service_framework::CollaborationLocalWorkObserver::Operation operation,
                         void* operationContext) {
    auto observed = std::static_pointer_cast<ObserverState>(owner);
    {
      std::lock_guard<std::mutex> lock(observed->mutex);
      observed->observedThread = std::this_thread::get_id();
    }
    NativeWorkScope work(observed->statistics, phase, NativeWorkKind::LOCAL);
    operation(operationContext);
  };
  observer.addCount = [] (const std::shared_ptr<void>& owner,
                          std::string_view name, std::uint64_t value) {
    auto observed = std::static_pointer_cast<ObserverState>(owner);
    observed->statistics->addCount(name, value);
    if (name == "collaboration.publish.callbackCompleted") {
      {
        std::lock_guard<std::mutex> lock(observed->mutex);
        observed->completed += value;
      }
      observed->condition.notify_all();
    }
  };

  auto callbackEntered = std::make_shared<std::promise<void>>();
  auto callbackEnteredFuture = callbackEntered->get_future();
  auto releaseCallback = std::make_shared<std::promise<void>>();
  const auto releaseCallbackFuture = releaseCallback->get_future().share();
  std::atomic<bool> pumpDone{false};
  std::thread pumpThread;
  struct Cleanup
  {
    ndn_service_framework::ServiceProvider& provider;
    std::shared_ptr<std::promise<void>> release;
    std::atomic<bool>& pumpDone;
    std::thread& pumpThread;
    ~Cleanup()
    {
      try {
        release->set_value();
      }
      catch (const std::future_error&) {
      }
      pumpDone.store(true, std::memory_order_release);
      if (pumpThread.joinable()) pumpThread.join();
      ServiceProviderTestAccess::setCollaborationPublicationInterceptor(provider, {});
    }
  } cleanup{provider, releaseCallback, pumpDone, pumpThread};
  ServiceProviderTestAccess::setCollaborationPublicationInterceptor(provider,
    [callbackEntered, releaseCallbackFuture] (const ndn::Name&) {
      callbackEntered->set_value();
      releaseCallbackFuture.wait();
      return false;
    });

  ndn_service_framework::ServiceProvider::CollaborationAssignment assignment;
  assignment.role = "/spec220/role";
  assignment.scopeKeys.emplace("spec220", ndn::Buffer(32, 0x5a));
  ndn_service_framework::ServiceProvider::CollaborationContext context(
    provider, environment.user().getName(), ndn::Name("/spec220/publish-observer"),
    RequestMessage(), assignment);

  pumpThread = std::thread([&] {
    environment.pumpUntil([&] {
      return pumpDone.load(std::memory_order_acquire);
    });
  });
  context.publish("spec220", ndn::Name("/spec220/callback"),
                  ndn::Buffer{'x'}, observer);
  const auto entered = callbackEnteredFuture.wait_for(std::chrono::seconds(5)) ==
    std::future_status::ready;
  auto pending = state->statistics->snapshot();
  BOOST_CHECK(entered);
  BOOST_CHECK_EQUAL(pending.counts.at("collaboration.publish.callbackSubmitted"), 1U);
  BOOST_CHECK_EQUAL(pending.counts.count("collaboration.publish.callbackCompleted"), 0U);
  if (entered) {
    BOOST_CHECK_EQUAL(pending.activeSpans, 1U);
    BOOST_CHECK(!pending.complete);
  }

  try {
    releaseCallback->set_value();
  }
  catch (const std::future_error&) {
  }
  {
    std::unique_lock<std::mutex> lock(state->mutex);
    state->condition.wait_for(lock, std::chrono::seconds(5), [&] {
      return state->completed == 1;
    });
  }
  const auto completed = state->statistics->snapshot();
  BOOST_CHECK_EQUAL(state->completed, 1U);
  BOOST_CHECK(completed.complete);
  BOOST_CHECK_EQUAL(completed.activeSpans, 0U);
  BOOST_REQUIRE_EQUAL(completed.phases.count("collaboration-face-publish"), 1U);
  BOOST_CHECK(completed.phases.at("collaboration-face-publish").kind ==
              NativeWorkKind::LOCAL);
  BOOST_CHECK_EQUAL(completed.phases.at("collaboration-face-publish").calls, 1U);
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    BOOST_CHECK_NE(state->observedThread, std::this_thread::get_id());
  }

  auto unobservedCallback = std::make_shared<std::promise<void>>();
  auto unobservedFuture = unobservedCallback->get_future();
  ServiceProviderTestAccess::setCollaborationPublicationInterceptor(provider,
    [unobservedCallback] (const ndn::Name&) {
      unobservedCallback->set_value();
      return false;
    });
  context.publish("spec220", ndn::Name("/spec220/no-observer"), ndn::Buffer{'y'});
  BOOST_CHECK(unobservedFuture.wait_for(std::chrono::seconds(5)) ==
              std::future_status::ready);
  const auto unchanged = state->statistics->snapshot();
  BOOST_CHECK_EQUAL(unchanged.counts.at("collaboration.publish.callbackSubmitted"), 1U);
  BOOST_CHECK_EQUAL(unchanged.counts.at("collaboration.publish.callbackCompleted"), 1U);
  BOOST_CHECK_EQUAL(unchanged.phases.at("collaboration-face-publish").calls, 1U);
  pumpDone.store(true, std::memory_order_release);
  pumpThread.join();
}

BOOST_AUTO_TEST_SUITE_END()

} // namespace ndnsf::di::tests
