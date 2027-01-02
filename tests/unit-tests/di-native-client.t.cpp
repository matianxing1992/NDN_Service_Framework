#include "tests/fixtures/test-resource-paths.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeInferenceClient.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeConversationCoordinator.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestPreparation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestEnvelope.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeGenerationLimits.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestPlanner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/pipeline-recovery.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCatalogModelAdapter.hpp"
#include <openssl/evp.h>
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderOfferV3.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderHandler.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeRequestOptionsTransport.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/request-work-statistics.hpp"
#include "ndn-service-framework/NDNSFMessages.hpp"
#include "tests/fixtures/spec182/native-model-fixture.hpp"
#include "tests/integration-tests/isolated-test-trust.hpp"

#include <boost/test/unit_test.hpp>
#include "tests/unit-tests/generic-dynamic-api-fixture.hpp"
#include <algorithm>
#include <future>
#include <deque>
#include <limits>
#include <thread>
#include <fstream>
#include <cstdlib>
#include <mutex>

namespace ndnsf::di {
// This friend is defined only in the unit test; no configurable production
// constructor or installed test-clock factory is exposed by the library.
class NativeClientTestAccess {
public:
  using Port = NativeInferenceClient::TestPort;
  static std::unique_ptr<NativeInferenceClient> create(
      const Port& port, std::shared_ptr<ndn_service_framework::ServiceUser> user,
      std::shared_ptr<const NativeAdapterRegistry> adapters,
      std::shared_ptr<NativeRequestPreparation> preparation = nullptr) {
    return std::unique_ptr<NativeInferenceClient>(
      new NativeInferenceClient(port, std::move(user), std::move(adapters),
                                nullptr, nullptr, std::move(preparation)));
  }
  static std::size_t operationEntryCount(const NativeInferenceClient& client)
  {
    std::lock_guard<std::mutex> lock(client.m_mutex);
    return client.m_operations.size();
  }
};
}

using namespace ndnsf::di;

BOOST_AUTO_TEST_SUITE(Spec182NativeInferenceClient)

BOOST_AUTO_TEST_CASE(ContinuationWaitKeepsColdStartAndHardLimit)
{
  using namespace std::chrono;
  using ndnsf::di::detail::activationPublicationWait;
  const auto start = steady_clock::time_point{};
  const auto hard = start + seconds(30);
  BOOST_CHECK(!activationPublicationWait(start, hard, "PIPELINE", 0, 6000, true));
  BOOST_CHECK(!activationPublicationWait(start, hard, "TOKEN_FEEDBACK", 1, 6000, true));
  BOOST_CHECK(!activationPublicationWait(start, hard, "PIPELINE", 1, 6000, false));
  BOOST_CHECK(!activationPublicationWait(start, hard, "ACTIVATION", 4, 35000, true));
  const auto wait = activationPublicationWait(start, hard, "PIPELINE", 1, 6000, true);
  BOOST_REQUIRE(wait);
  const auto limit = start + seconds(6);
  BOOST_CHECK(!wait->stopIfExpired(limit - microseconds(541)));
  BOOST_CHECK(!wait->expired.load());
  BOOST_CHECK(wait->stopIfExpired(limit));
  BOOST_CHECK(wait->expired.load());
}

BOOST_AUTO_TEST_CASE(OnlyAnAssignedConsumerCanReportItsMissingActivation)
{
  using ndnsf::di::detail::missingActivationProvider;
  using ndnsf::di::detail::pipelineInputTimeout;
  NativeSealedPlan plan;
  plan.planDigest = "plan-a";
  auto& edge = plan.core.executionPlan.dependencies.emplace_back();
  edge.operationKind = "ACTIVATION";
  edge.producers = {"/source"};
  edge.consumers = {"/sink"};
  plan.core.assignment.providerByRole = {{"/source", "/A"}, {"/sink", "/B"}};
  plan.core.offerDigestByProvider = {{"/A", "a"}, {"/B", "b"}, {"/C", "c"}};
  const auto report = pipelineInputTimeout(plan.planDigest, "/source", "/sink");
  const auto source = missingActivationProvider(plan, "/B", report);
  BOOST_REQUIRE(source);
  BOOST_CHECK_EQUAL(*source, "/A");
  BOOST_CHECK(!missingActivationProvider(plan, "/C", report));
  BOOST_CHECK(!missingActivationProvider(plan, "/B", report + "extra"));
  BOOST_CHECK(!missingActivationProvider(plan, "/B",
    pipelineInputTimeout("plan-b", "/source", "/sink")));
  BOOST_CHECK(!missingActivationProvider(plan, "/B",
    pipelineInputTimeout(plan.planDigest, "/C", "/sink")));
  edge.operationKind = "TOKEN_FEEDBACK";
  BOOST_CHECK(!missingActivationProvider(plan, "/B", report));
  edge.operationKind = "PIPELINE";
  edge.useNdnsfDataV1 = true;
  BOOST_CHECK(missingActivationProvider(plan, "/B", report));
  plan.core.offerDigestByProvider.erase("/A");
  BOOST_CHECK(!missingActivationProvider(plan, "/B", report));
}

BOOST_AUTO_TEST_CASE(EmptyHandleFailsClosedAndErrorKeepsStructuredIdentity)
{
  NativeInferenceHandle handle;
  BOOST_CHECK_THROW(handle.status(), NativeDiError);
  BOOST_CHECK_THROW(handle.result(std::chrono::milliseconds(0)), NativeDiError);
  BOOST_CHECK(!handle.conversationCheckpoint().has_value());

  NativeDiError error("INVALID_REQUEST", "local", "request", "bad input",
                      "/NDNSF/DI/REQUEST/1", 1);
  BOOST_CHECK_EQUAL(error.code(), "INVALID_REQUEST");
  BOOST_CHECK_EQUAL(error.domain(), "local");
  BOOST_CHECK_EQUAL(error.boundary(), "request");
  BOOST_CHECK_EQUAL(error.requestId(), "/NDNSF/DI/REQUEST/1");
  BOOST_CHECK_EQUAL(error.attempt(), 1U);
}

BOOST_AUTO_TEST_CASE(ClientRejectsMissingCoreOwner)
{
  auto adapters = std::make_shared<NativeAdapterRegistry>();
  BOOST_CHECK_THROW(
    NativeInferenceClient(nullptr, adapters), NativeDiError);
  BOOST_CHECK_THROW(
    NativeInferenceClient(nullptr, nullptr), NativeDiError);
}

BOOST_AUTO_TEST_CASE(NativeGenerationStreamBudgetIncludesTerminalEvent)
{
  BOOST_CHECK_EQUAL(nativeStreamEventBudgetForGeneration(1), 2U);
  BOOST_CHECK_EQUAL(nativeStreamEventBudgetForGeneration(1025), 1026U);
}

BOOST_AUTO_TEST_SUITE_END()

namespace {
class ClientTestAdapter final : public NativeModelAdapter {
public:
  std::function<void(const std::vector<std::uint8_t>&)> onEncode;
  std::string adapterId() const override { return "client-test"; }
  std::string adapterVersion() const override { return "1"; }
  NativeModelDescriptor inspect(const std::string&, const std::string&) const override
  { return {}; }
  std::vector<std::uint8_t> encodeInput(const std::vector<std::uint8_t>& x) const override
  { if (onEncode) onEncode(x); return x; }
  std::vector<std::uint8_t> decodeResult(const std::vector<std::uint8_t>& x) const override
  { return x; }
};
class ClientTestSplit final : public CooperativeModelSplitStrategy {
public:
  NativeStrategyIdentity identity() const override { return {"test", "1", nativePlanningDigest("{}")} ; }
  std::vector<NativeSplitCandidate>
  enumerate(const NativeModelDescriptor&, const NativeGraphSnapshot&,
            const NativeCandidateBudget&, const ExtensionControl& control) const override
  {
    control.requireActive();
    return {};
  }
};

// Verify the complete public field set and its binding to the private envelope.
void
checkCompactDiscovery(const NativeEncodedRequest& encoded, const NativeJson& wire)
{
  BOOST_REQUIRE(encoded.discoveryPayload);
  const std::string discovery(encoded.discoveryPayload->begin(), encoded.discoveryPayload->end());
  NativeJson expected{{"schema", "ndnsf-di-request-discovery-v2"},
                      {"schema_version", 2},
                      {"request_contract_digest",
                       nativePlanningDigest(encoded.wire.data(), encoded.wire.size())}};
  for (const auto* key : {"request_id", "attempt", "service",
                          "model_identity_hash", "plan_deadline_ms"})
    expected[key] = wire.at(key);
  expected["task"] = {{"adapter", wire.at("task").at("adapter")},
                      {"placement_profile", "DI_PLACEMENT_V3"}};
  BOOST_CHECK_EQUAL(discovery, nativeCanonicalJson(expected));
  BOOST_CHECK(matchesNativeRequestDiscovery(
    std::string(encoded.wire.begin(), encoded.wire.end()), discovery));
}

struct ClientStateFixture {
  ndn::security::KeyChain keyChain{"pib-memory:", "tpm-memory:"};
  ndn::DummyClientFace face{keyChain};
  std::unique_ptr<ndn_service_framework::test::IsolatedTestTrust> trust;
  std::shared_ptr<ndn_service_framework::test::LocalServiceUser> user;
  std::shared_ptr<NativeAdapterRegistry> adapters = std::make_shared<NativeAdapterRegistry>();
  std::shared_ptr<ClientTestAdapter> clientAdapter;
  std::deque<std::function<void()>> work;
  struct Timer {
    std::chrono::steady_clock::time_point deadline;
    std::function<void()> fire;
    bool cancelled = false;
  };
  std::vector<std::shared_ptr<Timer>> timers;
  std::chrono::steady_clock::time_point now{};
  NativeModelRef model;
  ClientStateFixture() {
    using namespace ndn_service_framework::test;
    auto cert = makeRsaIdentity(keyChain, ndn::Name("/client-test/user"));
    auto aa = makeRsaIdentity(keyChain, ndn::Name("/client-test/aa"));
    trust = std::make_unique<IsolatedTestTrust>(
      std::initializer_list<ndn::security::Certificate>{cert, aa});
    user = std::make_shared<LocalServiceUser>(face, ndn::Name("/client-test"), cert, aa,
                                             trust->schemaPath());
    clientAdapter = std::make_shared<ClientTestAdapter>();
    adapters->registerAdapter(clientAdapter);
    adapters->freeze();
    model.modelName = "client-model";
    model.contentDigest = nativePlanningDigest("model");
    model.semanticsDigest = nativePlanningDigest("semantics");
    model.graphDigest = nativePlanningDigest("graph");
    model.modelFormat = "onnx";
    model.precision = "float32";
    model.adapterId = "client-test";
    model.adapterVersion = "1";
    model.adapter = fixture::modelAdapter(model.adapterId, model.adapterVersion, model.modelFormat, model.precision);
  }
  NativeClientTestAccess::Port port() {
    return {[this] { return now; },
      [this](std::function<void()> f) { work.push_back(std::move(f)); },
      [this](std::chrono::steady_clock::time_point deadline, std::function<void()> fire) {
        auto timer = std::make_shared<Timer>(Timer{deadline, std::move(fire)});
        timers.push_back(timer);
        return [timer] { timer->cancelled = true; timer->fire = {}; };
      }};
  }
  NativeInferenceHandle request(NativeInferenceClient& client, NativeRequestOptions options = {}) {
    NativeApplicationInput input;
    input.payload = {1};
    return client.requestCooperative(model, input, std::make_shared<ClientTestSplit>(),
                          std::make_shared<NativePreSplitFirstPlacement>(), options);
  }
};
}

BOOST_AUTO_TEST_SUITE(Spec182NativeRequestIdentity)

BOOST_AUTO_TEST_CASE(ProductionRequestIdsCarryProcessOwnerScope)
{
  ClientStateFixture fixture;
  auto first = std::make_unique<NativeInferenceClient>(fixture.user, fixture.adapters);
  auto second = std::make_unique<NativeInferenceClient>(fixture.user, fixture.adapters);

  auto firstHandle = fixture.request(*first);
  auto secondHandle = fixture.request(*second);
  BOOST_CHECK_NE(firstHandle.requestId(), secondHandle.requestId());
  BOOST_CHECK(firstHandle.requestId().find("/NDNSF/DI/REQUEST/") == 0);
  const auto firstSuffix = firstHandle.requestId().substr(std::string("/NDNSF/DI/REQUEST/").size());
  const auto secondSuffix = secondHandle.requestId().substr(std::string("/NDNSF/DI/REQUEST/").size());
  BOOST_REQUIRE(firstSuffix.size() > 33);
  BOOST_REQUIRE(secondSuffix.size() > 33);
  BOOST_CHECK_EQUAL(firstSuffix[32], '-');
  BOOST_CHECK_EQUAL(secondSuffix[32], '-');
  BOOST_CHECK_NE(firstSuffix.substr(0, 32), secondSuffix.substr(0, 32));
  BOOST_CHECK(firstSuffix.substr(0, 32).find_first_not_of("0123456789abcdef") ==
              std::string::npos);
  BOOST_CHECK(firstSuffix.substr(33).find_first_not_of("0123456789") ==
              std::string::npos);
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_FIXTURE_TEST_SUITE(Spec182ClientState, ClientStateFixture)

BOOST_AUTO_TEST_CASE(CoreExplicitDiscoveryKeepsOriginalInputPrivateAndEnforcesLimit)
{
  struct Captured {
    std::mutex mutex;
    std::vector<ndn::Buffer> payloads;
  };
  const auto captured = std::make_shared<Captured>();
  user->setRequestPublisher([captured](const auto&, const auto&, const auto&, const auto&,
                                      const ndn_service_framework::RequestMessage& message, size_t) {
    std::lock_guard<std::mutex> lock(captured->mutex);
    captured->payloads.push_back(message.getPayload());
  });
  const std::string original = R"({"schema":"ndnsf-di-request-envelope-v3","input_payload_b64":"PRIVATE_INPUT"})";
  const ndn::Buffer body(original.begin(), original.end());
  ndn_service_framework::RequestCapabilities capabilities;
  capabilities.setField("RequestScopedConfidentialityV1", "required");
  const auto noop = [](const auto&...) {};
  const auto begin = [&](const ndn::Buffer& discovery, const ndn::Name& requestId) {
    return user->BeginCollaborationWithProviders(ndn::Name("/generic/work"), body,
      100, 1000, noop, noop, noop, requestId, {}, capabilities, std::nullopt,
      {}, {}, {}, {}, {}, std::optional<ndn::Buffer>(discovery));
  };
  for (const std::size_t bytes : {32U, 4096U}) {
    ndn::Buffer discovery(bytes);
    std::fill(discovery.begin(), discovery.end(), 'd');
    const auto id = begin(discovery, ndn::Name("/client-test/discovery/" + std::to_string(bytes)));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    bool observed = false;
    while (std::chrono::steady_clock::now() < deadline) {
      face.getIoContext().restart(); face.getIoContext().poll();
      {
        std::lock_guard<std::mutex> lock(captured->mutex);
        if (!captured->payloads.empty()) {
          BOOST_CHECK(captured->payloads.back() == discovery);
          BOOST_CHECK(captured->payloads.back() != body);
          captured->payloads.clear(); observed = true;
        }
      }
      if (observed) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    user->CancelCollaboration(id);
    BOOST_CHECK(observed);
  }
  const auto pending = user->getPendingCallCount();
  BOOST_CHECK_THROW(begin(ndn::Buffer(4097), ndn::Name("/client-test/discovery/oversized")),
                    std::invalid_argument);
  BOOST_CHECK_EQUAL(user->getPendingCallCount(), pending);
}

BOOST_AUTO_TEST_CASE(RequestEnvelopeMatchesSdkIdentityAndNativeProviderInput)
{
  model.modelName = "模型";
  NativeRequestContract contract{"/di/infer", "task", model.adapterId,
    model.adapter.descriptorDigest(), nativePlanningDigest("composition"), nativePlanningDigest("task")};
  NativeApplicationInput input;
  input.taskName = "task";
  input.inputSchemaDigest = model.adapter.inputSchemaDigest;
  input.optionsSchemaDigest = model.adapter.optionsSchemaDigest;
  input.payload = {0, 1, 255};
  input.options = {123, 125};
  auto encoded = encodeNativeRequestEnvelope(model, input, contract, "/request/1", 1, 10000);
  BOOST_CHECK_EQUAL(encoded.modelIntentDigest,
    "sha256:aae63c9a7d12327b3a5446a2c29130fd1c9779d6635d325593eea0a04dcff0dd");
  BOOST_CHECK_EQUAL(encoded.invocationId, "invocation:6b74ae8ab27493e15debe52670591432");
  BOOST_CHECK(encoded.modelIntentDigest != model.contentDigest);
  auto wire = NativeJson::parse(encoded.wire);
  BOOST_CHECK_EQUAL(wire.at("input_payload_b64").get<std::string>(), "AAH/");
  BOOST_CHECK_EQUAL(wire.at("options_payload_b64").get<std::string>(), "e30=");
  BOOST_CHECK(wire.at("model").at("source_revision").is_null());
  BOOST_CHECK_EQUAL(encoded.requestContractDigest,
    nativePlanningDigest(encoded.wire.data(), encoded.wire.size()));
  BOOST_CHECK(!wire.contains("candidate_artifacts"));
  BOOST_CHECK(!wire.contains("candidate_providers"));
  const auto providerName = ndn::Name("/provider/1").toUri();
  const auto requesterName = ndn::Name("/requester/1").toUri();
  const auto rosterOnly = encodeNativeRequestEnvelope(model, input, contract,
    "/request/1", 1, 10000, std::nullopt, {providerName});
  BOOST_CHECK(rosterOnly.wire == encoded.wire);
  NativeCandidateArtifactInventoryV4 inventory;
  inventory.identities = NativeJson::array({NativeJson{
    {"artifact_digest", nativePlanningDigest("request-artifact")},
    {"model_manifest_digest", nativePlanningDigest("request-manifest")},
    {"graph_digest", nativePlanningDigest("canonical-request-graph")},
    {"role", "encoder"}, {"rank", 0},
    {"backend", "onnxruntime"}, {"protection_epoch", "epoch-1"}}});
  inventory.digest = nativePlanningDigest(nativeCanonicalJson(NativeJson(inventory.identities)));
  NativePlacementProbeAllowlistV4 probeAllowlist;
  const auto v4Encoded = encodeNativeRequestEnvelope(model, input, contract,
    "/request/v4", 1, 10000, std::nullopt, {providerName}, inventory,
    probeAllowlist, requesterName);
  const auto v4Wire = NativeJson::parse(v4Encoded.wire);
  BOOST_CHECK_EQUAL(v4Wire.at("task").at("placement_profile").get<std::string>(),
                    "DI_PLACEMENT_V4");
  BOOST_CHECK_EQUAL(v4Wire.at("candidate_artifacts").size(), 1U);
  BOOST_CHECK_EQUAL(v4Wire.at("candidate_artifact_set_digest").get<std::string>(),
                    inventory.digest);
  BOOST_CHECK_EQUAL(v4Encoded.candidateArtifacts.size(), 1U);
  BOOST_CHECK_EQUAL(v4Encoded.candidateArtifactSetDigest, inventory.digest);
  BOOST_CHECK(v4Wire.at("rtt_pairs").empty());
  BOOST_CHECK(v4Wire.at("goodput_edges").empty());
  BOOST_CHECK_EQUAL(v4Wire.at("probe_scope_digest").get<std::string>(),
                    v4Encoded.probeScopeDigest);
  BOOST_CHECK_EQUAL(v4Wire.at("requester_identity").get<std::string>(), requesterName);
  const auto encodeForRuntime = [&](const auto& candidateInventory) {
    return detail::encodeNativeRequestEnvelopeForRuntime(model, input, contract, "/request/v4",
      1, 10000, std::nullopt, {providerName}, candidateInventory, probeAllowlist,
      requesterName, "INLINE", {});
  };
  const auto withinBudget = encodeForRuntime(inventory);
  BOOST_CHECK(withinBudget.wire == v4Encoded.wire);
  BOOST_REQUIRE(withinBudget.discoveryPayload);

  std::vector<std::string> roster;
  for (unsigned i = 0; i < 4; ++i)
    roster.push_back(ndn::Name("/provider/" + std::string(175, 'a') + "/" +
                              std::to_string(i)).toUri());
  NativePlacementProbeAllowlistV4 networkScope;
  for (const auto& from : roster) {
    for (const auto& to : roster) {
      if (from == to) continue;
      networkScope.rttPairs.push_back({from, to});
      networkScope.goodputEdges.push_back({from, to});
    }
  }
  const auto fullV4 = encodeNativeRequestEnvelope(model, input, contract, "/request/v4",
    1, 10000, std::nullopt, roster, inventory, networkScope, requesterName);
  auto fullDiscovery = NativeJson::parse(fullV4.wire);
  fullDiscovery["input_payload_b64"] = "";
  fullDiscovery["options_payload_b64"] = "";
  BOOST_REQUIRE_GT(nativeCanonicalJson(fullDiscovery).size(),
    ndn_service_framework::RequestMessage::MAX_DISCOVERY_PAYLOAD_SIZE);
  const auto compact = detail::encodeNativeRequestEnvelopeForRuntime(model, input, contract,
    "/request/v4", 1, 10000, std::nullopt, roster, inventory, networkScope,
    requesterName, "INLINE", {});
  BOOST_CHECK(compact.wire == fullV4.wire);
  BOOST_CHECK_EQUAL(compact.probeScopeDigest, fullV4.probeScopeDigest);
  BOOST_REQUIRE(compact.discoveryPayload);
  const std::string compactWire(compact.discoveryPayload->begin(), compact.discoveryPayload->end());
  BOOST_CHECK_LE(compactWire.size(),
    ndn_service_framework::RequestMessage::MAX_DISCOVERY_PAYLOAD_SIZE);
  const auto decodedDiscovery = parseNativeRequestOffer(compactWire);
  BOOST_REQUIRE(decodedDiscovery);
  const auto fullRequest = NativeJson::parse(fullV4.wire);
  for (const auto* key : {"rtt_pairs", "goodput_edges", "candidate_artifacts", "probe_scope_digest"})
    BOOST_CHECK(decodedDiscovery->at(key) == fullRequest.at(key));
  BOOST_CHECK_EQUAL(decodedDiscovery->at("request_contract_digest").get<std::string>(),
    fullV4.requestContractDigest);
  BOOST_CHECK(!decodedDiscovery->contains("input_payload_b64"));
  BOOST_CHECK(!parseNativeRequestEnvelope(compactWire));
  auto invalidDiscovery = NativeJson::parse(compactWire);
  invalidDiscovery["rtt_pairs"][0][1] = 4;
  BOOST_CHECK_THROW(parseNativeRequestOffer(nativeCanonicalJson(invalidDiscovery)),
    std::invalid_argument);
  invalidDiscovery = NativeJson::parse(compactWire);
  invalidDiscovery["rtt_pairs"][1] = invalidDiscovery["rtt_pairs"][0];
  BOOST_CHECK_THROW(parseNativeRequestOffer(nativeCanonicalJson(invalidDiscovery)),
    std::invalid_argument);
  BOOST_CHECK_THROW(parseNativeRequestOffer(std::string(4097, ' ') + compactWire),
    std::invalid_argument);

  // Four actors, two four-role layouts, both directions on every link.
  auto ranked = inventory;
  ranked.identities.clear();
  std::vector<std::string> providers;
  for (unsigned index = 0; index < 4; ++index)
    providers.push_back(ndn::Name("/ndnsf/site/provider/" + std::to_string(index)).toUri());
  NativePlacementProbeAllowlistV4 mesh;
  for (const auto& a : providers) {
    for (const auto& b : providers) {
      if (a == b) continue;
      mesh.rttPairs.push_back({a, b});
      mesh.goodputEdges.push_back({a, b});
    }
  }
  for (unsigned i = 0; i < 8; ++i) {
    auto artifact = inventory.identities.front();
    artifact["artifact_digest"] = nativePlanningDigest("artifact-" + std::to_string(i));
    artifact["role"] = "/LLM/Pipeline/Stage/" + std::to_string(i < 4 ? i : i < 6 ? 0 : i - 5);
    if (i >= 4) {
      const auto stage = i < 6 ? 0U : i - 5;
      artifact["role"] = "/LLM/Pipeline/Stage/" + std::to_string(stage) +
                         "/Tensor/Rank/" + std::to_string(i == 5 ? 1 : 0);
    }
    artifact["rank"] = i == 5 ? 1U : 0U;
    artifact["backend"] = "onnxruntime-cpu";
    ranked.identities.push_back(std::move(artifact));
  }
  std::sort(ranked.identities.begin(), ranked.identities.end(),
    [](const auto& a, const auto& b) { return nativeCanonicalJson(a) < nativeCanonicalJson(b); });
  ranked.digest = nativePlanningDigest(nativeCanonicalJson(NativeJson(ranked.identities)));
  const auto eight = detail::encodeNativeRequestEnvelopeForRuntime(model, input, contract,
    "/request/ranked", 1, 10000, std::nullopt, providers, ranked, mesh,
    requesterName, "INLINE", {});
  BOOST_REQUIRE(eight.discoveryPayload);
  const std::string packed(eight.discoveryPayload->begin(), eight.discoveryPayload->end());
  BOOST_REQUIRE_LE(packed.size(), ndn_service_framework::RequestMessage::MAX_DISCOVERY_PAYLOAD_SIZE);
  const auto expanded = parseNativeRequestOffer(packed);
  BOOST_REQUIRE(expanded);
  const auto original = NativeJson::parse(eight.wire);
  BOOST_REQUIRE_EQUAL(expanded->at("schema_version"), 3U);
  BOOST_CHECK(!expanded->contains("input_payload_b64"));
  BOOST_CHECK(expanded->at("candidate_artifacts") == NativeJson(ranked.identities));
  BOOST_CHECK_EQUAL(expanded->at("goodput_edges").size(), 12U);
  for (const auto* key : {"candidate_artifact_set_digest", "candidate_providers", "rtt_pairs",
                          "goodput_edges", "probe_scope_digest"})
    BOOST_CHECK(expanded->at(key) == original.at(key));
  BOOST_CHECK(expanded->at("request_contract_digest") ==
              nativePlanningDigest(eight.wire.data(), eight.wire.size()));
  const auto padding = ndn_service_framework::RequestMessage::MAX_DISCOVERY_PAYLOAD_SIZE -
                       packed.size();
  const auto boundary = [&](std::size_t extra) {
    return detail::encodeNativeRequestEnvelopeForRuntime(model, input, contract,
      "/request/ranked" + std::string(padding + extra, 'x'), 1, 10000, std::nullopt,
      providers, ranked, mesh, requesterName, "INLINE", {});
  };
  const auto exact = boundary(0);
  BOOST_REQUIRE(exact.discoveryPayload);
  BOOST_CHECK_EQUAL(exact.discoveryPayload->size(), 4096U);
  BOOST_CHECK_EQUAL(exact.candidateArtifacts.size(), 8U);
  const auto over = boundary(1);
  BOOST_CHECK(over.candidateArtifacts.empty());
  BOOST_CHECK(over.allowedGoodputEdges.empty());
  BOOST_CHECK(over.allowedRttPairs.empty());
  BOOST_CHECK_EQUAL(NativeJson::parse(over.wire).at("task").at("placement_profile"),
                    "DI_PLACEMENT_V3");
  auto forged = NativeJson::parse(packed);
  std::swap(forged["candidate_artifacts"][0], forged["candidate_artifacts"][1]);
  BOOST_CHECK_THROW(parseNativeRequestOffer(nativeCanonicalJson(forged)), std::invalid_argument);
  forged = NativeJson::parse(packed);
  forged["candidate_artifacts"][0][4] = 9U;
  BOOST_CHECK_THROW(parseNativeRequestOffer(nativeCanonicalJson(forged)), std::invalid_argument);
  forged["candidate_artifacts"][0].erase(0);
  BOOST_CHECK_THROW(parseNativeRequestOffer(nativeCanonicalJson(forged)), std::invalid_argument);

  auto largeInventory = inventory;
  for (unsigned rank = 1; rank <= 12; ++rank) {
    auto identity = inventory.identities.front();
    identity["rank"] = rank;
    largeInventory.identities.push_back(std::move(identity));
  }
  std::sort(largeInventory.identities.begin(), largeInventory.identities.end(),
    [](const auto& a, const auto& b) { return nativeCanonicalJson(a) < nativeCanonicalJson(b); });
  largeInventory.digest = nativePlanningDigest(nativeCanonicalJson(largeInventory.identities));
  const auto largeV4 = encodeNativeRequestEnvelope(model, input, contract,
    "/request/v4", 1, 10000, std::nullopt, {providerName}, largeInventory,
    probeAllowlist, requesterName);
  auto overBudget = NativeJson::parse(largeV4.wire);
  overBudget["input_payload_b64"] = "";
  BOOST_REQUIRE_GT(nativeCanonicalJson(overBudget).size(),
                   ndn_service_framework::RequestMessage::MAX_DISCOVERY_PAYLOAD_SIZE);
  const auto bounded = encodeForRuntime(largeInventory);
  const auto boundedWire = NativeJson::parse(bounded.wire);
  BOOST_CHECK_EQUAL(boundedWire.at("task").at("placement_profile").get<std::string>(),
                    "DI_PLACEMENT_V3");
  BOOST_CHECK_EQUAL(boundedWire.at("input_payload_b64").get<std::string>(), "AAH/");
  BOOST_CHECK_EQUAL(boundedWire.at("options_payload_b64").get<std::string>(), "e30=");
  BOOST_CHECK(bounded.candidateArtifacts.empty());
  BOOST_CHECK(bounded.probeScopeDigest.empty());
  BOOST_REQUIRE(bounded.discoveryPayload);
  const auto& metadata = *bounded.discoveryPayload;
  ndn_service_framework::RequestMessage request;
  BOOST_CHECK_NO_THROW(request.setDiscoveryPayload(ndn::Buffer(metadata.begin(), metadata.end())));
  checkCompactDiscovery(bounded, boundedWire);
  const auto otherRequester = encodeNativeRequestEnvelope(model, input, contract,
    "/request/v4", 1, 10000, std::nullopt, {providerName}, inventory,
    probeAllowlist, ndn::Name("/requester/2").toUri());
  BOOST_CHECK_NE(otherRequester.probeScopeDigest, v4Encoded.probeScopeDigest);
  const auto laterDeadline = encodeNativeRequestEnvelope(model, input, contract,
    "/request/v4", 1, 10001, std::nullopt, {providerName}, inventory,
    probeAllowlist, requesterName);
  BOOST_CHECK_NE(laterDeadline.probeScopeDigest, v4Encoded.probeScopeDigest);
  NativeGenerationRecovery recovery;
  recovery.generationId = std::string(32, 'a');
  recovery.originalRequestId = "/request/1";
  recovery.recoveryRequestId = "/request/recovery";
  recovery.originalInputManifestDigest = encoded.inputManifestDigest;
  recovery.priorPlanDigest = nativePlanningDigest("prior-plan");
  recovery.failedProvider = providerName;
  recovery.committedTokenIds = {1, 2};
  const auto recoveryEncoded = encodeNativeRequestEnvelope(
    model, input, contract, recovery.recoveryRequestId, 2, 10000,
    recovery, {providerName}, inventory, probeAllowlist);
  const auto recoveryWire = NativeJson::parse(recoveryEncoded.wire);
  BOOST_CHECK_EQUAL(recoveryWire.at("task").at("placement_profile").get<std::string>(),
                    "DI_PLACEMENT_V3");
  BOOST_CHECK(!recoveryWire.contains("candidate_artifacts"));
  BOOST_CHECK(recoveryEncoded.candidateArtifacts.empty());
  BOOST_CHECK(recoveryEncoded.allowedRttPairs.empty());
  BOOST_CHECK(recoveryEncoded.allowedGoodputEdges.empty());
  BOOST_CHECK(recoveryEncoded.probeScopeDigest.empty());
  BOOST_REQUIRE(recoveryEncoded.recovery);
  auto mismatchedInventory = inventory;
  mismatchedInventory.digest = nativePlanningDigest("foreign-inventory");
  BOOST_CHECK_THROW(encodeNativeRequestEnvelope(model, input, contract,
    "/request/v4", 1, 10000, std::nullopt, {providerName},
    mismatchedInventory, probeAllowlist, requesterName),
    std::invalid_argument);
  NativeProviderOfferV3Config provider;
  provider.provider = providerName; provider.service = contract.serviceName;
  provider.bootEpoch = "boot-1"; provider.signerKeyId = nativePlanningDigest("key-1");
  provider.acceptedRoles = {"worker"}; provider.backends = {"onnxruntime"};
  provider.devices = {"cpu"};
  unsigned signedOffers = 0;
  provider.signDigest = [&](const auto&) { ++signedOffers; return std::string(128, 'a'); };
  const auto offer = issueNativeProviderOfferV3(encoded.wire, provider, 1000);
  BOOST_REQUIRE(offer);
  BOOST_CHECK(offer->status);
  BOOST_CHECK_EQUAL(signedOffers, 1U);
  BOOST_CHECK_EQUAL(offer->pendingStateTtlMs, 9000U);
  const auto expired = issueNativeProviderOfferV3(encoded.wire, provider, 10000);
  BOOST_REQUIRE(expired);
  BOOST_CHECK(!expired->status);
  BOOST_CHECK_EQUAL(signedOffers, 1U);
  if (const auto path = std::getenv("NDNSF_REQUEST_ENVELOPE_ORACLE_OUTPUT")) {
    std::ofstream out(path);
    BOOST_REQUIRE(out.good());
    out << std::string(encoded.wire.begin(), encoded.wire.end()) << '\n';
  }

  input.transportMode = NativeInputTransportMode::RepositoryReference;
  input.payload.clear();
  input.repositoryReference = nativeCanonicalJson({{"dataName", "/encrypted/input"},
    {"encrypted", true}, {"plaintextSize", 3}, {"authorizationScope", "scope"},
    {"protectionEpoch", "epoch-1"}, {"manifestDigest", nativePlanningDigest("manifest")},
    {"ciphertextDigest", nativePlanningDigest("ciphertext")}});
  encoded = encodeNativeRequestEnvelope(model, input, contract, "/request/1", 1, 10000);
  if (const auto path = std::getenv("NDNSF_REQUEST_ENVELOPE_ORACLE_OUTPUT")) {
    std::ofstream out(path, std::ios::app);
    BOOST_REQUIRE(out.good());
    out << std::string(encoded.wire.begin(), encoded.wire.end()) << '\n';
  }
  wire = NativeJson::parse(encoded.wire);
  BOOST_CHECK_EQUAL(wire.at("input_transport").get<std::string>(), "REPO_REF");
  BOOST_CHECK_EQUAL(wire.at("input_payload_b64").get<std::string>(), "");
  input.payload = {1};
  BOOST_CHECK_THROW(encodeNativeRequestEnvelope(model, input, contract, "/r", 1, 10000), std::invalid_argument);
  input.payload.clear();
  contract.adapterDescriptorDigest = nativePlanningDigest("foreign-adapter");
  BOOST_CHECK_THROW(encodeNativeRequestEnvelope(model, input, contract, "/r", 1, 10000), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(RequestEnvelopeWorkObservationsPreserveWireAndCountRepresentations)
{
  NativeRequestContract contract{"/di/infer", "task", model.adapterId,
    model.adapter.descriptorDigest(), nativePlanningDigest("composition"), nativePlanningDigest("task")};
  contract.generationMode = "TOKEN_STREAMING";
  contract.tokenizerDigest = nativePlanningDigest("tokenizer");
  NativeApplicationInput input;
  input.taskName = "task";
  input.inputSchemaDigest = model.adapter.inputSchemaDigest;
  input.optionsSchemaDigest = model.adapter.optionsSchemaDigest;
  input.payload = {0, 1, 255, 2, 3};
  input.options = {'{', '}'};
  const auto encode = [&] (const NativeApplicationInput& value, const std::string& mode,
                           const std::shared_ptr<NativeWorkStatistics>& statistics,
                           const std::optional<NativeGenerationRecovery>& recovery = std::nullopt) {
    return detail::encodeNativeRequestEnvelopeForRuntime(model, value, contract,
      recovery ? recovery->recoveryRequestId : "/request/1", recovery ? 2 : 1, 10000,
      recovery, {}, std::nullopt, std::nullopt, {}, mode, statistics);
  };
  for (const bool referenced : {false, true}) {
    auto value = input;
    if (referenced) {
      value.transportMode = NativeInputTransportMode::RepositoryReference;
      value.payload.clear();
      value.repositoryReference = nativeCanonicalJson({
        {"dataName", "/client-test/user/input/v=1"}, {"encrypted", true},
        {"plaintextSize", 5}, {"authorizationScope", "scope"}, {"protectionEpoch", "epoch-1"},
        {"manifestDigest", nativePlanningDigest("manifest")},
        {"ciphertextDigest", nativePlanningDigest("ciphertext")}});
    }
    for (const std::string mode : {"INLINE", "SELECTION_GENERATION_V1"}) {
      auto statistics = makeNativeWorkStatistics();
      BOOST_REQUIRE(statistics);
      const std::weak_ptr<NativeWorkStatistics> owner = statistics;
      const auto expected = encode(value, mode, {});
      const auto encoded = encode(value, mode, statistics);
      BOOST_CHECK(encoded.wire == expected.wire);
      BOOST_CHECK_EQUAL(encoded.requestContractDigest, expected.requestContractDigest);
      const auto json = nativeParseJson(std::string(encoded.wire.begin(), encoded.wire.end()));
      BOOST_CHECK_EQUAL(json.at("input_payload_b64").get<std::string>(),
                        referenced ? "" : "AAH/AgM=");
      BOOST_CHECK_EQUAL(json.at("options_payload_b64").get<std::string>(),
                        mode == "INLINE" ? "e30=" : "");
      checkCompactDiscovery(encoded, json);
      const auto work = statistics->snapshot();
      BOOST_CHECK(work.complete);
      BOOST_CHECK_EQUAL(work.activeSpans, 0U);
      BOOST_CHECK(work.phases.at("request-envelope-encode").kind == NativeWorkKind::LOCAL);
      BOOST_CHECK_EQUAL(work.counts.at("request.successfulEnvelopeEncodes"), 1U);
      BOOST_CHECK_EQUAL(work.counts.at("request.envelopeRepresentationBytes"), encoded.wire.size());
      BOOST_CHECK_EQUAL(work.counts.at("request.encodedInputValueBytes"), referenced ? 0U : 8U);
      BOOST_CHECK_EQUAL(work.counts.at("request.encodedOptionsValueBytes"), mode == "INLINE" ? 4U : 0U);
      BOOST_CHECK_EQUAL(work.counts.at("request.envelopeControlRepresentationBytes"),
                        encoded.wire.size() - (referenced ? 0U : 8U));
      BOOST_CHECK_EQUAL(work.counts.at(mode == "INLINE" ? "request.inlineOptionsEnvelopeEncodes" :
                        "request.selectionOptionsEnvelopeEncodes"), 1U);
      statistics.reset();
      BOOST_CHECK(owner.expired());
    }
  }
  auto statistics = makeNativeWorkStatistics();
  BOOST_REQUIRE(statistics);
  const auto original = encode(input, "INLINE", statistics);
  NativeGenerationRecovery recovery;
  recovery.generationId = std::string(32, 'a');
  recovery.originalRequestId = "/request/1";
  recovery.recoveryRequestId = "/request/recovery";
  recovery.originalInputManifestDigest = original.inputManifestDigest;
  recovery.priorPlanDigest = nativePlanningDigest("prior-plan");
  recovery.failedProvider = "/provider/1";
  recovery.committedTokenIds = {1, 2};
  const auto expectedRecovery = encode(input, "INLINE", {}, recovery);
  const auto encodedRecovery = encode(input, "INLINE", statistics, recovery);
  BOOST_CHECK(encodedRecovery.wire == expectedRecovery.wire);
  const auto recovered = statistics->snapshot();
  BOOST_CHECK_EQUAL(recovered.counts.at("request.successfulEnvelopeEncodes"), 2U);
  BOOST_CHECK_EQUAL(recovered.counts.at("request.encodedInputValueBytes"), 16U);
  BOOST_CHECK_EQUAL(recovered.counts.at("request.envelopeControlRepresentationBytes"),
                    original.wire.size() + encodedRecovery.wire.size() - 16U);
  auto failedStatistics = makeNativeWorkStatistics();
  BOOST_REQUIRE(failedStatistics);
  auto tooLarge = input;
  tooLarge.options.assign(16U * 1024U * 1024U, 'x');
  BOOST_CHECK_THROW(encode(tooLarge, "INLINE", failedStatistics), std::invalid_argument);
  const auto failed = failedStatistics->snapshot();
  BOOST_CHECK(failed.complete);
  BOOST_CHECK_EQUAL(failed.activeSpans, 0U);
  BOOST_CHECK(failed.counts.empty());
}

BOOST_AUTO_TEST_CASE(ConfiguredClientClosesEmptyAckAndCancelsActualCorePendingCall)
{
  // Exercise the public runtime constructor and worker/Core callbacks. Only
  // model inspection and local Core transport are fixtures; no success or
  // authenticated network response is simulated by this lifecycle test.
  auto configuredAdapters = std::make_shared<NativeAdapterRegistry>();
  configuredAdapters->registerAdapter(std::make_shared<NativeCatalogModelAdapter>(
    std::vector<NativeModelDescriptor>{model}, NativeCatalogModelAdapter::Format::OpaqueBytes, 1024));
  configuredAdapters->freeze();
  std::ifstream file(ndnsf::test::testFixturePath("spec182/placement-v3-oracle.json").string());
  BOOST_REQUIRE(file.good());
  const auto oracle = NativeJson::parse(file);
  auto admission = std::make_shared<NativeOfferAdmission>(oracle.at("policy").dump(),
    std::map<std::string, std::string>{{oracle.at("key_id"), oracle.at("public_pem")}}, oracle.at("candidate"));
  const auto makeKey = [](char seed) {
    const std::string bytes(32, seed);
    return std::shared_ptr<EVP_PKEY>(EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr,
      reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size()), EVP_PKEY_free);
  };
  NativeGrantIssuerConfig issuer;
  issuer.authorityIdentity = "/client-test/aa";
  issuer.requesterIdentity = "/client-test/user";
  issuer.protectionEpoch = "test-epoch"; issuer.keyId = "test-key";
  issuer.authorityPrivateKey = makeKey('a'); issuer.requesterPublicKey = makeKey('b');
  issuer.allowedModelManifests = {nativePlanningDigest("manifest")};
  issuer.recipientPublicKeys = {{"/provider", makeKey('c')}};
  issuer.contentKey = [](const auto&, const auto&) { return std::vector<std::uint8_t>(32, 42); };
  std::string authorityPublic(32, '\0'); std::size_t size = authorityPublic.size();
  BOOST_REQUIRE_EQUAL(EVP_PKEY_get_raw_public_key(issuer.authorityPrivateKey.get(),
    reinterpret_cast<unsigned char*>(authorityPublic.data()), &size), 1);
  NativeRequestRuntime runtime;
  runtime.contract = {"/generic/work", "task", model.adapterId, model.adapter.descriptorDigest(),
    nativePlanningDigest("composition"), nativePlanningDigest("task")};
  runtime.requesterIdentity = issuer.requesterIdentity; runtime.protectionEpoch = issuer.protectionEpoch;
  runtime.security = {nativePlanningDigest("policy"), true};
  runtime.grants = std::make_shared<NativeAuthenticatedGrantClient>(issuer.requesterIdentity,
    issuer.requesterPublicKey, issuer.authorityIdentity, authorityPublic,
    std::make_shared<NativeArtifactGrantIssuer>(issuer), user);
  auto preparation = std::make_shared<NativeRequestPreparation>(configuredAdapters,
    [](const NativePreparedInput&, const NativeModelDescriptor& descriptor) {
      NativeGraphSnapshot graph;
      graph.graphDigest = descriptor.graphDigest;
      graph.nodes = {{"node", "Identity", 0}}; graph.topologicalOrder = {"node"};
      return NativeInspectedModel{descriptor, graph, "/fixture/source", nativePlanningDigest("source"),
        nativePlanningDigest("manifest"), nativePlanningDigest("canonical-graph")};
    });
  auto invalidContract = runtime.contract;
  invalidContract.generationMode = "UNSUPPORTED";
  BOOST_CHECK_EXCEPTION(
    NativeInferenceClient(user, configuredAdapters, invalidContract,
                          preparation, admission),
    NativeDiError,
    [](const auto& error) {
      return error.code() == "INVALID_CLIENT_CONFIGURATION" &&
             std::string(error.what()).find("generation mode") != std::string::npos;
    });
  NativeApplicationInput application;
  application.taskName = "task"; application.payload = {1};
  application.inputSchemaDigest = model.adapter.inputSchemaDigest;
  application.optionsSchemaDigest = model.adapter.optionsSchemaDigest;
  NativeRequestOptions diagnosticGeneration;
  diagnosticGeneration.stream = ndn_service_framework::StreamRequestOptions{};
  diagnosticGeneration.generation = NativeGenerationExecutionContractV1{};
  NativeInferenceClient diagnosticClient(user, configuredAdapters, runtime,
                                         preparation, admission);
  BOOST_CHECK_EXCEPTION(
    diagnosticClient.requestCooperative(model, application,
      std::make_shared<ClientTestSplit>(),
      std::make_shared<NativePreSplitFirstPlacement>(), diagnosticGeneration),
    NativeDiError,
    [](const auto& error) {
      return error.code() == "INVALID_GENERATION_OPTIONS" &&
             error.domain() == "local" && error.boundary() == "request" &&
             std::string(error.what()).find(
               "generation options require a token generation contract") != std::string::npos;
    });
  auto streamingRuntime = runtime;
  streamingRuntime.contract.generationMode = "TOKEN_STREAMING";
  streamingRuntime.contract.tokenizerDigest = nativePlanningDigest("tokenizer");
  NativeInferenceClient streamingClient(user, configuredAdapters, streamingRuntime,
                                        preparation, admission);
  NativeRequestOptions mismatchedGeneration;
  mismatchedGeneration.stream = ndn_service_framework::StreamRequestOptions{};
  mismatchedGeneration.stream->generationId.fill(0x11);
  mismatchedGeneration.generation = NativeGenerationExecutionContractV1{};
  mismatchedGeneration.generation->generationId = std::string(32, '2');
  BOOST_CHECK_EXCEPTION(
    streamingClient.requestCooperative(model, application,
      std::make_shared<ClientTestSplit>(),
      std::make_shared<NativePreSplitFirstPlacement>(), mismatchedGeneration),
    NativeDiError,
    [](const auto& error) {
      return error.code() == "INVALID_GENERATION_OPTIONS" &&
             error.domain() == "local" && error.boundary() == "request" &&
             std::string(error.what()).find("generation identity mismatch") != std::string::npos;
    });
  const auto pumpUntil = [&](const std::function<bool()>& done) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!done() && std::chrono::steady_clock::now() < deadline) {
      face.getIoContext().restart(); face.getIoContext().poll();
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return done();
  };
  NativeInferenceClient client(user, configuredAdapters, runtime, preparation, admission);
  NativeInferenceHandle previous;
  for (const bool cancel : {true, false}) {
    NativeRequestOptions requestOptions;
    requestOptions.applicationRequestId = "qwen-wire-id";
    requestOptions.workStatistics = std::make_shared<NativeWorkStatistics>();
    auto publishedBytes = std::make_shared<std::atomic<std::uint64_t>>(0);
    auto protectedDiscovery = std::make_shared<std::atomic<bool>>(false);
    user->setRequestPublisher(
      [publishedBytes, protectedDiscovery]
      (const auto&, const auto&, const auto&, const auto&,
       const ndn_service_framework::RequestMessage& message, size_t) {
        const auto& caps = message.getRequestCapabilities();
        protectedDiscovery->store(caps.hasField("RequestScopedConfidentialityV1") &&
                                  caps.getField("RequestScopedConfidentialityV1") == "required");
        publishedBytes->fetch_add(message.WireEncode().size());
      });
    auto handle = client.requestCooperative(model, application, std::make_shared<ClientTestSplit>(),
      std::make_shared<NativePreSplitFirstPlacement>(), requestOptions);
    const auto terminalObserved = std::make_shared<std::promise<bool>>();
    auto terminalFuture = terminalObserved->get_future();
    handle.observe(
      [statistics = requestOptions.workStatistics, terminalObserved]
      (const NativeInferenceEvent& event) {
        if (!event.terminal) return;
        const auto counts = statistics->snapshot().counts;
        const auto complete = counts.find("core.controlInventoryComplete");
        const auto calls = counts.find("core.requestPreparedCalls");
        terminalObserved->set_value(complete != counts.end() && complete->second == 1 &&
                                    calls != counts.end() && calls->second == 1);
      });
    BOOST_CHECK_EQUAL(handle.applicationRequestId(), "qwen-wire-id");
    const ndn::Name id(handle.requestId());
    BOOST_REQUIRE(pumpUntil([&] { return user->hasPendingCall(id) || handle.status() != NativeRequestStatus::Pending; }));
    if (handle.status() != NativeRequestStatus::Pending) handle.result(std::chrono::milliseconds(0));
    BOOST_REQUIRE(handle.status() == NativeRequestStatus::Pending);
    BOOST_REQUIRE(user->hasPendingCall(id));
    if (cancel) {
      previous = handle;
      handle.cancel();
    }
    else {
      // Reuse the client and application label while replaying the old cancellation.
      BOOST_REQUIRE_NE(previous.requestId(), handle.requestId());
      previous.cancel();
      face.getIoContext().restart();
      face.getIoContext().poll();
      BOOST_CHECK(previous.status() == NativeRequestStatus::Cancelled);
      BOOST_CHECK(!user->hasPendingCall(ndn::Name(previous.requestId())));
      BOOST_REQUIRE(user->hasPendingCall(id));
      BOOST_REQUIRE_EQUAL(user->getPendingCallCount(), 1U);
      user->postToIo([&, id] { BOOST_CHECK(user->closeDeferredAcksForTest(id)); });
    }
    BOOST_REQUIRE(pumpUntil([&] { return handle.status() != NativeRequestStatus::Pending && !user->hasPendingCall(id); }));
    BOOST_REQUIRE(terminalFuture.wait_for(std::chrono::seconds(1)) == std::future_status::ready);
    BOOST_CHECK(terminalFuture.get());
    const auto terminalCounts = requestOptions.workStatistics->snapshot().counts;
    BOOST_CHECK_EQUAL(terminalCounts.at("core.requestPreparedBytes"), publishedBytes->load());
    BOOST_CHECK_GT(publishedBytes->load(), 0U);
    BOOST_CHECK(protectedDiscovery->load());
    if (cancel) {
      BOOST_CHECK(handle.status() == NativeRequestStatus::Cancelled);
      BOOST_CHECK_EXCEPTION(handle.result(std::chrono::milliseconds(0)), NativeDiError,
        [](const auto& error) { return error.code() == "CANCELLED"; });
    }
    else {
      BOOST_CHECK(handle.status() == NativeRequestStatus::Failed);
      BOOST_CHECK_EXCEPTION(handle.result(std::chrono::milliseconds(0)), NativeDiError,
        [](const auto& error) { return error.code() == "NATIVE_REQUEST_STAGE_FAILED" && error.boundary() == "ACK_CLOSED"; });
    }
    if (!cancel) {
      client.close();
    }
    handle.cancel(); // Repeated terminal actions must not recreate Core state.
    face.getIoContext().restart(); face.getIoContext().poll();
    BOOST_CHECK(!user->hasPendingCall(id));
    BOOST_CHECK(requestOptions.workStatistics->snapshot().counts == terminalCounts);
  }
}

BOOST_AUTO_TEST_CASE(InvocationV3RejectsStreamBeforeAnyRequestPublication)
{
  // A LocalMockUser reports usesInvocationV3()==false, so exercise the actual
  // production User boundary with its external KeyChain. The Core V3 contract
  // rejects stream at native request validation, before any request is built,
  // dispatched, or published.
  ndn::security::KeyChain v3Keys("pib-memory:", "tpm-memory:");
  const auto certificate = ndn_service_framework::test::makeRsaIdentity(
    v3Keys, ndn::Name("/client-test/v3-user"));
  const auto authority = ndn_service_framework::test::makeRsaIdentity(
    v3Keys, ndn::Name("/client-test/v3-aa"));
  ndn_service_framework::test::IsolatedTestTrust v3Trust({certificate, authority});
  const auto configPath = v3Trust.schemaPath() + ".session";
  ndn_service_framework::test::ScopedEnvironmentValue session("NDNSF_CONFIG", configPath.c_str());
  ndn::DummyClientFace v3Face(v3Keys);
  auto v3User = std::make_shared<ndn_service_framework::ServiceUser>(
    ndn_service_framework::ServiceUser::ExternalKeyChainTag{}, v3Face,
    ndn::Name("/client-test/v3"), certificate, certificate, authority,
    v3Trust.schemaPath(), &v3Keys);
  BOOST_REQUIRE(v3User->usesInvocationV3());
  auto published = std::make_shared<std::atomic<std::size_t>>(0);
  v3User->setRequestPublisher(
    [published] (const auto&, const auto&, const auto&, const auto&,
                 const ndn_service_framework::RequestMessage&, size_t) {
      published->fetch_add(1);
    });
  NativeInferenceClient client(v3User, adapters);
  NativeApplicationInput input;
  input.taskName = "task";
  input.payload = {1};
  input.inputSchemaDigest = model.adapter.inputSchemaDigest;
  input.optionsSchemaDigest = model.adapter.optionsSchemaDigest;
  NativeRequestOptions options;
  options.stream = ndn_service_framework::StreamRequestOptions{};
  BOOST_CHECK_EXCEPTION(
    client.requestCooperative(model, input, std::make_shared<ClientTestSplit>(),
      std::make_shared<NativePreSplitFirstPlacement>(), options),
    NativeDiError,
    [] (const auto& error) {
      return error.code() == "UNSUPPORTED_FEATURE" && error.domain() == "local" &&
             error.boundary() == "request" &&
             std::string(error.what()).find("stream") != std::string::npos;
    });
  BOOST_CHECK_EQUAL(published->load(), 0U);
  BOOST_CHECK_EQUAL(v3User->getPendingCallCount(), 0U);
  client.close();
}

BOOST_AUTO_TEST_CASE(ExpiredOperationEntriesAreCompactedForLongLivedClient)
{
  now = std::chrono::steady_clock::now();
  auto client = NativeClientTestAccess::create(
    port(), user, adapters, std::make_shared<NativeRequestPreparation>(adapters));
  for (std::size_t i = 0; i < 128; ++i) {
    {
      auto handle = request(*client);
      BOOST_REQUIRE_EQUAL(work.size(), 1U);
      auto dispatch = std::move(work.front());
      work.pop_front();
      dispatch();
      BOOST_CHECK(handle.status() == NativeRequestStatus::Failed);
    }
  }
  BOOST_CHECK_LE(NativeClientTestAccess::operationEntryCount(*client), 1U);
  client->close();
}

BOOST_AUTO_TEST_CASE(ClientCloseCancelsPendingOperationAfterHandleDrop)
{
  now = std::chrono::steady_clock::now();
  std::atomic<std::size_t> encodeCalls{0};
  clientAdapter->onEncode = [&](const auto&) { ++encodeCalls; };
  auto client = NativeClientTestAccess::create(
    port(), user, adapters, std::make_shared<NativeRequestPreparation>(adapters));
  auto handle = request(*client);
  const auto requestId = handle.requestId();
  handle = NativeInferenceHandle{};

  // The public handle no longer owns the operation, but client close must
  // still cancel it before the queued preparation callback can run.
  client->close();
  BOOST_REQUIRE_EQUAL(work.size(), 1U);
  auto dispatch = std::move(work.front());
  work.pop_front();
  dispatch();
  BOOST_CHECK_EQUAL(encodeCalls.load(), 0U);
  BOOST_CHECK(!user->hasPendingCall(ndn::Name(requestId)));
}

BOOST_AUTO_TEST_CASE(SubmissionOwnsInputsAndStrategiesBeforeWorkerPreparation)
{
  now = std::chrono::steady_clock::now();
  auto adapter = std::make_shared<ClientTestAdapter>();
  auto registry = std::make_shared<NativeAdapterRegistry>();
  registry->registerAdapter(adapter);
  registry->freeze();
  std::vector<std::uint8_t> encoded;
  adapter->onEncode = [&](const auto& bytes) { encoded = bytes; };
  auto client = NativeClientTestAccess::create(port(), user, registry,
    std::make_shared<NativeRequestPreparation>(registry));
  NativeApplicationInput input;
  input.taskName = "inference";
  input.inputSchemaDigest = nativePlanningDigest("input-schema");
  input.optionsSchemaDigest = nativePlanningDigest("options-schema");
  input.payload = {1, 2, 3};
  NativeRequestOptions options;
  options.taskName = input.taskName;
  auto split = std::make_shared<ClientTestSplit>();
  std::weak_ptr<const CooperativeModelSplitStrategy> retained = split;
  auto handle = client->requestCooperative(model, input, split,
    std::make_shared<NativePreSplitFirstPlacement>(), options);
  split.reset();
  input.payload = {9};
  input.taskName = "changed";
  options.taskName = "different";
  model.adapterVersion = "invalid-after-submit";
  BOOST_CHECK(!retained.expired());
  BOOST_CHECK(encoded.empty());
  BOOST_REQUIRE_EQUAL(work.size(), 1U);
  auto dispatch = std::move(work.front()); work.pop_front(); dispatch();
  const std::vector<std::uint8_t> expected{1, 2, 3};
  BOOST_CHECK_EQUAL_COLLECTIONS(encoded.begin(), encoded.end(), expected.begin(), expected.end());
  // The remaining pipeline is still incomplete; preparation is not success.
  BOOST_CHECK_EXCEPTION(handle.result(std::chrono::milliseconds(0)), NativeDiError,
    [](const auto& e) { return e.code() == "NATIVE_REQUEST_PIPELINE_NOT_READY"; });
}

BOOST_AUTO_TEST_CASE(RepositoryReferenceReachesNativePreparationBoundary)
{
  now = std::chrono::steady_clock::now();
  auto client = NativeClientTestAccess::create(port(), user, adapters,
    std::make_shared<NativeRequestPreparation>(adapters));
  NativeApplicationInput input;
  input.taskName = "task";
  input.inputSchemaDigest = model.adapter.inputSchemaDigest;
  input.optionsSchemaDigest = model.adapter.optionsSchemaDigest;
  input.transportMode = NativeInputTransportMode::RepositoryReference;
  input.repositoryReference = nativeCanonicalJson({
    {"authorizationScope", "/SERVICE/di"},
    {"ciphertextDigest", nativePlanningDigest("ciphertext")},
    {"dataName", "/user/NDNSF/DI/DATA/request/object"},
    {"encrypted", true},
    {"manifestDigest", nativePlanningDigest("manifest")},
    {"plaintextSize", 17},
    {"protectionEpoch", "epoch-1"},
  });
  NativeRequestOptions options;
  options.taskName = input.taskName;
  auto handle = client->requestCooperative(model, input, std::make_shared<ClientTestSplit>(),
    std::make_shared<NativePreSplitFirstPlacement>(), options);
  BOOST_REQUIRE_EQUAL(work.size(), 1U);
  auto dispatch = std::move(work.front());
  work.pop_front();
  dispatch();
  // With no runtime configured this remains a deliberate not-ready boundary;
  // the repository reference must reach preparation instead of failing with
  // the old "resolution is not linked" sentinel.
  BOOST_CHECK_EXCEPTION(handle.result(std::chrono::milliseconds(0)), NativeDiError,
    [](const auto& error) {
      return error.code() == "NATIVE_REQUEST_PIPELINE_NOT_READY";
    });
}

BOOST_AUTO_TEST_CASE(DeadlineDuringAdapterEncodingDoesNotRequireTimerDelivery)
{
  now = std::chrono::steady_clock::now();
  auto adapter = std::make_shared<ClientTestAdapter>();
  auto registry = std::make_shared<NativeAdapterRegistry>();
  registry->registerAdapter(adapter);
  registry->freeze();
  auto client = NativeClientTestAccess::create(port(), user, registry,
    std::make_shared<NativeRequestPreparation>(registry));
  NativeApplicationInput input;
  input.taskName = "inference";
  input.inputSchemaDigest = nativePlanningDigest("input-schema");
  input.optionsSchemaDigest = nativePlanningDigest("options-schema");
  input.payload = {1};
  auto handle = client->requestCooperative(model, input, std::make_shared<ClientTestSplit>(),
    std::make_shared<NativePreSplitFirstPlacement>(), {});
  adapter->onEncode = [&](const auto&) { now += std::chrono::seconds(31); };
  BOOST_REQUIRE_EQUAL(work.size(), 1U);
  auto dispatch = std::move(work.front()); work.pop_front(); dispatch();
  BOOST_CHECK_EXCEPTION(handle.result(std::chrono::milliseconds(0)), NativeDiError,
    [](const auto& e) { return e.code() == "NATIVE_REQUEST_TIMEOUT"; });
  BOOST_REQUIRE_EQUAL(timers.size(), 1U);
  BOOST_CHECK(timers.front()->cancelled);
  adapter->onEncode = {};
}

BOOST_AUTO_TEST_CASE(CancellationDuringAdapterEncodingDiscardsLatePreparation)
{
  now = std::chrono::steady_clock::now();
  auto adapter = std::make_shared<ClientTestAdapter>();
  auto registry = std::make_shared<NativeAdapterRegistry>();
  registry->registerAdapter(adapter);
  registry->freeze();
  auto client = NativeClientTestAccess::create(port(), user, registry,
    std::make_shared<NativeRequestPreparation>(registry));
  NativeApplicationInput input;
  input.taskName = "inference";
  input.inputSchemaDigest = nativePlanningDigest("input-schema");
  input.optionsSchemaDigest = nativePlanningDigest("options-schema");
  input.payload = {1};
  auto handle = client->requestCooperative(model, input, std::make_shared<ClientTestSplit>(),
    std::make_shared<NativePreSplitFirstPlacement>(), {});
  unsigned calls = 0;
  adapter->onEncode = [&](const auto&) { ++calls; handle.cancel(); };
  BOOST_REQUIRE_EQUAL(work.size(), 1U);
  auto dispatch = std::move(work.front()); work.pop_front(); dispatch();
  BOOST_CHECK_EQUAL(calls, 1U);
  BOOST_CHECK(handle.status() == NativeRequestStatus::Cancelled);
  BOOST_REQUIRE_EQUAL(timers.size(), 1U);
  BOOST_CHECK(timers.front()->cancelled);
  adapter->onEncode = {};
}

BOOST_AUTO_TEST_CASE(SlowObserverDoesNotBlockCancelAndCloseRejectsLateRegistration)
{
  auto client = NativeClientTestAccess::create(port(), user, adapters);
  auto handle = request(*client);
  std::promise<void> entered, release;
  auto enteredFuture = entered.get_future();
  auto gate = release.get_future().share();
  handle.observe([&](const NativeInferenceEvent&) { entered.set_value(); gate.wait(); });
  handle.cancel();
  // The fixture queues observer delivery through the same submission hook as
  // request dispatch. Keep dispatch parked while delivering the cancelled event.
  BOOST_REQUIRE_GE(work.size(), 2U);
  auto delivery = std::move(work[1]);
  work.erase(work.begin() + 1);
  auto observing = std::async(std::launch::async, std::move(delivery));
  const auto enteredState = enteredFuture.wait_for(std::chrono::seconds(2));
  BOOST_CHECK(handle.status() == NativeRequestStatus::Cancelled);
  release.set_value();
  observing.get();
  BOOST_CHECK(enteredState == std::future_status::ready);
  auto replay = std::make_shared<std::promise<std::string>>();
  auto replayed = replay->get_future();
  handle.observe([replay](const NativeInferenceEvent& e) { replay->set_value(e.requestId); });
  while (work.size() > 1) {
    auto callback = std::move(work[1]);
    work.erase(work.begin() + 1);
    callback();
  }
  BOOST_REQUIRE(replayed.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
  BOOST_CHECK_EQUAL(replayed.get(), handle.requestId());
  client.reset();
  BOOST_CHECK_EXCEPTION(handle.observe([] (const NativeInferenceEvent&) {}),
                        NativeDiError, [] (const NativeDiError& error) {
                          return error.code() == "RUNTIME_CLOSED";
                        });
  while (!work.empty()) { auto f = std::move(work.front()); work.pop_front(); f(); }
  BOOST_CHECK(handle.status() == NativeRequestStatus::Cancelled);
  BOOST_CHECK(!handle.conversationCheckpoint().has_value());
}

BOOST_AUTO_TEST_CASE(LocalWaitDoesNotTerminateRequestAndExpiredDispatchFails)
{
  auto client = NativeClientTestAccess::create(port(), user, adapters);
  auto handle = request(*client);
  BOOST_CHECK_EXCEPTION(handle.result(std::chrono::milliseconds(0)), NativeDiError,
                        [](const NativeDiError& e) { return e.code() == "LOCAL_WAIT_TIMEOUT"; });
  BOOST_CHECK(handle.status() == NativeRequestStatus::Pending);
  now += std::chrono::seconds(31);
  work.front()();
  BOOST_CHECK_EXCEPTION(handle.result(std::chrono::milliseconds(0)), NativeDiError,
                        [](const NativeDiError& e) { return e.code() == "NATIVE_REQUEST_TIMEOUT"; });
  handle.cancel();
  BOOST_CHECK(handle.status() == NativeRequestStatus::Failed);
}

BOOST_AUTO_TEST_CASE(SubmitHookFailureRecoversInlineAndPreservesPreparationFailure)
{
  now = std::chrono::steady_clock::now();
  auto throwingPort = port();
  throwingPort.submitHook = [](std::function<void()>) { throw std::runtime_error("queue unavailable"); };
  std::size_t encodeCalls = 0;
  clientAdapter->onEncode = [&] (const auto&) {
    ++encodeCalls;
    throw std::runtime_error("invalid fixture encoding");
  };
  auto client = NativeClientTestAccess::create(
    throwingPort, user, adapters, std::make_shared<NativeRequestPreparation>(adapters));
  NativeApplicationInput input;
  input.taskName = "inference";
  input.inputSchemaDigest = nativePlanningDigest("input-schema");
  input.optionsSchemaDigest = nativePlanningDigest("options-schema");
  input.payload = {1};
  auto handle = client->requestCooperative(model, input, std::make_shared<ClientTestSplit>(),
    std::make_shared<NativePreSplitFirstPlacement>(), {});
  BOOST_CHECK_EXCEPTION(handle.result(std::chrono::milliseconds(0)), NativeDiError,
                        [] (const NativeDiError& e) {
                          return e.code() == "NATIVE_INPUT_PREPARATION_FAILED";
                        });
  BOOST_CHECK_EQUAL(encodeCalls, 1U);
  BOOST_REQUIRE_EQUAL(timers.size(), 1U);
  BOOST_CHECK(timers.front()->cancelled);
}

BOOST_AUTO_TEST_CASE(DeadlineFiresWithoutDispatchAndCannotBeRearmedByWait)
{
  auto client = NativeClientTestAccess::create(port(), user, adapters);
  auto handle = request(*client);
  BOOST_REQUIRE_EQUAL(timers.size(), 1U);
  BOOST_CHECK(timers.front()->deadline == now + std::chrono::seconds(30));
  BOOST_CHECK_EXCEPTION(handle.result(std::chrono::milliseconds(0)), NativeDiError,
                        [](const NativeDiError& e) { return e.code() == "LOCAL_WAIT_TIMEOUT"; });
  auto lateDeadline = timers.front()->fire;
  now += std::chrono::seconds(30);
  lateDeadline();
  BOOST_CHECK_EXCEPTION(handle.result(std::chrono::milliseconds(0)), NativeDiError,
                        [](const NativeDiError& e) { return e.code() == "NATIVE_REQUEST_TIMEOUT"; });
  BOOST_CHECK(timers.front()->cancelled);
  BOOST_CHECK_EQUAL(timers.size(), 1U);
  // Neither the overdue queued request nor an already-dispatched timer may
  // resurrect this operation or replace its first terminal error.
  work.front()();
  lateDeadline();
  handle.cancel();
  BOOST_CHECK(handle.status() == NativeRequestStatus::Failed);
}

BOOST_AUTO_TEST_CASE(CancelAndCloseRemoveTimersAndIgnoreLateExpiry)
{
  auto client = NativeClientTestAccess::create(port(), user, adapters);
  auto cancelled = request(*client);
  auto closing = request(*client);
  auto lateFirst = timers.at(0)->fire;
  auto lateSecond = timers.at(1)->fire;
  cancelled.cancel();
  client.reset();
  BOOST_CHECK(timers.at(0)->cancelled);
  BOOST_CHECK(timers.at(1)->cancelled);
  lateFirst();
  lateSecond();
  for (auto& task : work) task();
  BOOST_CHECK(cancelled.status() == NativeRequestStatus::Cancelled);
  BOOST_CHECK(closing.status() == NativeRequestStatus::Cancelled);
}

BOOST_AUTO_TEST_CASE(RealDeadlineDoesNotWaitForWorkOrSlowObserver)
{
  auto realPort = port();
  realPort.now = {};
  realPort.scheduleHook = {};
  const auto testThread = std::this_thread::get_id();
  bool parkTestThreadPosts = true;
  realPort.submitHook = [&, testThread] (std::function<void()> task) {
    if (std::this_thread::get_id() == testThread && parkTestThreadPosts)
      work.push_back(std::move(task));
    else
      task();
  };
  auto client = NativeClientTestAccess::create(realPort, user, adapters);
  auto first = request(*client);
  BOOST_REQUIRE_EQUAL(work.size(), 1U);
  auto firstDispatch = std::move(work.front());
  work.pop_front();
  std::promise<void> entered, release;
  auto enteredFuture = entered.get_future();
  auto gate = release.get_future().share();
  first.observe([&](const NativeInferenceEvent&) { entered.set_value(); gate.wait(); });
  first.cancel();
  BOOST_REQUIRE(!work.empty());
  auto observerDelivery = std::move(work.front());
  work.clear();
  auto observing = std::async(std::launch::async, std::move(observerDelivery));
  const auto enteredState = enteredFuture.wait_for(std::chrono::seconds(2));
  NativeRequestOptions options;
  options.timeoutMs = 50;
  options.ackTimeoutMs = 10;
  auto pending = request(*client, options);
  std::string errorCode;
  try { pending.result(std::chrono::seconds(2)); }
  catch (const NativeDiError& error) { errorCode = error.code(); }
  // Always release the worker before any fatal test assertion/unwinding.
  release.set_value();
  observing.get();
  BOOST_CHECK(enteredState == std::future_status::ready);
  BOOST_CHECK_EQUAL(errorCode, "NATIVE_REQUEST_TIMEOUT");
  BOOST_CHECK(pending.status() == NativeRequestStatus::Failed);
  BOOST_CHECK_EQUAL(work.size(), 1U); // Both DI dispatches stayed parked.
  firstDispatch = {};
  parkTestThreadPosts = false;
  // Queue a barrier to ensure the callback's referenced promises are no
  // longer used when the test returns.
  auto barrier = std::make_shared<std::promise<void>>();
  auto done = barrier->get_future();
  pending.observe([barrier](const NativeInferenceEvent&) { barrier->set_value(); });
  BOOST_REQUIRE(done.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
}

BOOST_AUTO_TEST_CASE(InvalidDeadlinesAndNegativeWaitAreRejectedWithoutSubmission)
{
  auto client = NativeClientTestAccess::create(port(), user, adapters);
  NativeRequestOptions options;
  options.timeoutMs = options.ackTimeoutMs;
  BOOST_CHECK_EXCEPTION(request(*client, options), NativeDiError,
                        [](const NativeDiError& e) { return e.code() == "INVALID_REQUEST"; });
  options.timeoutMs = std::numeric_limits<std::uint64_t>::max();
  BOOST_CHECK_EXCEPTION(request(*client, options), NativeDiError,
                        [](const NativeDiError& e) { return e.code() == "INVALID_REQUEST"; });
  BOOST_CHECK(work.empty());
  BOOST_CHECK(timers.empty());
  auto handle = request(*client);
  BOOST_CHECK_EXCEPTION(handle.result(std::chrono::milliseconds(-1)), NativeDiError,
                        [](const NativeDiError& e) { return e.code() == "INVALID_WAIT_TIMEOUT"; });
  BOOST_CHECK(handle.status() == NativeRequestStatus::Pending);
}

BOOST_AUTO_TEST_CASE(PlacementRosterBoundsAreRejectedBeforeSubmission)
{
  auto client = NativeClientTestAccess::create(port(), user, adapters);
  NativeApplicationInput input;
  input.payload = {1};
  const auto submit = [&](NativeRequestOptions options,
                          std::shared_ptr<const CooperativePlacementStrategy> placement) {
    return client->requestCooperative(model, input, std::make_shared<ClientTestSplit>(),
                           std::move(placement), options);
  };

  NativeRequestOptions options;
  BOOST_CHECK_EXCEPTION(
    submit(options, std::make_shared<NativeObservationAwarePlacementV4>()),
    NativeDiError,
    [](const NativeDiError& error) { return error.code() == "INVALID_REQUEST"; });

  options.providerNames = {ndn::Name("/provider/a"), ndn::Name("/provider/a")};
  BOOST_CHECK_EXCEPTION(
    submit(options, std::make_shared<NativeObservationAwarePlacementV4>()),
    NativeDiError,
    [](const NativeDiError& error) { return error.code() == "INVALID_REQUEST"; });

  options.providerNames.clear();
  for (int index = 0; index < 17; ++index)
    options.providerNames.emplace_back("/provider/" + std::to_string(index));
  BOOST_CHECK_EXCEPTION(
    submit(options, std::make_shared<NativePreSplitFirstPlacement>()),
    NativeDiError,
    [](const NativeDiError& error) { return error.code() == "INVALID_REQUEST"; });
  options.providerNames.clear();
  options.preferredProvidersByRole = {{"Whole", "not-an-absolute-provider"}};
  BOOST_CHECK_EXCEPTION(
    submit(options, std::make_shared<NativePreSplitFirstPlacement>()),
    NativeDiError,
    [](const NativeDiError& error) { return error.code() == "INVALID_REQUEST"; });
  BOOST_CHECK(work.empty());
  BOOST_CHECK(timers.empty());

  options.preferredProvidersByRole.clear();
  options.providerNames = {ndn::Name("/provider/a")};
  auto single = submit(options, std::make_shared<NativeObservationAwarePlacementV4>());
  BOOST_CHECK(single.status() == NativeRequestStatus::Pending);
  BOOST_CHECK(!work.empty());
  single.cancel();
}

BOOST_AUTO_TEST_CASE(DispatchExceptionIsContainedAndRemovesTimer)
{
  auto failingClock = port();
  unsigned calls = 0;
  failingClock.now = [&] {
    if (calls++ > 0) throw std::runtime_error("private diagnostic detail");
    return now;
  };
  auto client = NativeClientTestAccess::create(failingClock, user, adapters);
  auto handle = request(*client);
  BOOST_CHECK_NO_THROW(work.front()());
  BOOST_CHECK_EXCEPTION(handle.result(std::chrono::milliseconds(0)), NativeDiError,
                        [](const NativeDiError& e) {
                          return e.code() == "NATIVE_REQUEST_DISPATCH_FAILED" &&
                            std::string(e.what()).find("private diagnostic") == std::string::npos;
                        });
  BOOST_CHECK(timers.at(0)->cancelled);
}

BOOST_AUTO_TEST_CASE(CorePostUsesSharedFaceAndNeverRunsInline)
{
  BOOST_CHECK(!user->isOnIoThread());
  BOOST_CHECK_THROW(user->postToIo({}), std::invalid_argument);
  bool outerRan = false, outerReturned = false, innerRan = false;
  const auto ioThread = std::this_thread::get_id();
  auto submitter = std::async(std::launch::async, [&] {
    user->postToIo([&] {
      outerRan = true;
      BOOST_CHECK(user->isOnIoThread());
      BOOST_CHECK(std::this_thread::get_id() == ioThread);
      user->postToIo([&] {
        innerRan = true;
        BOOST_CHECK(outerReturned);
        BOOST_CHECK(user->isOnIoThread());
      });
      BOOST_CHECK(!innerRan);
      outerReturned = true;
    });
  });
  submitter.get();
  BOOST_CHECK(!outerRan);
  face.getIoContext().restart();
  face.getIoContext().poll();
  BOOST_CHECK(outerRan);
  BOOST_CHECK(innerRan);
  BOOST_CHECK(!user->isOnIoThread());
}

BOOST_AUTO_TEST_CASE(CoreIoRejectsBlockingResultButAllowsPollAndCancel)
{
  auto client = NativeClientTestAccess::create(port(), user, adapters);
  auto handle = request(*client);
  bool checked = false;
  user->postToIo([&] {
    checked = true;
    BOOST_CHECK_EXCEPTION(handle.result(std::chrono::milliseconds(1)), NativeDiError,
                          [&](const NativeDiError& e) {
                            return e.code() == "CORE_IO_WAIT_FORBIDDEN" &&
                              e.requestId() == handle.requestId();
                          });
    BOOST_CHECK(handle.status() == NativeRequestStatus::Pending);
    BOOST_CHECK_EXCEPTION(handle.result(std::chrono::milliseconds(0)), NativeDiError,
                          [](const NativeDiError& e) { return e.code() == "LOCAL_WAIT_TIMEOUT"; });
    handle.cancel();
    BOOST_CHECK_EXCEPTION(handle.result(std::chrono::milliseconds(0)), NativeDiError,
                          [](const NativeDiError& e) { return e.code() == "CANCELLED"; });
  });
  face.getIoContext().restart();
  face.getIoContext().poll();
  BOOST_CHECK(checked);
  BOOST_CHECK(handle.status() == NativeRequestStatus::Cancelled);
}

BOOST_AUTO_TEST_CASE(Spec184TurnPublicationRace)
{
  NativeConversationConfig config;
  config.authenticationKeys = {std::vector<std::uint8_t>(32, 0x5a)};
  config.requesterIdentity = "/client-test/user";
  config.serviceName = "/client-test/conversation";
  config.securityDomainDigest = nativePlanningDigest("spec184-security");
  config.nowMs = [] { return std::uint64_t{2'000'000'000'001ULL}; };
  NativeConversationCoordinator owner(config);

  const auto makeContinuation = [&] (const std::string& id, bool mapped) {
    NativeConversationContinuation continuation;
    continuation.conversationId = id;
    continuation.serviceName = config.serviceName;
    continuation.requestContractDigest = nativePlanningDigest("spec184-request");
    continuation.retentionDeadlineMs = 2'000'000'060'000ULL;
    continuation.generationId = std::string(32, '1');
    continuation.canonicalTokenIds = {1, 2};
    if (mapped) {
      continuation.planRoleMapDigest = nativePlanningDigest(
        nativeCanonicalJson(NativeJson::array({NativeJson::array({"/role/A", "/provider/A"})})));
      continuation.expectedRoles = {"/role/A"};
    }
    return continuation;
  };
  const NativeDiError cancelled("CANCELLED", "conversation", "test", "cancel");

  // The planner-side publication and terminal cleanup contend on one ticket.
  // Whichever operation wins, the other must observe the same ticket as stale;
  // no half-bound turn may remain available for token acceptance.
  const auto initial = owner.beginTurn(makeContinuation(
    "spec184-initial-race", false), "/request/spec184-initial");
  std::promise<void> releaseInitial;
  auto initialGate = releaseInitial.get_future().share();
  std::atomic<bool> initialBound{false};
  std::atomic<bool> initialBindFailed{false};
  auto initialBinder = std::async(std::launch::async, [&] {
    initialGate.wait();
    try {
      (void) owner.bindInitialPlanRoleMap(initial,
        {{"/role/A", "/provider/A"}});
      initialBound.store(true);
    }
    catch (const std::exception&) {
      initialBindFailed.store(true);
    }
  });
  auto initialAborter = std::async(std::launch::async, [&] {
    initialGate.wait();
    owner.abortTurn(initial, cancelled);
  });
  releaseInitial.set_value();
  initialBinder.get();
  initialAborter.get();
  BOOST_CHECK_NO_THROW(owner.abortTurn(initial, cancelled));
  BOOST_CHECK_THROW(owner.acceptTokenPrefix(initial, {3}), std::runtime_error);

  const auto replacementParent = owner.beginTurn(makeContinuation(
    "spec184-replacement-race", true), "/request/spec184-replacement");
  const auto replacement = owner.replaceAttempt(
    replacementParent, "/request/spec184-replacement/attempt-2");
  std::promise<void> releaseReplacement;
  auto replacementGate = releaseReplacement.get_future().share();
  std::atomic<bool> replacementBound{false};
  std::atomic<bool> replacementBindFailed{false};
  auto replacementBinder = std::async(std::launch::async, [&] {
    replacementGate.wait();
    try {
      (void) owner.bindAttemptPlanRoleMap(replacement,
        {{"/role/A", "/provider/replacement"}});
      replacementBound.store(true);
    }
    catch (const std::exception&) {
      replacementBindFailed.store(true);
    }
  });
  auto replacementAborter = std::async(std::launch::async, [&] {
    replacementGate.wait();
    owner.abortTurn(replacement, cancelled);
  });
  releaseReplacement.set_value();
  replacementBinder.get();
  replacementAborter.get();
  BOOST_CHECK_NO_THROW(owner.abortTurn(replacement, cancelled));
  BOOST_CHECK_THROW(owner.acceptTokenPrefix(replacement, {4}), std::runtime_error);
  BOOST_CHECK(initialBound.load() || initialBindFailed.load());
  BOOST_CHECK(replacementBound.load() || replacementBindFailed.load());
}

BOOST_AUTO_TEST_CASE(AutomaticRequestRejectsLegacyAssignmentBeforeBackendActions)
{
  using namespace ndn_service_framework;
  using namespace ndn_service_framework::test;
  const auto providerCert = makeRsaIdentity(keyChain, ndn::Name("/client-test/provider"));
  const auto authorityCert = makeRsaIdentity(keyChain, ndn::Name("/client-test/provider-aa"));
  IsolatedTestTrust providerTrust{providerCert, authorityCert};
  LocalServiceProvider provider(face, ndn::Name("/client-test"), providerCert,
                                authorityCert, providerTrust.schemaPath());
  std::size_t runnerCalls = 0;
  std::size_t preparationCalls = 0;
  std::size_t protectedCalls = 0;
  class CountingFactory final : public NativeModelRunnerFactory
  {
  public:
    explicit CountingFactory(std::size_t& calls) : m_calls(calls) {}
    std::shared_ptr<NativeModelRunner>
    create(const NativeModelRunnerSpec&) const override
    {
      ++m_calls;
      throw std::logic_error("unexpected backend creation");
    }
  private:
    std::size_t& m_calls;
  };
  NativeProviderHandlerConfig config;
  config.executionPolicy = "DATA_DRIVEN_V2";
  config.plan.executionPolicy = config.executionPolicy;
  config.localProviderName = providerCert.getIdentity().toUri();
  config.providerBootId = "automatic-assignment-guard";
  config.runnerFactory = std::make_shared<CountingFactory>(runnerCalls);
  config.runnerPreparationFactory = [&] (auto&, const auto&, const auto&) {
    ++preparationCalls;
    throw std::logic_error("unexpected role preparation");
    return NativeModelRunnerSpec{};
  };
  config.protectedRuntimeFactory = [&] (auto&, const auto&, const auto&, const auto&)
      -> std::shared_ptr<ProtectedRuntime> {
    ++protectedCalls;
    throw std::logic_error("unexpected protected runtime");
  };
  std::string failure;
  config.nativeFailureObserver =
    std::make_shared<NativeProviderHandlerConfig::NativeFailureObserver>(
      [&] (const auto&, const std::string& reason) { failure = reason; });
  // All callback inputs and the real Core provider outlive this synchronous handler/runtime.
  auto runtime = makeNativeProviderCollaborationRuntime(std::move(config));
  NativeAutomaticShapeSeed seed{nativePlanningDigest("contract"), nativePlanningDigest("binding"),
    nativePlanningDigest("budget"), nativePlanningDigest("envelope"), 32, 0, {{"graph/X", {2, 2}}}};
  const std::vector<std::string> assignments{"", "role=Backbone;", "{}"};
  for (std::size_t index = 0; index < assignments.size(); ++index) {
    const std::string requestId = "/client-test/automatic-guard/" + std::to_string(index);
    const auto wire = nativeCanonicalJson(NativeJson{
      {"schema", "ndnsf-di-request-envelope-v3"}, {"schema_version", 3},
      {"request_id", requestId}, {"attempt", 1},
      {"task", {{"adapter", "automatic-onnx"}, {"generation_mode", "TOKEN_DIAGNOSTIC"}}},
      {"automatic_shape_seed", nativeAutomaticShapeSeedToJson(seed)}});
    BOOST_REQUIRE(parseNativeRequestEnvelope(wire).has_value());
    BOOST_REQUIRE(!ndnsf::di::detail::requiresSelectionGenerationOptions(wire, false));
    RequestMessage request;
    ndn::Buffer payload(wire.begin(), wire.end());
    request.setPayload(payload, payload.size());
    ServiceProvider::CollaborationAssignment assignment;
    assignment.role = "/Backbone";
    assignment.service = ndn::Name("/di/infer");
    assignment.assignmentPayload = ndn::Buffer(assignments[index].begin(), assignments[index].end());
    assignment.workDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    assignment.workCurrent = [] { return true; };
    ServiceProvider::CollaborationContext context(provider, ndn::Name("/client-test/user"),
      ndn::Name(requestId), request, std::move(assignment));
    failure.clear();
    runtime.handler(context, request);
    BOOST_CHECK_EQUAL(failure, "automatic Selection differs from its original request");
    BOOST_CHECK_EQUAL(runnerCalls, 0U);
    BOOST_CHECK_EQUAL(preparationCalls, 0U);
    BOOST_CHECK_EQUAL(protectedCalls, 0U);
  }
}

BOOST_AUTO_TEST_CASE(HandleRetainsCoreOwnerAfterClientClose)
{
  auto client = NativeClientTestAccess::create(port(), user, adapters);
  auto handle = request(*client);
  std::weak_ptr<ndn_service_framework::ServiceUser> weakUser = user;
  client.reset();
  user.reset();
  BOOST_CHECK(!weakUser.expired());
  BOOST_CHECK_EXCEPTION(handle.result(std::chrono::milliseconds(1)), NativeDiError,
                        [](const NativeDiError& e) { return e.code() == "CANCELLED"; });
  work.clear();
  handle = NativeInferenceHandle{};
  BOOST_CHECK(weakUser.expired());
}

BOOST_AUTO_TEST_SUITE_END()
