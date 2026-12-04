#include "tests/fixtures/service-provider-test-access.hpp"
#include "tests/fixtures/test-resource-paths.hpp"
#include "tests/boost-test.hpp"

#include "tests/integration-tests/ndnsf-integration-fixture.hpp"
#include "ndn-service-framework/InvocationStream.hpp"
#include "ndn-service-framework/HybridMessageCrypto.hpp"
#include "ndn-service-framework/PolicyStatus.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/OnnxRuntimeModelRunner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"

#include <ndn-cxx/util/scope.hpp>
#include <ndn-cxx/util/time-custom-clock.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <future>
#include <map>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace ndn_service_framework::test {

namespace {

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
  const auto block = envelope.WireEncode();
  return {std::move(key), ndn::Buffer(block.data(), block.size())};
}

void
prepareStreamCrypto(NdnsfIntegrationEnvironment& environment,
                    const ndn::Name& serviceName)
{
  const auto ackKey = environment.provider().prepareHybridSendKeyForTest(
      serviceName, "ACK");
  environment.user().cacheHybridReceiveKeyForTest(
      ackKey.keyId, ackKey.epochId, ackKey.key);
  const auto responseKey = environment.provider().prepareHybridSendKeyForTest(
      serviceName, "RESPONSE");
  environment.user().cacheHybridReceiveKeyForTest(
      responseKey.keyId, responseKey.epochId, responseKey.key);
  const auto selectionKey = environment.user().prepareHybridSendKeyForTest(
      serviceName, "SELECTION");
  environment.provider().cacheHybridReceiveKeyForTest(
      selectionKey.keyId, selectionKey.epochId, selectionKey.key);
}

void
installEncryptedRequestPublisher(NdnsfIntegrationEnvironment& environment,
                                 const ndn::Name& serviceName,
                                 RequestScope* requestScope = nullptr)
{
  environment.user().setRequestPublisher(
      [&environment, serviceName, requestScope] (const ndn::Name&, const ndn::Name& requestName,
                                                 const std::vector<ndn::Name>& providers,
                                                 const ndn::Name& publishedService,
                                                 const RequestMessage& request, size_t strategy) {
        BOOST_REQUIRE(providers.empty());
        BOOST_CHECK_EQUAL(publishedService, serviceName);
        BOOST_CHECK_EQUAL(strategy, tlv::FirstResponding);
        const auto requestId = parseRequestNameV2(requestName)->requestId;
        const auto requestBlock = request.WireEncode();
        const auto encrypted = makeTestHybridPublication(
            requestName, serviceName, requestId, environment.user().getName(),
            "REQUEST", ndn::Buffer(requestBlock.data(), requestBlock.size()));
        environment.provider().cacheHybridReceiveKeyForTest(
            encrypted.key.keyId, encrypted.key.epochId, encrypted.key.key);
        if (requestScope && !requestScope->requestPublished) {
          environment.markRequestPublished(*requestScope);
        }
        environment.userPubSub().publish(
            requestName,
            ndn::span<const uint8_t>(encrypted.wire.data(), encrypted.wire.size()));
      });
}

void
installEncryptedTargetedRequestPublisher(NdnsfIntegrationEnvironment& environment,
                                         const ndn::Name& serviceName,
                                         const ndn::Name& providerName)
{
  environment.user().setRequestPublisher(
      [&environment, serviceName, providerName] (const ndn::Name&, const ndn::Name& requestName,
                                                 const std::vector<ndn::Name>& providers,
                                                 const ndn::Name& publishedService,
                                                 const RequestMessage& request, size_t strategy) {
        BOOST_REQUIRE_EQUAL(providers.size(), 1);
        BOOST_CHECK_EQUAL(providers.front(), providerName);
        BOOST_CHECK_EQUAL(publishedService, serviceName);
        BOOST_CHECK_EQUAL(strategy, tlv::FirstResponding);
        BOOST_CHECK_EQUAL(request.getRequestMode(), tlv::TargetedBootstrapRequest);
        const auto requestId = parseRequestNameV2(requestName)->requestId;
        const auto requestBlock = request.WireEncode();
        const auto encrypted = makeTestHybridPublication(
            requestName, serviceName, requestId, environment.user().getName(),
            "REQUEST", ndn::Buffer(requestBlock.data(), requestBlock.size()));
        environment.provider().cacheHybridReceiveKeyForTest(
            encrypted.key.keyId, encrypted.key.epochId, encrypted.key.key);
        environment.userPubSub().publish(
            requestName,
            ndn::span<const uint8_t>(encrypted.wire.data(), encrypted.wire.size()));
      });
}

StreamedInvocationOptions
testStreamOptions()
{
  StreamedInvocationOptions options;
  options.maxEvents = 8;
  options.interestWindow = 4;
  options.reorderCapacity = 4;
  options.publisherQueueCapacity = 4;
  options.retentionMs = 3000;
  options.maxEventWireBytes = 4096;
  return options;
}

std::filesystem::path
findSpec175OneRoleFixture()
{
  return ndnsf::test::testFixturePath(
    "spec175/tiny-causal-lm-v1/one-role/role-0.onnx").parent_path();
}

ndnsf::di::TensorBundle
makeStreamZeroState(const std::string& name)
{
  return ndnsf::di::makeEncodedTensorBundle(
    name,
    {ndnsf::di::NamedTensor{name, ndnsf::di::TensorElementType::Float32,
                            {4, 8},
                            std::vector<std::uint8_t>(4 * 8 * sizeof(float), 0)}});
}

ndnsf::di::TensorBundle
makeStreamInputIds(std::int64_t token)
{
  std::vector<std::uint8_t> bytes(sizeof(token));
  std::memcpy(bytes.data(), &token, sizeof(token));
  return ndnsf::di::makeEncodedTensorBundle(
    "input_ids",
    {ndnsf::di::NamedTensor{"input_ids", ndnsf::di::TensorElementType::Int64,
                            {1, 1}, std::move(bytes)}});
}

ndnsf::di::NativeModelRunnerSpec
makeStreamStatefulSpec(const std::filesystem::path& path)
{
  ndnsf::di::NativeModelRunnerSpec spec;
  spec.role = "/LLM/Pipeline/Stage/0";
  spec.kind = "spec175-tiny-stateful-onnx";
  spec.backend = "onnxruntime";
  spec.path = path.string();
  spec.metadata["executionProvider"] = "cpu";
  spec.metadata["statefulModel"] = "true";
  spec.metadata["inputNames"] =
    "input_ids,attention_kv_in,recurrent_state_in,convolution_state_in";
  spec.metadata["outputNames"] =
    "logits,attention_kv_out,recurrent_state_out,convolution_state_out";
  spec.metadata["stateInputNames"] =
    "attention_kv_in,recurrent_state_in,convolution_state_in";
  spec.metadata["stateOutputNames"] =
    "attention_kv_out,recurrent_state_out,convolution_state_out";
  return spec;
}

std::vector<ndnsf::di::NamedTensor>
decodeStreamOutput(const std::map<std::string, ndnsf::di::TensorBundle>& outputs)
{
  const auto found = outputs.find("onnx-output-bundle");
  if (found == outputs.end()) {
    throw std::runtime_error("native stream runner returned no ONNX output bundle");
  }
  return ndnsf::di::decodeTensorBundle(found->second.payload);
}

ndnsf::di::TensorBundle
streamStateOutputAsInput(const std::vector<ndnsf::di::NamedTensor>& tensors,
                         const std::string& outputName)
{
  const auto& output = ndnsf::di::findTensor(tensors, outputName);
  const auto inputName = outputName.substr(0, outputName.size() - 4) + "_in";
  return ndnsf::di::makeEncodedTensorBundle(
    inputName,
    {ndnsf::di::NamedTensor{inputName, output.elementType, output.shape,
                            output.payload}});
}

} // namespace

BOOST_AUTO_TEST_SUITE(Spec175InvocationStream)

BOOST_AUTO_TEST_CASE(NativeTinyOnnxStreamRunsPersistentState)
{
  const auto fixture = findSpec175OneRoleFixture();
  BOOST_REQUIRE_MESSAGE(!fixture.empty(),
                        "Spec175 one-role ONNX fixture is unavailable");
  BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Spec175/Stream/NativeTiny");
  NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();

  const auto serviceName = environment.profile().serviceName;
  prepareStreamCrypto(environment, serviceName);
  auto runner = std::make_shared<ndnsf::di::OnnxRuntimeModelRunner>(
    makeStreamStatefulSpec(fixture / "role-0.onnx"));
  bool handlerCalled = false;
  // maxEvents includes the terminal End cursor; eight application events
  // therefore require a nine-cursor budget.
  auto streamOptions = testStreamOptions();
  streamOptions.maxEvents = 9;
  environment.provider().addStreamingHandler<ndn::Buffer, ndn::Buffer, ndn::Buffer>(
    serviceName,
    [runner, &handlerCalled] (const ndn::Buffer& request,
                              StreamedResponseWriter<ndn::Buffer, ndn::Buffer>& writer) {
      handlerCalled = request.size() == 5;
      std::map<std::string, ndnsf::di::TensorBundle> state{
        {"attention_kv_in", makeStreamZeroState("attention_kv_in")},
        {"recurrent_state_in", makeStreamZeroState("recurrent_state_in")},
        {"convolution_state_in", makeStreamZeroState("convolution_state_in")},
      };
      std::int64_t token = 3;
      const std::vector<std::int64_t> expected{4, 5, 6, 7, 8, 9, 10, 2};
      for (const auto expectedToken : expected) {
        ndnsf::di::RoleExecutionContext context;
        context.sessionId = "spec175-native-stream";
        context.role = "/LLM/Pipeline/Stage/0";
        context.inputsByScope = state;
        context.inputsByScope.emplace("input_ids", makeStreamInputIds(token));
        const auto outputs = decodeStreamOutput(runner->run(context));
        const auto& logits = ndnsf::di::findTensor(outputs, "logits");
        BOOST_REQUIRE_EQUAL(static_cast<int>(logits.elementType),
                            static_cast<int>(ndnsf::di::TensorElementType::Float32));
        BOOST_REQUIRE_EQUAL(logits.payload.size(), 32U * sizeof(float));
        const auto* values = reinterpret_cast<const float*>(logits.payload.data());
        const auto* best = std::max_element(values, values + 32);
        BOOST_REQUIRE(best != values + 32);
        BOOST_REQUIRE_EQUAL(std::distance(values, best), expectedToken);

        std::string eventText = std::to_string(expectedToken);
        const ndn::Buffer event(reinterpret_cast<const std::uint8_t*>(eventText.data()),
                                eventText.size());
        BOOST_REQUIRE(writer.publish(event));
        state["attention_kv_in"] = streamStateOutputAsInput(
          outputs, "attention_kv_out");
        state["recurrent_state_in"] = streamStateOutputAsInput(
          outputs, "recurrent_state_out");
        state["convolution_state_in"] = streamStateOutputAsInput(
          outputs, "convolution_state_out");
        token = expectedToken;
      }
      const ndn::Buffer result(reinterpret_cast<const std::uint8_t*>("native-onnx"), 11);
      writer.finish(result, StreamFinishReason::Eos);
    });
  environment.enableProductionIngressForTest();
  installEncryptedRequestPublisher(environment, serviceName);

  const auto options = streamOptions;
  const ndn::Buffer request(reinterpret_cast<const std::uint8_t*>("hello"), 5);
  std::vector<std::string> events;
  std::string result;
  std::vector<StreamedInvocationError> errors;
  auto handle = environment.user().RequestServiceStreaming<ndn::Buffer,
                                                            ndn::Buffer,
                                                            ndn::Buffer>(
    serviceName, request, options,
    [&] (const ndn::Buffer& event) {
      events.emplace_back(reinterpret_cast<const char*>(event.data()), event.size());
    },
    [&] (const ndn::Buffer& response) {
      result.assign(reinterpret_cast<const char*>(response.data()), response.size());
    },
    [&] (const StreamedInvocationError& error) { errors.push_back(error); });

  BOOST_REQUIRE(handle);
  const auto terminal = [&] {
    const auto status = handle->status();
    return status == StreamedInvocationStatus::Completed ||
           status == StreamedInvocationStatus::Failed;
  };
  for (int round = 0; round < 16 && !terminal(); ++round) {
    environment.pumpUntil(terminal);
  }
  const std::vector<std::string> expectedEvents{"4", "5", "6", "7", "8", "9", "10", "2"};
  BOOST_CHECK(handlerCalled);
  for (const auto& error : errors) {
    BOOST_TEST_MESSAGE("native tiny stream error code=" <<
                       static_cast<int>(error.code) << " message=" << error.message);
  }
  BOOST_CHECK(errors.empty());
  BOOST_CHECK_EQUAL_COLLECTIONS(events.begin(), events.end(),
                                expectedEvents.begin(), expectedEvents.end());
  BOOST_CHECK_EQUAL(result, "native-onnx");
  BOOST_CHECK(handle->status() == StreamedInvocationStatus::Completed);
  BOOST_CHECK_EQUAL(handle->metrics().deliveredEvents, expectedEvents.size());
}

BOOST_AUTO_TEST_CASE(NativeTinyOnnxAdapterRunsIncrementalStream)
{
  const auto fixture = findSpec175OneRoleFixture();
  BOOST_REQUIRE_MESSAGE(!fixture.empty(),
                        "Spec175 one-role ONNX fixture is unavailable");
  auto spec = makeStreamStatefulSpec(fixture / "role-0.onnx");
  spec.metadata["providerIdentity"] = "/test/provider/spec175-native-adapter";
  spec.metadata["providerBootId"] = "spec175-native-adapter-boot";
  spec.metadata["streamingGeneration"] = "true";
  spec.metadata["maxGeneratedTokens"] = "8";
  spec.metadata["eosTokenIds"] = "2";
  spec.metadata["samplingDigest"] =
    "sha256:1750001000000000000000000000000000000000000000000000000000000000";
  ndnsf::di::OnnxRuntimeModelRunner runner(spec);

  ndnsf::di::RoleExecutionContext context;
  context.sessionId = "spec175-native-adapter-stream";
  context.role = "/LLM/Pipeline/Stage/0";
  context.inputsByScope.emplace("input_ids", makeStreamInputIds(3));
  std::vector<std::string> events;
  context.streamEventSink = [&events] (const std::vector<std::uint8_t>& payload) {
    events.emplace_back(payload.begin(), payload.end());
    return true;
  };

  const auto outputs = runner.runStreamed(context);
  BOOST_REQUIRE(outputs.has_value());
  BOOST_REQUIRE(outputs->count("final-response") == 1);
  const auto& finalPayload = outputs->at("final-response").payload;
  const std::string finalText(finalPayload.begin(), finalPayload.end());
  BOOST_CHECK(finalText.find("\"tokenIds\":[4,5,6,7,8,9,10,2]") !=
              std::string::npos);
  BOOST_REQUIRE_EQUAL(events.size(), 8U);
  BOOST_CHECK(events.front().find("\"tokenId\":4") != std::string::npos);
  BOOST_CHECK(events.back().find("\"tokenId\":2") != std::string::npos);
  BOOST_CHECK(events.back().find("\"finishHint\":\"EOS\"") !=
              std::string::npos);
}

BOOST_AUTO_TEST_CASE(NormalServiceOnlyRequestPublishesOrderedEventsAndOneResult)
{
  BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Spec175/Stream");
  NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();

  const auto serviceName = environment.profile().serviceName;
  prepareStreamCrypto(environment, serviceName);
  bool handlerCalled = false;
  environment.provider().addStreamingHandler<ndn::Buffer, ndn::Buffer, ndn::Buffer>(
      serviceName,
      [&] (const ndn::Buffer& request,
           StreamedResponseWriter<ndn::Buffer, ndn::Buffer>& writer) {
        handlerCalled = request.size() == 5;
        const ndn::Buffer first(reinterpret_cast<const uint8_t*>("event-1"), 7);
        const ndn::Buffer second(reinterpret_cast<const uint8_t*>("event-2"), 7);
        const ndn::Buffer third(reinterpret_cast<const uint8_t*>("event-3"), 7);
        const ndn::Buffer result(reinterpret_cast<const uint8_t*>("result"), 6);
        if (!writer.publish(first) || !writer.publish(second) || !writer.publish(third)) {
          writer.fail(StreamedInvocationErrorCode::ProviderFailure,
                      "test publisher rejected an event");
          return;
        }
        writer.finish(result, StreamFinishReason::Eos);
      });
  environment.enableProductionIngressForTest();

  // The LocalMock fixture deliberately bypasses controller/NAC-ABE bootstrap,
  // but still publishes the real encrypted Request through SVS.  This keeps
  // the stream test focused on Core event transport and exact Interests.
  installEncryptedRequestPublisher(environment, serviceName);

  auto options = testStreamOptions();

  const ndn::Buffer request(reinterpret_cast<const uint8_t*>("hello"), 5);
  std::vector<std::string> events;
  std::string result;
  std::vector<StreamedInvocationError> errors;
  auto handle = environment.user().RequestServiceStreaming<ndn::Buffer,
                                                            ndn::Buffer,
                                                            ndn::Buffer>(
      serviceName, request, options,
      [&] (const ndn::Buffer& event) {
        events.emplace_back(reinterpret_cast<const char*>(event.data()), event.size());
      },
      [&] (const ndn::Buffer& response) {
        result.assign(reinterpret_cast<const char*>(response.data()), response.size());
      },
      [&] (const StreamedInvocationError& error) {
        errors.push_back(error);
      });

  BOOST_REQUIRE(handle);
  const auto terminal = [&] {
    const auto status = handle->status();
    return status == StreamedInvocationStatus::Completed ||
           status == StreamedInvocationStatus::Failed;
  };
  for (int round = 0; round < 8 && !terminal(); ++round) {
    environment.pumpUntil(terminal);
  }

  BOOST_CHECK(handlerCalled);
  BOOST_CHECK(errors.empty());
  const std::vector<std::string> expectedEvents{"event-1", "event-2", "event-3"};
  BOOST_CHECK_EQUAL_COLLECTIONS(
      events.begin(), events.end(),
      expectedEvents.begin(), expectedEvents.end());
  BOOST_CHECK_EQUAL(result, "result");
  BOOST_CHECK(handle->status() == StreamedInvocationStatus::Completed);
  BOOST_CHECK_EQUAL(handle->metrics().deliveredEvents, 3);
}

enum class StreamWithdrawal { USER, SELECTED_PROVIDER, OTHER_PROVIDER };

static void
checkStreamWithdrawal(StreamWithdrawal withdrawal)
{
  BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Spec175/Stream/Revocation");
  NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();

  const auto serviceName = environment.profile().serviceName;

  const auto now = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch()).count());
  PolicyStatusData current;
  current.setServiceName(serviceName);
  current.setControllerVersion(ControllerVersion{now, 1});
  current.setValidity(now - 1000, now + 60000);
  current.setPolicyDigest("sha256:" + std::string(64, '0'));
  current.setControllerCertificate(ndn::Name("/controller/spec175/stream"));
  BOOST_REQUIRE(environment.user().installControllerStatus(current));
  BOOST_REQUIRE(environment.provider().installControllerStatus(current));
  // Install the test status before priming the request/ACK/Response keys.
  // A status transition intentionally invalidates service-scoped message-key
  // caches; preparing them earlier would make this test exercise a stale-key
  // setup instead of the stream revocation boundary.
  prepareStreamCrypto(environment, serviceName);

  std::atomic<bool> handlerCalled{false};
  std::atomic<bool> releaseProducer{false};
  std::atomic<bool> revocationAttempted{false};
  std::atomic<bool> statusInstalled{false};
  bool failedDuringInstall = false;
  environment.provider().addStreamingHandler<ndn::Buffer, ndn::Buffer, ndn::Buffer>(
      serviceName,
      [&] (const ndn::Buffer&, StreamedResponseWriter<ndn::Buffer, ndn::Buffer>& writer) {
        handlerCalled = true;
        if (!writer.publish(ndn::Buffer(reinterpret_cast<const uint8_t*>("event-1"), 7))) {
          return;
        }
        // Keep the old Producer alive across the User's status installation.
        for (int round = 0; round < 2000 && !releaseProducer.load(); ++round) {
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!releaseProducer.load())
          return;
        for (const char* payload : {"event-2", "event-3"}) {
          if (!writer.publish(ndn::Buffer(reinterpret_cast<const uint8_t*>(payload), 7))) {
            return;
          }
        }
        writer.finish(ndn::Buffer(reinterpret_cast<const uint8_t*>("result"), 6),
                      StreamFinishReason::Eos);
      });
  environment.enableProductionIngressForTest();
  installEncryptedRequestPublisher(environment, serviceName);

  const ndn::Buffer request(reinterpret_cast<const uint8_t*>("hello"), 5);
  std::vector<std::string> events;
  std::vector<StreamedInvocationError> errors;
  bool completed = false;
  auto handle = environment.user().RequestServiceStreaming<ndn::Buffer,
                                                            ndn::Buffer,
                                                            ndn::Buffer>(
      serviceName, request, testStreamOptions(),
      [&] (const ndn::Buffer& event) {
        events.emplace_back(reinterpret_cast<const char*>(event.data()), event.size());
        if (events.size() == 1 && !revocationAttempted.exchange(true)) {
          environment.user().postToIo([&] {
            auto revoked = current;
            auto version = current.getControllerVersion();
            ++version.controllerEpoch;
            revoked.setControllerVersion(version);
            RevocationTarget target;
            target.kind = RevocationKind::IDENTITY;
            if (withdrawal == StreamWithdrawal::USER)
              target.targetIdentity = environment.user().getName();
            else if (withdrawal == StreamWithdrawal::SELECTED_PROVIDER)
              target.targetIdentity = environment.provider().getName();
            else
              target.targetIdentity = ndn::Name("/Spec175/UnselectedProvider");
            revoked.addRevocation(target);
            statusInstalled = environment.user().installControllerStatus(revoked);
            failedDuringInstall = !errors.empty();
            releaseProducer = true;
          });
        }
      },
      [&] (const ndn::Buffer&) { completed = true; },
      [&] (const StreamedInvocationError& error) {
        errors.push_back(error);
        if (withdrawal != StreamWithdrawal::OTHER_PROVIDER)
          environment.user().cancelStreamRequest(error.requestId);
      });
  BOOST_REQUIRE(handle);
  const auto terminal = [&] {
    return handle->status() == StreamedInvocationStatus::Completed ||
           handle->status() == StreamedInvocationStatus::Failed;
  };
  for (int round = 0; round < 8 && !terminal(); ++round) {
    environment.pumpUntil(terminal);
  }

  BOOST_CHECK(handlerCalled);
  BOOST_CHECK(statusInstalled);
  BOOST_CHECK_EQUAL(failedDuringInstall, withdrawal != StreamWithdrawal::OTHER_PROVIDER);
  BOOST_REQUIRE_EQUAL(events.size(), 1U);
  BOOST_CHECK_EQUAL(events.front(), "event-1");
  BOOST_CHECK(!completed);
  BOOST_REQUIRE_EQUAL(errors.size(), 1U);
  BOOST_CHECK(errors.front().code == StreamedInvocationErrorCode::Unauthorized);
  BOOST_CHECK(handle->status() == StreamedInvocationStatus::Failed);
}

BOOST_AUTO_TEST_CASE(StreamEventAfterUserRevocationIsRejectedBeforeDelivery)
{
  checkStreamWithdrawal(StreamWithdrawal::USER);
}

BOOST_AUTO_TEST_CASE(SelectedProviderWithdrawalAndStaleEventHaveDistinctBoundaries)
{
  checkStreamWithdrawal(StreamWithdrawal::SELECTED_PROVIDER);
  checkStreamWithdrawal(StreamWithdrawal::OTHER_PROVIDER);
}

BOOST_AUTO_TEST_CASE(TargetedStreamRevocationStopsBeforeBootstrap)
{
  BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Spec175/Stream/TargetedRevocation");
  NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();

  const auto serviceName = environment.profile().serviceName;
  const auto providerName = environment.provider().getName();
  const auto now = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch()).count());
  PolicyStatusData current;
  current.setServiceName(serviceName);
  current.setControllerVersion(ControllerVersion{now, 1});
  current.setValidity(now - 1000, now + 60000);
  current.setPolicyDigest("sha256:" + std::string(64, '0'));
  current.setControllerCertificate(ndn::Name("/controller/spec175/targeted"));
  BOOST_REQUIRE(environment.user().installControllerStatus(current));
  BOOST_REQUIRE(environment.provider().installControllerStatus(current));

  auto revoked = current;
  auto revokedVersion = current.getControllerVersion();
  ++revokedVersion.controllerEpoch;
  revoked.setControllerVersion(revokedVersion);
  RevocationTarget target;
  target.kind = RevocationKind::IDENTITY;
  target.targetIdentity = environment.user().getName();
  revoked.addRevocation(target);
  BOOST_REQUIRE(environment.user().installControllerStatus(revoked));

  bool requestPublished = false;
  environment.user().setRequestPublisher(
      [&] (const ndn::Name&, const ndn::Name&, const std::vector<ndn::Name>&,
           const ndn::Name&, const RequestMessage&, size_t) {
        requestPublished = true;
      });
  std::vector<StreamedInvocationError> errors;
  StreamedInvocationOptions options = testStreamOptions();
  options.mode = InvocationMode::Targeted;
  auto handle = environment.user().RequestServiceStreaming<ndn::Buffer,
                                                            ndn::Buffer,
                                                            ndn::Buffer>(
      providerName, serviceName,
      ndn::Buffer(reinterpret_cast<const uint8_t*>("hello"), 5), options,
      [] (const ndn::Buffer&) {}, [] (const ndn::Buffer&) {},
      [&] (const StreamedInvocationError& error) { errors.push_back(error); });

  BOOST_CHECK(!handle);
  BOOST_CHECK(!requestPublished);
  BOOST_REQUIRE_EQUAL(errors.size(), 1U);
  BOOST_CHECK(errors.front().code == StreamedInvocationErrorCode::Unauthorized);
}

BOOST_AUTO_TEST_CASE(StreamEventAfterProviderRevocationIsRejectedAtPublication)
{
  BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Spec175/Stream/ProviderRevocation");
  NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();

  const auto serviceName = environment.profile().serviceName;

  const auto now = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch()).count());
  PolicyStatusData current;
  current.setServiceName(serviceName);
  current.setControllerVersion(ControllerVersion{now, 1});
  current.setValidity(now - 1000, now + 60000);
  current.setPolicyDigest("sha256:" + std::string(64, '0'));
  current.setControllerCertificate(ndn::Name("/controller/spec175/provider"));
  BOOST_REQUIRE(environment.user().installControllerStatus(current));
  BOOST_REQUIRE(environment.provider().installControllerStatus(current));
  // Prime keys only after the current status is installed; accepted status
  // changes invalidate existing service-scoped message-key caches.
  prepareStreamCrypto(environment, serviceName);

  std::atomic<bool> handlerCalled{false};
  std::atomic<bool> firstEventDelivered{false};
  std::atomic<bool> statusInstalled{false};
  std::atomic<bool> secondPublishAccepted{false};
  environment.provider().addStreamingHandler<ndn::Buffer, ndn::Buffer, ndn::Buffer>(
      serviceName,
      [&] (const ndn::Buffer&, StreamedResponseWriter<ndn::Buffer, ndn::Buffer>& writer) {
        handlerCalled = true;
        if (!writer.publish(ndn::Buffer(reinterpret_cast<const uint8_t*>("event-1"), 7))) {
          return;
        }
        for (int round = 0; round < 200 && !firstEventDelivered.load(); ++round) {
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        auto revoked = current;
        auto version = current.getControllerVersion();
        ++version.controllerEpoch;
        revoked.setControllerVersion(version);
        RevocationTarget target;
        target.kind = RevocationKind::IDENTITY;
        target.targetIdentity = environment.provider().getName();
        revoked.addRevocation(target);
        statusInstalled = environment.provider().installControllerStatus(revoked);

        // The Provider-side Face commit point must re-check the current
        // Controller status.  A successful return here would mean that the
        // revoked Provider retained/published a post-withdrawal event.
        secondPublishAccepted = writer.publish(
            ndn::Buffer(reinterpret_cast<const uint8_t*>("event-2"), 7));
        if (secondPublishAccepted.load()) {
          try {
            writer.finish(ndn::Buffer(reinterpret_cast<const uint8_t*>("result"), 6),
                          StreamFinishReason::Eos);
          }
          catch (...) {
          }
        }
      });
  environment.enableProductionIngressForTest();
  installEncryptedRequestPublisher(environment, serviceName);

  std::vector<std::string> events;
  std::vector<StreamedInvocationError> errors;
  bool completed = false;
  auto handle = environment.user().RequestServiceStreaming<ndn::Buffer,
                                                            ndn::Buffer,
                                                            ndn::Buffer>(
      serviceName,
      ndn::Buffer(reinterpret_cast<const uint8_t*>("hello"), 5),
      testStreamOptions(),
      [&] (const ndn::Buffer& event) {
        events.emplace_back(reinterpret_cast<const char*>(event.data()), event.size());
        if (events.size() == 1) {
          firstEventDelivered = true;
        }
      },
      [&] (const ndn::Buffer&) { completed = true; },
      [&] (const StreamedInvocationError& error) { errors.push_back(error); });
  BOOST_REQUIRE(handle);

  const auto terminal = [&] {
    const auto status = handle->status();
    return status == StreamedInvocationStatus::Completed ||
           status == StreamedInvocationStatus::Failed;
  };
  for (int round = 0; round < 12 && !terminal(); ++round) {
    environment.pumpUntil(terminal);
  }

  BOOST_CHECK(handlerCalled);
  BOOST_CHECK(statusInstalled);
  BOOST_CHECK(!secondPublishAccepted);
  BOOST_REQUIRE_EQUAL(events.size(), 1U);
  BOOST_CHECK_EQUAL(events.front(), "event-1");
  BOOST_CHECK(!completed);
  if (!errors.empty()) {
    BOOST_CHECK(errors.front().code == StreamedInvocationErrorCode::ProviderFailure ||
                errors.front().code == StreamedInvocationErrorCode::EventTimeout);
  }
}

BOOST_AUTO_TEST_CASE(NormalStreamRetriesOneSuppressedEventFromProviderIms)
{
  // Bootstrap runs on real time. During the request only the test advances
  // NDN timers; a descheduled Provider cannot lose an unrelated prefetch.
  class InterestClock final : public ndn::time::CustomSteadyClock
  {
  public:
    using Clock = ndn::time::steady_clock;

    Clock::time_point
    getNow() const override
    {
      const auto ticks = m_ticks.load();
      if (ticks >= 0) return Clock::time_point(Clock::duration(ticks));
      const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - m_hostStart);
      return m_ndnStart + ndn::time::nanoseconds(elapsed.count());
    }

    std::string getSince() const override { return " since steady clock epoch"; }

    Clock::duration
    toWaitDuration(Clock::duration d) const override
    {
      return m_ticks.load() < 0 ? d : std::min(d, Clock::duration(ndn::time::milliseconds(1)));
    }

    void freeze() { m_ticks.store(getNow().time_since_epoch().count()); }
    void advance(ndn::time::milliseconds step) { m_ticks += Clock::duration(step).count(); }

  private:
    const Clock::time_point m_ndnStart = Clock::now();
    const std::chrono::steady_clock::time_point m_hostStart = std::chrono::steady_clock::now();
    std::atomic<Clock::rep> m_ticks{-1};
  };
  const auto clock = std::make_shared<InterestClock>();
  ndn::time::setCustomClocks(clock);
  const auto restoreClock = ndn::make_scope_exit([] { ndn::time::setCustomClocks(); });
  BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Spec175/Stream/Retry");
  NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();

  const auto serviceName = environment.profile().serviceName;
  prepareStreamCrypto(environment, serviceName);
  bool handlerCalled = false;
  environment.provider().addStreamingHandler<ndn::Buffer, ndn::Buffer, ndn::Buffer>(
      serviceName,
      [&] (const ndn::Buffer& request,
           StreamedResponseWriter<ndn::Buffer, ndn::Buffer>& writer) {
        handlerCalled = request.size() == 5;
        for (const char* payload : {"event-1", "event-2", "event-3"}) {
          if (!writer.publish(ndn::Buffer(reinterpret_cast<const uint8_t*>(payload),
                                          std::strlen(payload)))) {
            writer.fail(StreamedInvocationErrorCode::ProviderFailure,
                        "test publisher rejected an event");
            return;
          }
        }
        writer.finish(ndn::Buffer(reinterpret_cast<const uint8_t*>("result"), 6),
                      StreamFinishReason::Eos);
  });
  environment.enableProductionIngressForTest();

  // Drop the first exact Interest for cursor 1, then suppress its SVS
  // publication after retention.  The subsequent bounded retry must recover
  // the already-retained signed Data from the Provider IMS.
  FaultProfile retryFault;
  retryFault.dropStreamInterestCursor = 1;
  retryFault.dropStreamInterestCount = 1;
  auto requestScope = environment.beginRequest("stream-retry", retryFault);
  installEncryptedRequestPublisher(environment, serviceName, &requestScope);
  std::atomic<size_t> suppressed{0};
  const auto producer = environment.provider().getName();
  ServiceProviderTestAccess::setStreamPublicationInterceptor(environment.provider(),
      [&] (const ndn::Data& data) {
        if (inspectEventCursorForTest(data.getName(), producer) == 1) {
          ++suppressed;
          return false;
        }
        return true;
      });

  StreamedInvocationOptions options = testStreamOptions();
  options.maxEventRetries = 2;
  options.interestLifetimeMs = 100;
  const ndn::Buffer request(reinterpret_cast<const uint8_t*>("hello"), 5);
  std::vector<std::string> events;
  std::string result;
  std::vector<StreamedInvocationError> errors;
  clock->freeze();
  auto handle = environment.user().RequestServiceStreaming<ndn::Buffer,
                                                            ndn::Buffer,
                                                            ndn::Buffer>(
      serviceName, request, options,
      [&] (const ndn::Buffer& event) {
        events.emplace_back(reinterpret_cast<const char*>(event.data()), event.size());
      },
      [&] (const ndn::Buffer& response) {
        result.assign(reinterpret_cast<const char*>(response.data()), response.size());
      },
      [&] (const StreamedInvocationError& error) { errors.push_back(error); });
  BOOST_REQUIRE(handle);
  const auto terminal = [&] {
    const auto status = handle->status();
    return status == StreamedInvocationStatus::Completed ||
           status == StreamedInvocationStatus::Failed;
  };
  const auto countCursor = [&](const auto& packets, uint64_t cursor) {
    return std::count_if(packets.begin(), packets.end(), [&](const auto& packet) {
      return inspectEventCursorForTest(packet.getName(), producer) == cursor;
    });
  };
  const auto& replies = environment.providerFace().sentData;
  environment.pumpUntil([&] {
    if (environment.bridgeStats().droppedStreamInterests != 0 || terminal()) return true;
    clock->advance(ndn::time::milliseconds(5));
    return false;
  });
  BOOST_REQUIRE_EQUAL(environment.bridgeStats().droppedStreamInterests, 1);
  const auto healthyRepliesArrived = [&] {
    return countCursor(replies, 2) && countCursor(replies, 3) && countCursor(replies, 4);
  };
  environment.pumpUntil([&] { return healthyRepliesArrived() || terminal(); });
  BOOST_REQUIRE(healthyRepliesArrived());
  BOOST_REQUIRE_EQUAL(countCursor(replies, 1), 0);
  // The inline bridge has delivered all three healthy replies to the User
  // Face. Expire the actual pending Interest for cursor 1 and let the normal
  // timeout callback fetch its retained Data. Give the final Response its
  // scheduling ticks only after the recovery reply crosses the bridge.
  clock->advance(ndn::time::milliseconds(options.interestLifetimeMs + 1));
  for (int round = 0; round < 8 && !terminal(); ++round) {
    environment.pumpUntil([&] {
      if (countCursor(replies, 1) != 0) clock->advance(ndn::time::milliseconds(1));
      return terminal();
    });
  }

  BOOST_CHECK(handlerCalled);
  BOOST_CHECK(errors.empty());
  const std::vector<std::string> expectedEvents{"event-1", "event-2", "event-3"};
  BOOST_CHECK_EQUAL_COLLECTIONS(
      events.begin(), events.end(),
      expectedEvents.begin(), expectedEvents.end());
  BOOST_CHECK_EQUAL(result, "result");
  BOOST_CHECK(handle->status() == StreamedInvocationStatus::Completed);
  BOOST_CHECK_EQUAL(handle->metrics().deliveredEvents, 3);
  BOOST_CHECK_EQUAL(handle->metrics().retryCount, 1);
  BOOST_CHECK_EQUAL(countCursor(environment.userFace().sentInterests, 1), 2);
  BOOST_CHECK_EQUAL(countCursor(replies, 1), 1);
  BOOST_CHECK_EQUAL(suppressed.load(), 1);

  ServiceProviderTestAccess::setStreamPublicationInterceptor(environment.provider(), {});
  environment.flushReorderedPackets();
  environment.updateRequestResidue(requestScope, {});
  environment.resetRequest(requestScope);
}

BOOST_AUTO_TEST_CASE(NormalStreamPublishesSvsPacketOnProviderFaceEventLoop)
{
  BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Spec175/Stream/EventLoopPublication");
  NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();

  const auto serviceName = environment.profile().serviceName;
  prepareStreamCrypto(environment, serviceName);
  const auto faceThread = std::this_thread::get_id();
  std::atomic<bool> handlerRanOffFaceThread{false};
  std::atomic<bool> publicationObserved{false};
  std::atomic<bool> publicationRanOnFaceThread{false};
  ServiceProviderTestAccess::setStreamPublicationInterceptor(environment.provider(),
      [&] (const ndn::Data&) {
        publicationObserved = true;
        publicationRanOnFaceThread = std::this_thread::get_id() == faceThread;
        return true;
      });
  environment.provider().addStreamingHandler<ndn::Buffer, ndn::Buffer, ndn::Buffer>(
      serviceName,
      [&] (const ndn::Buffer&,
           StreamedResponseWriter<ndn::Buffer, ndn::Buffer>& writer) {
        handlerRanOffFaceThread = std::this_thread::get_id() != faceThread;
        const ndn::Buffer event{
          reinterpret_cast<const uint8_t*>("event"), 5};
        const ndn::Buffer result{
          reinterpret_cast<const uint8_t*>("result"), 6};
        if (!writer.publish(event)) {
          writer.fail(StreamedInvocationErrorCode::ProviderFailure,
                      "test publisher rejected event");
          return;
        }
        writer.finish(result, StreamFinishReason::Eos);
      });
  environment.enableProductionIngressForTest();
  installEncryptedRequestPublisher(environment, serviceName);

  std::vector<std::string> events;
  std::string result;
  std::vector<StreamedInvocationError> errors;
  const ndn::Buffer request{
    reinterpret_cast<const uint8_t*>("hello"), 5};
  auto handle = environment.user().RequestServiceStreaming<ndn::Buffer,
                                                            ndn::Buffer,
                                                            ndn::Buffer>(
      serviceName, request, testStreamOptions(),
      [&] (const ndn::Buffer& event) {
        events.emplace_back(reinterpret_cast<const char*>(event.data()), event.size());
      },
      [&] (const ndn::Buffer& response) {
        result.assign(reinterpret_cast<const char*>(response.data()), response.size());
      },
      [&] (const StreamedInvocationError& error) { errors.push_back(error); });
  BOOST_REQUIRE(handle);
  const auto terminal = [&] {
    const auto status = handle->status();
    return status == StreamedInvocationStatus::Completed ||
           status == StreamedInvocationStatus::Failed;
  };
  for (int round = 0; round < 8 && !terminal(); ++round) {
    environment.pumpUntil(terminal);
  }

  BOOST_REQUIRE(handlerRanOffFaceThread.load());
  BOOST_REQUIRE(publicationObserved.load());
  BOOST_CHECK(publicationRanOnFaceThread.load());
  BOOST_CHECK(errors.empty());
  BOOST_REQUIRE_EQUAL(events.size(), 1U);
  BOOST_CHECK_EQUAL(events.front(), "event");
  BOOST_CHECK_EQUAL(result, "result");
  BOOST_CHECK(handle->status() == StreamedInvocationStatus::Completed);
  ServiceProviderTestAccess::setStreamPublicationInterceptor(environment.provider(), {});
}

BOOST_AUTO_TEST_CASE(NormalStreamReordersOneEventAndDrainsInOrder)
{
  BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Spec175/Stream/Reorder");
  NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  const auto serviceName = environment.profile().serviceName;
  prepareStreamCrypto(environment, serviceName);
  environment.provider().addStreamingHandler<ndn::Buffer, ndn::Buffer, ndn::Buffer>(
      serviceName,
      [&] (const ndn::Buffer&, StreamedResponseWriter<ndn::Buffer, ndn::Buffer>& writer) {
        for (const char* payload : {"event-1", "event-2", "event-3", "event-4", "event-5"}) {
          BOOST_REQUIRE(writer.publish(ndn::Buffer(
              reinterpret_cast<const uint8_t*>(payload), std::strlen(payload))));
        }
        writer.finish(ndn::Buffer(reinterpret_cast<const uint8_t*>("result"), 6),
                      StreamFinishReason::Eos);
      });
  environment.enableProductionIngressForTest();
  installEncryptedRequestPublisher(environment, serviceName);
  std::optional<ndn::Data> delayed;
  bool reinjecting = false;
  size_t reordered = 0;
  ServiceProviderTestAccess::setStreamPublicationInterceptor(environment.provider(),
      [&] (const ndn::Data& data) {
        const auto parsed = inspectEventCursorForTest(data.getName(), environment);
        if (reinjecting || !parsed) return true;
        if (*parsed == 3 && !delayed) {
          delayed = data;
          return false;
        }
        if (delayed) {
          reinjecting = true;
          environment.providerPubSub().publishPacket(data);
          environment.providerPubSub().publishPacket(*delayed);
          reinjecting = false;
          delayed.reset();
          ++reordered;
          return false;
        }
        return true;
      });

  std::vector<std::string> events;
  std::vector<StreamedInvocationError> errors;
  std::string result;
  auto handle = environment.user().RequestServiceStreaming<ndn::Buffer,
                                                            ndn::Buffer,
                                                            ndn::Buffer>(
      serviceName, ndn::Buffer(reinterpret_cast<const uint8_t*>("hello"), 5),
      testStreamOptions(),
      [&] (const ndn::Buffer& event) {
        events.emplace_back(reinterpret_cast<const char*>(event.data()), event.size());
      },
      [&] (const ndn::Buffer& response) {
        result.assign(reinterpret_cast<const char*>(response.data()), response.size());
      },
      [&] (const StreamedInvocationError& error) { errors.push_back(error); });
  BOOST_REQUIRE(handle);
  const auto terminal = [&] {
    const auto status = handle->status();
    return status == StreamedInvocationStatus::Completed ||
           status == StreamedInvocationStatus::Failed;
  };
  for (int round = 0; round < 12 && !terminal(); ++round) {
    environment.pumpUntil(terminal);
  }

  const std::vector<std::string> expected{
    "event-1", "event-2", "event-3", "event-4", "event-5"};
  BOOST_CHECK_EQUAL_COLLECTIONS(events.begin(), events.end(),
                                expected.begin(), expected.end());
  BOOST_CHECK(errors.empty());
  BOOST_CHECK_EQUAL(result, "result");
  BOOST_CHECK(handle->status() == StreamedInvocationStatus::Completed);
  BOOST_CHECK_EQUAL(handle->metrics().deliveredEvents, expected.size());
  BOOST_CHECK_EQUAL(reordered, 1);
  ServiceProviderTestAccess::setStreamPublicationInterceptor(environment.provider(), {});
}

BOOST_AUTO_TEST_CASE(NormalStreamSuppressesDuplicateEventData)
{
  BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Spec175/Stream/Duplicate");
  NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  const auto serviceName = environment.profile().serviceName;
  prepareStreamCrypto(environment, serviceName);
  environment.provider().addStreamingHandler<ndn::Buffer, ndn::Buffer, ndn::Buffer>(
      serviceName,
      [&] (const ndn::Buffer&, StreamedResponseWriter<ndn::Buffer, ndn::Buffer>& writer) {
        for (const char* payload : {"event-1", "event-2", "event-3", "event-4", "event-5"}) {
          BOOST_REQUIRE(writer.publish(ndn::Buffer(
              reinterpret_cast<const uint8_t*>(payload), std::strlen(payload))));
        }
        writer.finish(ndn::Buffer(reinterpret_cast<const uint8_t*>("result"), 6),
                      StreamFinishReason::Eos);
      });
  environment.enableProductionIngressForTest();
  installEncryptedRequestPublisher(environment, serviceName);
  bool reinjecting = false;
  size_t duplicated = 0;
  ServiceProviderTestAccess::setStreamPublicationInterceptor(environment.provider(),
      [&] (const ndn::Data& data) {
        const auto parsed = inspectEventCursorForTest(data.getName(), environment);
        if (reinjecting || !parsed || *parsed != 4) return true;
        reinjecting = true;
        environment.providerPubSub().publishPacket(data);
        environment.providerPubSub().publishPacket(data);
        reinjecting = false;
        ++duplicated;
        return false;
      });

  std::vector<std::string> events;
  std::vector<StreamedInvocationError> errors;
  auto handle = environment.user().RequestServiceStreaming<ndn::Buffer,
                                                            ndn::Buffer,
                                                            ndn::Buffer>(
      serviceName, ndn::Buffer(reinterpret_cast<const uint8_t*>("hello"), 5),
      testStreamOptions(),
      [&] (const ndn::Buffer& event) {
        events.emplace_back(reinterpret_cast<const char*>(event.data()), event.size());
      },
      [] (const ndn::Buffer&) {},
      [&] (const StreamedInvocationError& error) { errors.push_back(error); });
  BOOST_REQUIRE(handle);
  const auto terminal = [&] {
    const auto status = handle->status();
    return status == StreamedInvocationStatus::Completed ||
           status == StreamedInvocationStatus::Failed;
  };
  for (int round = 0; round < 12 && !terminal(); ++round) {
    environment.pumpUntil(terminal);
  }

  const std::vector<std::string> expected{
    "event-1", "event-2", "event-3", "event-4", "event-5"};
  BOOST_CHECK_EQUAL_COLLECTIONS(events.begin(), events.end(),
                                expected.begin(), expected.end());
  BOOST_CHECK(errors.empty());
  BOOST_CHECK(handle->status() == StreamedInvocationStatus::Completed);
  BOOST_CHECK_EQUAL(handle->metrics().deliveredEvents, expected.size());
  BOOST_CHECK_EQUAL(duplicated, 1);
  ServiceProviderTestAccess::setStreamPublicationInterceptor(environment.provider(), {});
}

BOOST_AUTO_TEST_CASE(NormalStreamRejectsTamperedEventBeforeDelivery)
{
  BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Spec175/Stream/Tamper");
  NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  const auto serviceName = environment.profile().serviceName;
  prepareStreamCrypto(environment, serviceName);
  environment.provider().addStreamingHandler<ndn::Buffer, ndn::Buffer, ndn::Buffer>(
      serviceName,
      [&] (const ndn::Buffer&, StreamedResponseWriter<ndn::Buffer, ndn::Buffer>& writer) {
        for (const char* payload : {"event-1", "event-2"}) {
          BOOST_REQUIRE(writer.publish(ndn::Buffer(
              reinterpret_cast<const uint8_t*>(payload), std::strlen(payload))));
        }
        writer.finish(ndn::Buffer(reinterpret_cast<const uint8_t*>("result"), 6),
                      StreamFinishReason::Eos);
      });
  environment.enableProductionIngressForTest();
  installEncryptedRequestPublisher(environment, serviceName);
  bool tampered = false;
  bool reinjecting = false;
  // Drop the original packet before IMS insertion and inject only a tampered
  // copy into SVS.  This makes the validator failure deterministic: no valid
  // exact Data can race the intentionally invalid publication.
  ServiceProviderTestAccess::setStreamRetentionInterceptor(environment.provider(),
      [&] (const ndn::Data& data) {
        const auto parsed = inspectEventCursorForTest(data.getName(), environment);
        if (reinjecting || tampered || !parsed || *parsed != 1) return true;
        tampered = true;
        auto bad = data;
        const auto content = bad.getContent();
        ndn::Buffer altered(content.value(), content.value_size());
        BOOST_REQUIRE(!altered.empty());
        altered[0] ^= 0x01;
        bad.setContent(altered);
        reinjecting = true;
        environment.providerPubSub().publishPacket(bad);
        reinjecting = false;
        return false;
      });

  StreamedInvocationOptions options = testStreamOptions();
  options.maxEventRetries = 0;
  std::vector<std::string> events;
  std::vector<StreamedInvocationError> errors;
  std::string result;
  auto handle = environment.user().RequestServiceStreaming<ndn::Buffer,
                                                            ndn::Buffer,
                                                            ndn::Buffer>(
      serviceName, ndn::Buffer(reinterpret_cast<const uint8_t*>("hello"), 5),
      options,
      [&] (const ndn::Buffer& event) {
        events.emplace_back(reinterpret_cast<const char*>(event.data()), event.size());
      },
      [&] (const ndn::Buffer& response) {
        result.assign(reinterpret_cast<const char*>(response.data()), response.size());
      },
      [&] (const StreamedInvocationError& error) { errors.push_back(error); });
  BOOST_REQUIRE(handle);
  const auto terminal = [&] {
    const auto status = handle->status();
    return status == StreamedInvocationStatus::Completed ||
           status == StreamedInvocationStatus::Failed;
  };
  for (int round = 0; round < 12 && !terminal(); ++round) {
    environment.pumpUntil(terminal);
  }

  BOOST_CHECK(tampered);
  BOOST_CHECK(!errors.empty());
  BOOST_CHECK(events.empty());
  BOOST_CHECK(result.empty());
  BOOST_CHECK(handle->status() == StreamedInvocationStatus::Failed);
  ServiceProviderTestAccess::setStreamRetentionInterceptor(environment.provider(), {});
}

BOOST_AUTO_TEST_CASE(NormalStreamContainsCallbackException)
{
  BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Spec175/Stream/CallbackException");
  NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  const auto serviceName = environment.profile().serviceName;
  prepareStreamCrypto(environment, serviceName);
  environment.provider().addStreamingHandler<ndn::Buffer, ndn::Buffer, ndn::Buffer>(
      serviceName,
      [&] (const ndn::Buffer&, StreamedResponseWriter<ndn::Buffer, ndn::Buffer>& writer) {
        for (const char* payload : {"event-1", "event-2", "event-3", "event-4"}) {
          // A consumer callback failure may fence the Provider while this
          // worker is still producing events.  Publication is transactional:
          // once the Face commit rejects a later event, stop producing rather
          // than treating the rejected event as a successful publication.
          if (!writer.publish(ndn::Buffer(
                  reinterpret_cast<const uint8_t*>(payload), std::strlen(payload)))) {
            return;
          }
        }
        writer.finish(ndn::Buffer(reinterpret_cast<const uint8_t*>("result"), 6),
                      StreamFinishReason::Eos);
      });
  environment.enableProductionIngressForTest();
  installEncryptedRequestPublisher(environment, serviceName);

  size_t delivered = 0;
  std::vector<StreamedInvocationError> errors;
  auto handle = environment.user().RequestServiceStreaming<ndn::Buffer,
                                                            ndn::Buffer,
                                                            ndn::Buffer>(
      serviceName, ndn::Buffer(reinterpret_cast<const uint8_t*>("hello"), 5),
      testStreamOptions(),
      [&] (const ndn::Buffer&) {
        ++delivered;
        if (delivered == 3) throw std::runtime_error("callback failure");
      },
      [] (const ndn::Buffer&) {},
      [&] (const StreamedInvocationError& error) { errors.push_back(error); });
  BOOST_REQUIRE(handle);
  const auto terminal = [&] {
    const auto status = handle->status();
    return status == StreamedInvocationStatus::Completed ||
           status == StreamedInvocationStatus::Failed;
  };
  for (int round = 0; round < 12 && !terminal(); ++round) {
    environment.pumpUntil(terminal);
  }

  BOOST_CHECK_EQUAL(delivered, 3);
  BOOST_REQUIRE_EQUAL(errors.size(), 1);
  BOOST_CHECK(handle->status() == StreamedInvocationStatus::Failed);
}

BOOST_AUTO_TEST_CASE(NormalStreamDoesNotPublishApplicationEventAfterFaceTimeout)
{
  BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Spec175/Stream/FaceTimeout");
  NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();

  const auto serviceName = environment.profile().serviceName;
  prepareStreamCrypto(environment, serviceName);
  auto& provider = environment.provider();
  provider.setHandlerThreads(1);
  const auto publication = std::make_shared<std::promise<bool>>();
  auto published = publication->get_future();
  provider.addStreamingHandler<ndn::Buffer, ndn::Buffer, ndn::Buffer>(
      serviceName,
      [publication] (const ndn::Buffer& payload,
                      StreamedResponseWriter<ndn::Buffer, ndn::Buffer>& writer) {
        const bool accepted = writer.publish(payload);
        publication->set_value(accepted);
        if (accepted) {
          writer.finish(payload, StreamFinishReason::Eos);
        }
        else {
          writer.fail(StreamedInvocationErrorCode::ProviderFailure, "Face commit timed out");
        }
      });
  environment.enableProductionIngressForTest();
  installEncryptedRequestPublisher(environment, serviceName);

  ndn::Name expiredEvent;
  size_t emitted = 0;
  ServiceProviderTestAccess::setStreamRetentionInterceptor(provider,
      [&] (const ndn::Data& data) {
        if (expiredEvent.empty()) {
          expiredEvent = data.getName();
          BOOST_CHECK(published.wait_for(std::chrono::seconds(7)) == std::future_status::ready);
        }
        return true;
      });
  ServiceProviderTestAccess::setStreamPublicationInterceptor(provider,
      [&] (const ndn::Data&) {
        ++emitted;
        return true;
      });
  const auto clearInterceptors = ndn::make_scope_exit([&] {
    ServiceProviderTestAccess::setStreamRetentionInterceptor(provider, {});
    ServiceProviderTestAccess::setStreamPublicationInterceptor(provider, {});
  });

  size_t delivered = 0;
  std::vector<StreamedInvocationError> errors;
  auto handle = environment.user().RequestServiceStreaming<ndn::Buffer, ndn::Buffer, ndn::Buffer>(
      serviceName, ndn::Buffer{'h', 'i'}, testStreamOptions(),
      [&] (const ndn::Buffer&) { ++delivered; },
      [] (const ndn::Buffer&) {},
      [&] (const StreamedInvocationError& error) { errors.push_back(error); });
  BOOST_REQUIRE(handle);
  environment.pumpUntil([&] { return handle->status() == StreamedInvocationStatus::Failed; });
  BOOST_REQUIRE(!expiredEvent.empty());
  BOOST_REQUIRE(published.wait_for(std::chrono::seconds(0)) == std::future_status::ready);
  BOOST_CHECK(!published.get());
  BOOST_CHECK(!ServiceProviderTestAccess::hasRetainedStreamEvent(provider, expiredEvent));
  BOOST_CHECK_EQUAL(emitted, 0U);
  BOOST_CHECK_EQUAL(delivered, 0U);
  BOOST_REQUIRE_EQUAL(errors.size(), 1U);
  BOOST_CHECK_EQUAL(errors.front().message, "Face commit timed out");
}

BOOST_AUTO_TEST_CASE(NormalStreamFailsWhenMissingEventWasNeverRetained)
{
  BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Spec175/Stream/PermanentGap");
  NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();

  const auto serviceName = environment.profile().serviceName;
  prepareStreamCrypto(environment, serviceName);
  bool handlerCalled = false;
  environment.provider().addStreamingHandler<ndn::Buffer, ndn::Buffer, ndn::Buffer>(
      serviceName,
      [&] (const ndn::Buffer& request,
           StreamedResponseWriter<ndn::Buffer, ndn::Buffer>& writer) {
        handlerCalled = request.size() == 5;
        for (const char* payload : {"event-1", "event-2"}) {
          if (!writer.publish(ndn::Buffer(reinterpret_cast<const uint8_t*>(payload),
                                          std::strlen(payload)))) {
            writer.fail(StreamedInvocationErrorCode::ProviderFailure,
                        "test publisher rejected an event");
            return;
          }
        }
        writer.finish(ndn::Buffer(reinterpret_cast<const uint8_t*>("result"), 6),
                      StreamFinishReason::Eos);
      });
  environment.enableProductionIngressForTest();
  installEncryptedRequestPublisher(environment, serviceName);

  // Suppress the first event before IMS insertion.  The later event and End
  // expose a real gap, but no exact retransmission can succeed because the
  // missing Data was never retained.
  std::atomic<bool> suppressNext{true};
  std::atomic<size_t> suppressed{0};
  ServiceProviderTestAccess::setStreamRetentionInterceptor(environment.provider(),
      [&] (const ndn::Data&) {
        if (suppressNext.exchange(false)) {
          ++suppressed;
          return false;
        }
        return true;
      });

  StreamedInvocationOptions options = testStreamOptions();
  options.maxEventRetries = 1;
  options.interestLifetimeMs = 100;
  const ndn::Buffer request(reinterpret_cast<const uint8_t*>("hello"), 5);
  std::vector<std::string> events;
  std::string result;
  std::vector<StreamedInvocationError> errors;
  auto handle = environment.user().RequestServiceStreaming<ndn::Buffer,
                                                            ndn::Buffer,
                                                            ndn::Buffer>(
      serviceName, request, options,
      [&] (const ndn::Buffer& event) {
        events.emplace_back(reinterpret_cast<const char*>(event.data()), event.size());
      },
      [&] (const ndn::Buffer& response) {
        result.assign(reinterpret_cast<const char*>(response.data()), response.size());
      },
      [&] (const StreamedInvocationError& error) { errors.push_back(error); });
  BOOST_REQUIRE(handle);
  const auto terminal = [&] {
    const auto status = handle->status();
    return status == StreamedInvocationStatus::Completed ||
           status == StreamedInvocationStatus::Failed;
  };
  for (int round = 0; round < 8 && !terminal(); ++round) {
    environment.pumpUntil(terminal);
  }

  BOOST_CHECK(handlerCalled);
  BOOST_REQUIRE_EQUAL(errors.size(), 1);
  BOOST_CHECK_EQUAL(errors.front().message, "stream event gap exceeded retry budget");
  BOOST_CHECK(handle->status() == StreamedInvocationStatus::Failed);
  BOOST_CHECK(events.empty());
  BOOST_CHECK(result.empty());
  BOOST_CHECK_EQUAL(handle->metrics().retryCount, 1);
  BOOST_CHECK_EQUAL(suppressed.load(), 1);

  ServiceProviderTestAccess::setStreamRetentionInterceptor(environment.provider(), {});
}

BOOST_AUTO_TEST_CASE(StreamedTargetedOverloadRejectsNormalModeAndProviderList)
{
  BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Spec175/Stream/Targeted");
  NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();

  StreamedInvocationOptions normal;
  normal.mode = InvocationMode::Normal;
  const ndn::Buffer request(reinterpret_cast<const uint8_t*>("hello"), 5);
  auto wrongMode = environment.user().RequestServiceStreaming<ndn::Buffer,
                                                                ndn::Buffer,
                                                                ndn::Buffer>(
      environment.provider().getName(), profile.serviceName, request, normal,
      [] (const ndn::Buffer&) {}, [] (const ndn::Buffer&) {},
      [] (const StreamedInvocationError&) {});
  BOOST_CHECK(!wrongMode);
}

BOOST_AUTO_TEST_CASE(NormalStreamCompletesWithZeroEvents)
{
  BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Spec175/Stream/Zero");
  NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  const auto serviceName = environment.profile().serviceName;
  prepareStreamCrypto(environment, serviceName);
  bool handlerCalled = false;
  environment.provider().addStreamingHandler<ndn::Buffer, ndn::Buffer, ndn::Buffer>(
      serviceName,
      [&] (const ndn::Buffer&, StreamedResponseWriter<ndn::Buffer, ndn::Buffer>& writer) {
        handlerCalled = true;
        writer.finish(ndn::Buffer(), StreamFinishReason::Eos);
      });
  environment.enableProductionIngressForTest();
  installEncryptedRequestPublisher(environment, serviceName);

  bool completed = false;
  std::vector<StreamedInvocationError> errors;
  const ndn::Buffer request(reinterpret_cast<const uint8_t*>("hello"), 5);
  auto handle = environment.user().RequestServiceStreaming<ndn::Buffer,
                                                            ndn::Buffer,
                                                            ndn::Buffer>(
      serviceName, request, testStreamOptions(),
      [] (const ndn::Buffer&) {},
      [&] (const ndn::Buffer& response) {
        completed = response.empty();
      },
      [&] (const StreamedInvocationError& error) { errors.push_back(error); });
  BOOST_REQUIRE(handle);
  const auto terminal = [&] {
    return handle->status() == StreamedInvocationStatus::Completed ||
           handle->status() == StreamedInvocationStatus::Failed;
  };
  for (int round = 0; round < 8 && !terminal(); ++round) {
    environment.pumpUntil(terminal);
  }
  BOOST_CHECK(handlerCalled);
  BOOST_CHECK(completed);
  BOOST_CHECK(errors.empty());
  BOOST_CHECK(handle->status() == StreamedInvocationStatus::Completed);
  BOOST_CHECK_EQUAL(handle->metrics().deliveredEvents, 0);
}

BOOST_AUTO_TEST_CASE(NormalStreamProviderFailureClosesWithError)
{
  BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Spec175/Stream/Failure");
  NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  const auto serviceName = environment.profile().serviceName;
  prepareStreamCrypto(environment, serviceName);
  bool handlerCalled = false;
  environment.provider().addStreamingHandler<ndn::Buffer, ndn::Buffer, ndn::Buffer>(
      serviceName,
      [&] (const ndn::Buffer&, StreamedResponseWriter<ndn::Buffer, ndn::Buffer>& writer) {
        handlerCalled = true;
        writer.fail(StreamedInvocationErrorCode::ProviderFailure,
                    "expected integration failure");
      });
  environment.enableProductionIngressForTest();
  installEncryptedRequestPublisher(environment, serviceName);

  std::vector<StreamedInvocationError> errors;
  const ndn::Buffer request(reinterpret_cast<const uint8_t*>("hello"), 5);
  auto handle = environment.user().RequestServiceStreaming<ndn::Buffer,
                                                            ndn::Buffer,
                                                            ndn::Buffer>(
      serviceName, request, testStreamOptions(),
      [] (const ndn::Buffer&) {},
      [] (const ndn::Buffer&) {},
      [&] (const StreamedInvocationError& error) { errors.push_back(error); });
  BOOST_REQUIRE(handle);
  const auto terminal = [&] {
    return handle->status() == StreamedInvocationStatus::Completed ||
           handle->status() == StreamedInvocationStatus::Failed;
  };
  for (int round = 0; round < 8 && !terminal(); ++round) {
    environment.pumpUntil(terminal);
  }
  BOOST_CHECK(handlerCalled);
  BOOST_REQUIRE_EQUAL(errors.size(), 1);
  BOOST_CHECK(handle->status() == StreamedInvocationStatus::Failed);
  BOOST_CHECK_EQUAL(static_cast<int>(errors.front().code),
                    static_cast<int>(StreamedInvocationErrorCode::ProviderFailure));
  BOOST_CHECK_EQUAL(errors.front().providerName,
                    environment.provider().getName());
  BOOST_CHECK(!errors.front().requestId.empty());
}

BOOST_AUTO_TEST_CASE(NormalStreamCancellationFencesLaterCallbacks)
{
  BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Spec175/Stream/Cancel");
  NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  const auto serviceName = environment.profile().serviceName;
  prepareStreamCrypto(environment, serviceName);
  bool handlerCalled = false;
  environment.provider().addStreamingHandler<ndn::Buffer, ndn::Buffer, ndn::Buffer>(
      serviceName,
      [&] (const ndn::Buffer&, StreamedResponseWriter<ndn::Buffer, ndn::Buffer>& writer) {
        handlerCalled = true;
        for (const char* payload : {"event-1", "event-2", "event-3", "event-4", "event-5"}) {
          if (!writer.publish(ndn::Buffer(reinterpret_cast<const uint8_t*>(payload),
                                          std::strlen(payload)))) {
            return;
          }
        }
        writer.finish(ndn::Buffer(
            reinterpret_cast<const uint8_t*>("result"), 6), StreamFinishReason::Eos);
      });
  environment.enableProductionIngressForTest();
  installEncryptedRequestPublisher(environment, serviceName);

  std::vector<std::string> events;
  std::vector<StreamedInvocationError> errors;
  bool completed = false;
  std::shared_ptr<StreamedInvocationHandle<ndn::Buffer, ndn::Buffer>> handle;
  const ndn::Buffer request(reinterpret_cast<const uint8_t*>("hello"), 5);
  handle = environment.user().RequestServiceStreaming<ndn::Buffer,
                                                       ndn::Buffer,
                                                       ndn::Buffer>(
      serviceName, request, testStreamOptions(),
      [&] (const ndn::Buffer& event) {
        events.emplace_back(reinterpret_cast<const char*>(event.data()), event.size());
        if (events.size() == 1 && handle) handle->cancel();
      },
      [&] (const ndn::Buffer&) { completed = true; },
      [&] (const StreamedInvocationError& error) { errors.push_back(error); });
  BOOST_REQUIRE(handle);
  const auto terminal = [&] {
    const auto status = handle->status();
    return status == StreamedInvocationStatus::Cancelled ||
           status == StreamedInvocationStatus::Completed ||
           status == StreamedInvocationStatus::Failed;
  };
  for (int round = 0; round < 8 && !terminal(); ++round) {
    environment.pumpUntil(terminal);
  }

  BOOST_CHECK(handlerCalled);
  BOOST_REQUIRE_EQUAL(events.size(), 1);
  BOOST_CHECK_EQUAL(events.front(), "event-1");
  BOOST_CHECK(!completed);
  BOOST_CHECK(errors.empty());
  BOOST_CHECK(handle->status() == StreamedInvocationStatus::Cancelled);
}

BOOST_AUTO_TEST_CASE(NormalStreamCapacityOneSlowConsumerConcurrentCancel)
{
  BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Spec175/Stream/CapacityOne");
  NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  const auto serviceName = environment.profile().serviceName;
  prepareStreamCrypto(environment, serviceName);
  environment.provider().addStreamingHandler<ndn::Buffer, ndn::Buffer, ndn::Buffer>(
      serviceName,
      [&] (const ndn::Buffer&, StreamedResponseWriter<ndn::Buffer, ndn::Buffer>& writer) {
        for (const char* payload : {"event-1", "event-2", "event-3", "event-4"}) {
          if (!writer.publish(ndn::Buffer(reinterpret_cast<const uint8_t*>(payload),
                                          std::strlen(payload)))) {
            return;
          }
        }
        writer.finish(ndn::Buffer(reinterpret_cast<const uint8_t*>("result"), 6),
                      StreamFinishReason::Eos);
      });
  environment.enableProductionIngressForTest();
  installEncryptedRequestPublisher(environment, serviceName);

  auto options = testStreamOptions();
  options.publisherQueueCapacity = 1;
  options.callbackQueueCapacity = 1;
  options.interestWindow = 1;
  options.reorderCapacity = 4;

  std::atomic<size_t> delivered{0};
  std::shared_ptr<StreamedInvocationHandle<ndn::Buffer, ndn::Buffer>> handle;
  std::vector<StreamedInvocationError> errors;
  handle = environment.user().RequestServiceStreaming<ndn::Buffer,
                                                       ndn::Buffer,
                                                       ndn::Buffer>(
      serviceName, ndn::Buffer(reinterpret_cast<const uint8_t*>("hello"), 5),
      options,
      [&] (const ndn::Buffer&) {
        const auto count = ++delivered;
        if (count == 1) {
          // Keep the callback occupied while another thread claims cancel.
          // The consumer must fence every later callback after this race,
          // even though the Provider may already have published its queue.
          std::thread canceller([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            handle->cancel();
          });
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
          canceller.join();
        }
      },
      [] (const ndn::Buffer&) {},
      [&] (const StreamedInvocationError& error) { errors.push_back(error); });
  BOOST_REQUIRE(handle);
  const auto terminal = [&] {
    const auto status = handle->status();
    return status == StreamedInvocationStatus::Cancelled ||
           status == StreamedInvocationStatus::Completed ||
           status == StreamedInvocationStatus::Failed;
  };
  for (int round = 0; round < 12 && !terminal(); ++round) {
    environment.pumpUntil(terminal);
  }

  BOOST_CHECK_EQUAL(delivered.load(), 1);
  BOOST_CHECK(errors.empty());
  BOOST_CHECK(handle->status() == StreamedInvocationStatus::Cancelled);
}

BOOST_AUTO_TEST_CASE(TargetedStreamBootstrapsAndUsesOneSelection)
{
  BootstrapProfile profile;
  profile.serviceName = ndn::Name("/Spec175/Stream/TargetedBootstrap");
  NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  const auto serviceName = environment.profile().serviceName;
  const auto providerName = environment.provider().getName();
  prepareStreamCrypto(environment, serviceName);
  bool handlerCalled = false;
  environment.provider().addStreamingHandler<ndn::Buffer, ndn::Buffer, ndn::Buffer>(
      serviceName,
      [&] (const ndn::Buffer& request,
           StreamedResponseWriter<ndn::Buffer, ndn::Buffer>& writer) {
        handlerCalled = request.size() == 5;
        writer.publish(ndn::Buffer(reinterpret_cast<const uint8_t*>("event"), 5));
        writer.finish(ndn::Buffer(reinterpret_cast<const uint8_t*>("result"), 6),
                      StreamFinishReason::Eos);
      });
  environment.enableProductionIngressForTest();
  installEncryptedTargetedRequestPublisher(environment, serviceName, providerName);

  std::vector<std::string> events;
  std::string result;
  std::vector<StreamedInvocationError> errors;
  const ndn::Buffer request(reinterpret_cast<const uint8_t*>("hello"), 5);
  auto options = testStreamOptions();
  options.mode = InvocationMode::Targeted;
  auto handle = environment.user().RequestServiceStreaming<ndn::Buffer,
                                                            ndn::Buffer,
                                                            ndn::Buffer>(
      providerName, serviceName, request, options,
      [&] (const ndn::Buffer& event) {
        events.emplace_back(reinterpret_cast<const char*>(event.data()), event.size());
      },
      [&] (const ndn::Buffer& response) {
        result.assign(reinterpret_cast<const char*>(response.data()), response.size());
      },
      [&] (const StreamedInvocationError& error) { errors.push_back(error); });
  BOOST_REQUIRE(handle);
  const auto terminal = [&] {
    const auto status = handle->status();
    return status == StreamedInvocationStatus::Completed ||
           status == StreamedInvocationStatus::Failed;
  };
  for (int round = 0; round < 12 && !terminal(); ++round) {
    environment.pumpUntil(terminal);
  }

  BOOST_CHECK(handlerCalled);
  BOOST_REQUIRE_EQUAL(events.size(), 1);
  BOOST_CHECK_EQUAL(events.front(), "event");
  BOOST_CHECK_EQUAL(result, "result");
  BOOST_CHECK(errors.empty());
  BOOST_CHECK(handle->status() == StreamedInvocationStatus::Completed);
}

BOOST_AUTO_TEST_SUITE_END()

} // namespace ndn_service_framework::test
