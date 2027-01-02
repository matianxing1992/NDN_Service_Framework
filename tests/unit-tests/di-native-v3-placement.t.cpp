#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/generation-step-shape.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/placement-probe-budget.hpp"
#include "tests/fixtures/test-resource-paths.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeV3Placement.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeJointSplitPlacementCoordinator.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderOfferV3.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ExecutionLeaseService.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-gguf-folder.hpp"
#include "ndn-service-framework/NetworkProbeRate.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestPlanner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/model-object-keys.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeConversationCoordinator.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeConversationWire.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestEnvelope.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderOfferV4.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanProjectionBuilder.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeSelectionJsonValues.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-step-template-json.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/placement-probe-refresh.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativePlacementObservationExpired.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeTensorTransportDeclaration.hpp"
#include "tests/fixtures/spec182/native-model-fixture.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/request-work-statistics.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-source-transform.hpp"
#include "tests/fixtures/spec182/native-sealing-fixture.hpp"
#include "ndn-service-framework/ServiceUser.hpp"
#include <ndn-cxx/security/signing-helpers.hpp>
#include <boost/test/unit_test.hpp>
#include <boost/property_tree/exceptions.hpp>
#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <cstdlib>
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeAuthenticatedGrantClient.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeGrantVerifier.hpp"
#include <openssl/evp.h>
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeGroupKeyAdmission.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeGroupProjectionBuilder.hpp"
#include "ndn-service-framework/HybridMessageCrypto.hpp"
#include "ndn-service-framework/ProducerDataNaming.hpp"
#include <ndn-cxx/security/key-params.hpp>
#include <ndn-svs/security-options.hpp>
#include <ndn-svs/svspubsub.hpp>
#include "tests/unit-tests/generic-dynamic-api-fixture.hpp"
#include "tests/integration-tests/isolated-test-trust.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCatalogModelAdapter.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/native-qwen-tensor-split.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProtectedProvider.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderHandler.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/NativeOnnxAssemblyWorker.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NdnsfCollaborationDependencyIo.hpp"
#include "tests/integration-tests/fixture-controller-status.hpp"
#include "tests/integration-tests/ndnsf-integration-fixture.hpp"
#include "tests/fixtures/service-provider-test-access.hpp"
#include <thread>
#include <atomic>
#include <future>
#include <sstream>
#include <set>
#include <limits>
#include <locale>
#include <numeric>
#include <cfenv>
#include <cstring>

namespace {
using namespace ndnsf::di;
NativeJson oracle()
{
  std::ifstream file(ndnsf::test::testFixturePath("spec182/placement-v3-oracle.json").string());
  if (!file) throw std::runtime_error("missing V3 placement oracle");
  return NativeJson::parse(file);
}
std::string resignOfferAcceptingRole(const std::string& wire, const std::string& addedRole);

std::string uriProfileFixturePolicy(const NativeJson& fixture)
{
  auto policy = fixture.at("policy");
  for (auto& entry : policy.at("entries")) {
    for (const auto* field : {"provider", "service", "keyLocatorPrefix", "certificateName"})
      entry[field] = ndn::Name(entry.at(field).get<std::string>()).toUri();
  }
  return policy.dump();
}

struct Input
{
  NativeOfferBindingContext context;
  std::vector<NativeSelectionRoleV3> roles;
  std::vector<NativeAdmittedOfferV3> offers;
  std::vector<ndn_service_framework::AckSelectionCandidate> acks;
  std::string ackDigest;
  NativeInspectedModel inspected;
  NativeSplitCandidate split;
  Input(const NativeJson& f, const NativeJson& sample, bool useUriProfile = false)
  {
    context = {"request", 1, "/service", f.at("model_digest"), f.at("graph_digest"), 900};
    if (useUriProfile) {
      context.requestId = ndn::Name(context.requestId).toUri();
      context.serviceName = ndn::Name(context.serviceName).toUri();
    }
    context.deadlineMs = sample.value<std::uint64_t>("deadline_ms", 900);
    ackDigest = f.at("ack_digest");
    const auto& r = f.at("role");
    NativePlanSealingInputs inputs;
    inputs.artifacts.artifactDigestByRole = {{r.at("role"), r.at("artifact_digest")}};
    inputs.artifacts.manifestDigest = r.at("model_manifest_digest");
    inputs.artifacts.recipeDigest = r.at("recipe_digest");
    inputs.artifacts.graphDigest = r.at("graph_digest");
    inputs.artifacts.canonicalGraphDigest = sample.value<std::string>(
      "canonical_graph_digest", r.at("graph_digest").get<std::string>());
    inputs.protectionEpoch = r.at("protection_epoch");
    fixture::assemblies(inputs);
    for (const auto& rank : sample.at("ranks")) {
      auto role = inputs.assemblyByRole.begin()->second;
      role.rank = rank.get<std::uint64_t>();
      if (role.rank != 0) role.artifactDigest = nativePlanningDigest("rank-artifact-" + std::to_string(role.rank));
      role.backend = "onnxruntime";
      role.requiredDeviceMemoryMb = 1024;
      roles.push_back(role);
    }
    NativeModelDescriptor descriptor{"QwenFixture", f.at("source_content_digest"), nativePlanningDigest("semantics"),
      context.graphDigest, "onnx", "fp32", roles.front().adapterId, roles.front().adapterVersion};
    descriptor = fixture::completeModel(descriptor);
    NativeGraphSnapshot graph;
    graph.graphDigest = context.graphDigest; graph.nodes = {{"node", "Identity", 0}};
    graph.topologicalOrder = {"node"};
    inspected = {descriptor, graph, "/catalog/model", nativePlanningDigest("source"),
      r.at("model_manifest_digest"), inputs.artifacts.canonicalGraphDigest};
    split.model = descriptor; split.graphDigest = context.graphDigest;
    split.splitter = {"fixture", "1", nativePlanningDigest("split")};
    split.source = "PRE_SPLIT";
    split.nodeRoles = {{"node", roles.front().role}};
    for (const auto& role : roles) {
      if (!split.tensorDegreesByRole.count(role.role)) split.executionPlan.roles.push_back(role.role);
      ++split.tensorDegreesByRole[role.role];
      split.fragmentsByRole[role.role] = nativePlanningDigest("fragment");
      split.artifactsByRole[role.role].push_back(role.artifactDigest);
      split.rankArtifactDigestsByRole[role.role].push_back(role.artifactDigest);
      split.requirementsByRole[role.role] = {{"onnxruntime"}, 1, 0, 0, 0, 0, 1.0};
    }
    if (roles.size() > 1) {
      NativeHybridPlan hybrid;
      hybrid.stages = 1; hybrid.tensorDegrees = {std::uint64_t(roles.size())};
      for (std::size_t rank = 0; rank < roles.size(); ++rank) hybrid.rankLabels.push_back("S0R" + std::to_string(rank));
      split.hybridPlan = std::move(hybrid);
    }
    split.candidateDigest = split.computedDigest();
    NativeRequestPreparation preparation(std::make_shared<NativeAdapterRegistry>(), {}, {},
      [&](const NativeInspectedModel&, const NativeSplitCandidate&, const NativeRequestControl&) { return roles; });
    NativeRequestControl control{"request", 1, std::chrono::steady_clock::now() + std::chrono::seconds(10), {}};
    roles = preparation.prepareRoles(inspected, split, control);
    NativeOfferAdmission admission(useUriProfile ? uriProfileFixturePolicy(f) : f.at("policy").dump(),
      {{f.at("key_id").get<std::string>(), f.at("public_pem").get<std::string>()}}, f.at("candidate"));
    for (const auto& item : sample.at("offers")) {
      auto wire = item.get<std::string>();
      if (useUriProfile) {
        auto value = nativeParseJson(wire);
        value["provider"] = ndn::Name(value.at("provider").get<std::string>()).toUri();
        value["service"] = context.serviceName;
        value["request_id"] = context.requestId;
        value["topology"]["provider"] = value.at("provider");
        wire = resignOfferAcceptingRole(nativeCanonicalJson(value),
          value.at("accepted_roles").front().get<std::string>());
      }
      const auto offer = decodeNativeProviderOfferV3(wire);
      ndn_service_framework::AckSelectionCandidate ack;
      ack.providerName = ndn::Name(offer.provider);
      ack.serviceName = ndn::Name(offer.service);
      ack.requestId = ndn::Name(offer.requestId);
      ack.ack.setStatus(offer.status);
      ndn::Buffer payload(wire.begin(), wire.end());
      ack.ack.setPayload(payload, payload.size());
      // Fixture of Core evidence only; no claim of real NFD authentication.
      ack.authenticationEvidence = {offer.provider, offer.provider + "/KEY/fixture/issuer/v=1",
                                    "sha256:" + std::string(64, '1'), true};
      offers.push_back(admission.verify(ack, context, 200));
      acks.push_back(ack);
    }
  }
};

void makeStepCapabilityCandidate(Input& input)
{
  if (input.roles.size() != 1)
    throw std::invalid_argument("capability fixture needs one ordinary unit");
  const auto& role = input.roles.front();
  auto& execution = input.split.executionPlan;
  execution.stepPlanVersion = NATIVE_STEP_PLAN_VERSION_V2;
  execution.tensorDegree = 1;
  execution.stageLayout = {{"capability-stage", nativePlanningDigest("capability-region"),
                            {role.role}}};
  const auto layout = nativePlanningDigest("capability-value-layout");
  NativeExecutionStepSpec call;
  call.stepId = "capability-call";
  call.unitId = role.role;
  call.operation = "CALL_SUBGRAPH";
  call.artifactEntry = "capability-entry";
  for (const auto& tensor : role.expectedInputs) {
    NativeStepSlotSpec inputSlot;
    inputSlot.slotId = tensor.name;
    inputSlot.dtype = tensor.dtype;
    inputSlot.shape = tensor.shape;
    inputSlot.layoutDigest = layout;
    inputSlot.source = "EPOCH_INPUT";
    call.inputSlots.push_back(std::move(inputSlot));
  }
  call.outputSlots = {{"left", "float32", {std::int64_t{1}}, layout, "LOCAL_STEP", {}, {}},
                      {"right", "float32", {std::int64_t{1}}, layout, "LOCAL_STEP", {}, {}}};
  NativeExecutionStepSpec sum;
  sum.stepId = "capability-sum";
  sum.unitId = role.role;
  sum.operation = "SUM";
  sum.inputSlots = {{"lhs", "float32", {std::int64_t{1}}, layout, "LOCAL_STEP",
                     call.stepId, "left"},
                    {"rhs", "float32", {std::int64_t{1}}, layout, "LOCAL_STEP",
                     call.stepId, "right"}};
  sum.outputSlots = {{"merged", "float32", {std::int64_t{1}}, layout, "LOCAL_STEP", {}, {}}};
  execution.steps = {std::move(call), std::move(sum)};
  input.split.candidateDigest = input.split.computedDigest();
  input.split.validate(input.inspected.graph);
}

void makeInterRoleProbeInput(Input& input)
{
  auto roles = std::vector<NativeSelectionRoleV3>{input.roles[0], input.roles[1]};
  const auto roleA = roles[0].selectedRole;
  const auto roleB = roleA + "/successor";
  roles[0].role = roles[0].selectedRole = roleA;
  roles[1].role = roles[1].selectedRole = roleB;
  roles[0].rank = 0;
  roles[1].rank = 0;
  roles[0].nodeIndices = {0};
  roles[1].nodeIndices = {1};

  NativeGraphSnapshot graph;
  graph.graphDigest = input.inspected.graph.graphDigest;
  graph.nodes = {{"node-0", "Identity", 0}, {"node-1", "Identity", 1}};
  graph.topologicalOrder = {"node-0", "node-1"};
  graph.edges = {{"activation-tensor", "node-0", {"node-1"},
    NativeTensorContract{"activation-tensor", "float32", {std::int64_t{1}},
                         std::uint64_t{1024}}}};
  graph.legalCutEdges = {"activation-tensor"};
  input.inspected.graph = graph;
  input.roles = roles;

  auto& candidate = input.split;
  candidate.model = input.inspected.descriptor;
  candidate.graphDigest = graph.graphDigest;
  candidate.executionPlan.roles = {roleA, roleB};
  candidate.executionPlan.dependencies.clear();
  candidate.executionPlan.dependencies.emplace_back(
    std::vector<std::string>{roleA}, std::vector<std::string>{roleB},
    "spec196-test", "/spec196/test", "activation", 1, 1024,
    std::vector<std::string>{"activation-tensor"});
  candidate.nodeRoles = {{"node-0", roleA}, {"node-1", roleB}};
  candidate.fragmentsByRole.clear();
  candidate.artifactsByRole.clear();
  candidate.requirementsByRole.clear();
  candidate.crossPartitionTensors = {"activation-tensor"};
  candidate.tensorDegreesByRole.clear();
  candidate.rankArtifactDigestsByRole.clear();
  candidate.hybridPlan.reset();
  candidate.inputIngressRole = roleA;
  candidate.resultEgressRole = roleB;
  for (const auto& role : roles) {
    candidate.fragmentsByRole[role.selectedRole] =
      nativePlanningDigest("spec196-fragment-" + role.selectedRole);
    candidate.artifactsByRole[role.selectedRole] = {role.artifactDigest};
    candidate.requirementsByRole[role.selectedRole] =
      {{"onnxruntime"}, 1, 0, 0, 0, 0, 1.0};
    candidate.tensorDegreesByRole[role.selectedRole] = 1;
    candidate.rankArtifactDigestsByRole[role.selectedRole] = {role.artifactDigest};
  }
  candidate.candidateDigest = candidate.computedDigest();
}

std::string
signOfferDigest(const std::string& digest)
{
  std::array<unsigned char, 32> seed{};
  for (std::size_t i = 0; i < seed.size(); ++i)
    seed[i] = static_cast<unsigned char>(i);
  std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> signingKey(
    EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr, seed.data(), seed.size()),
    EVP_PKEY_free);
  std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> signing(
    EVP_MD_CTX_new(), EVP_MD_CTX_free);
  std::array<unsigned char, 64> signature{};
  std::size_t signatureLength = signature.size();
  std::array<unsigned char, 89> encoded{};
  if (!signingKey || !signing ||
      EVP_DigestSignInit(signing.get(), nullptr, nullptr, nullptr, signingKey.get()) != 1 ||
      EVP_DigestSign(signing.get(), signature.data(), &signatureLength,
        reinterpret_cast<const unsigned char*>(digest.data()), digest.size()) != 1 ||
      signatureLength != signature.size() ||
      EVP_EncodeBlock(encoded.data(), signature.data(), static_cast<int>(signatureLength)) != 88)
    throw std::runtime_error("could not sign modified V3 placement fixture");
  return std::string(reinterpret_cast<const char*>(encoded.data()), 88);
}

std::string signOffer(NativeJson offer)
{
  offer["signature"] = "pending";
  const auto digest = decodeNativeProviderOfferV3(nativeCanonicalJson(offer)).offerDigest;
  offer["signature"] = signOfferDigest(digest);
  return nativeCanonicalJson(offer);
}

std::string resignOfferAcceptingRole(
  const std::string& wire, const std::string& addedRole)
{
  auto offer = nativeParseJson(wire);
  auto acceptedRoles = offer.at("accepted_roles").get<std::vector<std::string>>();
  if (std::find(acceptedRoles.begin(), acceptedRoles.end(), addedRole) == acceptedRoles.end())
    acceptedRoles.push_back(addedRole);
  offer["accepted_roles"] = std::move(acceptedRoles);
  return signOffer(std::move(offer));
}

NativeJson makeV4PlacementSnapshot(
  Input& input, const std::vector<NativeSelectionRoleV3>& roles,
  NativeJson estimatedBytes, const bool includeDataFetch)
{
  constexpr std::uint64_t capturedAtMs = 190;
  constexpr std::uint64_t payloadBytes = 1'000'000;
  const auto expiresAtMs = input.context.deadlineMs;
  input.context.requesterIdentity = "/requester";

  NativeJson providerOffers = NativeJson::array();
  NativeJson requesterSamples = NativeJson::array();
  NativeJson providerRoster = NativeJson::array();
  for (const auto& admitted : input.offers) {
    const auto& offer = admitted.observation();
    NativeJson residency = NativeJson::array();
    auto devices = offer.devices;
    if (devices.empty() && std::any_of(offer.backends.begin(), offer.backends.end(),
        [] (const auto& backend) {
          return backend.size() >= 4 &&
            backend.compare(backend.size() - 4, 4, "-cpu") == 0;
        }))
      devices.push_back("cpu");
    for (const auto& role : roles) {
      for (const auto& device : devices) {
        if (!role.deviceSet.empty() &&
            std::find(role.deviceSet.begin(), role.deviceSet.end(), device) == role.deviceSet.end())
          continue;
        auto backend = role.backend;
        const auto suffix = device == "cpu" ? "-cpu" : "-cuda";
        if (std::find(offer.backends.begin(), offer.backends.end(), backend + suffix) !=
            offer.backends.end())
          backend += suffix;
        NativeJson deviceSet = device == "cpu" ? NativeJson::array() :
          NativeJson::array({device});
        residency.push_back(NativeJson{
          {"artifact_digest", role.artifactDigest}, {"role", role.role},
          {"rank", role.rank}, {"model_manifest_digest", role.modelManifestDigest},
          {"graph_digest", role.graphDigest}, {"backend", backend},
          {"device_set", std::move(deviceSet)}, {"protection_epoch", role.protectionEpoch},
          {"state", "EXACT_LOADED"}, {"process_epoch", offer.bootEpoch},
          {"captured_at_ms", capturedAtMs}, {"expires_at_ms", expiresAtMs},
          {"runtime_generation", "fixture-runtime"},
          {"missing_verified_bytes", std::uint64_t{0}},
          {"estimated_assembly_ms", nullptr}, {"estimated_load_ms", nullptr}});
      }
    }
    providerOffers.push_back(NativeJson{
      {"provider", offer.provider}, {"boot_epoch", offer.bootEpoch},
      {"captured_at_ms", capturedAtMs}, {"expires_at_ms", expiresAtMs},
      {"offer_digest", offer.offerDigest}, {"signer_identity", offer.provider},
      {"signer_key_locator", offer.provider + "/KEY/fixture/issuer/v=1"},
      {"ack_wire_digest", "sha256:" + std::string(64, '1')},
      {"values", NativeJson{{"capacity_state", "OBSERVED"},
        {"capacity", NativeJson{{"worker_count", std::uint64_t{1}},
          {"active_worker_count", std::uint64_t{0}},
          {"ready_queue_depth", std::uint64_t{0}},
          {"ready_queue_capacity", std::uint64_t{0}},
          {"waiting_for_input_count", std::uint64_t{0}},
          {"dependency_wait_worker_count", std::uint64_t{0}},
          {"dependency_wait_queued_count", std::uint64_t{0}},
          {"dependency_wait_active_count", std::uint64_t{0}}, {"stopping", false}}},
        {"queue_depth", std::uint64_t{0}}, {"estimated_wait_ms", 0.0},
        {"residency_state", "OBSERVED"},
        {"residency", std::move(residency)}}}});
    providerRoster.push_back(offer.provider);
    const auto rttMs = offer.provider == "/provider/a" ? 10.0 : 3.0;
    requesterSamples.push_back(NativeJson{
      {"provider", offer.provider},
      {"sample", NativeJson{{"provider", offer.provider}, {"service", offer.service},
        {"kind", "ACK_RTT"}, {"rtt_ms", rttMs},
        {"observed_at_ms", capturedAtMs}, {"peer_boot_epoch", offer.bootEpoch}}}});
  }

  NativeJson preparedRoles = NativeJson::array();
  for (const auto& role : roles)
    preparedRoles.push_back(nativeAssemblyJson(role));
  NativeJson dependencies = NativeJson::array();
  if (roles.size() > 1) {
    const bool bytesKnown = !estimatedBytes.is_null();
    const auto roleKey = [] (const NativeSelectionRoleV3& role) {
      return role.role + "#" + std::to_string(role.rank);
    };
    dependencies.push_back(NativeJson{
      {"producer_role", roleKey(roles.front())},
      {"consumer_role", roleKey(roles.back())}, {"tensors", {"hidden"}},
      {"estimated_bytes", estimatedBytes},
      {"estimated_bytes_source", bytesKnown
        ? NativeJson("graph-tensor-contract") : NativeJson(nullptr)},
      {"expected_segments", std::uint64_t{1}}, {"operation_kind", "ACTIVATION"}});
  }
  NativeJson links = NativeJson::array();
  if (includeDataFetch) {
    const auto sourceDigest = nativePlanningDigest("fixture-v4-data-fetch");
    NativeJson row{
      {"src_peer", "/provider/a"}, {"dst_peer", "/provider/b"},
      {"kind", "DATA_FETCH"}, {"direction_semantics", "PAYLOAD_SOURCE_TO_RECEIVER"},
      {"observer_peer", "/provider/b"}, {"captured_at_ms", capturedAtMs},
      {"expires_at_ms", expiresAtMs}, {"sample_count", std::uint64_t{1}},
      {"payload_bytes", payloadBytes}, {"elapsed_ms", 1000.0},
      {"goodput_mbps", 8.0}, {"source_digest", sourceDigest}};
    // Keep the business download diagnostic alongside a separate dedicated
    // sample. Scoring must select the latter even with DATA_FETCH present.
    auto probe = row;
    probe["kind"] = "ACTIVE_PROBE_GOODPUT";
    probe["probe_complete"] = true;
    probe["probe_segments_sent"] = std::uint64_t{16};
    probe["probe_signature_valid"] = true;
    probe["probe_profile_digest"] = ndn_service_framework::NETWORK_PROBE_TRAIN_PROFILE_DIGEST;
    probe["probe_source_timing_validated"] = true;
    probe["probe_source_send_gaps_ms"] = NativeJson(std::vector<double>(14, 0.01));
    probe["probe_data_arrival_gaps_ms"] = NativeJson(std::vector<double>(15, 4.096));
    probe["probe_rate_status"] = "MEASURED_GOODPUT";
    probe["probe_rate_reason"] = "MEASURED_WARMED_PACKET_TRAIN";
    probe["probe_train_goodput_mbps"] = 8.0;
    probe["source_digest"] = nativePlanningDigest("fixture-v4-dedicated-train");
    links.push_back(NativeJson{{"src_peer", "/provider/a"},
      {"dst_peer", "/provider/b"}, {"row", std::move(probe)}});
    links.push_back(NativeJson{{"src_peer", "/provider/a"},
      {"dst_peer", "/provider/b"}, {"row", std::move(row)}});
  }

  return NativeJson{
    {"schema", "ndnsf-placement-observation-snapshot-v4"},
    {"request_id", input.context.requestId}, {"attempt", input.context.attempt},
    {"requester_identity", input.context.requesterIdentity},
    {"service", input.context.serviceName}, {"model_digest", input.context.modelDigest},
    {"graph_digest", input.context.graphDigest}, {"ack_closed_digest", input.ackDigest},
    {"provider_roster", std::move(providerRoster)},
    {"prepared_role_graph", NativeJson::array({NativeJson{
      {"candidate_digest", input.split.candidateDigest},
      {"graph_digest", input.split.graphDigest}, {"node_roles", input.split.nodeRoles},
      {"stage_order", input.split.executionPlan.roles}, {"roles", std::move(preparedRoles)},
      {"dependencies", std::move(dependencies)}}})},
    {"provider_offers", std::move(providerOffers)},
    {"requester_provider_samples", std::move(requesterSamples)},
    {"eligible_link_observations", std::move(links)},
    {"captured_at_ms", capturedAtMs}, {"expires_at_ms", expiresAtMs}};
}

NativePlacementPlanCore sealV4Proposal(
  const Input& input, const NativeRolePlacementProposalV3& proposal,
  std::shared_ptr<const NativeFixedPlacementCoreV1> previous = {})
{
  const auto& context = proposal.context;
  NativeExecutionPlan execution = input.split.executionPlan;
  execution.serviceName = context.serviceName;
  execution.modelName = input.inspected.descriptor.modelName;
  execution.roles.clear();
  NativePlanSealingInputs sealing;
  sealing.previousFixedCore = std::move(previous);
  sealing.requesterIdentity = context.requesterIdentity;
  sealing.protectionEpoch = input.roles.front().protectionEpoch;
  sealing.expiresAtMs = context.deadlineMs;
  sealing.placementObservationSnapshotDigest =
    context.placementObservationSnapshotDigest;
  auto& artifacts = sealing.artifacts;
  artifacts.requestId = context.requestId;
  artifacts.attempt = context.attempt;
  artifacts.modelDigest = input.inspected.descriptor.contentDigest;
  artifacts.graphDigest = context.graphDigest;
  artifacts.canonicalGraphDigest = input.inspected.canonicalGraphDigest;
  artifacts.manifestDigest = input.inspected.modelManifestDigest;
  artifacts.recipeDigest = input.roles.front().recipeDigest;
  for (const auto& role : proposal.roles) {
    execution.roles.push_back(role.selectedRole);
    artifacts.sourceByRole[role.selectedRole] = "/catalog/source";
    artifacts.artifactDigestByRole[role.selectedRole] = role.artifactDigest;
  }
  for (std::size_t i = 0; i < input.roles.size(); ++i)
    sealing.assemblyByRole.emplace(std::to_string(i), input.roles[i]);
  return NativePlanSealer::sealCore(input.inspected, input.split, proposal,
    execution, input.offers, input.ackDigest, sealing);
}

std::map<std::string, ndn::security::Certificate> groupCertificates(Input& input, ndn::security::KeyChain& keyChain)
{
  std::map<std::string, ndn::security::Certificate> certificates;
  for (auto& ack : input.acks) {
    const auto payload = ack.ack.getPayload();
    const auto offer = decodeNativeProviderOfferV3(std::string(payload.begin(), payload.end()));
    const auto cert = keyChain.createIdentity(ndn::Name(offer.provider), ndn::RsaKeyParams(2048))
      .getDefaultKey().getDefaultCertificate();
    certificates.emplace(offer.provider, cert);
    const auto bytes = cert.getPublicKey();
    ndn_service_framework::SelectionInputKeyOffer value;
    value.setField("schemaVersion", "1"); value.setField("recipient", offer.provider);
    value.setField("recipientCertName", cert.getName().toUri());
    value.setField("recipientPublicKey", ndn_service_framework::selectionGatedHex(bytes));
    value.setField("recipientCertDigest", nativePlanningDigest(std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size())));
    value.setField("providerBootEpoch", offer.provider + ":" + offer.bootEpoch);
    value.setField("ndnsfDataV1EndpointPrefix", offer.provider);
    ack.ack.setSelectionInputKeyOffer(value);
  }
  return certificates;
}
NativeSealedPlan projectionPlan(const NativePlacementPlanCore& core)
{
  // Grant metadata fixture only; this test does not claim grant issuance or
  // Provider cryptographic acceptance. The builder owns no grant authority.
  std::vector<NativeGrantBinding> grants;
  for (const auto& item : core.assignment.providerByRole)
    grants.push_back({item.second, item.first, "/grant/" + item.first,
      nativePlanningDigest("grant-" + item.first), item.second, "{}", core.expiresAtMs});
  return NativePlanSealer::finalizeSecurity(core, grants, {nativePlanningDigest("projection-policy"), true});
}

void recordProjectionOracle(const std::map<std::string, NativeRoleProjectionInputs>& values)
{
  // Optional raw evidence consumed by the independent offline SDK decoder.
  const auto* path = std::getenv("NDNSF_PROJECTION_ORACLE_OUTPUT");
  if (!path) return;
  std::ofstream file(path, std::ios::app);
  if (!file) throw std::runtime_error("cannot write projection oracle evidence");
  for (const auto& item : values) file << nativeCanonicalJson(nativeDataflowJson(item.second.dataflow)) << '\n';
}

// A native policy implements only the authenticated V3 contract. It does not
// need a legacy planning view or a Python trampoline to be injected.
class PreferProvider final : public CooperativePlacementStrategy
{
public:
  explicit PreferProvider(std::string provider) : m_provider(std::move(provider)) {}
  NativeStrategyIdentity identity() const override
  { return {"prefer-provider-fixture", "1", nativePlanningDigest(m_provider)}; }
  NativeRolePlacementProposalV3 proposeRoles(
    const NativeOfferBindingContext& context, const std::string& ackClosedDigest,
    const std::vector<NativeSelectionRoleV3>& roles,
    const std::vector<NativeAdmittedOfferV3>& offers, std::uint64_t nowMs,
    const ExtensionControl& control) const override
  {
    auto preferred = offers;
    preferred.erase(std::remove_if(preferred.begin(), preferred.end(), [&](const auto& offer) {
      return offer.observation().provider != m_provider;
    }), preferred.end());
    return NativePreSplitFirstPlacement(identity()).proposeRoles(
      context, ackClosedDigest, roles, preferred, nowMs, control);
  }
private:
  const std::string m_provider;
};
}
BOOST_AUTO_TEST_SUITE(Spec182V3Placement)

BOOST_AUTO_TEST_CASE(SelectionPreparedRolesRequireAnAdmittedProvisioningCapability)
{
  const auto fixture = oracle();
  const auto sample = std::find_if(fixture.at("seal_cases").begin(),
    fixture.at("seal_cases").end(), [] (const auto& row) { return row.at("name") == "cpu"; });
  BOOST_REQUIRE(sample != fixture.at("seal_cases").end());
  Input input(fixture, *sample);
  BOOST_REQUIRE(!input.offers.empty());
  BOOST_REQUIRE_EQUAL(input.roles.size(), 1);
  const auto& original = input.offers.front().observation();
  auto config = NativeProviderOfferV3Config{};
  config.provider = original.provider;
  config.service = original.service;
  config.bootEpoch = original.bootEpoch;
  config.signerKeyId = original.signerKeyId;
  config.backends = {"onnxruntime-cpu"};
  config.onnxCpuThreads = 4;
  config.capabilities = {NATIVE_SELECTION_ROLE_PREPARATION_V1};
  config.signDigest = [] (const std::string&) { return "fixture-signature-pending"; };
  const auto request = nativeCanonicalJson(NativeJson{
    {"schema", "ndnsf-di-request-envelope-v2"}, {"placementProfile", "DI_PLACEMENT_V3"},
    {"request_id", input.context.requestId}, {"service", input.context.serviceName},
    {"attempt", input.context.attempt}, {"plan_deadline_ms", input.context.deadlineMs},
    {"model_identity_hash", input.context.modelDigest}, {"graphDigest", input.context.graphDigest}});
  const std::vector<std::uint8_t> payload(request.begin(), request.end());
  const auto issued = issueNativeProviderOfferV3(payload, config, 200);
  BOOST_REQUIRE(issued && issued->status);
  auto offer = nativeParseJson(issued->payload);
  BOOST_CHECK_EQUAL(decodeNativeProviderOfferV3(issued->payload).onnxCpuThreads, 4U);
  BOOST_CHECK(offer.at("accepted_roles").empty());
  NativeOfferAdmission admission(fixture.at("policy").dump(),
    {{fixture.at("key_id").get<std::string>(), fixture.at("public_pem").get<std::string>()}},
    fixture.at("candidate"));
  const auto admit = [&] (const std::string& wire) {
    auto ack = input.acks.front();
    ndn::Buffer bytes(wire.begin(), wire.end());
    ack.ack.setPayload(bytes, bytes.size());
    return admission.verify(ack, input.context, 200);
  };
  const std::vector<NativeAdmittedOfferV3> offers{admit(signOffer(offer))};
  const auto proposal = NativePreSplitFirstPlacement().proposeRoles(
    input.context, input.ackDigest, input.roles, offers, 200);
  BOOST_CHECK_EQUAL(proposal.providerByRole.at(input.roles.front().role), config.provider);
  BOOST_CHECK_NO_THROW(validateNativeRolePlacement(proposal, input.roles, offers, 200));
  auto recipientContext = input.context;
  recipientContext.requireTensorRecipient = true;
  BOOST_CHECK_THROW(NativePreSplitFirstPlacement().proposeRoles(
    recipientContext, input.ackDigest, input.roles, offers, 200), NativeNoFeasiblePlacement);
  auto incompatibleRoles = input.roles;
  incompatibleRoles.front().backend = "onnxruntime-cuda";
  BOOST_CHECK_THROW(NativePreSplitFirstPlacement().proposeRoles(
    input.context, input.ackDigest, incompatibleRoles, offers, 200), NativeNoFeasiblePlacement);

  offer["can_provision"] = false;
  BOOST_CHECK_THROW(decodeNativeProviderOfferV3(nativeCanonicalJson(offer)), std::invalid_argument);
  offer["can_provision"] = true;
  offer["accepted_roles"] = NativeJson::array({"another-role"});
  BOOST_CHECK_THROW(decodeNativeProviderOfferV3(nativeCanonicalJson(offer)), std::invalid_argument);
  offer.erase("capabilities");
  const auto legacyWire = signOffer(offer);
  const std::vector<NativeAdmittedOfferV3> legacy{admit(legacyWire)};
  BOOST_CHECK_THROW(NativePreSplitFirstPlacement().proposeRoles(
    input.context, input.ackDigest, input.roles, legacy, 200), NativeNoFeasiblePlacement);
  offer = nativeParseJson(legacyWire);
  offer["accepted_roles"] = NativeJson::array();
  offer["capabilities"] = NativeJson::array({NATIVE_SELECTION_ROLE_PREPARATION_V1});
  BOOST_CHECK_EXCEPTION(admit(nativeCanonicalJson(offer)), std::runtime_error,
    [] (const std::runtime_error& error) {
      return std::string(error.what()) == "DI_NATIVE_OFFER_REJECTED";
    });

  config.canProvision = false;
  BOOST_CHECK_THROW(issueNativeProviderOfferV3(payload, config, 200), std::invalid_argument);
  config.canProvision = true;
  config.capabilities.clear();
  BOOST_CHECK_THROW(issueNativeProviderOfferV3(payload, config, 200), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(ProductionGpuOfferFeedsAdmissionAndMemoryConstrainedPlacement)
{
  const auto fixture = oracle();
  const auto sample = std::find_if(fixture.at("seal_cases").begin(),
    fixture.at("seal_cases").end(), [] (const auto& row) { return row.at("name") == "cpu"; });
  BOOST_REQUIRE(sample != fixture.at("seal_cases").end());
  Input input(fixture, *sample);
  BOOST_REQUIRE(!input.offers.empty());
  const auto previous = input.offers.front().observation();
  NativeProviderOfferV3Config config;
  config.provider = previous.provider;
  config.service = previous.service;
  config.bootEpoch = previous.bootEpoch;
  config.signerKeyId = previous.signerKeyId;
  config.acceptedRoles = {input.roles.front().role};
  config.backends = {"onnxruntime-cuda"};
  config.devices = {"cuda:0"};
  config.capabilities = {NATIVE_RESIDENT_CONVERSATION_CUDA_V1};
  config.signDigest = [] (const std::string&) { return "fixture-signature-pending"; };
  const auto request = nativeCanonicalJson(NativeJson{
    {"schema", "ndnsf-di-request-envelope-v2"}, {"placementProfile", "DI_PLACEMENT_V3"},
    {"request_id", input.context.requestId}, {"service", input.context.serviceName},
    {"attempt", input.context.attempt}, {"plan_deadline_ms", input.context.deadlineMs},
    {"model_identity_hash", input.context.modelDigest}, {"graphDigest", input.context.graphDigest}});
  NativeOfferAdmission admission(fixture.at("policy").dump(),
    {{fixture.at("key_id").get<std::string>(), fixture.at("public_pem").get<std::string>()}},
    fixture.at("candidate"));
  const auto admit = [&] (const NativeProviderOfferV3Config& offerConfig) {
    const auto issued = issueNativeProviderOfferV3(
      std::vector<std::uint8_t>(request.begin(), request.end()), offerConfig, 200);
    BOOST_REQUIRE(issued && issued->status);
    // Use the fixture's Ed25519 admission key and controlled Core evidence.
    const auto wire = resignOfferAcceptingRole(issued->payload, input.roles.front().role);
    auto ack = input.acks.front();
    ndn::Buffer payload(wire.begin(), wire.end());
    ack.ack.setPayload(payload, payload.size());
    return admission.verify(ack, input.context, 200);
  };
  auto cpuConfig = config;
  cpuConfig.backends = {"onnxruntime-cpu"};
  cpuConfig.devices.clear();
  cpuConfig.capabilities.clear();
  const std::vector<NativeAdmittedOfferV3> cpuOffers{admit(cpuConfig)};
  const auto cpuPlacement = NativePreSplitFirstPlacement().proposeRoles(
    input.context, input.ackDigest, input.roles, cpuOffers, 200);
  BOOST_REQUIRE_EQUAL(cpuPlacement.roles.size(), 1);
  BOOST_CHECK_EQUAL(cpuPlacement.roles.front().backend, "onnxruntime-cpu");
  BOOST_CHECK(cpuPlacement.roles.front().deviceSet.empty());
  BOOST_CHECK_NO_THROW(validateNativeRolePlacement(cpuPlacement, input.roles, cpuOffers, 200));

  for (const auto freeMemory : {4096U, 512U}) {
    config.observeResources = [freeMemory] (
        std::uint64_t nowMs, const std::shared_ptr<NativeWorkStatistics>&) {
      NativeDeviceResourceObservationV3 row;
      row.device = "cuda:0";
      row.totalMemoryMb = 24576;
      row.freeMemoryMb = freeMemory;
      row.capturedAtMs = nowMs;
      return std::vector<NativeDeviceResourceObservationV3>{row};
    };
    const std::vector<NativeAdmittedOfferV3> offers{admit(config)};
    if (freeMemory == 4096) {
      const auto selected = NativePreSplitFirstPlacement().proposeRoles(
        input.context, input.ackDigest, input.roles, offers, 200);
      BOOST_REQUIRE_EQUAL(selected.roles.size(), 1);
      BOOST_CHECK_EQUAL(selected.roles.front().backend, "onnxruntime-cuda");
      BOOST_REQUIRE_EQUAL(selected.roles.front().deviceSet.size(), 1);
      BOOST_CHECK_EQUAL(selected.roles.front().deviceSet.front(), "cuda:0");
      BOOST_CHECK_EQUAL(selected.roles.front().artifactDigest,
                        cpuPlacement.roles.front().artifactDigest);
      BOOST_CHECK_EQUAL(selected.context.modelDigest, cpuPlacement.context.modelDigest);
      BOOST_CHECK_EQUAL(selected.context.graphDigest, cpuPlacement.context.graphDigest);
      BOOST_CHECK_NO_THROW(validateNativeRolePlacement(selected, input.roles, offers, 200));
    }
    else {
      BOOST_CHECK_THROW(NativePreSplitFirstPlacement().proposeRoles(
        input.context, input.ackDigest, input.roles, offers, 200), NativeNoFeasiblePlacement);
      const auto& role = input.roles.front();
      const NativeFixedProviderPlacement fixed(
        std::map<std::string, std::string>{{role.role, config.provider}});
      const ExtensionControl control{
        std::chrono::steady_clock::now() + std::chrono::seconds(5), [] { return false; }};
      BOOST_CHECK_THROW(fixed.proposeRoles(
        input.context, input.ackDigest, input.roles, offers, 200, control), NativeNoFeasiblePlacement);
      auto pinned = input.context;
      pinned.preferredProvidersByRole.emplace(role.role, config.provider);
      pinned.pinnedConversationDeviceBudget.emplace(role.role, std::make_pair("cuda:0", freeMemory));
      const auto proposal = fixed.proposeRoles(pinned, input.ackDigest, input.roles, offers, 200, control);
      BOOST_CHECK_EQUAL(proposal.roles.front().requiredDeviceMemoryMb, role.requiredDeviceMemoryMb);
      BOOST_CHECK_NO_THROW(validateNativeRolePlacement(proposal, input.roles, offers, 200));
      pinned.pinnedConversationDeviceBudget.at(role.role).second = freeMemory + 1;
      BOOST_CHECK_THROW(fixed.proposeRoles(
        pinned, input.ackDigest, input.roles, offers, 200, control), NativeNoFeasiblePlacement);
      pinned.pinnedConversationDeviceBudget.at(role.role).second = freeMemory;
      pinned.preferredProvidersByRole.at(role.role) = "/provider/other";
      BOOST_CHECK_THROW(fixed.proposeRoles(
        pinned, input.ackDigest, input.roles, offers, 200, control), NativeNoFeasiblePlacement);
    }
  }
}

BOOST_AUTO_TEST_CASE(GgufResidentCreditUsesExactSignedLoadedProof)
{
  const auto fixture = oracle();
  const auto sample = std::find_if(fixture.at("seal_cases").begin(),
    fixture.at("seal_cases").end(), [] (const auto& row) { return row.at("name") == "cpu"; });
  BOOST_REQUIRE(sample != fixture.at("seal_cases").end());
  Input input(fixture, *sample);
  BOOST_REQUIRE(!input.offers.empty());

  // Reuse the maintained V3 assembly fixture as a whole-range GGUF folder role.
  auto role = input.roles.front();
  role.backend = GGUF_FOLDER_CUDA_BACKEND;
  role.adapterId = GGUF_FOLDER_ADAPTER;
  role.adapterVersion = "1";
  role.backendAbi = GGUF_FOLDER_WHOLE_ABI;
  role.ggufMaterialIndexDigest = nativePlanningDigest("gguf-material-index");
  role.deviceSet.clear();
  role.nodeIndices.clear();
  role.canonicalInitializerDigest.clear();
  role.assemblerDescriptorDigest.clear();
  role.customOpDomains.clear();
  role.sourceTransformV1.clear();
  role.tensorShardV1.clear();
  role.automaticContractDigest.clear();
  role.artifactCoordinate.clear();
  role.mergeKind.clear();
  role.maxAssembledBytes = 0;
  role.maxNodes = 0;
  role.requiredDeviceMemoryMb = 9216;
  std::vector<NativeSelectionRoleV3> roles{role};
  const auto provider = input.offers.front().observation().provider;
  const auto bootEpoch = input.offers.front().observation().bootEpoch;
  const std::vector<std::string> capability{NATIVE_GGUF_RESIDENT_DEVICE_MEMORY_V1};

  const auto request = nativeCanonicalJson(NativeJson{
    {"schema", "ndnsf-di-request-envelope-v2"}, {"placementProfile", "DI_PLACEMENT_V3"},
    {"request_id", input.context.requestId}, {"service", input.context.serviceName},
    {"attempt", input.context.attempt}, {"plan_deadline_ms", input.context.deadlineMs},
    {"model_identity_hash", input.context.modelDigest}, {"graphDigest", input.context.graphDigest}});
  NativeOfferAdmission admission(fixture.at("policy").dump(),
    {{fixture.at("key_id").get<std::string>(), fixture.at("public_pem").get<std::string>()}},
    fixture.at("candidate"));

  const auto issueWire = [&](std::uint64_t freeMb,
                             const std::vector<std::string>& capabilities) {
    NativeProviderOfferV3Config config;
    config.provider = provider;
    config.service = input.context.serviceName;
    config.bootEpoch = bootEpoch;
    config.signerKeyId = fixture.at("key_id").get<std::string>();
    config.acceptedRoles = {role.role};
    config.backends = {role.backend};
    config.devices = {"cuda:0"};
    config.capabilities = capabilities;
    config.signDigest = [] (const std::string&) { return "fixture-signature-pending"; };
    config.observeResources = [freeMb] (std::uint64_t nowMs,
        const std::shared_ptr<NativeWorkStatistics>&) {
      NativeDeviceResourceObservationV3 row;
      row.device = "cuda:0";
      row.totalMemoryMb = 11264;
      row.freeMemoryMb = freeMb;
      row.capturedAtMs = nowMs;
      return std::vector<NativeDeviceResourceObservationV3>{row};
    };
    auto issued = issueNativeProviderOfferV3(
      std::vector<std::uint8_t>(request.begin(), request.end()), config, 200);
    if (!issued || !issued->status)
      throw std::runtime_error("fixture GGUF CUDA offer was rejected");
    return issued->payload;
  };

  const auto templateWire = issueWire(2622, capability);
  const auto base = decodeNativeProviderOfferV3(templateWire);
  BOOST_REQUIRE(base.residency.empty());
  const NativeJson proof{
    {"artifact_digest", role.artifactDigest}, {"role", role.role}, {"rank", role.rank},
    {"tier", "GPU"}, {"device_set", NativeJson::array({std::string{"cuda:0"}})},
    {"boot_epoch", base.bootEpoch}, {"process_epoch", base.bootEpoch},
    {"topology_digest", base.topologyDigest},
    {"captured_at_ms", base.capturedAtMs}, {"expires_at_ms", base.expiresAtMs},
    {"proof_digest", nativePlanningDigest("gguf-resident-proof")},
    {"residency_class", "LOADED_RUNTIME"},
    {"identity_digest", role.artifactDigest},
    {"assembly_spec_digest", role.recipeDigest},
    {"model_manifest_digest", role.modelManifestDigest},
    {"artifact_profile_digest", role.artifactProfileDigest},
    {"graph_digest", role.graphDigest},
    {"backend", GGUF_FOLDER_CUDA_BACKEND},
    {"protection_epoch", role.protectionEpoch},
    {"runtime_generation", std::uint64_t{1}},
    {"fencing_token", "fence-1"},
    {"missing_verified_bytes", std::uint64_t{0}},
    {"estimated_assembly_ms", 0.0}, {"estimated_load_ms", 0.0},
    {"resident_device_memory_mb", std::uint64_t{6743}}};

  const auto admit = [&](std::uint64_t freeMb, const NativeJson* residency,
                         const std::vector<std::string>& capabilities) {
    auto value = nativeParseJson(issueWire(freeMb, capabilities));
    if (residency != nullptr) value["residency"] = NativeJson::array({*residency});
    const auto wire = signOffer(std::move(value));
    auto ack = input.acks.front();
    ndn::Buffer payload(wire.begin(), wire.end());
    ack.ack.setPayload(payload, payload.size());
    return admission.verify(ack, input.context, 200);
  };

  const ExtensionControl control{
    std::chrono::steady_clock::now() + std::chrono::seconds(5), [] { return false; }};
  const auto ordinary = [&](const std::vector<NativeAdmittedOfferV3>& offers) {
    return NativePreSplitFirstPlacement().proposeRoles(
      input.context, input.ackDigest, roles, offers, 200);
  };
  const auto fixed = [&](const std::vector<NativeAdmittedOfferV3>& offers) {
    return NativeFixedProviderPlacement(
      std::map<std::string, std::string>{{role.role, provider}}).proposeRoles(
        input.context, input.ackDigest, roles, offers, 200, control);
  };
  const auto refusesDiscount = [&](const NativeJson& residency,
                                   const std::vector<std::string>& capabilities) {
    std::vector<NativeAdmittedOfferV3> offers;
    offers.push_back(admit(2622, &residency, capabilities));
    BOOST_CHECK_THROW(ordinary(offers), NativeNoFeasiblePlacement);
    BOOST_CHECK_THROW(fixed(offers), NativeNoFeasiblePlacement);
  };

  // Measured cold capacity alone cannot cover the 9216 MiB role estimate.
  std::vector<NativeAdmittedOfferV3> offers;
  offers.push_back(admit(2622, nullptr, capability));
  BOOST_CHECK_THROW(ordinary(offers), NativeNoFeasiblePlacement);
  BOOST_CHECK_THROW(fixed(offers), NativeNoFeasiblePlacement);

  // The exact signed 6743 MiB loaded proof leaves 2473 MiB incremental charge.
  offers.clear();
  offers.push_back(admit(2622, &proof, capability));
  BOOST_REQUIRE_EQUAL(offers.front().observation().residency.size(), 1u);
  BOOST_CHECK_EQUAL(
    offers.front().observation().residency.front().residentDeviceMemoryMb, 6743u);
  const auto proposal = ordinary(offers);
  BOOST_REQUIRE_EQUAL(proposal.roles.size(), 1u);
  BOOST_CHECK_EQUAL(proposal.roles.front().requiredDeviceMemoryMb, 9216u);
  BOOST_CHECK_EQUAL(proposal.roles.front().backend, GGUF_FOLDER_CUDA_BACKEND);
  BOOST_REQUIRE_EQUAL(proposal.roles.front().deviceSet.size(), 1u);
  BOOST_CHECK_EQUAL(proposal.roles.front().deviceSet.front(), "cuda:0");
  BOOST_CHECK_NO_THROW(validateNativeRolePlacement(proposal, roles, offers, 200));
  const auto fixedProposal = fixed(offers);
  BOOST_CHECK_EQUAL(fixedProposal.providerByRole.at(role.role), provider);
  BOOST_CHECK_NO_THROW(validateNativeRolePlacement(fixedProposal, roles, offers, 200));

  auto wrongRole = proof;
  wrongRole["role"] = role.role + "/foreign";
  refusesDiscount(wrongRole, capability);
  auto wrongArtifact = proof;
  wrongArtifact["artifact_digest"] = nativePlanningDigest("foreign-artifact");
  refusesDiscount(wrongArtifact, capability);
  auto wrongEpoch = proof;
  wrongEpoch["boot_epoch"] = "foreign-boot";
  refusesDiscount(wrongEpoch, capability);
  auto wrongProcess = proof;
  wrongProcess["process_epoch"] = "foreign-process";
  refusesDiscount(wrongProcess, capability);
  auto expired = proof;
  expired["captured_at_ms"] = std::uint64_t{100};
  expired["expires_at_ms"] = std::uint64_t{200};
  refusesDiscount(expired, capability);
  auto invalidRuntime = proof;
  invalidRuntime["runtime_generation"] = std::uint64_t{0};
  refusesDiscount(invalidRuntime, capability);
  // The proof is signed but the offer lacks the resident-capability declaration.
  refusesDiscount(proof, {});
  // A 6743 MiB claim exceeds the measured 11264 - 7000 = 4264 MiB physical use.
  offers.clear();
  offers.push_back(admit(7000, &proof, capability));
  BOOST_CHECK_THROW(ordinary(offers), NativeNoFeasiblePlacement);
  BOOST_CHECK_THROW(fixed(offers), NativeNoFeasiblePlacement);

  role.backend = GGUF_STRATA_CUDA_BACKEND;
  role.backendAbi = GGUF_STRATA_WHOLE_ABI;
  roles.front() = role;
  const std::vector<std::string> warmCapability{NATIVE_GGUF_RESIDENT_WARM_DEVICE_MEMORY_V1};
  auto warm = proof;
  warm.erase("resident_device_memory_mb");
  warm["backend"] = role.backend;
  warm["resident_warm_device_memory_mb"] = std::uint64_t{1024};
  offers.clear();
  offers.push_back(admit(1481, &warm, warmCapability));
  BOOST_REQUIRE_EQUAL(offers.front().observation().residency.size(), 1u);
  BOOST_CHECK_EQUAL(offers.front().observation().residency.front().residentWarmDeviceMemoryMb,
                    1024u);
  const auto warmProposal = ordinary(offers);
  BOOST_REQUIRE_EQUAL(warmProposal.roles.size(), 1u);
  BOOST_CHECK_EQUAL(warmProposal.roles.front().requiredDeviceMemoryMb, 9216u);
  BOOST_CHECK_EQUAL(fixed(offers).providerByRole.at(role.role), provider);
  BOOST_CHECK_NO_THROW(validateNativeRolePlacement(warmProposal, roles, offers, 200));
  for (const auto available : {1023u, 1481u}) {
    offers.clear();
    offers.push_back(admit(available, &warm,
                          available == 1023u ? warmCapability : std::vector<std::string>{}));
    BOOST_CHECK_THROW(ordinary(offers), NativeNoFeasiblePlacement);
    BOOST_CHECK_THROW(fixed(offers), NativeNoFeasiblePlacement);
  }
  // The same signed resident is already part of physical host usage. Keep
  // the sealed source budget and configured cap intact across placement.
  constexpr std::uint64_t gib = 1ULL << 30;
  roles.front().maxSourceBytes = 30 * gib;
  const auto bindHost = [&](const NativeJson& row, std::uint64_t available,
                            std::uint64_t limit, std::uint64_t total = 48ULL << 30,
                            bool transactional = false) {
    auto capabilities = warmCapability;
    if (transactional)
      capabilities.emplace_back(NATIVE_EXECUTION_LEASE_CAPABILITY);
    input.offers.clear();
    // Even cold GPU capacity suffices so each rejection isolates host admission.
    input.offers.push_back(admit(10000, &row, capabilities));
    auto snapshot = makeV4PlacementSnapshot(input, roles, nullptr, false);
    snapshot["provider_offers"][0]["values"]["resources"] = NativeJson{
      {"host_total_memory_bytes", total}, {"host_available_memory_bytes", available},
      {"limits", {{"host_memory_bytes", limit}}}};
    input.context.placementObservationSnapshotDigest =
      nativePlanningDigest(nativeCanonicalJson(snapshot));
    input.context.placementObservationSnapshot = std::move(snapshot);
  };
  bindHost(warm, 25 * gib, 30 * gib);
  BOOST_CHECK_THROW(ordinary(input.offers), NativeNoFeasiblePlacement);
  auto measured = warm;
  measured["resident_host_private_bytes"] = 5 * gib;
  bindHost(measured, 25 * gib, 30 * gib);
  const auto exact = ordinary(input.offers);
  BOOST_CHECK_EQUAL(exact.roles.front().maxSourceBytes, 30 * gib);
  BOOST_CHECK_NO_THROW(validateNativeRolePlacement(exact, roles, input.offers, 200));
  BOOST_CHECK_NO_THROW(validateNativeRolePlacement(fixed(input.offers), roles, input.offers, 200));
  const NativeObservationAwarePlacementV4 aware(32, 4096, "network-only");
  const auto choose = [&] {
    return aware.proposeRoles(input.context, input.ackDigest, roles, input.offers, 200);
  };
  BOOST_CHECK_NO_THROW(choose());
  for (int bad = 0; bad < 7; ++bad) {
    auto row = measured;
    if (bad == 3)
      row["process_epoch"] = "old-boot";
    if (bad == 4) {
      row["captured_at_ms"] = std::uint64_t{100};
      row["expires_at_ms"] = std::uint64_t{200};
    }
    if (bad == 5)
      row["resident_host_private_bytes"] = 5 * gib - 1;
    bindHost(row, 25 * gib - (bad == 0), 30 * gib - (bad == 1),
             bad == 2 ? 30 * gib - 1 : 48 * gib, bad == 6);
    BOOST_CHECK_THROW(ordinary(input.offers), NativeNoFeasiblePlacement);
    BOOST_CHECK_THROW(choose(), NativeNoFeasiblePlacement);
    auto stale = exact;
    stale.context = input.context;
    BOOST_CHECK_THROW(validateNativeRolePlacement(stale, roles, input.offers, 200),
                      std::invalid_argument);
  }
  for (const NativeJson& bad : NativeJson::array({0, -1, true, nullptr, 4.5})) {
    auto row = warm;
    row["resident_host_private_bytes"] = bad;
    BOOST_CHECK_THROW(admit(1481, &row, warmCapability), std::exception);
  }
  auto cold = proof;
  cold["resident_host_private_bytes"] = 5 * gib;
  BOOST_CHECK_THROW(admit(1481, &cold, capability), std::exception);
  input.context.placementObservationSnapshot = nullptr;
  input.context.placementObservationSnapshotDigest.clear();
  warm["artifact_profile_digest"] = nativePlanningDigest("another-strata-profile");
  refusesDiscount(warm, warmCapability);
}

BOOST_AUTO_TEST_CASE(StepCapabilitiesReachSignedPlacementAndIndependentSealing)
{
  const auto f = oracle();
  const auto sample = std::find_if(f.at("seal_cases").begin(), f.at("seal_cases").end(),
    [] (const auto& row) { return row.at("name") == "cpu"; });
  BOOST_REQUIRE(sample != f.at("seal_cases").end());
  Input input(f, *sample, true);
  makeStepCapabilityCandidate(input);
  input.context.requesterIdentity = "/requester";
  input.context.requiredExecutionCapabilities = nativePlanRequiredCapabilities(input.split.executionPlan);
  const std::vector<std::string> required{NATIVE_STEP_PLAN_CAPABILITY_V2, NATIVE_SUM_CAPABILITY_V1};
  BOOST_REQUIRE(input.context.requiredExecutionCapabilities == required);
  const auto originalAcks = input.acks;
  const auto originalOffers = input.offers;
  BOOST_REQUIRE_EQUAL(originalOffers.size(), 2u);
  NativeOfferAdmission admission(uriProfileFixturePolicy(f),
    {{f.at("key_id").get<std::string>(), f.at("public_pem").get<std::string>()}},
    f.at("candidate"));
  const auto request = nativeCanonicalJson(NativeJson{
    {"schema", "ndnsf-di-request-envelope-v2"}, {"placementProfile", "DI_PLACEMENT_V3"},
    {"request_id", input.context.requestId}, {"service", input.context.serviceName},
    {"attempt", input.context.attempt}, {"plan_deadline_ms", input.context.deadlineMs},
    {"model_identity_hash", input.context.modelDigest}, {"graphDigest", input.context.graphDigest}});
  const ExtensionControl control{std::chrono::steady_clock::now() + std::chrono::seconds(5),
                                  [] { return false; }};
  const std::vector<std::vector<std::string>> profiles{
    required, {}, {NATIVE_STEP_PLAN_CAPABILITY_V1, NATIVE_SUM_CAPABILITY_V1},
    {NATIVE_STEP_PLAN_CAPABILITY_V2}};
  std::shared_ptr<const NativeFixedPlacementCoreV1> fixedCore;
  for (std::size_t profile = 0; profile < profiles.size(); ++profile) {
    BOOST_TEST_CONTEXT("capability profile " << profile) {
      input.offers.clear();
      input.acks.clear();
      input.context.placementObservationSnapshot = nullptr;
      input.context.placementObservationSnapshotDigest.clear();
      input.context.requiredExecutionCapabilities = required;
      for (std::size_t index = 0; index < originalOffers.size(); ++index) {
        const auto& original = originalOffers[index].observation();
        NativeProviderOfferV3Config config;
        config.provider = original.provider;
        config.service = original.service;
        config.bootEpoch = original.bootEpoch;
        config.signerKeyId = original.signerKeyId;
        config.acceptedRoles = {input.roles.front().role};
        config.backends = {"onnxruntime-cpu"};
        config.capabilities = profile == 0 && index == 0
          ? profiles[2] : profiles[profile];
        config.signDigest = [] (const std::string&) { return "fixture-signature-pending"; };
        const auto issued = issueNativeProviderOfferV3(
          {request.begin(), request.end()}, config, 200);
        BOOST_REQUIRE(issued && issued->status);
        const auto wire = resignOfferAcceptingRole(issued->payload, input.roles.front().role);
        auto ack = originalAcks[index];
        ndn::Buffer payload(wire.begin(), wire.end());
        ack.ack.setPayload(payload, payload.size());
        input.offers.push_back(admission.verify(ack, input.context, 200));
        input.acks.push_back(std::move(ack));
      }
      const auto role = input.roles.front().role;
      const auto goodProvider = originalOffers.back().observation().provider;
      const NativeFixedProviderPlacement fixed(
        std::map<std::string, std::string>{{role, goodProvider}});
      const auto ordinary = [&] {
        return NativePreSplitFirstPlacement().proposeRoles(
          input.context, input.ackDigest, input.roles, input.offers, 200);
      };
      const auto pinned = [&] {
        return fixed.proposeRoles(input.context, input.ackDigest, input.roles,
                                  input.offers, 200, control);
      };
      const auto observed = [&] {
        return NativeObservationAwarePlacementV4().proposeRoles(
          input.context, input.ackDigest, input.roles, input.offers, 200);
      };
      if (profile == 0) {
        const auto proposal = ordinary();
        BOOST_CHECK_EQUAL(proposal.providerByRole.at(role), goodProvider);
        BOOST_CHECK_EQUAL(pinned().providerByRole.at(role), goodProvider);
        const auto fallback = observed();
        BOOST_CHECK_EQUAL(fallback.providerByRole.at(role), goodProvider);
        BOOST_REQUIRE(fallback.placementDecisionV4);
        BOOST_CHECK_EQUAL(fallback.placementDecisionV4->at("status").get<std::string>(),
                          "BASELINE_FALLBACK");
        const auto core = sealV4Proposal(input, proposal);
        const auto shared = NativePlanSealer::shareFixedCore(core);
        fixedCore = shared.fixedCoreOwner;
        BOOST_REQUIRE(fixedCore);
        BOOST_CHECK_NO_THROW(sealV4Proposal(input, proposal, fixedCore));
        BOOST_CHECK_NO_THROW(validateNativeRolePlacementWithFixedCore(
          proposal, input.roles, *fixedCore, input.offers, 200));
        BOOST_CHECK_NO_THROW(validateNativePublishedRolePlacement(
          proposal, *fixedCore, input.offers, 200));
      }
      else {
        BOOST_CHECK_THROW(ordinary(), NativeNoFeasiblePlacement);
        BOOST_CHECK_THROW(pinned(), NativeNoFeasiblePlacement);
        BOOST_CHECK_THROW(observed(), NativeNoFeasiblePlacement);
        auto unconstrained = input.context;
        unconstrained.requiredExecutionCapabilities.clear();
        auto forged = fixed.proposeRoles(
          unconstrained, input.ackDigest, input.roles, input.offers, 200, control);
        BOOST_CHECK_EQUAL(forged.providerByRole.at(role), goodProvider);
        const auto mismatched = [] (const std::invalid_argument& error) {
          return std::string(error.what()) ==
            "V3 placement execution capability requirements differ from plan";
        };
        BOOST_CHECK_EXCEPTION(sealV4Proposal(input, forged), std::invalid_argument, mismatched);
        forged.context.requiredExecutionCapabilities = required;
        BOOST_CHECK_THROW(validateNativeRolePlacement(forged, input.roles, input.offers, 200),
                          std::invalid_argument);
        BOOST_CHECK_THROW(validateNativeRolePlacementWithFixedCore(
          forged, input.roles, *fixedCore, input.offers, 200), std::invalid_argument);
        BOOST_CHECK_THROW(validateNativePublishedRolePlacement(
          forged, *fixedCore, input.offers, 200), std::invalid_argument);
        const auto unsupported = [] (const std::invalid_argument& error) {
          return std::string(error.what()) ==
            "V3 selected Provider lacks required execution capabilities";
        };
        BOOST_CHECK_EXCEPTION(sealV4Proposal(input, forged), std::invalid_argument, unsupported);
        BOOST_CHECK_EXCEPTION(sealV4Proposal(input, forged, fixedCore),
                              std::invalid_argument, unsupported);
      }
      input.context.placementObservationSnapshot = makeV4PlacementSnapshot(
        input, input.roles, NativeJson(nullptr), false);
      input.context.placementObservationSnapshotDigest = nativePlanningDigest(
        nativeCanonicalJson(input.context.placementObservationSnapshot));
      BOOST_CHECK_EQUAL(input.context.placementObservationSnapshot.at("provider_roster").size(), 2u);
      if (profile == 0) {
        const auto scored = observed();
        BOOST_CHECK_EQUAL(scored.providerByRole.at(role), goodProvider);
        BOOST_REQUIRE(scored.placementDecisionV4);
        BOOST_CHECK_EQUAL(scored.placementDecisionV4->at("status").get<std::string>(), "SCORED");
      }
      else {
        BOOST_CHECK_THROW(observed(), NativeNoFeasiblePlacement);
      }
    }
  }
}

BOOST_AUTO_TEST_CASE(AssemblyValidationRetainsEncodingAndLocaleChecks)
{
  const auto f = oracle();
  const auto sample = std::find_if(f.at("seal_cases").begin(), f.at("seal_cases").end(),
    [](const auto& value) { return value.at("name") == "cpu"; });
  BOOST_REQUIRE(sample != f.at("seal_cases").end());
  Input input(f, *sample);
  const auto proposal = NativePreSplitFirstPlacement().proposeRoles(
    input.context, input.ackDigest, input.roles, input.offers, 200);
  BOOST_REQUIRE_EQUAL(proposal.roles.size(), 1U);
  const auto role = proposal.roles.front();
  BOOST_REQUIRE(std::locale() == std::locale::classic());
  BOOST_CHECK_NO_THROW(validateNativeAssembly(role));
  auto nodeOrder = role;
  nodeOrder.nodeIndices = {0, 1};
  BOOST_CHECK_NO_THROW(validateNativeAssembly(nodeOrder));
  nodeOrder.nodeIndices = {1, 0};
  BOOST_CHECK_THROW(validateNativeAssembly(nodeOrder), std::invalid_argument);
  nodeOrder.nodeIndices = {0, 0};
  BOOST_CHECK_THROW(validateNativeAssembly(nodeOrder), std::invalid_argument);
  // This list follows the unchanged serializer, including fields whose
  // semantic validation would otherwise mask a missed UTF-8 check.
  const std::vector<std::string NativeSelectionRoleV3::*> encodedStrings{
    &NativeSelectionRoleV3::role, &NativeSelectionRoleV3::backend,
    &NativeSelectionRoleV3::artifactDigest, &NativeSelectionRoleV3::recipeDigest,
    &NativeSelectionRoleV3::roleKind, &NativeSelectionRoleV3::adapterId,
    &NativeSelectionRoleV3::adapterVersion, &NativeSelectionRoleV3::modelManifestDigest,
    &NativeSelectionRoleV3::artifactProfileDigest, &NativeSelectionRoleV3::graphDigest,
    &NativeSelectionRoleV3::canonicalInitializerDigest, &NativeSelectionRoleV3::adapterDescriptorDigest,
    &NativeSelectionRoleV3::assemblerDescriptorDigest, &NativeSelectionRoleV3::backendAbi,
    &NativeSelectionRoleV3::precision, &NativeSelectionRoleV3::quantization,
    &NativeSelectionRoleV3::layout, &NativeSelectionRoleV3::padding,
    &NativeSelectionRoleV3::protectionEpoch, &NativeSelectionRoleV3::mergeKind,
    &NativeSelectionRoleV3::postprocessIdentity, &NativeSelectionRoleV3::postprocessOutputName,
    &NativeSelectionRoleV3::postprocessSort};
  const std::string invalidUtf8(1, static_cast<char>(0xff));
  for (const auto field : encodedStrings) {
    auto changed = role;
    changed.*field = invalidUtf8;
    BOOST_CHECK_THROW(nativeCanonicalJson(nativeAssemblyJson(changed)), NativeJson::type_error);
    BOOST_CHECK_THROW(validateNativeAssembly(changed), NativeJson::type_error);
  }
  for (unsigned field = 0; field < 7; ++field) {
    auto changed = role;
    if (field == 0) changed.deviceSet = {invalidUtf8};
    else {
      auto& tensor = field <= 3 ? changed.expectedInputs.front() : changed.expectedOutputs.front();
      if ((field - 1) % 3 == 0) tensor.dtype = invalidUtf8;
      else if ((field - 1) % 3 == 1) tensor.name = invalidUtf8;
      else tensor.shape = {invalidUtf8};
    }
    BOOST_CHECK_THROW(nativeCanonicalJson(nativeAssemblyJson(changed)), NativeJson::type_error);
    BOOST_CHECK_THROW(validateNativeAssembly(changed), NativeJson::type_error);
  }
  auto unicode = role;
  unicode.expectedInputs.front().name = u8"激活";
  unicode.expectedInputs.front().shape = {u8"批次", std::numeric_limits<std::int64_t>::min(),
    std::numeric_limits<std::int64_t>::max()};
  BOOST_CHECK_NO_THROW(nativeCanonicalJson(nativeAssemblyJson(unicode)));
  BOOST_CHECK_NO_THROW(validateNativeAssembly(unicode));
  auto internalOnly = role;
  internalOnly.selectedRole = invalidUtf8;
  internalOnly.materializedRole = !internalOnly.materializedRole;
  BOOST_CHECK_NO_THROW(validateNativeAssembly(internalOnly));
  for (const auto confidence : {0.0, -0.0}) {
    auto changed = role;
    changed.postprocessConfidenceThreshold = confidence;
    BOOST_CHECK_NO_THROW(validateNativeAssembly(changed));
  }
  for (const auto confidence : {std::numeric_limits<double>::infinity(),
       -std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()}) {
    auto changed = role;
    changed.postprocessConfidenceThreshold = confidence;
    BOOST_CHECK_THROW(nativeCanonicalJson(nativeAssemblyJson(changed)), std::invalid_argument);
    BOOST_CHECK_THROW(validateNativeAssembly(changed), std::invalid_argument);
  }
  struct RestoreRounding {
    int previous = std::fegetround();
    ~RestoreRounding() { std::fesetround(previous); }
  };
  {
    RestoreRounding restoreRounding;
    auto merge = role;
    merge.roleKind = "COMPONENT_SET";
    merge.layerBegin = merge.layerEnd = 0;
    merge.mergeKind = "NATIVE_POSTPROCESS";
    merge.postprocessIdentity = "fixture-native-merge";
    merge.postprocessOutputName = merge.expectedOutputs.front().name;
    merge.postprocessConfidenceThreshold = 0.1;
    merge.postprocessSort = "confidence-desc,class-asc,xyxy-asc";
    for (const auto mode : {FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO}) {
      BOOST_REQUIRE_EQUAL(std::fesetround(mode), 0);
      std::string oldEncodingFailure;
      try { (void)nativeCanonicalJson(nativeAssemblyJson(merge)); }
      catch (const std::invalid_argument& error) { oldEncodingFailure = error.what(); }
      if (oldEncodingFailure.empty()) BOOST_CHECK_NO_THROW(validateNativeAssembly(merge));
      else BOOST_CHECK_EXCEPTION(validateNativeAssembly(merge), std::invalid_argument,
        [&] (const std::invalid_argument& error) { return oldEncodingFailure == error.what(); });
    }
  }
  struct RejectUnsigned : std::num_get<char> {
    iter_type do_get(iter_type first, iter_type, std::ios_base&, std::ios_base::iostate& state,
                     unsigned long& value) const override {
      state |= std::ios_base::failbit; value = 0; return first;
    }
    iter_type do_get(iter_type first, iter_type, std::ios_base&, std::ios_base::iostate& state,
                     unsigned long long& value) const override {
      state |= std::ios_base::failbit; value = 0; return first;
    }
  };
  struct RestoreLocale {
    std::locale previous = std::locale();
    ~RestoreLocale() { std::locale::global(previous); }
  } restoreLocale;
  std::locale::global(std::locale(std::locale::classic(), new RejectUnsigned));
  BOOST_CHECK_THROW(validateNativeAssembly(role), boost::property_tree::ptree_bad_data);
}

BOOST_AUTO_TEST_CASE(FixedProviderPlacementBindsEachPipelineRankToConfiguredProvider)
{
  const auto f = oracle();
  Input input(f, f.at("cases")[11]);
  NativeFixedProviderPlacement strategy(std::map<std::string, std::string>{
    {"/LLM/Pipeline/Stage/0#0", "/provider/a"},
    {"/LLM/Pipeline/Stage/0#1", "/provider/b"}});
  ExtensionControl control{std::chrono::steady_clock::now() + std::chrono::seconds(5),
                           [] { return false; }};

  const auto proposal = strategy.proposeRoles(
    input.context, input.ackDigest, input.roles, input.offers, 200, control);
  BOOST_REQUIRE_NO_THROW(validateNativeRolePlacement(
    proposal, input.roles, input.offers, 200));
  BOOST_CHECK_EQUAL(proposal.strategy.name, strategy.identity().name);
  BOOST_CHECK_EQUAL(proposal.providerByRole.at("/LLM/Pipeline/Stage/0#0"), "/provider/a");
  BOOST_CHECK_EQUAL(proposal.providerByRole.at("/LLM/Pipeline/Stage/0#1"), "/provider/b");
}

BOOST_AUTO_TEST_CASE(PlacementRejectsPeersSharingOneAdmittedProvider)
{
  const auto f = oracle();
  Input input(f, f.at("cases")[11]);
  const std::string first = "/LLM/Pipeline/Stage/0#0";
  const std::string second = "/LLM/Pipeline/Stage/0#1";
  input.context.distinctProviderPairs = {{first, second}};
  const NativeFixedProviderPlacement separate({{first, "/provider/a"}, {second, "/provider/b"}});
  const NativeFixedProviderPlacement together({{first, "/provider/a"}, {second, "/provider/a"}});
  ExtensionControl control{std::chrono::steady_clock::now() + std::chrono::seconds(5),
                           [] { return false; }};
  const auto fixed = separate.proposeRoles(
    input.context, input.ackDigest, input.roles, input.offers, 200, control);
  BOOST_CHECK_NO_THROW(validateNativeRolePlacement(fixed, input.roles, input.offers, 200));
  BOOST_CHECK_THROW(together.proposeRoles(
    input.context, input.ackDigest, input.roles, input.offers, 200, control),
    NativeNoFeasiblePlacement);
  auto forged = fixed;
  forged.providerByRole.at(second) = forged.providerByRole.at(first);
  BOOST_CHECK_EXCEPTION(validateNativeRolePlacement(forged, input.roles, input.offers, 200),
    std::invalid_argument, [] (const std::invalid_argument& error) {
      return std::string(error.what()) == "placement does not separate the required tensor peers";
    });
  const auto ordinary = NativePreSplitFirstPlacement().proposeRoles(
    input.context, input.ackDigest, input.roles, input.offers, 200);
  BOOST_CHECK_NE(ordinary.providerByRole.at(first), ordinary.providerByRole.at(second));

  input.context.requiredExecutionCapabilities.push_back(NATIVE_SOURCE_ENTRY_PROGRAM_CAPABILITY_V1);
  BOOST_CHECK_THROW(separate.proposeRoles(
    input.context, input.ackDigest, input.roles, input.offers, 200, control),
    NativeNoFeasiblePlacement);
  BOOST_CHECK_THROW(NativePreSplitFirstPlacement().proposeRoles(
    input.context, input.ackDigest, input.roles, input.offers, 200),
    NativeNoFeasiblePlacement);
}

BOOST_AUTO_TEST_CASE(SignedTensorRecipientsSurviveInvocationV3)
{
  using namespace ndn_service_framework;
  const auto f = oracle();
  Input input(f, f.at("cases")[0]);
  NativeOfferAdmission admission(f.at("policy").dump(),
    {{f.at("key_id").get<std::string>(), f.at("public_pem").get<std::string>()}}, f.at("candidate"));
  ndn::security::KeyChain keys("pib-memory:tensor-recipient", "tpm-memory:tensor-recipient");
  auto context = input.context;
  context.requireTensorRecipient = true;
  BOOST_REQUIRE_GE(input.acks.size(), 2);
  BOOST_CHECK_THROW(NativeGroupKeyAdmission(admission, input.acks, context, 200),
                    std::invalid_argument);
  const auto request = nativeCanonicalJson(NativeJson{
    {"schema", "ndnsf-di-request-discovery-v2"}, {"schema_version", 2},
    {"task", {{"adapter", "onnx"}, {"placement_profile", "DI_PLACEMENT_V3"}}},
    {"request_contract_digest", nativePlanningDigest("request-wire")},
    {"request_id", context.requestId}, {"service", context.serviceName},
    {"attempt", context.attempt}, {"plan_deadline_ms", context.deadlineMs},
    {"model_identity_hash", context.modelDigest}});
  const auto setRecipient = [&] (AckSelectionCandidate& ack, const std::string& wire) {
    const auto original = ack.ack.getAckMetaData();
    const auto previous = decodeNativeProviderOfferV3(std::string(original.begin(), original.end()));
    NativeProviderOfferV3Config config;
    config.provider = previous.provider;
    config.service = previous.service;
    config.bootEpoch = previous.bootEpoch;
    config.signerKeyId = previous.signerKeyId;
    config.backends = {"onnxruntime-cpu"};
    config.acceptedRoles = {"unit"};
    config.signDigest = signOfferDigest;
    const auto issued = issueNativeProviderOfferV3(
      std::vector<uint8_t>(request.begin(), request.end()), config, 200, wire);
    BOOST_REQUIRE(issued && issued->status);
    const auto& signedOffer = issued->payload;
    RequestAckMessage message;
    message.setStatus(true);
    message.setUserToken(std::string(32, 'a'));
    message.setProviderToken(std::string(32, 'b'));
    message.setControllerVersion({5, 9});
    message.setAckMetaData(ndn::Buffer(signedOffer.begin(), signedOffer.end()));
    BOOST_REQUIRE(ack.ack.wireDecodeV3(message.wireEncodeV3()));
    BOOST_CHECK(!ack.ack.hasSelectionInputKeyOffer());
  };
  std::vector<std::string> recipients;
  for (auto& ack : input.acks) {
    const auto cert = keys.createIdentity(ack.providerName, ndn::RsaKeyParams(2048))
                        .getDefaultKey().getDefaultCertificate();
    const auto& block = cert.wireEncode();
    recipients.push_back(selectionGatedHex(ndn::span<const uint8_t>(block.data(), block.size())));
    setRecipient(ack, recipients.back());
  }
  NativeGroupKeyAdmission group(admission, input.acks, context, 200);
  for (const auto& ack : input.acks) {
    const auto id = ack.providerName.toUri();
    BOOST_CHECK_EQUAL(group.endpoint(id), id);
    const auto wrapped = group.options().wrapEpochKey(id, ProviderGroupBytes(32, 17));
    const auto plain = unwrapSelectionGatedInputKey(ndn::Buffer(wrapped.begin(), wrapped.end()),
      group.recipient(id).certificateName, keys);
    BOOST_CHECK(plain == ndn::Buffer(32, 17));
  }
  BOOST_CHECK_THROW(NativeGroupKeyAdmission(admission, input.acks, input.context, 200),
                    std::invalid_argument);
  auto changed = input.acks;
  std::reverse(changed.begin(), changed.end());
  NativeGroupKeyAdmission reversed(admission, changed, context, 200);
  for (const auto& ack : input.acks) {
    const auto name = ack.providerName.toUri();
    BOOST_CHECK_EQUAL(reversed.recipient(name).publicKeyDigest,
                      group.recipient(name).publicKeyDigest);
  }
  changed = input.acks;
  SelectionInputKeyOffer legacy;
  legacy.setField("recipient", changed.front().providerName.toUri());
  changed.front().ack.setSelectionInputKeyOffer(legacy);
  BOOST_CHECK_THROW(NativeGroupKeyAdmission(admission, changed, context, 200),
                    std::invalid_argument);
  changed = input.acks;
  setRecipient(changed.front(), "0000");
  BOOST_CHECK_THROW(NativeGroupKeyAdmission(admission, changed, context, 200),
                    std::invalid_argument);
  changed = input.acks;
  setRecipient(changed.front(), recipients.back());
  BOOST_CHECK_THROW(NativeGroupKeyAdmission(admission, changed, context, 200),
                    std::invalid_argument);
  const auto bytes = input.acks.front().ack.getAckMetaData();
  auto altered = nativeParseJson(std::string(bytes.begin(), bytes.end()));
  altered["tensor_recipient_v1"] = recipients.back();
  const auto wire = nativeCanonicalJson(altered);
  changed.front().ack.setAckMetaData(ndn::Buffer(wire.begin(), wire.end()));
  BOOST_CHECK_THROW(admission.verify(changed.front(), context, 200), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(AdmittedGroupKeysReachCoreRsaCapabilityUnwrap)
{
  const auto f = oracle();
  Input input(f, f.at("cases")[0]);
  NativeOfferAdmission admission(f.at("policy").dump(),
    {{f.at("key_id").get<std::string>(), f.at("public_pem").get<std::string>()}}, f.at("candidate"));
  ndn::security::KeyChain keyChain("pib-memory:spec182-group-key", "tpm-memory:spec182-group-key");
  std::map<std::string, ndn::security::Certificate> certificates;
  for (auto& ack : input.acks) {
    const auto payload = ack.ack.getPayload();
    const auto offer = decodeNativeProviderOfferV3(std::string(payload.begin(), payload.end()));
    const auto certificate = keyChain.createIdentity(ndn::Name(offer.provider), ndn::RsaKeyParams(2048))
      .getDefaultKey().getDefaultCertificate();
    certificates.emplace(offer.provider, certificate);
    const auto bytes = certificate.getPublicKey();
    ndn_service_framework::SelectionInputKeyOffer keyOffer;
    keyOffer.setField("schemaVersion", "1"); keyOffer.setField("recipient", offer.provider);
    keyOffer.setField("recipientCertName", certificate.getName().toUri());
    keyOffer.setField("recipientPublicKey", ndn_service_framework::selectionGatedHex(bytes));
    keyOffer.setField("recipientCertDigest", nativePlanningDigest(
      std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size())));
    keyOffer.setField("providerBootEpoch", offer.provider + ":" + offer.bootEpoch);
    keyOffer.setField("ndnsfDataV1EndpointPrefix", offer.provider);
    ack.ack.setSelectionInputKeyOffer(keyOffer);
  }
  NativeGroupKeyAdmission keys(admission, input.acks, input.context, 200);
  std::vector<GroupMemberV1> members;
  for (const auto& pair : certificates) {
    members.push_back({pair.first, members.size(), keys.offer(pair.first).observation().offerDigest, keys.endpoint(pair.first)});
    BOOST_CHECK_EQUAL(keys.endpoint(pair.first), pair.first);
  }
  BOOST_REQUIRE_GE(members.size(), 2);
  // The wrap closure outlives its admission object and owns the key snapshot.
  auto options = [&] {
    NativeGroupKeyAdmission temporary(admission, input.acks, input.context, 200);
    return temporary.options();
  }();
  BOOST_CHECK_THROW(options.wrapEpochKey("/foreign", ProviderGroupBytes(32, 42)), std::out_of_range);
  BOOST_CHECK_THROW(options.wrapEpochKey(members[0].provider, ProviderGroupBytes(1, 42)), std::invalid_argument);
  ProviderGroupCoordinator producer(options);
  const auto capability = producer.createCapability(input.context.requestId, "attempt-1",
    nativePlanningDigest("sealed-group-plan"), "group-1", 1, members,
    {{7, "PIPELINE", {"0"}, {"1"}, nativePlanningDigest("layout"), 1024, 16}}, 1024, 100, 500);
  const auto provider = members[1].provider;
  ProviderGroupCoordinatorOptions receiver;
  receiver.localProvider = provider;
  receiver.unwrapEpochKey = [&](const std::string& id, const ProviderGroupBytes& wrapped) {
    const auto plain = ndn_service_framework::unwrapSelectionGatedInputKey(ndn::Buffer(wrapped.begin(), wrapped.end()),
      certificates.at(id).getName(), keyChain);
    return ProviderGroupBytes(plain.begin(), plain.end());
  };
  ProviderGroupCoordinator consumer(receiver);
  const auto projected = capability.projectForProvider(provider);
  BOOST_CHECK_EQUAL(projected.wrappedEpochKeyByProvider.size(), 1);
  const auto wire = ProviderGroupCoordinator::encodeCapability(projected);
  consumer.installCapability(ProviderGroupCoordinator::decodeCapability(wire), {}, true);
  BOOST_CHECK(consumer.hasCapability());
  BOOST_CHECK_EQUAL(consumer.capability().epochKeyId, capability.epochKeyId);
  auto tampered = projected; tampered.sealerSignature[0] ^= 1;
  ProviderGroupCoordinator rejecting(receiver);
  BOOST_CHECK_THROW(rejecting.installCapability(tampered, {}, true), std::runtime_error);
  for (const auto& change : std::vector<std::pair<std::string, std::string>>{
      {"schemaVersion", "2"}, {"recipient", "/foreign"}, {"providerBootEpoch", "foreign"},
      {"recipientCertName", "/foreign/KEY/a/issuer/v=1"}, {"ndnsfDataV1EndpointPrefix", "/foreign/data"},
      {"recipientPublicKey", "ABC"}, {"recipientCertDigest", nativePlanningDigest("wrong-key")}}) {
    auto changed = input.acks;
    auto offer = changed.front().ack.getSelectionInputKeyOffer();
    offer.setField(change.first, change.second); changed.front().ack.setSelectionInputKeyOffer(offer);
    BOOST_CHECK_THROW(NativeGroupKeyAdmission(admission, changed, input.context, 200), std::exception);
  }
  auto duplicate = input.acks; duplicate.push_back(duplicate.front());
  BOOST_CHECK_THROW(NativeGroupKeyAdmission(admission, duplicate, input.context, 200), std::exception);
  auto unauthenticated = input.acks; unauthenticated.front().authenticationEvidence.trustSchemaValidated = false;
  BOOST_CHECK_THROW(NativeGroupKeyAdmission(admission, unauthenticated, input.context, 200), std::exception);
}
BOOST_AUTO_TEST_CASE(WanProductionGeometryUsesBoundedDynamicInvocation)
{
  const auto* vaePath = std::getenv("NDNSF_DI_WAN_VAE_PROJECTION_PAYLOAD_IN");
  const auto* path = vaePath ? vaePath : std::getenv("NDNSF_DI_WAN_PROJECTION_PAYLOAD_IN");
  if (!path) return; // Opt-in metadata profile generated by WanSourceLayout.
  std::ifstream stream(path);
  BOOST_REQUIRE(stream.good());
  const auto source = NativeJson::parse(stream);
  const auto productionProfile = source.value("profile", std::string{});
  BOOST_REQUIRE(productionProfile.empty() || productionProfile == "wan22-25");
  const bool shortClip = productionProfile == "wan22-25";
  auto execution = nativeCanonicalOnnxStepPlanFromJson(source.at("steps"),
                                                       source.at("dependencies"));
  BOOST_REQUIRE_EQUAL(execution.roles.size(), 2);
  if (vaePath) {
    BOOST_REQUIRE(!execution.dependencies.empty());
    BOOST_REQUIRE(!execution.steps.empty());
    const auto& rgb = execution.steps.back().outputSlots.at(0);
    BOOST_REQUIRE_EQUAL(rgb.slotId, "rgb");
    BOOST_REQUIRE_EQUAL(rgb.dtype, "float32");
    BOOST_REQUIRE_EQUAL(rgb.shape.size(), 5);
    const std::array<std::int64_t, 5> expected = shortClip
      ? std::array<std::int64_t, 5>{1, 3, 25, 320, 320}
      : std::array<std::int64_t, 5>{1, 3, 81, 480, 832};
    for (std::size_t axis = 0; axis < expected.size(); ++axis)
      BOOST_REQUIRE_EQUAL(std::get<std::int64_t>(rgb.shape[axis]), expected[axis]);
  }
  else {
    BOOST_REQUIRE_EQUAL(execution.dependencies.size(), shortClip ? 788 : 4709);
  }
  const auto f = oracle();
  const auto sample = std::find_if(f.at("seal_cases").begin(), f.at("seal_cases").end(),
    [](const auto& item) { return item.at("name") == "rank_cover"; });
  BOOST_REQUIRE(sample != f.at("seal_cases").end());
  Input input(f, *sample);
  // Reuse the authenticated fixture's identities and artifact references.
  // Bind its role recipes to the actual CALL cuts before sealing the plan.
  std::map<std::string, std::set<std::uint64_t>> nodesByRole;
  std::uint64_t nodeLimit = 0;
  for (const auto& step : execution.steps) {
    auto& nodes = nodesByRole[step.unitId];
    for (const auto index : step.onnxNodeIndices) {
      BOOST_REQUIRE(nodes.insert(index).second);
      nodeLimit = std::max(nodeLimit, index + 1);
    }
  }
  for (auto& role : input.roles) {
    role.tensorParallelDegree = 2;
    role.tensorParallelRank = role.rank;
    const auto& nodes = nodesByRole.at(execution.roles.at(role.rank));
    BOOST_REQUIRE(!nodes.empty());
    role.nodeIndices.assign(nodes.begin(), nodes.end());
    role.maxNodes = nodeLimit;
    role.recipeDigest = nativePlanningDigest(canonicalNativeOnnxRecipeJson(role));
  }
  input.split.inputIngressRole = input.split.resultEgressRole = input.roles.front().role;
  input.split.candidateDigest = input.split.computedDigest();
  const auto now = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::system_clock::now().time_since_epoch()).count());
  const auto proposal = NativePreSplitFirstPlacement().proposeRoles(
    input.context, input.ackDigest, input.roles, input.offers, now);
  BOOST_REQUIRE_EQUAL(proposal.roles.size(), 2);
  const std::map<std::string, std::string> roleNames{
    {execution.roles[0], proposal.roles[0].selectedRole},
    {execution.roles[1], proposal.roles[1].selectedRole}};
  for (auto& role : execution.roles) role = roleNames.at(role);
  for (auto& stage : execution.stageLayout)
    for (auto& role : stage.unitRoleIds) role = roleNames.at(role);
  for (auto& step : execution.steps) {
    step.unitId = roleNames.at(step.unitId);
  }
  for (auto& dependency : execution.dependencies) {
    for (auto& role : dependency.producers) role = roleNames.at(role);
    for (auto& role : dependency.consumers) role = roleNames.at(role);
  }
  execution.serviceName = input.context.serviceName;
  execution.modelName = input.inspected.descriptor.modelName;
  execution.validateSteps();
  using PortMap = std::map<std::string, NativeAssemblyTensorContractV3>;
  std::map<std::string, PortMap> workerInputs, workerOutputs;
  std::map<std::string, const NativeExecutionStepSpec*> stepsById;
  std::set<std::pair<std::string, std::string>> consumedSlots;
  for (const auto& step : execution.steps)
    stepsById.emplace(step.stepId, &step);
  const auto addPort = [](PortMap& ports, const NativeStepSlotSpec& slot) {
    const auto [found, inserted] = ports.emplace(slot.slotId,
      NativeAssemblyTensorContractV3{slot.slotId, slot.dtype, slot.shape});
    if (!inserted) {
      BOOST_REQUIRE(found->second.dtype == slot.dtype);
      BOOST_REQUIRE(found->second.shape == slot.shape);
    }
  };
  for (const auto& step : execution.steps) {
    const bool isCall = step.operation == "CALL_SUBGRAPH";
    for (const auto& slot : step.inputSlots) {
      if (slot.producerStepId.empty()) {
        if (isCall) addPort(workerInputs[step.unitId], slot);
        continue;
      }
      BOOST_REQUIRE_EQUAL(slot.producerSlotId, slot.slotId);
      consumedSlots.emplace(slot.producerStepId, slot.producerSlotId);
      const auto& producer = *stepsById.at(slot.producerStepId);
      const bool fromCall = producer.operation == "CALL_SUBGRAPH";
      const bool crossesRole = producer.unitId != step.unitId;
      if (isCall && (!fromCall || crossesRole))
        addPort(workerInputs[step.unitId], slot);
      if (fromCall && (!isCall || crossesRole))
        addPort(workerOutputs[producer.unitId], slot);
    }
  }
  for (const auto& step : execution.steps) {
    if (step.operation != "CALL_SUBGRAPH") continue;
    for (const auto& slot : step.outputSlots) {
      if (consumedSlots.count({step.stepId, slot.slotId}) == 0)
        addPort(workerOutputs[step.unitId], slot);
    }
  }
  NativePlanSealingInputs sealing;
  sealing.requesterIdentity = "/fixture/requester";
  sealing.protectionEpoch = input.roles.front().protectionEpoch;
  sealing.expiresAtMs = input.context.deadlineMs;
  auto& artifacts = sealing.artifacts;
  artifacts.requestId = input.context.requestId;
  artifacts.attempt = input.context.attempt;
  artifacts.modelDigest = input.inspected.descriptor.contentDigest;
  artifacts.graphDigest = input.context.graphDigest;
  artifacts.canonicalGraphDigest = input.inspected.canonicalGraphDigest;
  artifacts.manifestDigest = input.inspected.modelManifestDigest;
  artifacts.recipeDigest = input.roles.front().recipeDigest;
  for (const auto& role : proposal.roles) {
    artifacts.sourceByRole[role.selectedRole] = "/catalog/source";
    artifacts.artifactDigestByRole[role.selectedRole] = role.artifactDigest;
  }
  for (std::size_t i = 0; i < input.roles.size(); ++i)
    sealing.assemblyByRole.emplace(std::to_string(i), input.roles[i]);
  const auto sealed = projectionPlan(NativePlanSealer::sealCore(input.inspected, input.split,
    proposal, execution, input.offers, input.ackDigest, sealing));
  ndn::security::KeyChain chain("pib-memory:wan-projection", "tpm-memory:wan-projection");
  const auto certificates = groupCertificates(input, chain);
  NativeOfferAdmission admission(f.at("policy").dump(),
    {{f.at("key_id").get<std::string>(), f.at("public_pem").get<std::string>()}}, f.at("candidate"));
  NativeGroupKeyAdmission keys(admission, input.acks, input.context, now);
  NativeProjectionContext context{now, 1000, 16384};
  context.logicalInputDigest = nativePlanningDigest("wan-input");
  context.inputLayoutDigest = nativePlanningDigest("wan-input-layout");
  const auto groups = NativeGroupProjectionBuilder::build(sealed, input.split, keys, context,
                                                          64ULL << 20);
  std::map<std::pair<std::string, std::string>, const NativeStepSlotSpec*> outputSlots;
  for (const auto& step : execution.steps)
    for (const auto& slot : step.outputSlots)
      outputSlots.emplace(std::make_pair(step.stepId, slot.slotId), &slot);
  std::map<std::string, const NativeStepSlotSpec*> outputByDependency;
  for (const auto& edge : execution.dependencies) {
    outputByDependency.emplace(edge.dependencyId,
                               outputSlots.at({edge.producerStepId, edge.producerSlotId}));
  }
  for (const auto& role : execution.roles) {
    const auto projected = NativePlanSealer::project(sealed, proposal.providerByRole.at(role),
                                                    groups.at(role));
    const auto fixed = nativeFixedRoleAssignmentV1FromProjection(projected);
    BOOST_REQUIRE(fixed);
    const auto fixedJson = nativeFixedRoleAssignmentV1ToJson(*fixed);
    BOOST_TEST_MESSAGE("Wan geometry role=" << role
                       << " fixed JSON=" << fixedJson.size());
    const auto fixedWire = nativeFixedRoleAssignmentV1ToWire(*fixed);
    BOOST_REQUIRE_LT(fixedWire.size(), fixedJson.size());
    BOOST_CHECK_LE(fixedWire.size(), 4U << 20);
    const auto reopened = nativeFixedRoleAssignmentV1FromWire(fixedWire);
    BOOST_REQUIRE(reopened);
    BOOST_CHECK_EQUAL(reopened->digest(), fixed->digest());
    BOOST_CHECK(reopened->matchesExecutionTemplate(projected));
    auto wrongRole = projected.assemblyContract();
    wrongRole.nodeIndices.pop_back();
    BOOST_CHECK_THROW(validateNativeOnnxEntrySelection(execution, wrongRole),
                      std::invalid_argument);
    BOOST_TEST_MESSAGE("Wan geometry role=" << role << " fixed wire=" << fixedWire.size()
                       << " owned CALL nodes=" << reopened->roleOwner()->nodeIndices.size());

    const auto sourceName = nativeFixedRoleSourceContentName(projected, *fixed)
      .representationPrefix(ndn::Name(sealing.requesterIdentity), std::string(64, 'a')).append("DATA");
    const NativeFixedRoleSourceV1 sourceRef{
      sourceName.toUri(ndn::name::UriFormat::CANONICAL), nativePlanningDigest(fixedWire),
      fixedWire.size(), {}};
    const auto plain = nativeSelectionInvocationV1ToJson(projected, *fixed, &sourceRef);
    const auto capabilityWire = ndn_service_framework::selectionGatedUnhex(
      projected.groupCapabilityV1);
    const auto capability = ProviderGroupCoordinator::decodeCapability(capabilityWire);
    BOOST_CHECK_EQUAL(capability.operationCount(), execution.dependencies.size());
    BOOST_CHECK_LT(capabilityWire.size(), 1U << 20);
    BOOST_TEST_MESSAGE("Wan geometry role=" << role << " expanded invocation=" << plain.size()
                       << " group capability=" << capabilityWire.size()
                       << " operation runs=" << capability.operationRuns.size()
                       << " fetch=" << projected.dataflow.mustFetch.size()
                       << " publish=" << projected.dataflow.mayPublish.size());
    BOOST_CHECK_LT(plain.size(), (vaePath ? 8U : 4U) << 20);
    std::string wire;
    BOOST_CHECK_NO_THROW(wire = nativeSelectionInvocationV2ToJson(projected, *fixed, &sourceRef));
    if (!wire.empty()) {
      BOOST_TEST_MESSAGE("Wan geometry role=" << role << " compact invocation=" << wire.size());
      BOOST_CHECK_LT(wire.size(), 4U << 20);
      BOOST_CHECK_NO_THROW(validateNativeSelectionInvocationBindingShapeV1(nativeParseJson(wire)));
      std::istringstream stream(wire);
      const auto decoded = nativeSelectionInvocationV1FromJson(stream, role, *reopened);
      BOOST_CHECK(nativeDataflowJson(decoded.dataflow) == nativeDataflowJson(projected.dataflow));
      BOOST_CHECK_EQUAL(decoded.groupCapabilityV1, projected.groupCapabilityV1);
    }
    const auto checkOperations = [&](const auto& endpoints) {
      for (const auto& endpoint : endpoints) {
        if (endpoint.sourceKind != "ROLE") continue;
        const auto operation = capability.operation(endpoint.round);
        BOOST_CHECK_EQUAL(operation.kind, endpoint.operation);
        BOOST_CHECK_EQUAL(operation.tensorLayoutDigest, nativePlanningDigest(nativeCanonicalJson(
          NativeJson{{"source", endpoint.layoutDigest}, {"target", endpoint.targetLayoutDigest}})));
        BOOST_CHECK_EQUAL(operation.producerRanks.size(), 1);
        BOOST_CHECK_EQUAL(operation.producerRanks.front(), std::to_string(endpoint.producerRank));
        std::vector<std::string> consumerRanks;
        for (const auto& consumer : endpoint.consumerRoles) {
          const auto& provider = proposal.providerByRole.at(consumer);
          const auto member = std::find_if(capability.orderedMembers.begin(),
            capability.orderedMembers.end(),
            [&](const auto& entry) { return entry.provider == provider; });
          BOOST_REQUIRE(member != capability.orderedMembers.end());
          consumerRanks.push_back(std::to_string(member->rank));
        }
        std::sort(consumerRanks.begin(), consumerRanks.end());
        BOOST_CHECK(operation.consumerRanks == consumerRanks);
      }
    };
    checkOperations(projected.dataflow.mayPublish);
    checkOperations(projected.dataflow.mustFetch);

    // Rebuild the file-backed worker boundary from the official CALL port
    // cover. A native SUM is outside the materialized ONNX role graph.
    auto workerRecipe = *reopened->roleOwner();
    workerRecipe.materializedRole = true;
    std::iota(workerRecipe.nodeIndices.begin(), workerRecipe.nodeIndices.end(), 0);
    if (workerRecipe.roleKind != "COMPONENT_SET")
      workerRecipe.layerEnd = workerRecipe.nodeIndices.size();
    workerRecipe.expectedInputs.clear();
    workerRecipe.expectedOutputs.clear();
    auto inputNames = NativeJson::array();
    auto outputNames = NativeJson::array();
    for (const auto& [name, port] : workerInputs.at(role)) {
      workerRecipe.expectedInputs.push_back(port);
      inputNames.push_back(name);
    }
    for (const auto& [name, port] : workerOutputs.at(role)) {
      workerRecipe.expectedOutputs.push_back(port);
      outputNames.push_back(name);
    }
    workerRecipe.recipeDigest = nativePlanningDigest(canonicalNativeOnnxRecipeJson(workerRecipe));
    const auto graphDigest = nativePlanningDigest("metadata-only file identity");
    const auto requestMetadata = buildNativeOnnxWorkerRequestMetadata(workerRecipe, 1, graphDigest);
    const auto validated = validateNativeOnnxWorkerMetadata(requestMetadata);
    BOOST_REQUIRE_MESSAGE(validated.ok, validated.failureMessage);
    const auto resultMetadata = nativeCanonicalJson(NativeJson{
      {"inputNames", inputNames}, {"outputNames", outputNames},
      {"schema", kNativeOnnxAssemblyResultSchema}, {"modelDigest", graphDigest},
      {"nodeCount", workerRecipe.nodeIndices.size()}});
    BOOST_TEST_MESSAGE("Wan geometry role=" << role << " worker inputs=" << inputNames.size()
                       << " worker outputs=" << outputNames.size()
                       << " request metadata bytes=" << requestMetadata.size()
                       << " result metadata bytes=" << resultMetadata.size());
    // Use the existing v1 header, FD-backed bit, and incremental request
    // decoder without creating a large weight file or starting ORT.
    auto requestFrame = composeNativeOnnxWorkerRequest("", {0}, {}, false);
    requestFrame.resize(33);
    for (unsigned byte = 0; byte < 8; ++byte)
      requestFrame[8 + byte] = static_cast<std::uint8_t>(
        static_cast<std::uint64_t>(requestMetadata.size()) >> (8 * byte));
    requestFrame[32] = 2;
    requestFrame.insert(requestFrame.end(), requestMetadata.begin(), requestMetadata.end());
    NativeOnnxRequestDecoder requestDecoder;
    BOOST_CHECK(requestDecoder.feed(requestFrame.data(), requestFrame.size()) ==
                NativeOnnxRequestDecoder::Result::Complete);
    std::vector<std::uint8_t> resultFrame;
    BOOST_CHECK_NO_THROW(resultFrame = composeNativeOnnxWorkerResponse(
      kNativeOnnxWorkerDigestOnlyStatus, resultMetadata, {}));
    if (!resultFrame.empty()) {
      NativeOnnxResponseDecoder responseDecoder;
      BOOST_CHECK(responseDecoder.feed(resultFrame.data(), resultFrame.size()) ==
                  NativeOnnxResponseDecoder::Result::Complete);
      BOOST_CHECK_EQUAL(responseDecoder.header().metadataLength, resultMetadata.size());
    }


    // Size ordinary exact Data with this admitted fixture's RSA key and names.
    // The compact encoder is exercised for one payload, then packet sizes are
    // bounded using the last segment name for each object and a full wire-size
    // allowance for its manifest.
    constexpr std::uint64_t SEGMENT_BYTES = 7000;
    constexpr std::uint64_t DEPLOYMENT_SEGMENT_BYTES = 7600;
    BOOST_REQUIRE(!projected.dataflow.mayPublish.empty());
    const auto& sampleEndpoint = projected.dataflow.mayPublish.front();
    const auto operation = capability.operation(sampleEndpoint.round);
    const auto sampleName = tensorObjectSegmentName(sampleEndpoint, 0);
    const auto makeProbe = [&](std::uint64_t chunk, const ndn::security::Certificate& certificate) {
      ProviderGroupCoordinator sizingCoordinator(keys.options());
      sizingCoordinator.createCapability(capability.requestId, capability.attemptId,
        capability.planDigest, capability.groupId, capability.epoch, capability.orderedMembers,
        {operation}, capability.maxInflightBytes, capability.noProgressMs,
        capability.hardDeadlineMs);
      const auto probe = sizingCoordinator.sealOperation(operation,
        std::to_string(sampleEndpoint.producerRank), sampleEndpoint.layoutDigest,
        sampleEndpoint.targetLayoutDigest, sampleEndpoint.tensorDigest,
        {ProviderGroupBytes(chunk, 0x5a)}, now, {sampleName});
      ndn::Data data{ndn::Name(sampleName)};
      data.setFreshnessPeriod(ndn::time::milliseconds(60000));
      data.setContent(ProviderGroupCoordinator::encodeSegmentsCompact(probe).at(0));
      chain.sign(data, ndn::security::signingByCertificate(certificate));
      return data;
    };
    auto signedProbe = makeProbe(SEGMENT_BYTES, certificates.at(proposal.providerByRole.at(role)));
    const auto rank = std::to_string(projected.assemblyContract().tensorParallelRank);
    const ndn::Name deployedProvider(
      std::string(shortClip ? "/spec271/wan22/provider-" : "/ndnsf-test/wan/provider-") + rank);
    const auto deployedCertificate = chain.createIdentity(deployedProvider, ndn::RsaKeyParams(2048))
      .getDefaultKey().getDefaultCertificate();
    auto deployedProbe = makeProbe(SEGMENT_BYTES, deployedCertificate);
    auto largerProbe = makeProbe(DEPLOYMENT_SEGMENT_BYTES, deployedCertificate);
    const std::string publicId = std::string(32, 'a') + "-" +
      std::to_string(std::numeric_limits<std::uint64_t>::max());
    const auto deployedRequest = ndn::Name("/NDNSF/DI/REQUEST").append(publicId).toUri();
    std::uint64_t diskUpperBound = 0;
    std::uint64_t largestObjectBound = 0;
    std::uint64_t deployedDiskLowerBound = 0;
    std::uint64_t deployedDiskUpperBound = 0;
    std::uint64_t deployedLargestObject = 0;
    std::uint64_t largerDiskUpperBound = 0;
    std::uint64_t largerLargestObject = 0;
    std::uint64_t largestSegmentCount = 0;
    for (const auto& endpoint : projected.dataflow.mayPublish) {
      const auto& slot = *outputByDependency.at(endpoint.dependencyId);
      BOOST_REQUIRE_EQUAL(slot.dtype, "float32");
      BOOST_REQUIRE(endpoint.bundleTensorNames.empty() ||
                    endpoint.bundleTensorNames == std::vector<std::string>{slot.slotId});
      std::uint64_t bytes = sizeof(float);
      for (const auto& dim : slot.shape) bytes *= std::get<std::int64_t>(dim);
      const auto payload = tensorBundleEncodedSize({{slot.slotId.size(), slot.shape.size(), bytes}});
      const auto segments = 1 + (payload - 1) / SEGMENT_BYTES;
      BOOST_REQUIRE_LE(segments, endpoint.segmentCount);
      signedProbe.setName(ndn::Name(tensorObjectSegmentName(endpoint, segments - 1)));
      const auto packetWire = signedProbe.wireEncode().size();
      BOOST_CHECK_LE(packetWire, ndn::MAX_NDN_PACKET_SIZE);
      const auto objectWire =
        payload + segments * (packetWire - SEGMENT_BYTES) + ndn::MAX_NDN_PACKET_SIZE;
      largestObjectBound = std::max(largestObjectBound, objectWire);
      diskUpperBound += objectWire + 2 * sizeof(std::uint64_t) * (segments + 1);

      auto deployedEndpoint = endpoint;
      deployedEndpoint.requestId = deployedRequest;
      deployedEndpoint.publicRequestId = publicId;
      deployedEndpoint.producerRole = shortClip
        ? std::string(vaePath ? "vae" : "dit") + "/rank-" + rank
        : "/dit/split/rank-" + rank;
      deployedEndpoint.producerNamespace = deployedProvider.toUri();
      NativePlanProjectionBuilder::certifyEndpoint(deployedEndpoint);
      deployedProbe.setName(ndn::Name(tensorObjectSegmentName(deployedEndpoint, segments - 1)));
      const auto deployedWire = deployedProbe.wireEncode().size();
      BOOST_CHECK_LE(deployedWire, ndn::MAX_NDN_PACKET_SIZE);
      const auto deployedObjectWire =
        payload + segments * (deployedWire - SEGMENT_BYTES) + ndn::MAX_NDN_PACKET_SIZE;
      deployedLargestObject = std::max(deployedLargestObject, deployedObjectWire);
      constexpr auto FILE_ENTRY_BYTES = 2 * sizeof(std::uint64_t);
      deployedDiskUpperBound += deployedObjectWire + FILE_ENTRY_BYTES * (segments + 1);
      // Omit the manifest and the first and last segments. The first may
      // be inlined, and the final segment can be shorter. Every remaining
      // full-sized segment has at least the wire size of segment one.
      if (segments > 2) {
        deployedProbe.setName(ndn::Name(tensorObjectSegmentName(deployedEndpoint, 1)));
        deployedDiskLowerBound += (segments - 2) *
          (deployedProbe.wireEncode().size() + FILE_ENTRY_BYTES);
      }
      const auto largerCount = 1 + (payload - 1) / DEPLOYMENT_SEGMENT_BYTES;
      BOOST_REQUIRE_LE(largerCount, endpoint.segmentCount);
      largestSegmentCount = std::max(largestSegmentCount, largerCount);
      largerProbe.setName(ndn::Name(tensorObjectSegmentName(deployedEndpoint, largerCount - 1)));
      const auto largerWire = largerProbe.wireEncode().size();
      BOOST_CHECK_LE(largerWire, ndn::MAX_NDN_PACKET_SIZE);
      const auto largerObject =
        payload + largerCount * (largerWire - DEPLOYMENT_SEGMENT_BYTES) + ndn::MAX_NDN_PACKET_SIZE;
      largerLargestObject = std::max(largerLargestObject, largerObject);
      largerDiskUpperBound += largerObject + FILE_ENTRY_BYTES * (largerCount + 1);
    }
    BOOST_TEST_MESSAGE("Wan geometry role=" << role << " fixture RSA signed-object bound="
                       << largestObjectBound << " single-child disk bound=" << diskUpperBound);
    BOOST_CHECK_LE(largestObjectBound, 64ULL << 20);
    BOOST_CHECK_LE(deployedLargestObject, 64ULL << 20);
    BOOST_CHECK_LE(deployedDiskLowerBound, deployedDiskUpperBound);
    BOOST_CHECK_LE(largerLargestObject, 64ULL << 20);
    BOOST_TEST_MESSAGE("Wan deployment Provider=" << deployedProvider
                       << " RSA signed-object bound=" << deployedLargestObject
                       << " single-child disk lower=" << deployedDiskLowerBound
                       << " upper=" << deployedDiskUpperBound
                       << " 7600-byte segment object bound=" << largerLargestObject
                       << " segments=" << largestSegmentCount
                       << " disk upper=" << largerDiskUpperBound);
    if (shortClip && vaePath)
      BOOST_CHECK_GT(largestSegmentCount, 4096U);
    if (shortClip || vaePath) {
      BOOST_CHECK_LE(largerDiskUpperBound, 128ULL << 30);
    }
    else {
      BOOST_CHECK_LE(diskUpperBound, 128ULL << 30);
      if (rank == "0")
        BOOST_CHECK_GT(deployedDiskLowerBound, 128ULL << 30);
      BOOST_CHECK_LE(largerDiskUpperBound, 128ULL << 30);
    }
  }
}

BOOST_AUTO_TEST_CASE(ProjectionBuilderDerivesApplicationInputAndDependencyReadiness)
{
  const auto f = oracle();
  for (const auto& name : {"cpu", "rank_cover"}) {
    const auto sample = std::find_if(f.at("seal_cases").begin(), f.at("seal_cases").end(),
      [&](const auto& value) { return value.at("name") == name; });
    BOOST_REQUIRE(sample != f.at("seal_cases").end());
    Input input(f, *sample);
    const bool single = input.roles.size() == 1;
    if (single) {
      input.split.inputIngressRole = input.split.resultEgressRole = input.roles.front().role;
      input.split.candidateDigest = input.split.computedDigest();
    }
    const auto now = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count());
    auto proposal = NativePreSplitFirstPlacement().proposeRoles(input.context, input.ackDigest, input.roles, input.offers, now);
    auto execution = input.split.executionPlan;
    execution.serviceName = input.context.serviceName; execution.modelName = input.inspected.descriptor.modelName;
    execution.roles.clear();
    NativePlanSealingInputs sealing;
    sealing.requesterIdentity = "/requester"; sealing.protectionEpoch = input.roles.front().protectionEpoch;
    sealing.expiresAtMs = input.context.deadlineMs;
    auto& artifacts = sealing.artifacts;
    artifacts.requestId = input.context.requestId; artifacts.attempt = input.context.attempt;
    artifacts.modelDigest = input.inspected.descriptor.contentDigest; artifacts.graphDigest = input.context.graphDigest;
    artifacts.canonicalGraphDigest = input.inspected.canonicalGraphDigest;
    artifacts.manifestDigest = input.inspected.modelManifestDigest; artifacts.recipeDigest = input.roles.front().recipeDigest;
    for (const auto& role : proposal.roles) {
      execution.roles.push_back(role.selectedRole);
      artifacts.sourceByRole[role.selectedRole] = "/catalog/source";
      artifacts.artifactDigestByRole[role.selectedRole] = role.artifactDigest;
    }
    for (std::size_t i = 0; i < input.roles.size(); ++i) sealing.assemblyByRole.emplace(std::to_string(i), input.roles[i]);
    NativeProjectionContext context{now, 1000, 4096};
    if (single) { context.logicalInputDigest = nativePlanningDigest("input"); context.inputLayoutDigest = nativePlanningDigest("input-layout"); }
    else {
      NativeDependencySpec dependency;
      dependency.producers = {execution.roles.front()}; dependency.consumers = {execution.roles.back()};
      dependency.keyScope = "activation"; dependency.tensors = {"hidden", "mask"};
      dependency.operationKind = "ACTIVATION";
      execution.dependencies = {dependency};
      context.dependencies[0] = {"group", "epoch", {{proposal.providerByRole.at(execution.roles.front()), proposal.providerByRole.at(execution.roles.front())}}, 7};
    }
    const auto seal = [&](const NativeExecutionPlan& plan) {
      return projectionPlan(NativePlanSealer::sealCore(input.inspected, input.split, proposal,
        plan, input.offers, input.ackDigest, sealing));
    };
    const auto sealed = seal(execution);
    BOOST_CHECK_EQUAL(sealed.core.modelDigest, input.inspected.descriptor.intentDigest());
    BOOST_CHECK_EQUAL(sealed.core.sourceContentDigest, input.inspected.descriptor.contentDigest);
    BOOST_CHECK(sealed.core.modelDigest != sealed.core.sourceContentDigest);
    auto foreignSource = sealing;
    foreignSource.artifacts.modelDigest = input.context.modelDigest;
    BOOST_CHECK_THROW(NativePlanSealer::sealCore(input.inspected, input.split, proposal,
      execution, input.offers, input.ackDigest, foreignSource), std::invalid_argument);
    const auto built = NativePlanProjectionBuilder::build(sealed, input.split, input.offers, context);
    std::shared_ptr<const NativeStaticProjectionLayout> layout;
    auto cachedContext = context;
    cachedContext.layoutOwner = &layout;
    const auto initial = NativePlanProjectionBuilder::build(sealed, input.split, input.offers, cachedContext);
    BOOST_REQUIRE(layout);
    for (const auto& role : execution.roles)
      BOOST_CHECK(nativeDataflowJson(initial.at(role).dataflow) == nativeDataflowJson(built.at(role).dataflow));
    const auto retainedLayout = layout;
    cachedContext.nowMs += 1;
    cachedContext.noProgressMs = 777;
    cachedContext.maxSegments = 2048;
    cachedContext.inlineFirstSegment = true;
    if (single) cachedContext.logicalInputDigest = nativePlanningDigest("new-input");
    else {
      cachedContext.dependencies.at(0).groupId = "new-group";
      cachedContext.dependencies.at(0).groupEpoch = "new-epoch";
      cachedContext.dependencies.at(0).operationIndex = 19;
    }
    const auto reused = NativePlanProjectionBuilder::build(sealed, input.split, input.offers, cachedContext);
    BOOST_CHECK(layout == retainedLayout);
    auto uncachedContext = cachedContext;
    uncachedContext.layoutOwner = nullptr;
    const auto reference = NativePlanProjectionBuilder::build(sealed, input.split, input.offers, uncachedContext);
    for (const auto& role : execution.roles) {
      BOOST_CHECK(nativeDataflowJson(reused.at(role).dataflow) == nativeDataflowJson(reference.at(role).dataflow));
      BOOST_CHECK(nativeDeviceBindingJson(reused.at(role).deviceBinding) == nativeDeviceBindingJson(reference.at(role).deviceBinding));
    }
    auto expiredCacheContext = cachedContext;
    expiredCacheContext.nowMs = sealed.core.expiresAtMs;
    BOOST_CHECK_THROW(NativePlanProjectionBuilder::build(sealed, input.split, input.offers, expiredCacheContext), std::invalid_argument);
    BOOST_CHECK_THROW(NativePlanProjectionBuilder::build(sealed, input.split, {}, cachedContext), std::invalid_argument);
    if (!single) {
      auto renamedTransport = execution;
      renamedTransport.dependencies.front().topicPrefix = "/new-request/activation";
      renamedTransport.dependencies.front().objectNameTemplate = "new-request-object";
      renamedTransport.dependencies.front().expectedSegments = 13;
      renamedTransport.dependencies.front().expectedBytes = 100000;
      const auto renamed = NativePlanProjectionBuilder::build(seal(renamedTransport), input.split, input.offers, cachedContext);
      BOOST_CHECK(layout == retainedLayout);
      BOOST_CHECK_EQUAL(renamed.at(execution.roles.front()).dataflow.mayPublish.front().producerNamespace, proposal.providerByRole.at(execution.roles.front()));
      auto invalidBinding = cachedContext;
      invalidBinding.dependencies.at(0).producerNamespaces.begin()->second.clear();
      BOOST_CHECK_THROW(NativePlanProjectionBuilder::build(sealed, input.split, input.offers, invalidBinding), std::invalid_argument);
      invalidBinding = cachedContext;
      invalidBinding.dependencies.at(0).producerNamespaces.begin()->second += "/transport";
      BOOST_CHECK_THROW(NativePlanProjectionBuilder::build(sealed, input.split, input.offers, invalidBinding), std::invalid_argument);
      invalidBinding = cachedContext;
      invalidBinding.dependencies.erase(0);
      BOOST_CHECK_THROW(NativePlanProjectionBuilder::build(sealed, input.split, input.offers, invalidBinding), std::invalid_argument);
      auto changedGeometry = execution;
      changedGeometry.dependencies.front().tensors = {"changed-tensor"};
      const auto changed = NativePlanProjectionBuilder::build(seal(changedGeometry), input.split, input.offers, cachedContext);
      BOOST_CHECK(layout != retainedLayout);
      BOOST_CHECK_EQUAL(changed.at(execution.roles.front()).dataflow.mayPublish.front().tensorId, "changed-tensor");

      // Post-admission endpoint derivation: internal step values need not be whole-role
      // inputs/outputs. This fixture does not qualify v2 offer screening or graph execution.
      auto stepExecution = execution;
      stepExecution.stepPlanVersion = NATIVE_STEP_PLAN_VERSION_V2;
      stepExecution.tensorDegree = stepExecution.roles.size();
      stepExecution.stageLayout = {{"fixture-stage", nativePlanningDigest("fixture-region"),
                                     stepExecution.roles}};
      NativeStepSlotSpec output;
      output.slotId = "out";
      output.dtype = "float32";
      output.shape = {std::int64_t(1), std::string("batch")};
      output.layoutDigest = nativePlanningDigest("step-value-layout");
      output.source = "LOCAL_STEP";
      NativeExecutionStepSpec producerStep;
      producerStep.stepId = stepExecution.roles.front() + "/produce";
      producerStep.unitId = stepExecution.roles.front();
      producerStep.operation = "CALL_SUBGRAPH";
      producerStep.artifactEntry = "fixture-producer";
      producerStep.outputSlots = {output};
      NativeStepSlotSpec remote = output;
      remote.slotId = "in";
      remote.source = "REMOTE_STEP";
      remote.producerStepId = producerStep.stepId;
      remote.producerSlotId = output.slotId;
      NativeExecutionStepSpec consumerStep;
      consumerStep.stepId = stepExecution.roles.back() + "/consume";
      consumerStep.unitId = stepExecution.roles.back();
      consumerStep.operation = "CALL_SUBGRAPH";
      consumerStep.artifactEntry = "fixture-consumer";
      consumerStep.inputSlots = {remote};
      consumerStep.outputSlots = {output};
      stepExecution.steps = {producerStep, consumerStep};
      auto& edge = stepExecution.dependencies.front();
      edge.tensors = {"internal.entry.value"};
      edge.producerStepId = producerStep.stepId;
      edge.producerSlotId = output.slotId;
      edge.consumerStepId = consumerStep.stepId;
      edge.consumerSlotId = remote.slotId;
      stepExecution.validateSteps();
      // Keep the logical source/rank candidate, but bind the final execution capabilities
      // to newly signed observations before invoking the explicit execution-plan sealer.
      NativeOfferAdmission stepAdmission(f.at("policy").dump(),
        {{f.at("key_id").get<std::string>(), f.at("public_pem").get<std::string>()}},
        f.at("candidate"));
      std::vector<NativeAdmittedOfferV3> stepOffers;
      for (auto ack : input.acks) {
        const auto payload = ack.ack.getPayload();
        auto value = nativeParseJson(std::string(payload.begin(), payload.end()));
        value["capabilities"] = std::vector<std::string>{NATIVE_STEP_PLAN_CAPABILITY_V2};
        const auto wire = resignOfferAcceptingRole(nativeCanonicalJson(value), input.roles.front().role);
        ndn::Buffer signedPayload(wire.begin(), wire.end());
        ack.ack.setPayload(signedPayload, signedPayload.size());
        stepOffers.push_back(stepAdmission.verify(ack, input.context, now));
      }
      auto stepProposal = proposal;
      stepProposal.context.requiredExecutionCapabilities = nativePlanRequiredCapabilities(input.split);
      stepProposal.offerDigestByProvider.clear();
      for (const auto& assignment : stepProposal.providerByRole) {
        const auto offer = std::find_if(stepOffers.begin(), stepOffers.end(), [&assignment] (const auto& item) {
          return item.observation().provider == assignment.second;
        });
        BOOST_REQUIRE(offer != stepOffers.end());
        stepProposal.offerDigestByProvider.emplace(assignment.second, offer->observation().offerDigest);
      }
      const auto sealStep = [&] (const NativeExecutionPlan& plan) {
        return projectionPlan(NativePlanSealer::sealCore(input.inspected, input.split, stepProposal,
          plan, stepOffers, input.ackDigest, sealing));
      };
      std::shared_ptr<const NativeStaticProjectionLayout> stepLayout;
      auto stepContext = context;
      stepContext.layoutOwner = &stepLayout;
      const auto stepSealed = sealStep(stepExecution);
      const auto sharedCore = NativePlanSealer::shareFixedCore(stepSealed.core);
      BOOST_REQUIRE(sharedCore.fixedCoreOwner);
      BOOST_CHECK(sharedCore.fixedCoreOwner->matches(sharedCore));
      BOOST_CHECK_EQUAL(sharedCore.coreDigest, stepSealed.core.coreDigest);
      auto changedCore = sharedCore;
      changedCore.executionPlan.steps.front().artifactEntry = "unsealed-fixed-entry";
      BOOST_CHECK(!sharedCore.fixedCoreOwner->matches(changedCore));
      BOOST_CHECK_THROW(changedCore.validate(), std::invalid_argument);
      changedCore = sharedCore;
      changedCore.executionPlan.stageLayout.front().sourceRegionDigest =
        nativePlanningDigest("unsealed-fixed-region");
      BOOST_CHECK(!sharedCore.fixedCoreOwner->matches(changedCore));
      BOOST_CHECK_THROW(changedCore.validate(), std::invalid_argument);
      const auto exact = NativePlanProjectionBuilder::build(stepSealed, input.split,
        stepOffers, stepContext);
      const auto& published = exact.at(producerStep.unitId).dataflow.mayPublish;
      const auto& fetched = exact.at(consumerStep.unitId).dataflow.mustFetch;
      BOOST_REQUIRE_EQUAL(published.size(), 1u);
      BOOST_REQUIRE_EQUAL(fetched.size(), 1u);
      BOOST_REQUIRE_EQUAL(published.front().bundleTensorNames.size(), 1u);
      BOOST_CHECK_EQUAL(published.front().bundleTensorNames.front(), "internal.entry.value");
      BOOST_CHECK(published.front().bundleTensorNames == fetched.front().bundleTensorNames);
      BOOST_CHECK_EQUAL(published.front().layoutDigest, output.layoutDigest);
      BOOST_CHECK_EQUAL(published.front().targetLayoutDigest, output.layoutDigest);
      BOOST_CHECK_EQUAL(fetched.front().layoutDigest, output.layoutDigest);
      auto tampered = stepSealed;
      tampered.core.executionPlan.steps.front().artifactEntry = "unsealed-entry";
      BOOST_CHECK_THROW(tampered.validate(), std::invalid_argument);
      tampered = stepSealed;
      tampered.core.executionPlan.stageLayout.front().sourceRegionDigest =
        nativePlanningDigest("unsealed-region");
      BOOST_CHECK_THROW(tampered.validate(), std::invalid_argument);
      const auto exactLayout = stepLayout;
      stepContext.dependencies.at(0).groupEpoch = "refreshed-step-epoch";
      const auto refreshed = NativePlanProjectionBuilder::build(stepSealed, input.split,
        stepOffers, stepContext);
      BOOST_CHECK(stepLayout == exactLayout);
      BOOST_CHECK_EQUAL(refreshed.at(producerStep.unitId).dataflow.mayPublish.front().groupEpoch,
                        "refreshed-step-epoch");
      auto changedPorts = stepExecution;
      const auto changedLayout = nativePlanningDigest("changed-step-value-layout");
      changedPorts.steps.front().outputSlots.front().layoutDigest = changedLayout;
      changedPorts.steps.back().inputSlots.front().layoutDigest = changedLayout;
      changedPorts.validateSteps();
      const auto portChanged = NativePlanProjectionBuilder::build(sealStep(changedPorts), input.split,
        stepOffers, stepContext);
      BOOST_CHECK(sealStep(changedPorts).core.coreDigest != stepSealed.core.coreDigest);
      BOOST_CHECK(stepLayout != exactLayout);
      BOOST_CHECK_EQUAL(portChanged.at(producerStep.unitId).dataflow.mayPublish.front().layoutDigest,
                        changedLayout);
      auto wrongPort = stepExecution;
      wrongPort.dependencies.front().producerSlotId = "absent";
      stepLayout = exactLayout;
      BOOST_CHECK_THROW(NativePlanProjectionBuilder::build(sealStep(wrongPort), input.split,
        stepOffers, stepContext), std::invalid_argument);
      auto wrongType = stepExecution;
      wrongType.steps.back().inputSlots.front().dtype = "int64";
      BOOST_CHECK_THROW(NativePlanProjectionBuilder::build(sealStep(wrongType), input.split,
        stepOffers, stepContext), std::invalid_argument);
      auto wrongOrigin = stepExecution;
      wrongOrigin.steps.front().outputSlots.front().source = "EPOCH_INPUT";
      BOOST_CHECK_THROW(NativePlanProjectionBuilder::build(sealStep(wrongOrigin), input.split,
        stepOffers, stepContext), std::invalid_argument);
    }
    recordProjectionOracle(built);
    BOOST_REQUIRE_EQUAL(built.size(), execution.roles.size());
    const auto& first = built.at(execution.roles.front()).dataflow;
    const auto& last = built.at(execution.roles.back()).dataflow;
    BOOST_CHECK(last.terminalResponseOwner);
    if (single) {
      BOOST_REQUIRE_EQUAL(first.mustFetch.size(), 1);
      BOOST_CHECK_EQUAL(first.mustFetch.front().sourceKind, "APPLICATION_INPUT");
      BOOST_CHECK_EQUAL(first.mustFetch.front().tensorDigest, context.logicalInputDigest);
      BOOST_CHECK_EQUAL(first.mustFetch.front().targetLayoutDigest, context.inputLayoutDigest);
      BOOST_CHECK_EQUAL(first.mustFetch.front().hardDeadlineMs, sealed.core.expiresAtMs - now);
      auto missing = context; missing.logicalInputDigest.clear();
      BOOST_CHECK_THROW(NativePlanProjectionBuilder::build(sealed, input.split, input.offers, missing), std::invalid_argument);
    }
    else {
      BOOST_CHECK(!first.terminalResponseOwner);
      BOOST_REQUIRE_EQUAL(first.mayPublish.size(), 2);
      BOOST_REQUIRE_EQUAL(last.mustFetch.size(), 2);
      BOOST_REQUIRE_EQUAL(last.waitFor.size(), 1);
      BOOST_CHECK_EQUAL(last.waitFor.front().mode, "ALL");
      {
        ndn::security::KeyChain keyChain("pib-memory:group-projection", "tpm-memory:group-projection");
        const auto certificates = groupCertificates(input, keyChain);
        NativeOfferAdmission admission(f.at("policy").dump(),
          {{f.at("key_id").get<std::string>(), f.at("public_pem").get<std::string>()}}, f.at("candidate"));
        NativeGroupKeyAdmission keys(admission, input.acks, input.context, now);
        // A locator descendant may be advertised, but cannot replace the
        // sealed assignment's complete Producer when allocating tensor Names.
        auto descendantAcks = input.acks;
        auto descendantOffer = descendantAcks.front().ack.getSelectionInputKeyOffer();
        descendantOffer.setField("ndnsfDataV1EndpointPrefix",
          descendantOffer.getFields().at("recipient") + "/transport");
        descendantAcks.front().ack.setSelectionInputKeyOffer(descendantOffer);
        NativeGroupKeyAdmission descendantKeys(admission, descendantAcks, input.context, now);
        BOOST_CHECK_EXCEPTION(NativeGroupProjectionBuilder::build(sealed, input.split,
          descendantKeys, NativeProjectionContext{now, 1000, 4096}), std::invalid_argument,
          [](const std::invalid_argument& error) {
            return std::string(error.what()) ==
              "advertised tensor endpoint differs from the actual Producer";
          });
        const auto original = proposal.providerByRole;
        const auto preparedRole = [&](auto& prepared, const std::string& selectedRole) -> NativeSelectionRoleV3& {
          const auto selected = std::find_if(proposal.roles.begin(), proposal.roles.end(),
            [&](const auto& role) { return role.selectedRole == selectedRole; });
          if (selected == proposal.roles.end())
            throw std::runtime_error("prefetch fixture placement role is missing");
          const auto found = std::find_if(prepared.assemblyByRole.begin(), prepared.assemblyByRole.end(),
            [&](const auto& entry) {
              return entry.second.role == selected->role && entry.second.rank == selected->rank;
            });
          if (found == prepared.assemblyByRole.end())
            throw std::runtime_error("prefetch fixture selected role is missing");
          return found->second;
        };
        const auto withPrefetchContracts = [&](auto& prepared, auto& placement) {
          auto& source = preparedRole(prepared, execution.roles.front());
          auto& target = preparedRole(prepared, execution.roles.back());
          source.expectedOutputs = {{"hidden", "float32", {1, 8}}, {"mask", "uint8", {1}}};
          source.expectedInputs = {{"source-input", "float32", {1, 8}}};
          target.expectedInputs = source.expectedOutputs;
          for (auto& role : placement.roles) {
            const auto& metadata = preparedRole(prepared, role.selectedRole);
            role.expectedInputs = metadata.expectedInputs;
            role.expectedOutputs = metadata.expectedOutputs;
          }
        };
        NamedTensor hidden;
        hidden.name = "hidden"; hidden.elementType = TensorElementType::Float32;
        hidden.shape = {1, 8}; hidden.payload.resize(32);
        NamedTensor mask;
        mask.name = "mask"; mask.elementType = TensorElementType::UInt8;
        mask.shape = {1}; mask.payload = {1};
        const auto actualBundleBytes = encodeTensorBundle({hidden, mask}).size();
        NativeProjectionContext prefetchContext{now, 1000, 4096};
        const auto sourceProvider = original.at(execution.roles.front());
        const auto targetProvider = original.at(execution.roles.back());
        prefetchContext.tensorSegmentBytesByProvider[sourceProvider] = 7000;
        prefetchContext.tensorSegmentBytesByProvider[targetProvider] = 4000;
        auto prefetchSealing = sealing;
        auto prefetchProposal = proposal;
        withPrefetchContracts(prefetchSealing, prefetchProposal);
        auto prefetchExecution = execution;
        for (auto& dependency : prefetchExecution.dependencies) {
          dependency.topicPrefix = "/tensor";
          dependency.objectNameTemplate =
            "{producerProvider}/NDNSF/DI/DATA/{sessionId}/{keyScope}/{producerRole}/{sequence}";
        }
        const auto prefetchSealed = projectionPlan(NativePlanSealer::sealCore(
          input.inspected, input.split, prefetchProposal, prefetchExecution, input.offers,
          input.ackDigest, prefetchSealing));
        const auto prefetchGroups = NativeGroupProjectionBuilder::build(
          prefetchSealed, input.split, keys, prefetchContext, 2U << 20);
        for (const auto& endpoint : prefetchGroups.at(execution.roles.front()).dataflow.mayPublish) {
          BOOST_CHECK_EQUAL(endpoint.prefetchBundleBytes, actualBundleBytes);
          BOOST_CHECK_EQUAL(endpoint.prefetchSegmentBytes, 7000U);
        }
        const auto chunk = std::max<std::size_t>(1, actualBundleBytes / 34);
        auto manifestContext = prefetchContext;
        manifestContext.inlineFirstSegment = true;
        manifestContext.requireTensorSegmentManifests = true;
        manifestContext.tensorSegmentBytesByProvider[sourceProvider] = chunk;
        manifestContext.manifestSegmentBytesByProvider = {{sourceProvider, chunk},
                                                         {targetProvider, 4000}};
        const auto manifestGroups = NativeGroupProjectionBuilder::build(
          prefetchSealed, input.split, keys, manifestContext, 2U << 20);
        const auto& publishedManifest =
          manifestGroups.at(execution.roles.front()).dataflow.mayPublish.front();
        const auto& fetchedManifest =
          manifestGroups.at(execution.roles.back()).dataflow.mustFetch.front();
        BOOST_REQUIRE(publishedManifest.segmentManifest);
        BOOST_REQUIRE(fetchedManifest.segmentManifest);
        BOOST_CHECK(*publishedManifest.segmentManifest == *fetchedManifest.segmentManifest);
        BOOST_CHECK_EQUAL(publishedManifest.segmentManifest->sourceSegments,
                          1 + (actualBundleBytes - 1) / chunk);
        BOOST_CHECK_EQUAL(publishedManifest.segmentManifest->segmentPayloadBytes, chunk);
        BOOST_CHECK(!publishedManifest.inlineFirstSegment);
        BOOST_CHECK_EQUAL(publishedManifest.prefetchBundleBytes, 0U);
        for (const auto& endpoint : manifestGroups.at(execution.roles.front()).dataflow.mayPublish) {
          BOOST_CHECK(endpoint.segmentManifest.has_value());
        }
        for (const auto& role : execution.roles) {
          const auto projection = NativePlanSealer::project(prefetchSealed, original.at(role),
            manifestGroups.at(role));
          const auto fixed = nativeFixedRoleAssignmentV1FromProjection(projection);
          const auto fixedSource = nativeFixedRoleAssignmentV1ToJson(*fixed);
          BOOST_CHECK(fixedSource.find("segment_manifest_v1") == std::string::npos);
          std::istringstream fixedInput(fixedSource);
          const auto restored = nativeFixedRoleAssignmentV1FromJson(fixedInput);
          std::istringstream invocation(nativeSelectionInvocationV2ToJson(projection, *fixed));
          const auto decoded = nativeSelectionInvocationV1FromJson(invocation, role, *restored);
          const auto& endpoint = role == execution.roles.front()
            ? decoded.dataflow.mayPublish.front() : decoded.dataflow.mustFetch.front();
          BOOST_REQUIRE(endpoint.segmentManifest);
          BOOST_CHECK(*endpoint.segmentManifest == *publishedManifest.segmentManifest);
          BOOST_CHECK(!endpoint.inlineFirstSegment);
        }

        auto shortManifestContext = manifestContext;
        const auto twoSegmentChunk = (actualBundleBytes + 1) / 2;
        shortManifestContext.tensorSegmentBytesByProvider[sourceProvider] = twoSegmentChunk;
        shortManifestContext.manifestSegmentBytesByProvider[sourceProvider] = twoSegmentChunk;
        const auto shortManifestGroups = NativeGroupProjectionBuilder::build(
          prefetchSealed, input.split, keys, shortManifestContext, 2U << 20);
        const auto& shortPublication =
          shortManifestGroups.at(execution.roles.front()).dataflow.mayPublish.front();
        const auto& shortRead =
          shortManifestGroups.at(execution.roles.back()).dataflow.mustFetch.front();
        BOOST_REQUIRE(shortPublication.segmentManifest);
        BOOST_REQUIRE(shortRead.segmentManifest);
        BOOST_CHECK_EQUAL(shortPublication.segmentManifest->sourceSegments, 2U);
        BOOST_CHECK(*shortRead.segmentManifest == *shortPublication.segmentManifest);

        auto overLimitManifestContext = shortManifestContext;
        overLimitManifestContext.maxSegments = 1;
        BOOST_CHECK_THROW(NativeGroupProjectionBuilder::build(
          prefetchSealed, input.split, keys, overLimitManifestContext, 2U << 20),
          std::invalid_argument);

        auto singleSegmentContext = shortManifestContext;
        singleSegmentContext.tensorSegmentBytesByProvider[sourceProvider] = actualBundleBytes;
        singleSegmentContext.manifestSegmentBytesByProvider[sourceProvider] = actualBundleBytes;
        const auto singleSegmentGroups = NativeGroupProjectionBuilder::build(
          prefetchSealed, input.split, keys, singleSegmentContext, 2U << 20);
        const auto& singlePublication =
          singleSegmentGroups.at(execution.roles.front()).dataflow.mayPublish.front();
        const auto& singleRead =
          singleSegmentGroups.at(execution.roles.back()).dataflow.mustFetch.front();
        BOOST_CHECK(!singlePublication.segmentManifest);
        BOOST_CHECK_EQUAL(singlePublication.segmentCount, 1U);
        BOOST_CHECK_EQUAL(singleRead.segmentCount, 1U);

        auto scopedManifestContext = manifestContext;
        scopedManifestContext.segmentManifestDependencyId = "different-dependency";
        BOOST_CHECK_THROW(NativeGroupProjectionBuilder::build(
          prefetchSealed, input.split, keys, scopedManifestContext, 2U << 20),
          std::invalid_argument);
        scopedManifestContext.requireTensorSegmentManifests = false;
        const auto scopedManifestGroups = NativeGroupProjectionBuilder::build(
          prefetchSealed, input.split, keys, scopedManifestContext, 2U << 20);
        BOOST_CHECK(!scopedManifestGroups.at(execution.roles.front())
                       .dataflow.mayPublish.front().segmentManifest);

        // The legacy sizing declaration alone cannot opt a consumer into proof mode.
        manifestContext.manifestSegmentBytesByProvider.erase(targetProvider);
        BOOST_CHECK_THROW(NativeGroupProjectionBuilder::build(
          prefetchSealed, input.split, keys, manifestContext, 2U << 20),
          std::invalid_argument);
        manifestContext.requireTensorSegmentManifests = false;
        const auto partialManifestGroups = NativeGroupProjectionBuilder::build(
          prefetchSealed, input.split, keys, manifestContext, 2U << 20);
        const auto& legacyEndpoint =
          partialManifestGroups.at(execution.roles.front()).dataflow.mayPublish.front();
        BOOST_CHECK(!legacyEndpoint.segmentManifest);
        BOOST_CHECK(legacyEndpoint.inlineFirstSegment);

        auto legacyContext = prefetchContext;
        legacyContext.tensorSegmentBytesByProvider.erase(targetProvider);
        const auto legacyGroups = NativeGroupProjectionBuilder::build(
          prefetchSealed, input.split, keys, legacyContext, 2U << 20);
        for (const auto& endpoint : legacyGroups.at(execution.roles.front()).dataflow.mayPublish)
          BOOST_CHECK_EQUAL(endpoint.prefetchBundleBytes, 0U);
        // A dynamic contract requires an exact current-input estimate with
        // the same complete member set; unrelated hints remain unknown.
        auto dynamicSealing = prefetchSealing;
        auto dynamicProposal = prefetchProposal;
        preparedRole(dynamicSealing, execution.roles.front()).expectedOutputs[0].shape[1] = "seq";
        preparedRole(dynamicSealing, execution.roles.back()).expectedInputs[0].shape[1] = "seq";
        for (auto& role : dynamicProposal.roles) {
          const auto& metadata = preparedRole(dynamicSealing, role.selectedRole);
          role.expectedInputs = metadata.expectedInputs;
          role.expectedOutputs = metadata.expectedOutputs;
        }
        const auto dynamicSealed = projectionPlan(NativePlanSealer::sealCore(
          input.inspected, input.split, dynamicProposal, execution, input.offers,
          input.ackDigest, dynamicSealing));
        auto dynamicContext = prefetchContext;
        dynamicContext.tensorPrefetchByDependency[0] = {actualBundleBytes, {"hidden", "mask"}};
        const auto dynamicGroups = NativeGroupProjectionBuilder::build(
          dynamicSealed, input.split, keys, dynamicContext, 2U << 20);
        BOOST_CHECK_EQUAL(dynamicGroups.at(execution.roles.front()).dataflow.mayPublish.front()
          .prefetchBundleBytes, actualBundleBytes);
        dynamicContext.tensorPrefetchByDependency[0].tensorNames = {"foreign"};
        const auto foreignGroups = NativeGroupProjectionBuilder::build(
          dynamicSealed, input.split, keys, dynamicContext, 2U << 20);
        BOOST_CHECK_EQUAL(foreignGroups.at(execution.roles.front()).dataflow.mayPublish.front()
          .prefetchBundleBytes, 0U);
        {
          // A small deployment may place both stages in one Provider.  The
          // group contract must remain role-scoped even though its member
          // list and wrapped key projection contain one Provider identity.
          auto colocated = proposal;
          // The fixture's normal placement uses cuda:0 on both machines.  Use
          // the second device on the co-located Provider so the placement
          // invariant remains explicit rather than weakening device fencing.
          BOOST_REQUIRE_EQUAL(colocated.roles.size(), 2);
          colocated.roles.back().deviceSet = {"cuda:1"};
          const auto originalProposal = proposal;
          const auto originalDeviceSet = sealing.assemblyByRole.at("1").deviceSet;
          sealing.assemblyByRole.at("1").deviceSet = {"cuda:1"};
          const auto provider = original.at(execution.roles.front());
          colocated.providerByRole.at(execution.roles.back()) = provider;
          const auto offer = std::find_if(input.offers.begin(), input.offers.end(),
            [&](const auto& item) { return item.observation().provider == provider; });
          BOOST_REQUIRE(offer != input.offers.end());
          colocated.offerDigestByProvider = {{provider, offer->observation().offerDigest}};
          proposal = colocated;
          const auto colocatedPlan = seal(execution);
          NativeProjectionContext colocatedContext{now, 1000, 4096};
          const auto colocatedGroups = NativeGroupProjectionBuilder::build(
            colocatedPlan, input.split, keys, colocatedContext, 4096);
          BOOST_REQUIRE_EQUAL(colocatedGroups.size(), execution.roles.size());
          BOOST_CHECK(!colocatedGroups.at(execution.roles.front()).groupCapabilityV1.empty());
          BOOST_CHECK_EQUAL(colocatedGroups.at(execution.roles.front()).dataflow.mayPublish.size(), 2);
          BOOST_CHECK_EQUAL(colocatedGroups.at(execution.roles.back()).dataflow.mustFetch.size(), 2);
          proposal = originalProposal;
          sealing.assemblyByRole.at("1").deviceSet = originalDeviceSet;
        }
        std::swap(proposal.providerByRole.at(execution.roles.front()), proposal.providerByRole.at(execution.roles.back()));
        const auto swapped = seal(execution);
        NativeProjectionContext requestContext{now, 1000, 4096};
        const auto authorized = NativeGroupProjectionBuilder::build(swapped, input.split, keys, requestContext, 4096);
        const auto& source = authorized.at(execution.roles.front());
        const auto& target = authorized.at(execution.roles.back());
        BOOST_REQUIRE_EQUAL(source.dataflow.mayPublish.size(), 2);
        BOOST_CHECK_NE(source.dataflow.mayPublish[0].round, source.dataflow.mayPublish[1].round);
        BOOST_CHECK_NE(source.dataflow.mayPublish[0].producerRank, source.executionRole.rank);
        const auto openCoordinator = [&](const std::string& role) {
          const auto provider = swapped.core.assignment.providerByRole.at(role);
          ProviderGroupCoordinatorOptions options;
          options.localProvider = provider;
          options.unwrapEpochKey = [&](const std::string& id, const ProviderGroupBytes& wrapped) {
            const auto plain = ndn_service_framework::unwrapSelectionGatedInputKey(ndn::Buffer(wrapped.begin(), wrapped.end()),
              certificates.at(id).getName(), keyChain);
            return ProviderGroupBytes(plain.begin(), plain.end());
          };
          auto owner = std::make_shared<ProviderGroupCoordinator>(options);
          const auto wire = ndn_service_framework::selectionGatedUnhex(authorized.at(role).groupCapabilityV1);
          owner->installCapability(ProviderGroupCoordinator::decodeCapability({wire.begin(), wire.end()}), {}, true);
          return owner;
        };
        const auto producer = openCoordinator(execution.roles.front()), consumer = openCoordinator(execution.roles.back());
        BOOST_REQUIRE_EQUAL(producer->capability().operationCount(), 2);
        for (std::size_t i = 0; i < source.dataflow.mayPublish.size(); ++i) {
          const auto& endpoint = source.dataflow.mayPublish[i];
          BOOST_CHECK_EQUAL(endpoint.namingCapabilityDigest,
                            "sha256:" + producer->capability().capabilityDigest);
          BOOST_CHECK_EQUAL(tensorObjectManifestName(endpoint),
                            tensorObjectManifestName(target.dataflow.mustFetch[i]));
          BOOST_CHECK_EQUAL(endpoint.endpointDigest, target.dataflow.mustFetch[i].endpointDigest);
          BOOST_CHECK_EQUAL(endpoint.endpointDigest, target.dataflow.waitFor.front().endpointDigests[i]);
          const auto op = producer->capability().operation(endpoint.round);
          const auto transfer = producer->sealOperation(op, std::to_string(endpoint.producerRank),
            endpoint.layoutDigest, endpoint.targetLayoutDigest, endpoint.tensorDigest, {{1, 2, 3}}, now,
            {tensorObjectSegmentName(endpoint, 0)});
          BOOST_CHECK(consumer->openSegment(transfer.manifest, transfer.segments.front(),
            tensorObjectSegmentName(endpoint, 0)) == ProviderGroupBytes({1, 2, 3}));
        }
        {
          // Exercise trusted construction and the complete wire boundary, not
          // a hand-built endpoint/digest oracle. Keep the outer fixture intact.
          auto generationPlan = execution;
          // The older builder-only fixture omitted wire-required dependency
          // fields. Supply them on this copy before the parser roundtrip.
          generationPlan.dependencies.front().topicPrefix = "/tensor";
          generationPlan.dependencies.front().objectNameTemplate =
            "{producerProvider}/NDNSF/DI/DATA/{sessionId}/{keyScope}/{producerRole}/{sequence}";
          auto generationSealing = sealing;
          const auto options = NativeJson{{"useCache", true}, {"outputMode", "TOKEN_STREAMING"},
            {"maxNewTokens", 1}, {"tokenizerDigest", nativePlanningDigest("tokenizer")},
            {"eosTokenIds", NativeJson::array({2})}}.dump();
          generationSealing.generationContract = nativeGenerationFromOptions(
            {options.begin(), options.end()}, std::string(32, 'a'));
          generationSealing.generationContract.streamingOperationStride = 3;
          generationPlan.streamingOperationStride = 3;
          NativeDependencySpec feedback;
          feedback.producers = {execution.roles.back()};
          feedback.consumers = {execution.roles.front()};
          feedback.keyScope = "generation-feedback";
          feedback.topicPrefix = "/token-feedback";
          feedback.objectNameTemplate = "{producerProvider}/NDNSF/DI/DATA/{sessionId}/{keyScope}/{producerRole}/{sequence}";
          feedback.tensors = {"input_ids"};
          feedback.operationKind = "TOKEN_FEEDBACK";
          feedback.useNdnsfDataV1 = true;
          feedback.collectiveOperationIndex = 2;
          std::set<std::string> providers;
          for (const auto& assignment : proposal.providerByRole) providers.insert(assignment.second);
          feedback.collectiveProducerRank = std::to_string(std::distance(providers.begin(),
            providers.find(proposal.providerByRole.at(execution.roles.back()))));
          // These digests configure the input feedback contract only. All
          // endpoint/manifest identities below come from production builders.
          feedback.collectiveSourceLayoutDigest = feedback.collectiveTargetLayoutDigest =
            nativePlanningDigest(nativeCanonicalJson(NativeJson{{"tensor", "input_ids"},
              {"layout", "int64[1,1]"}, {"operation", "TOKEN_FEEDBACK"}}));
          feedback.collectiveTensorDigest = nativePlanningDigest(
            nativeCanonicalJson(NativeJson::array({"input_ids"})));
          generationPlan.dependencies.push_back(feedback);
          {
            // Production builder/sealer, not a hand-computed wire-size model.
            // Preserve the byte limit independently of a token-count guess.
            // Compact capabilities let one microbatch fit at 1024 tokens.
            auto largeSealing = generationSealing;
            largeSealing.generationContract.maxGeneratedTokens = 1024;
            const auto oversizedPlan = projectionPlan(NativePlanSealer::sealCore(
              input.inspected, input.split, proposal, generationPlan, input.offers,
              input.ackDigest, largeSealing));
            auto oversizedGroups = NativeGroupProjectionBuilder::build(
              oversizedPlan, input.split, keys, requestContext, 4096);
            for (const auto& role : execution.roles) {
              const auto projected = NativePlanSealer::project(oversizedPlan,
                proposal.providerByRole.at(role), oversizedGroups.at(role));
              const auto bytes = ndn_service_framework::selectionGatedUnhex(projected.groupCapabilityV1);
              auto explicitCapability = ProviderGroupCoordinator::decodeCapability(
                {bytes.begin(), bytes.end()});
              // Reconstruct the former explicit builder representation and
              // prove laziness did not change this case's capability wire.
              for (const auto& run : explicitCapability.operationRuns) {
                for (std::uint64_t epoch = 0; epoch < run.count; ++epoch) {
                  auto operation = run.first;
                  operation.operationIndex += epoch * run.stride;
                  explicitCapability.permittedOperations.push_back(std::move(operation));
                }
              }
              explicitCapability.operationRuns.clear();
              BOOST_CHECK(ProviderGroupCoordinator::encodeCapability(explicitCapability) ==
                          ProviderGroupBytes(bytes.begin(), bytes.end()));
              BOOST_CHECK_LE(NativePlanSealer::encode(projected).size(), 4U << 20);
            }
            // A second fully declared microbatch makes the valid contract
            // unambiguously larger than 4 MiB, with exact paired endpoints.
            for (auto& item : oversizedGroups) {
              for (auto* endpoints : {&item.second.dataflow.mayPublish,
                                      &item.second.dataflow.mustFetch}) {
                const auto base = *endpoints;
                for (auto endpoint : base) {
                  if (endpoint.sourceKind != "ROLE") continue;
                  endpoint.microbatch = 1;
                  endpoints->push_back(std::move(endpoint));
                }
              }
            }
            NativePlanProjectionBuilder::certify(oversizedGroups, oversizedPlan);
            for (const auto& role : execution.roles) {
              const auto projected = NativePlanSealer::project(oversizedPlan,
                proposal.providerByRole.at(role), oversizedGroups.at(role));
              BOOST_CHECK_EXCEPTION(NativePlanSealer::encode(projected), std::invalid_argument,
                [](const std::invalid_argument& error) {
                  return std::string(error.what()) ==
                    "V3 Selection exceeds external assignment wire limit";
                });
            }
            // Keep a complete, independently declared bounded large request;
            // the oversized contract above is never truncated or stripped.
            largeSealing.generationContract.maxGeneratedTokens = 512;
            const auto largePlan = projectionPlan(NativePlanSealer::sealCore(
              input.inspected, input.split, proposal, generationPlan, input.offers,
              input.ackDigest, largeSealing));
            const auto largeGroups = NativeGroupProjectionBuilder::build(
              largePlan, input.split, keys, requestContext, 4096);
            for (const auto& role : execution.roles) {
              const auto projected = NativePlanSealer::project(largePlan,
                proposal.providerByRole.at(role), largeGroups.at(role));
              const auto wire = NativePlanSealer::encode(projected);
              BOOST_TEST_MESSAGE("512-token Selection role=" << role << " bytes=" << wire.size());
              BOOST_REQUIRE_LE(wire.size(), 4U << 20);
              std::istringstream stream(std::string(wire.begin(), wire.end()));
              const auto decoded = nativeSelectionProjectionV3FromJson(stream, role);
              BOOST_CHECK_EQUAL(decoded.generationContract.maxGeneratedTokens, 512);
              const auto& endpoints = role == execution.roles.front() ?
                decoded.dataflow.mayPublish : decoded.dataflow.mustFetch;
              BOOST_REQUIRE_EQUAL(endpoints.size(), 2U * 513U);
              const auto& feedbackEndpoints = role == execution.roles.front() ?
                decoded.dataflow.mustFetch : decoded.dataflow.mayPublish;
              BOOST_CHECK_EQUAL(std::count_if(feedbackEndpoints.begin(), feedbackEndpoints.end(),
                [](const auto& endpoint) { return endpoint.operation == "TOKEN_FEEDBACK"; }), 513U);
              for (const std::uint64_t epoch : {0U, 64U, 512U}) {
                const auto local = roleSpecFromSelectionProjectionV3(decoded, decoded.provider, epoch);
                BOOST_CHECK_EQUAL((role == execution.roles.front() ? local.outputs : local.inputs).size(), 2);
                const auto& localFeedback = role == execution.roles.front() ? local.inputs : local.outputs;
                const auto feedback = std::find_if(localFeedback.begin(), localFeedback.end(),
                  [](const auto& edge) { return edge.operationKind == "TOKEN_FEEDBACK"; });
                BOOST_REQUIRE(feedback != localFeedback.end());
                BOOST_CHECK_EQUAL(feedback->round, 2 + 3 * epoch);
                BOOST_CHECK_EQUAL(feedback->collectiveOperationIndex, 2 + 3 * epoch);
                BOOST_CHECK_EQUAL(feedback->namingOperationStride, 3);
              }
              BOOST_CHECK_THROW(roleSpecFromSelectionProjectionV3(decoded, decoded.provider, 513),
                                std::invalid_argument);
            }
          }
          const auto generationSealed = projectionPlan(NativePlanSealer::sealCore(
            input.inspected, input.split, proposal, generationPlan, input.offers,
            input.ackDigest, generationSealing));
          const auto generationGroups = NativeGroupProjectionBuilder::build(
            generationSealed, input.split, keys, requestContext, 4096);
          auto namedTokenPlan = generationPlan;
          auto namedTokenSealing = generationSealing;
          namedTokenSealing.generationContract.tokenInputName = "tokens";
          auto& namedFeedback = namedTokenPlan.dependencies.back();
          BOOST_REQUIRE_EQUAL(namedFeedback.operationKind, "TOKEN_FEEDBACK");
          namedFeedback.tensors = {"tokens"};
          namedFeedback.collectiveSourceLayoutDigest =
            namedFeedback.collectiveTargetLayoutDigest = nativePlanningDigest(nativeCanonicalJson(
              NativeJson{{"tensor", "tokens"}, {"layout", "int64[1,1]"},
                         {"operation", "TOKEN_FEEDBACK"}}));
          namedFeedback.collectiveTensorDigest =
            nativePlanningDigest(nativeCanonicalJson(NativeJson::array({"tokens"})));
          const auto namedTokenSeal = projectionPlan(NativePlanSealer::sealCore(
            input.inspected, input.split, proposal, namedTokenPlan, input.offers,
            input.ackDigest, namedTokenSealing));
          const auto namedGroups = NativeGroupProjectionBuilder::build(
            namedTokenSeal, input.split, keys, requestContext, 4096);
          std::size_t namedEndpoints = 0;
          for (const auto& role : namedGroups) {
            for (const auto* edges : {&role.second.dataflow.mayPublish,
                                      &role.second.dataflow.mustFetch}) {
              for (const auto& endpoint : *edges) {
                if (endpoint.operation != "TOKEN_FEEDBACK") continue;
                ++namedEndpoints;
                BOOST_CHECK_EQUAL(endpoint.tensorId, "tokens");
                BOOST_REQUIRE_EQUAL(endpoint.bundleTensorNames.size(), 1u);
                BOOST_CHECK_EQUAL(endpoint.bundleTensorNames.front(), "tokens");
              }
            }
          }
          BOOST_CHECK_GT(namedEndpoints, 0u);
          auto mismatchedTokenPlan = namedTokenPlan;
          mismatchedTokenPlan.dependencies.back().tensors = {"input_ids"};
          const auto mismatchedTokenSeal = projectionPlan(NativePlanSealer::sealCore(
            input.inspected, input.split, proposal, mismatchedTokenPlan, input.offers,
            input.ackDigest, namedTokenSealing));
          BOOST_CHECK_THROW(NativeGroupProjectionBuilder::build(mismatchedTokenSeal,
            input.split, keys, requestContext, 4096), std::invalid_argument);
          auto staleTokenDigestPlan = namedTokenPlan;
          staleTokenDigestPlan.dependencies.back().collectiveTensorDigest =
            generationPlan.dependencies.back().collectiveTensorDigest;
          const auto staleTokenDigestSeal = projectionPlan(NativePlanSealer::sealCore(
            input.inspected, input.split, proposal, staleTokenDigestPlan, input.offers,
            input.ackDigest, namedTokenSealing));
          BOOST_CHECK_THROW(NativeGroupProjectionBuilder::build(staleTokenDigestSeal,
            input.split, keys, requestContext, 4096), std::invalid_argument);
          auto multiRoleSelfPlan = generationPlan;
          multiRoleSelfPlan.dependencies.back().consumers =
            multiRoleSelfPlan.dependencies.back().producers;
          const auto multiRoleSelf = projectionPlan(NativePlanSealer::sealCore(
            input.inspected, input.split, proposal, multiRoleSelfPlan, input.offers,
            input.ackDigest, generationSealing));
          BOOST_CHECK_EXCEPTION(NativeGroupProjectionBuilder::build(multiRoleSelf,
            input.split, keys, requestContext, 4096), std::invalid_argument,
            [](const std::invalid_argument& error) {
              return std::string(error.what()) ==
                "self feedback requires the authenticated single-role local plan";
            });

          // Preserve the old warm/rebound layout oracle on actual signed
          // generation feedback instead of the unsigned cycle fixture below.
          std::shared_ptr<const NativeStaticProjectionLayout> feedbackLayout;
          auto warmGenerationContext = requestContext;
          warmGenerationContext.layoutOwner = &feedbackLayout;
          const auto cachedGeneration = NativeGroupProjectionBuilder::build(
            generationSealed, input.split, keys, warmGenerationContext, 4096);
          BOOST_REQUIRE(feedbackLayout);
          const auto retainedFeedbackLayout = feedbackLayout;
          generationPlan.dependencies.back().keyScope = "generation-feedback-rebound";
          const auto reboundGenerationSealed = projectionPlan(NativePlanSealer::sealCore(
            input.inspected, input.split, proposal, generationPlan, input.offers,
            input.ackDigest, generationSealing));
          const auto reboundGeneration = NativeGroupProjectionBuilder::build(
            reboundGenerationSealed, input.split, keys, warmGenerationContext, 4096);
          const auto freshGeneration = NativeGroupProjectionBuilder::build(
            reboundGenerationSealed, input.split, keys, requestContext, 4096);
          // Independently created capabilities intentionally give different original
          // Data Names. Compare the two projection layouts within one unchanged scope.
          const auto useNamingCapability = [](auto flow, const std::string& groupCapability) {
            const auto wire = ndn_service_framework::selectionGatedUnhex(groupCapability);
            const auto capability = ProviderGroupCoordinator::decodeCapability(
              {wire.begin(), wire.end()});
            std::map<std::string, std::string> endpointDigests;
            for (auto* endpoints : {&flow.mayPublish, &flow.mustFetch}) {
              for (auto& endpoint : *endpoints) {
                if (endpoint.sourceKind != "ROLE") continue;
                const auto oldDigest = endpoint.endpointDigest;
                endpoint.namingCapabilityDigest = "sha256:" + capability.capabilityDigest;
                NativePlanProjectionBuilder::certifyEndpoint(endpoint);
                endpointDigests.emplace(oldDigest, endpoint.endpointDigest);
              }
            }
            for (auto& readiness : flow.waitFor)
              for (auto& digest : readiness.endpointDigests) {
                const auto replacement = endpointDigests.find(digest);
                if (replacement != endpointDigests.end()) digest = replacement->second;
              }
            auto identity = nativeDataflowJson(flow);
            identity.erase("dataflow_digest");
            for (const auto* section : {"may_publish", "must_fetch"})
              for (auto& endpoint : identity.at(section)) endpoint.erase("dependency_id");
            flow.dataflowDigest = nativePlanningDigest(nativeCanonicalJson(identity));
            return flow;
          };
          BOOST_CHECK_NE(tensorObjectManifestName(
            reboundGeneration.at(execution.roles.front()).dataflow.mayPublish.front()),
            tensorObjectManifestName(
              freshGeneration.at(execution.roles.front()).dataflow.mayPublish.front()));
          BOOST_CHECK(feedbackLayout == retainedFeedbackLayout);
          for (const auto& role : execution.roles) {
            BOOST_CHECK_EQUAL(reboundGeneration.at(role).dataflow.mayPublish.size(),
                              cachedGeneration.at(role).dataflow.mayPublish.size());
            BOOST_CHECK(nativeDataflowJson(useNamingCapability(reboundGeneration.at(role).dataflow,
                          freshGeneration.at(role).groupCapabilityV1)) ==
                        nativeDataflowJson(freshGeneration.at(role).dataflow));
          }
          generationPlan.dependencies.back().keyScope = feedback.keyScope;
          auto hintedGenerationSealing = generationSealing;
          auto hintedGenerationProposal = proposal;
          withPrefetchContracts(hintedGenerationSealing, hintedGenerationProposal);
          const auto hintedGenerationSealed = projectionPlan(NativePlanSealer::sealCore(
            input.inspected, input.split, hintedGenerationProposal, generationPlan, input.offers,
            input.ackDigest, hintedGenerationSealing));
          auto hintedGenerationContext = requestContext;
          hintedGenerationContext.tensorSegmentBytesByProvider[
            proposal.providerByRole.at(execution.roles.front())] = 7000;
          hintedGenerationContext.tensorSegmentBytesByProvider[
            proposal.providerByRole.at(execution.roles.back())] = 4000;
          const auto hintedGenerationGroups = NativeGroupProjectionBuilder::build(
            hintedGenerationSealed, input.split, keys, hintedGenerationContext, 2U << 20);
          for (const auto& role : execution.roles) {
            const auto hintedProjection = NativePlanSealer::project(hintedGenerationSealed,
              proposal.providerByRole.at(role), hintedGenerationGroups.at(role));
            const auto wire = NativePlanSealer::encode(hintedProjection);
            std::istringstream stream(std::string(wire.begin(), wire.end()));
            const auto decoded = nativeSelectionProjectionV3FromJson(stream, role);
            const auto& endpoints = role == execution.roles.front() ?
              decoded.dataflow.mayPublish : decoded.dataflow.mustFetch;
            const auto wireValue = nativeParseJson(std::string(wire.begin(), wire.end()));
            for (const auto& invalid : {NativeJson("7000"), NativeJson(-1),
                 NativeJson(7000.0), NativeJson(nullptr), NativeJson(true), NativeJson(0),
                 NativeJson(std::uint64_t{ndn::MAX_NDN_PACKET_SIZE} + 1)}) {
              auto changed = wireValue;
              auto& endpoint = changed["dataflow"][role == execution.roles.front() ?
                "may_publish" : "must_fetch"][0];
              endpoint["prefetch_segment_bytes"] = invalid;
              std::istringstream invalidStream(nativeCanonicalJson(changed));
              BOOST_CHECK_THROW(nativeSelectionProjectionV3FromJson(invalidStream, role),
                                std::exception);
            }
            for (const auto* field : {"prefetch_bundle_bytes", "prefetch_segment_bytes"}) {
              auto changed = wireValue;
              changed["dataflow"][role == execution.roles.front() ?
                "may_publish" : "must_fetch"][0].erase(field);
              std::istringstream invalidStream(nativeCanonicalJson(changed));
              BOOST_CHECK_THROW(nativeSelectionProjectionV3FromJson(invalidStream, role),
                                std::exception);
            }
            for (const auto& endpoint : endpoints) {
              BOOST_CHECK_EQUAL(endpoint.prefetchBundleBytes,
                endpoint.round < 3 ? actualBundleBytes : 0U);
              BOOST_CHECK_EQUAL(endpoint.prefetchSegmentBytes,
                endpoint.round < 3 ? 7000U : 0U);
            }
            const auto local = roleSpecFromSelectionProjectionV3(decoded, decoded.provider, 0);
            for (const auto& edge : role == execution.roles.front() ? local.outputs : local.inputs) {
              BOOST_CHECK_EQUAL(edge.prefetchBundleBytes, actualBundleBytes);
              BOOST_CHECK_EQUAL(edge.expectedBytes, 0U);
              BOOST_CHECK_EQUAL(edge.expectedSegments, 0U);
            }
          }
          // The same real builder/sealer produces the expanded reference and
          // the compact candidate. Compare every execution-visible endpoint.
          std::map<std::string, std::shared_ptr<const NativeFixedRoleAssignmentV1>> rangeFixed;
          for (const std::size_t budget : {32U, 128U, 256U, 1025U}) {
            auto rangeSealing = hintedGenerationSealing;
            rangeSealing.generationContract.maxGeneratedTokens = budget;
            const auto rangePlan = projectionPlan(NativePlanSealer::sealCore(
              input.inspected, input.split, hintedGenerationProposal, generationPlan, input.offers,
              input.ackDigest, rangeSealing));
            const auto ownedRange = NativePlanSealer::finalizeSecurityOwned(
              rangePlan.core, rangePlan.grants, rangePlan.security);
            auto expandedContext = hintedGenerationContext;
            expandedContext.workStatistics = makeNativeWorkStatistics();
            BOOST_REQUIRE(expandedContext.workStatistics);
            const auto expandedGroups = NativeGroupProjectionBuilder::build(
              rangePlan, input.split, keys, expandedContext, 2U << 20);
            auto compactContext = hintedGenerationContext;
            compactContext.compactGenerationEndpoints = true;
            compactContext.workStatistics = makeNativeWorkStatistics();
            BOOST_REQUIRE(compactContext.workStatistics);
            const auto compactGroups = NativeGroupProjectionBuilder::build(
              rangePlan, input.split, keys, compactContext, 2U << 20);
            std::size_t expectedFutureEndpoints = 0;
            std::size_t expectedCompactCapacity = 0;
            std::size_t expectedCompactRecords = 0, expectedExpandedRecords = 0;
            std::size_t expectedCompactLiveSlots = 0, expectedExpandedLiveSlots = 0;
            for (const auto& role : execution.roles) {
              const auto& expanded = expandedGroups.at(role).dataflow;
              const auto& compact = compactGroups.at(role).dataflow;
              expectedFutureEndpoints += expanded.mustFetch.size() + expanded.mayPublish.size() -
                                         compact.mustFetch.size() - compact.mayPublish.size();
              expectedCompactCapacity += compact.mustFetch.capacity() + compact.mayPublish.capacity();
              expectedCompactRecords += compact.mustFetch.size() + compact.mayPublish.size();
              expectedExpandedRecords += expanded.mustFetch.size() + expanded.mayPublish.size();
              // Independently construct the same kind of temporary owned vector copy.
              const auto compactCopy = compact;
              const auto expandedCopy = expanded;
              expectedCompactLiveSlots += compact.mustFetch.capacity() + compact.mayPublish.capacity() +
                compactCopy.mustFetch.capacity() + compactCopy.mayPublish.capacity();
              expectedExpandedLiveSlots += expanded.mustFetch.capacity() + expanded.mayPublish.capacity() +
                expandedCopy.mustFetch.capacity() + expandedCopy.mayPublish.capacity();
            }
            const auto expandedWork = expandedContext.workStatistics->snapshot();
            const auto compactWork = compactContext.workStatistics->snapshot();
            BOOST_REQUIRE(expandedWork.complete);
            BOOST_REQUIRE(compactWork.complete);
            BOOST_CHECK_EQUAL(expandedWork.counts.at("peak.projection.futureEndpointRecords"),
                              expectedFutureEndpoints);
            BOOST_CHECK_EQUAL(compactWork.counts.at("peak.projection.futureEndpointRecords"), 0U);
            BOOST_CHECK_EQUAL(compactWork.counts.at("peak.projection.allocatedEndpointSlots"),
                              expectedCompactCapacity);
            BOOST_CHECK_EQUAL(compactWork.counts.at("peak.groupCapability.explicitFutureRecords"), 0U);
            BOOST_CHECK_EQUAL(compactWork.counts.at("peak.projection.liveEndpointRecords"),
                              2U * expectedCompactRecords);
            BOOST_CHECK_EQUAL(expandedWork.counts.at("peak.projection.liveEndpointRecords"),
                              2U * expectedExpandedRecords);
            BOOST_CHECK_EQUAL(compactWork.counts.at("peak.projection.liveEndpointSlots"),
                              expectedCompactLiveSlots);
            BOOST_CHECK_EQUAL(expandedWork.counts.at("peak.projection.liveEndpointSlots"),
                              expectedExpandedLiveSlots);
            BOOST_CHECK_EQUAL(compactWork.counts.at("peak.projection.liveFutureEndpointRecords"), 0U);
            BOOST_CHECK_EQUAL(expandedWork.counts.at("peak.projection.liveFutureEndpointRecords"),
                              2U * expectedFutureEndpoints);
            std::vector<NativeSelectionProjectionV3> rangePeers;
            for (const auto& role : execution.roles) {
              auto sharedScopeExpanded = expandedGroups.at(role);
              sharedScopeExpanded.groupCapabilityV1 = compactGroups.at(role).groupCapabilityV1;
              sharedScopeExpanded.dataflow = useNamingCapability(
                std::move(sharedScopeExpanded.dataflow), sharedScopeExpanded.groupCapabilityV1);
              const auto reference = NativePlanSealer::project(
                rangePlan, proposal.providerByRole.at(role), sharedScopeExpanded);
              auto compact = NativePlanSealer::projectInvocation(
                ownedRange, proposal.providerByRole.at(role),
                compactGroups.at(role));
              BOOST_REQUIRE(compact.dataflow.endpointRange);
              BOOST_CHECK_EQUAL(compact.dataflow.endpointRange->epochCount, budget + 1);
              BOOST_CHECK_EQUAL(compact.dataflow.endpointRange->operationStride, 3U);
              BOOST_CHECK_EQUAL(compact.dataflow.mayPublish.size() * (budget + 1),
                                reference.dataflow.mayPublish.size());
              BOOST_CHECK_EQUAL(compact.dataflow.mustFetch.size() * (budget + 1),
                                reference.dataflow.mustFetch.size());
              const auto coldFixed = nativeFixedRoleAssignmentV1FromProjection(compact);
              if (!rangeFixed.count(role)) rangeFixed.emplace(role, coldFixed);
              const auto& fixed = rangeFixed.at(role);
              BOOST_CHECK_EQUAL(coldFixed->digest(), fixed->digest());
              BOOST_CHECK_EQUAL(nativeFixedRoleAssignmentV1FromProjection(reference)->digest(),
                                fixed->digest());
              std::istringstream fixedSource(nativeFixedRoleAssignmentV1ToJson(*fixed));
              auto restoredFixed = nativeFixedRoleAssignmentV1FromJson(fixedSource);
              NativeFixedRoleAssignmentCache ownerCache(1);
              ownerCache.remember("/requester", "/service", restoredFixed);
              const auto wire = nativeSelectionInvocationV3ToJson(compact, *restoredFixed);
              const auto root = nativeParseJson(wire);
              BOOST_CHECK_EQUAL(root.at("schema").get<std::string>(),
                                "ndnsf-di-selection-invocation-v3");
              std::istringstream invocation(wire);
              const auto decoded = nativeSelectionInvocationV1FromJson(invocation, role, *restoredFixed);
              ownerCache.clear();
              restoredFixed.reset();
              BOOST_REQUIRE(decoded.dataflow.endpointRange);
              BOOST_CHECK_EQUAL(decoded.dataflow.mayPublish.size(), compact.dataflow.mayPublish.size());
              BOOST_CHECK_THROW(nativeSelectionProjectionV3ToJson(compact), std::invalid_argument);
              BOOST_CHECK_THROW(nativeSelectionInvocationV1ToJson(compact, *fixed), std::invalid_argument);
              BOOST_CHECK_THROW(nativeSelectionInvocationV2ToJson(compact, *fixed), std::invalid_argument);
              if (budget == 32) {
                struct DistinctNumericFacet : std::numpunct<char> {};
                struct RestoreLocale
                {
                  std::locale previous = std::locale();
                  ~RestoreLocale() { std::locale::global(previous); }
                } restore;
                std::locale::global(std::locale(std::locale::classic(), new DistinctNumericFacet));
                BOOST_CHECK(std::locale() != std::locale::classic());
                const auto localeFixed = nativeFixedRoleAssignmentV1FromProjection(compact);
                BOOST_CHECK_EQUAL(localeFixed->digest(), fixed->digest());
                BOOST_CHECK_NO_THROW(nativeSelectionInvocationV3ToJson(compact, *localeFixed));
              }
              NativeSelectionProjectionRoleFactory factory(decoded, decoded.provider);
              const auto prefillSteps = factory(0).steps;
              for (const auto epoch : {std::uint64_t{0}, std::uint64_t{1},
                                      std::uint64_t(budget / 2), std::uint64_t(budget)}) {
                const auto expected = roleSpecFromSelectionProjectionV3(reference, reference.provider, epoch);
                const auto actual = factory(epoch);
                BOOST_CHECK(actual.steps == prefillSteps);
                BOOST_REQUIRE_EQUAL(actual.inputs.size(), expected.inputs.size());
                BOOST_REQUIRE_EQUAL(actual.outputs.size(), expected.outputs.size());
                for (std::size_t side = 0; side != 2; ++side) {
                  const auto& left = side ? actual.outputs : actual.inputs;
                  const auto& right = side ? expected.outputs : expected.inputs;
                  for (std::size_t slot = 0; slot < left.size(); ++slot) {
                    BOOST_CHECK_EQUAL(left[slot].plannedDataName, right[slot].plannedDataName);
                    BOOST_CHECK_EQUAL(left[slot].manifestContractDigest, right[slot].manifestContractDigest);
                    BOOST_CHECK_EQUAL(left[slot].endpointDigest, right[slot].endpointDigest);
                    BOOST_CHECK_EQUAL(left[slot].executionObjectDigest, right[slot].executionObjectDigest);
                    BOOST_CHECK_EQUAL(left[slot].collectiveOperationIndex, right[slot].collectiveOperationIndex);
                    BOOST_CHECK_EQUAL(left[slot].round, right[slot].round);
                    BOOST_CHECK_EQUAL(left[slot].prefetchBundleBytes, right[slot].prefetchBundleBytes);
                    BOOST_CHECK_EQUAL(left[slot].prefetchSegmentBytes, right[slot].prefetchSegmentBytes);
                    if (epoch != 0) {
                      BOOST_CHECK_EQUAL(left[slot].prefetchBundleBytes, 0U);
                      BOOST_CHECK_EQUAL(left[slot].prefetchSegmentBytes, 0U);
                    }
                  }
                }
              }
              BOOST_CHECK_THROW(factory(budget + 1), std::invalid_argument);
              auto altered = root;
              altered["dataflow"]["endpoint_range"]["epoch_count"] = budget;
              BOOST_CHECK_THROW(validateNativeSelectionInvocationBindingShapeV1(altered), std::invalid_argument);
              altered = root;
              altered["dataflow"]["dataflow_digest"] = nativePlanningDigest("tampered-range");
              std::istringstream tampered(nativeCanonicalJson(altered));
              BOOST_CHECK_THROW(nativeSelectionInvocationV1FromJson(tampered, role, *fixed), std::invalid_argument);
              altered = root;
              altered["dataflow"]["may_publish"][0]["tensor_digest"] = nativePlanningDigest("fake-input");
              altered["dataflow"]["may_publish"][0]["layout_digest"] = nativePlanningDigest("fake-layout");
              altered["dataflow"]["may_publish"][0]["target_layout_digest"] = nativePlanningDigest("fake-layout");
              std::istringstream wrongSlot(nativeCanonicalJson(altered));
              BOOST_CHECK_THROW(nativeSelectionInvocationV1FromJson(wrongSlot, role, *fixed), std::invalid_argument);
              rangePeers.push_back(decoded);
            }
            validateNativeSelectionProjectionSetV3(rangePeers);
            auto mixed = rangePeers;
            mixed.front().dataflow.endpointRange.reset();
            BOOST_CHECK_THROW(validateNativeSelectionProjectionSetV3(mixed), std::invalid_argument);
            // Exercise unequal ACTIVATION ranges independently of feedback.
            auto unequal = rangePeers;
            for (auto& peer : unequal) {
              for (auto* endpoints : {&peer.dataflow.mayPublish, &peer.dataflow.mustFetch}) {
                endpoints->erase(std::remove_if(endpoints->begin(), endpoints->end(),
                  [](const auto& endpoint) { return endpoint.operation == "TOKEN_FEEDBACK"; }),
                  endpoints->end());
              }
              peer.dataflow.waitFor.clear();
            }
            unequal.back().generationContract.maxGeneratedTokens = budget == 1025 ? budget - 1 : budget + 1;
            unequal.back().dataflow.endpointRange->epochCount =
              unequal.back().generationContract.maxGeneratedTokens + 1;
            for (auto& peer : unequal) {
              auto recipe = nativeDataflowJson(peer.dataflow);
              recipe.erase("dataflow_digest");
              peer.dataflow.dataflowDigest = nativePlanningDigest(nativeCanonicalJson(recipe));
            }
            BOOST_CHECK_THROW(validateNativeSelectionProjectionSetV3(unequal), std::invalid_argument);
          }
          {
            // A compact group may carry more logical operations than the
            // noncompact 8192-slot expansion estimate. With ten operations
            // over 1026 epochs the signed run set holds 10260 operations, which
            // the capability codec accepts; the legacy expanded plan must
            // still be rejected before it materializes those endpoints.
            constexpr std::uint64_t wideBudget = 1025;
            constexpr std::uint64_t wideStride = 64;
            constexpr std::size_t wideTensorCount = 9;
            auto wideSealing = hintedGenerationSealing;
            auto wideProposal = hintedGenerationProposal;
            auto widePlan = generationPlan;
            wideSealing.generationContract.maxGeneratedTokens = wideBudget;
            wideSealing.generationContract.streamingOperationStride = wideStride;
            widePlan.streamingOperationStride = wideStride;
            std::vector<std::string> wideTensors;
            auto& wideSource = preparedRole(wideSealing, execution.roles.front());
            auto& wideTarget = preparedRole(wideSealing, execution.roles.back());
            wideSource.expectedOutputs.clear();
            wideTarget.expectedInputs.clear();
            for (std::size_t index = 0; index < wideTensorCount; ++index) {
              const auto name = "wide-" + std::to_string(index);
              wideTensors.push_back(name);
              wideSource.expectedOutputs.push_back({name, "float32", {1, 8}});
              wideTarget.expectedInputs.push_back({name, "float32", {1, 8}});
            }
            for (auto& role : wideProposal.roles) {
              const auto& metadata = preparedRole(wideSealing, role.selectedRole);
              role.expectedInputs = metadata.expectedInputs;
              role.expectedOutputs = metadata.expectedOutputs;
            }
            widePlan.dependencies.front().tensors = wideTensors;
            const auto wideSealed = projectionPlan(NativePlanSealer::sealCore(
              input.inspected, input.split, wideProposal, widePlan, input.offers,
              input.ackDigest, wideSealing));
            auto wideExpandedContext = hintedGenerationContext;
            BOOST_CHECK_EXCEPTION(NativeGroupProjectionBuilder::build(
              wideSealed, input.split, keys, wideExpandedContext, 2U << 20),
              std::invalid_argument, [](const std::invalid_argument& error) {
                return std::string(error.what()) ==
                  "group operation expansion exceeds wire bounds";
              });
            auto wideCompactContext = hintedGenerationContext;
            wideCompactContext.compactGenerationEndpoints = true;
            const auto wideCompactGroups = NativeGroupProjectionBuilder::build(
              wideSealed, input.split, keys, wideCompactContext, 2U << 20);
            const auto wideOwned = NativePlanSealer::finalizeSecurityOwned(
              wideSealed.core, wideSealed.grants, wideSealed.security);
            for (const auto& role : execution.roles) {
              const auto& flow = wideCompactGroups.at(role).dataflow;
              const auto invocation = NativePlanSealer::projectInvocation(
                wideOwned, proposal.providerByRole.at(role), wideCompactGroups.at(role));
              const auto fixed = nativeFixedRoleAssignmentV1FromProjection(invocation);
              const auto encoded = nativeSelectionInvocationV3ToJson(invocation, *fixed);
              auto header = nativeParseJson(encoded);
              BOOST_REQUIRE_EQUAL(header.at("schema").get<std::string>(),
                                  "ndnsf-di-selection-invocation-v5");
              std::istringstream inputWire(encoded);
              const auto decoded = nativeSelectionInvocationV1FromJson(inputWire, role, *fixed);
              BOOST_REQUIRE(decoded.dataflow.endpointRange);
              BOOST_CHECK_EQUAL(decoded.dataflow.dataflowDigest, flow.dataflowDigest);
              auto legacy = header;
              legacy["schema"] = "ndnsf-di-selection-invocation-v3";
              legacy["schema_version"] = 3;
              BOOST_CHECK_THROW(validateNativeSelectionInvocationBindingShapeV1(legacy),
                                std::invalid_argument);
              auto forged = header;
              forged.erase("group_capability_v1");
              BOOST_CHECK_THROW(validateNativeSelectionInvocationBindingShapeV1(forged),
                                std::invalid_argument);
              header["schema_version"] = 3;
              BOOST_CHECK_THROW(validateNativeSelectionInvocationBindingShapeV1(header),
                                std::invalid_argument);
              BOOST_REQUIRE(flow.endpointRange);
              BOOST_CHECK_EQUAL(flow.endpointRange->epochCount, wideBudget + 1);
              BOOST_CHECK_EQUAL(flow.endpointRange->operationStride, wideStride);
              BOOST_CHECK_EQUAL(flow.mayPublish.size() + flow.mustFetch.size(),
                                wideTensorCount + 1);
              const auto wire = ndn_service_framework::selectionGatedUnhex(
                wideCompactGroups.at(role).groupCapabilityV1);
              const auto capability = ProviderGroupCoordinator::decodeCapability(
                {wire.begin(), wire.end()});
              BOOST_CHECK_GT(capability.operationCount(), std::size_t{8192});
              BOOST_REQUIRE_EQUAL(capability.operationRuns.size(), wideTensorCount + 1);
              for (const auto& run : capability.operationRuns) {
                BOOST_CHECK_EQUAL(run.count, wideBudget + 1);
                BOOST_CHECK_EQUAL(run.stride, wideStride);
              }
            }
          }
          std::vector<NativeSelectionProjectionV3> parsed;
          for (const auto& role : execution.roles) {
            const auto projection = NativePlanSealer::project(generationSealed,
              proposal.providerByRole.at(role), generationGroups.at(role));
            const auto wire = NativePlanSealer::encode(projection);
            std::istringstream stream(std::string(wire.begin(), wire.end()));
            parsed.push_back(nativeSelectionProjectionV3FromJson(stream, role));
            BOOST_CHECK_EQUAL(parsed.back().generationContract.maxGeneratedTokens, 1);
            BOOST_CHECK_EQUAL(parsed.back().generationContract.streamingOperationStride, 3);
          }
          BOOST_REQUIRE_EQUAL(parsed.size(), 2);
          validateNativeSelectionProjectionSetV3(parsed);
          // Feedback remains subject to exact ownership and signed generation
          // admission even though it does not enter the initial-readiness DAG.
          auto missingFeedbackOwner = parsed;
          missingFeedbackOwner[1].dataflow.mayPublish.erase(
            missingFeedbackOwner[1].dataflow.mayPublish.begin());
          BOOST_CHECK_EXCEPTION(validateNativeSelectionProjectionSetV3(missingFeedbackOwner),
            std::invalid_argument, [](const std::invalid_argument& error) {
              return std::string(error.what()) == "V3 mustFetch has no exact single mayPublish owner";
            });
          auto changedFeedbackOwner = parsed;
          changedFeedbackOwner[0].dataflow.mustFetch.front().producerRole = "foreign-role";
          BOOST_CHECK_EXCEPTION(validateNativeSelectionProjectionSetV3(changedFeedbackOwner),
            std::invalid_argument, [](const std::invalid_argument& error) {
              return std::string(error.what()) == "V3 mustFetch has no exact single mayPublish owner";
            });
          auto unsignedFeedback = parsed;
          unsignedFeedback[0].generationContract.enabled = false;
          BOOST_CHECK_EXCEPTION(validateNativeSelectionProjectionSetV3(unsignedFeedback),
            std::invalid_argument, [](const std::invalid_argument& error) {
              return std::string(error.what()) == "V3 feedback endpoint differs from its signed generation";
            });
          auto changedGeneration = parsed;
          ++changedGeneration[1].generationContract.maxGeneratedTokens;
          BOOST_CHECK_EXCEPTION(validateNativeSelectionProjectionSetV3(changedGeneration),
            std::invalid_argument, [](const std::invalid_argument& error) {
              return std::string(error.what()) == "V3 feedback endpoint differs from its signed generation";
            });
          auto changedStride = parsed;
          for (auto& value : changedStride)
            for (auto* endpoints : {&value.dataflow.mayPublish, &value.dataflow.mustFetch})
              for (auto& endpoint : *endpoints)
                if (endpoint.operation == "TOKEN_FEEDBACK") ++endpoint.namingOperationStride;
          BOOST_CHECK_EXCEPTION(validateNativeSelectionProjectionSetV3(changedStride),
            std::invalid_argument, [](const std::invalid_argument& error) {
              return std::string(error.what()) == "V3 feedback endpoint differs from its signed generation";
            });
          auto ordinaryCycle = parsed;
          for (auto& value : ordinaryCycle) {
            for (auto* endpoints : {&value.dataflow.mayPublish, &value.dataflow.mustFetch})
              for (auto& endpoint : *endpoints)
                if (endpoint.operation == "TOKEN_FEEDBACK") endpoint.operation = "PIPELINE_TRANSFER";
          }
          BOOST_CHECK_EXCEPTION(validateNativeSelectionProjectionSetV3(ordinaryCycle),
            std::invalid_argument, [](const std::invalid_argument& error) {
              return std::string(error.what()) == "V3 role dataflow contains a cycle";
            });

          BOOST_REQUIRE_EQUAL(parsed[0].dataflow.mayPublish.size(), 4);
          BOOST_REQUIRE_EQUAL(parsed[1].dataflow.mustFetch.size(), 4);
          BOOST_REQUIRE_EQUAL(parsed[1].dataflow.waitFor.size(), 1);
          const auto& readiness = parsed[1].dataflow.waitFor.front().endpointDigests;
          BOOST_REQUIRE_EQUAL(readiness.size(), 2);
          for (const auto& endpoint : parsed[1].dataflow.mustFetch) {
            const bool ready = std::find(readiness.begin(), readiness.end(), endpoint.endpointDigest) != readiness.end();
            BOOST_CHECK_EQUAL(ready, endpoint.round < 3);
          }
          for (const auto& projection : parsed) {
            const auto capabilityWire = ndn_service_framework::selectionGatedUnhex(projection.groupCapabilityV1);
            const auto capability = ProviderGroupCoordinator::decodeCapability(
              {capabilityWire.begin(), capabilityWire.end()});
            BOOST_REQUIRE_EQUAL(capability.operationCount(), 6);
            for (std::uint64_t epoch = 0; epoch != 2; ++epoch) {
              const auto op = capability.operation(2 + 3 * epoch);
              BOOST_CHECK_EQUAL(op.kind, "TOKEN_FEEDBACK");
              BOOST_REQUIRE_EQUAL(op.producerRanks.size(), 1);
              BOOST_CHECK_EQUAL(op.producerRanks.front(), feedback.collectiveProducerRank);
            }
          }
          const auto generationCoordinator = [&](const NativeSelectionProjectionV3& projection) {
            ProviderGroupCoordinatorOptions coordinatorOptions;
            coordinatorOptions.localProvider = projection.provider;
            coordinatorOptions.unwrapEpochKey = [&](const std::string& id, const ProviderGroupBytes& wrapped) {
              const auto plain = ndn_service_framework::unwrapSelectionGatedInputKey(
                ndn::Buffer(wrapped.begin(), wrapped.end()), certificates.at(id).getName(), keyChain);
              return ProviderGroupBytes(plain.begin(), plain.end());
            };
            auto owner = std::make_shared<ProviderGroupCoordinator>(coordinatorOptions);
            const auto wire = ndn_service_framework::selectionGatedUnhex(projection.groupCapabilityV1);
            owner->installCapability(ProviderGroupCoordinator::decodeCapability({wire.begin(), wire.end()}), {}, true);
            return owner;
          };
          const auto generationProducer = generationCoordinator(parsed[0]);
          const auto generationConsumer = generationCoordinator(parsed[1]);
          for (const auto& endpoint : parsed[0].dataflow.mayPublish) {
            const auto op = generationProducer->capability().operation(endpoint.round);
            BOOST_CHECK_EQUAL(op.kind, endpoint.operation);
            BOOST_REQUIRE_EQUAL(op.producerRanks.size(), 1);
            BOOST_CHECK_EQUAL(op.producerRanks.front(), std::to_string(endpoint.producerRank));
            const auto transfer = generationProducer->sealOperation(op, std::to_string(endpoint.producerRank),
              endpoint.layoutDigest, endpoint.targetLayoutDigest, endpoint.tensorDigest, {{1, 2, 3}}, now,
              {tensorObjectSegmentName(endpoint, 0)});
            BOOST_CHECK(generationConsumer->openSegment(transfer.manifest, transfer.segments.front(),
              tensorObjectSegmentName(endpoint, 0)) ==
              ProviderGroupBytes({1, 2, 3}));
          }
          BOOST_REQUIRE_EQUAL(parsed[1].dataflow.mayPublish.size(), 2);
          BOOST_REQUIRE_EQUAL(parsed[0].dataflow.mustFetch.size(), 2);
          BOOST_CHECK(parsed[0].dataflow.waitFor.empty());
          for (std::size_t epoch = 0; epoch != 2; ++epoch) {
            const auto& output = parsed[1].dataflow.mayPublish[epoch];
            const auto& inputEndpoint = parsed[0].dataflow.mustFetch[epoch];
            BOOST_CHECK_EQUAL(output.operation, "TOKEN_FEEDBACK");
            BOOST_CHECK_EQUAL(output.round, 2 + 3 * epoch);
            BOOST_CHECK_EQUAL(output.namingOperationStride, 3);
            BOOST_CHECK_EQUAL(output.producerRole, execution.roles.back());
            BOOST_CHECK_EQUAL(output.endpointDigest, inputEndpoint.endpointDigest);
            BOOST_CHECK(ndn::Name(tensorObjectManifestName(output)) ==
                        ndn::Name(tensorObjectManifestName(inputEndpoint)));
            const auto op = generationConsumer->capability().operation(output.round);
            const auto transfer = generationConsumer->sealOperation(op,
              std::to_string(output.producerRank), output.layoutDigest,
              output.targetLayoutDigest, output.tensorDigest, {{1, 2, 3}}, now,
              {tensorObjectSegmentName(output, 0)});
            BOOST_CHECK(generationProducer->openSegment(transfer.manifest,
              transfer.segments.front(), tensorObjectSegmentName(inputEndpoint, 0)) ==
              ProviderGroupBytes({1, 2, 3}));
            const auto localSender = roleSpecFromSelectionProjectionV3(parsed[1], parsed[1].provider, epoch);
            const auto localReceiver = roleSpecFromSelectionProjectionV3(parsed[0], parsed[0].provider, epoch);
            BOOST_REQUIRE_EQUAL(localSender.outputs.size(), 1);
            BOOST_REQUIRE_EQUAL(localReceiver.inputs.size(), 1);
            BOOST_CHECK_EQUAL(localSender.outputs.front().plannedDataName,
                              localReceiver.inputs.front().plannedDataName);
            BOOST_CHECK_EQUAL(localSender.outputs.front().collectiveOperationIndex, 2 + 3 * epoch);
          }
          auto feedbackReadiness = NativeJson::parse(nativeSelectionProjectionV3ToJson(parsed[0]));
          feedbackReadiness["dataflow"]["wait_for"] = NativeJson::array({
            NativeJson{{"mode", "ALL"}, {"endpoint_digests", NativeJson::array({
              parsed[0].dataflow.mustFetch.front().endpointDigest})}}});
          std::istringstream feedbackReadinessStream(nativeCanonicalJson(feedbackReadiness));
          BOOST_CHECK_EXCEPTION(nativeSelectionProjectionV3FromJson(feedbackReadinessStream,
            parsed[0].executionRole.roleId), std::invalid_argument,
            [](const std::invalid_argument& error) {
              return std::string(error.what()) ==
                "TOKEN_FEEDBACK cannot be an initial readiness dependency";
            });
          const auto prefill = roleSpecFromSelectionProjectionV3(parsed[0], parsed[0].provider, 0);
          BOOST_REQUIRE_EQUAL(prefill.outputs.size(), 2);
          for (std::uint64_t epoch = 0; epoch != 2; ++epoch) {
            const auto sender = roleSpecFromSelectionProjectionV3(parsed[0], parsed[0].provider, epoch);
            const auto receiver = roleSpecFromSelectionProjectionV3(parsed[1], parsed[1].provider, epoch);
            BOOST_REQUIRE_EQUAL(sender.outputs.size(), 2);
            BOOST_REQUIRE_EQUAL(receiver.inputs.size(), 2);
            std::set<std::string> tensors;
            for (std::size_t i = 0; i != 2; ++i) {
              const auto& out = sender.outputs[i];
              const auto& in = receiver.inputs[i];
              BOOST_REQUIRE_EQUAL(out.tensors.size(), 1);
              BOOST_CHECK(out.tensors == in.tensors);
              tensors.insert(out.tensors.front());
              BOOST_CHECK_EQUAL(out.plannedDataName, in.plannedDataName);
              BOOST_CHECK_EQUAL(out.endpointDigest, in.endpointDigest);
              BOOST_CHECK_EQUAL(out.manifestContractDigest, in.manifestContractDigest);
              BOOST_CHECK_EQUAL(out.collectiveOperationIndex, prefill.outputs[i].collectiveOperationIndex + 3 * epoch);
              if (epoch) {
                BOOST_CHECK_NE(out.plannedDataName, prefill.outputs[i].plannedDataName);
                BOOST_CHECK_NE(out.endpointDigest, prefill.outputs[i].endpointDigest);
                BOOST_CHECK_NE(out.manifestContractDigest, prefill.outputs[i].manifestContractDigest);
              }
            }
            BOOST_CHECK(tensors == std::set<std::string>({"hidden", "mask"}));
          }
          for (const auto& projection : parsed) {
            BOOST_CHECK_THROW(roleSpecFromSelectionProjectionV3(projection, projection.provider, 2), std::invalid_argument);
            auto missing = projection;
            auto& missingEndpoints = missing.dataflow.mayPublish.empty() ? missing.dataflow.mustFetch : missing.dataflow.mayPublish;
            missingEndpoints.pop_back();
            BOOST_CHECK_THROW(roleSpecFromSelectionProjectionV3(missing, missing.provider, 0), std::invalid_argument);
            auto duplicate = projection;
            auto& duplicateEndpoints = duplicate.dataflow.mayPublish.empty() ? duplicate.dataflow.mustFetch : duplicate.dataflow.mayPublish;
            const auto endpoint = duplicateEndpoints.back();
            duplicateEndpoints.push_back(endpoint);
            BOOST_CHECK_THROW(roleSpecFromSelectionProjectionV3(duplicate, duplicate.provider, 1), std::invalid_argument);
          }
        }
        BOOST_CHECK_THROW(NativeGroupProjectionBuilder::build(swapped, input.split, keys, context), std::invalid_argument);
        auto expired = requestContext; expired.nowMs = swapped.core.expiresAtMs;
        BOOST_CHECK_THROW(NativeGroupProjectionBuilder::build(swapped, input.split, keys, expired), std::invalid_argument);
        auto redistributedPlan = execution;
        for (const auto& tensor : std::vector<std::string>{"hidden", "mask"})
          redistributedPlan.dependencies.front().redistributions.push_back(RedistributionSpec{{0}, {1}, tensor,
            "GATHER", "epoch", nativePlanningDigest(tensor), nativePlanningDigest("source-" + tensor),
            nativePlanningDigest("target-" + tensor), 0, 16, true});
        const auto redistributedGroups = NativeGroupProjectionBuilder::build(seal(redistributedPlan), input.split, keys, requestContext);
        const auto& transfers = redistributedGroups.at(execution.roles.front()).dataflow.mayPublish;
        BOOST_REQUIRE_EQUAL(transfers.size(), 2);
        BOOST_CHECK_NE(transfers[0].round, transfers[1].round);
        BOOST_CHECK_NE(transfers[0].targetLayoutDigest, transfers[1].targetLayoutDigest);
        auto feedbackPlan = execution;
        auto feedbackEdge = execution.dependencies.front();
        std::swap(feedbackEdge.producers, feedbackEdge.consumers); feedbackEdge.operationKind = "TOKEN_FEEDBACK";
        feedbackPlan.dependencies.push_back(feedbackEdge);
        BOOST_CHECK_THROW(NativeGroupProjectionBuilder::build(seal(feedbackPlan), input.split, keys, requestContext), std::invalid_argument);
        proposal.providerByRole = original;
      }
      for (std::size_t i = 0; i < 2; ++i) {
        BOOST_CHECK_EQUAL(first.mayPublish[i].endpointDigest, last.mustFetch[i].endpointDigest);
        BOOST_CHECK_EQUAL(first.mayPublish[i].tensorId, execution.dependencies.front().tensors[i]);
        BOOST_CHECK_EQUAL(first.mayPublish[i].producerNamespace, proposal.providerByRole.at(execution.roles.front()));
        BOOST_CHECK_EQUAL(first.mayPublish[i].round, 7);
        BOOST_CHECK_EQUAL(first.mayPublish[i].segmentCount, 4096);
        BOOST_CHECK_EQUAL(last.waitFor.front().endpointDigests[i], last.mustFetch[i].endpointDigest);
      }
      auto missing = context; missing.dependencies.clear();
      BOOST_CHECK_THROW(NativePlanProjectionBuilder::build(sealed, input.split, input.offers, missing), std::invalid_argument);
      auto cycle = execution; auto back = execution.dependencies.front();
      std::swap(back.producers, back.consumers); cycle.dependencies.push_back(back);
      auto cycleContext = context;
      cycleContext.dependencies[1] = {"back", "epoch", {{proposal.providerByRole.at(execution.roles.back()), proposal.providerByRole.at(execution.roles.back())}}, 8};
      BOOST_CHECK_THROW(NativePlanProjectionBuilder::build(seal(cycle), input.split, input.offers, cycleContext), std::invalid_argument);
      auto feedback = cycle; feedback.dependencies.back().operationKind = "TOKEN_FEEDBACK";
      // This historical cycle has no signed generation contract or feedback
      // tensor commitments. It is intentionally rejected, not a warm oracle.
      BOOST_CHECK_THROW(NativePlanProjectionBuilder::build(seal(feedback), input.split,
        input.offers, context), std::invalid_argument);
      BOOST_CHECK_THROW(NativePlanProjectionBuilder::build(seal(feedback), input.split,
        input.offers, cachedContext), std::invalid_argument);
      auto redistributed = execution;
      redistributed.dependencies.front().redistributions = {RedistributionSpec{{0}, {1}, "hidden", "GATHER", "epoch",
        nativePlanningDigest("tensor"), nativePlanningDigest("source-layout"), nativePlanningDigest("target-layout"), 0, 16, true}};
      const auto gathered = NativePlanProjectionBuilder::build(seal(redistributed), input.split, input.offers, context);
      recordProjectionOracle(gathered);
      const auto& endpoints = gathered.at(execution.roles.back()).dataflow.mustFetch;
      BOOST_REQUIRE_EQUAL(endpoints.size(), 1);
      BOOST_CHECK_EQUAL(endpoints.front().operation, "GATHER");
      BOOST_CHECK_EQUAL(endpoints.front().targetLayoutDigest, nativePlanningDigest("target-layout"));
      BOOST_CHECK_EQUAL(endpoints.front().producerRank, 0);
      redistributed.dependencies.front().redistributions.front().consumerRanks = {9};
      BOOST_CHECK_THROW(NativePlanProjectionBuilder::build(seal(redistributed), input.split, input.offers, context), std::invalid_argument);
    }
  }
}

BOOST_AUTO_TEST_CASE(CurrentAckTransportHintHasBoundedIndependentParsing)
{
  auto value = NativeJson{{"schema", "ndnsf-di-tensor-transport-v1"},
    {"boot_epoch", "current-boot"}, {"segment_payload_bytes", std::uint64_t{7000}}};
  const auto parse = [&](const NativeJson& v, const std::string& boot = std::string{}) {
    return detail::nativeTensorTransportSegmentBytesV1(
      nativeCanonicalJson(v), ndn::MAX_NDN_PACKET_SIZE, boot);
  };
  BOOST_CHECK_EQUAL(parse(value), 7000U);
  BOOST_CHECK_EQUAL(parse(value, "current-boot"), 7000U);
  BOOST_CHECK_EQUAL(parse(value, "different-boot"), 0U);
  for (const auto& invalid : {NativeJson(0), NativeJson(-1), NativeJson(7000.0),
       NativeJson("7000"), NativeJson(true), NativeJson(nullptr),
       NativeJson(std::uint64_t{ndn::MAX_NDN_PACKET_SIZE} + 1)}) {
    auto malformed = value; malformed["segment_payload_bytes"] = invalid;
    BOOST_CHECK_EQUAL(parse(malformed), 0U);
  }
  for (const auto* field : {"schema", "boot_epoch", "segment_payload_bytes"}) {
    auto missing = value; missing.erase(field);
    BOOST_CHECK_EQUAL(parse(missing), 0U);
  }
  value["boot_epoch"] = ""; BOOST_CHECK_EQUAL(parse(value), 0U);
  value["boot_epoch"] = "current-boot";
  value["extra"] = 1; BOOST_CHECK_EQUAL(parse(value), 0U);
  BOOST_CHECK_EQUAL(detail::nativeTensorTransportSegmentBytesV1("not-json", 8800), 0U);
  BOOST_CHECK_EQUAL(detail::nativeTensorTransportSegmentBytesV1(std::string(257, 'x'), 8800), 0U);
}

BOOST_AUTO_TEST_CASE(InjectedV3PolicyUsesAdmittedOffersAndIndependentValidation)
{
  const auto f = oracle();
  Input input(f, f.at("seal_cases")[0]);
  const ExtensionControl control{std::chrono::steady_clock::time_point::max(), {}};
  const std::shared_ptr<const CooperativePlacementStrategy> strategy =
    std::make_shared<PreferProvider>("/provider/b");
  const auto proposal = strategy->proposeRoles(
    input.context, input.ackDigest, input.roles, input.offers, 200, control);
  BOOST_REQUIRE_EQUAL(proposal.providerByRole.size(), 1);
  BOOST_CHECK_EQUAL(proposal.providerByRole.begin()->second, "/provider/b");
  BOOST_CHECK_EQUAL(proposal.strategy.name, strategy->identity().name);
  BOOST_CHECK_EQUAL(proposal.strategy.configurationDigest, nativePlanningDigest("/provider/b"));
  BOOST_CHECK_NO_THROW(validateNativeRolePlacement(proposal, input.roles, input.offers, 200));
  auto changed = proposal;
  changed.offerDigestByProvider.begin()->second = nativePlanningDigest("foreign");
  BOOST_CHECK_THROW(validateNativeRolePlacement(changed, input.roles, input.offers, 200), std::invalid_argument);
  BOOST_CHECK_THROW(strategy->proposeRoles(input.context, input.ackDigest, input.roles, input.offers,
    input.context.deadlineMs, control), std::invalid_argument);
}
BOOST_AUTO_TEST_CASE(RequestPlannerComposesAuthenticatedGrantsAndCoreAssignments)
{
  const auto f = oracle();
  const auto sample = std::find_if(f.at("seal_cases").begin(), f.at("seal_cases").end(),
    [](const auto& value) { return value.at("name") == "cpu"; });
  BOOST_REQUIRE(sample != f.at("seal_cases").end());
  Input input(f, *sample, true);
  ndn::security::KeyChain recipientKeyChain(
    "pib-memory:spec222-stored-key-table", "tpm-memory:spec222-stored-key-table");
  const auto certificates = groupCertificates(input, recipientKeyChain);
  class Splitter final : public CooperativeModelSplitStrategy {
  public:
    explicit Splitter(NativeSplitCandidate candidate) : value(std::move(candidate)) {}
    NativeStrategyIdentity identity() const override { return value.splitter; }
    std::vector<NativeSplitCandidate> enumerate(const NativeModelDescriptor&, const NativeGraphSnapshot&,
        const NativeCandidateBudget&, const ExtensionControl& control) const override {
      control.requireActive();
      return alternative ? std::vector<NativeSplitCandidate>{value, *alternative}
                         : std::vector<NativeSplitCandidate>{value};
    }
    NativeSplitCandidate value;
    std::optional<NativeSplitCandidate> alternative;
  } splitter(input.split);
  unsigned publications = 0, grantPublications = 0;
  std::vector<std::string> preparedCandidates;
  std::function<void()> publicationHook;
  NativeArtifactBinding binding;
  binding.manifestDigest = input.inspected.modelManifestDigest;
  binding.recipeDigest = input.roles.front().recipeDigest;
  for (const auto& role : input.roles) {
    binding.sourceByRole[role.selectedRole] = ndn::Name("/catalog/root").toUri();
    binding.artifactNameByRole[role.selectedRole] = "/catalog/artifact";
    binding.artifactDigestByRole[role.selectedRole] = role.artifactDigest;
  }
  auto registry = std::make_shared<NativeAdapterRegistry>();
  registry->freeze();
  NativeRequestPreparation preparation(registry, {},
    [&](const auto&, const auto&, const auto&, const auto&) {
      ++publications;
      if (publicationHook) publicationHook();
      return binding;
    },
    [&](const auto&, const auto& candidate, const auto&) {
      preparedCandidates.push_back(candidate.candidateDigest);
      return input.roles;
    });
  NativeOfferAdmission admission(uriProfileFixturePolicy(f), {{f.at("key_id"), f.at("public_pem")}}, f.at("candidate"));
  const auto key = [](char c) {
    const std::string bytes(32, c);
    return std::shared_ptr<EVP_PKEY>(EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr,
      reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size()), EVP_PKEY_free);
  };
  NativeGrantIssuerConfig issuerConfig;
  issuerConfig.authorityIdentity = ndn::Name("/authority").toUri(); issuerConfig.requesterIdentity = ndn::Name("/requester").toUri();
  issuerConfig.protectionEpoch = input.roles.front().protectionEpoch;
  issuerConfig.keyId = "fixture-key"; issuerConfig.authorityPrivateKey = key('a');
  issuerConfig.requesterPublicKey = key('b'); issuerConfig.allowedModelManifests = {binding.manifestDigest};
  for (const auto& offer : input.offers) issuerConfig.recipientPublicKeys[offer.observation().provider] = key('c');
  issuerConfig.contentKey = [](const auto&, const auto&) { return std::vector<std::uint8_t>(32, 42); };
  std::string authorityPublic(32, '\0'); std::size_t publicSize = authorityPublic.size();
  BOOST_REQUIRE_EQUAL(EVP_PKEY_get_raw_public_key(issuerConfig.authorityPrivateKey.get(),
    reinterpret_cast<unsigned char*>(authorityPublic.data()), &publicSize), 1);
  NativeRequestRuntime runtime;
  runtime.contract = {input.context.serviceName, "task", input.inspected.descriptor.adapterId,
    input.inspected.descriptor.adapter.descriptorDigest(), nativePlanningDigest("composition"), nativePlanningDigest("task")};
  runtime.requesterIdentity = ndn::Name("/requester").toUri(); runtime.protectionEpoch = issuerConfig.protectionEpoch;
  runtime.security = {nativePlanningDigest("runtime-policy"), true};
  runtime.budget.maxPolicyMs = 1000;
  runtime.grants = std::make_shared<NativeAuthenticatedGrantClient>(ndn::Name("/requester").toUri(), key('b'), ndn::Name("/authority").toUri(),
    authorityPublic, std::make_shared<NativeArtifactGrantIssuer>(issuerConfig),
    [&](const auto& name, const auto&, const auto&) { ++grantPublications; return name; });
  NativeApplicationInput application;
  application.taskName = "task"; application.payload = {1};
  application.inputSchemaDigest = input.inspected.descriptor.adapter.inputSchemaDigest;
  application.optionsSchemaDigest = input.inspected.descriptor.adapter.optionsSchemaDigest;
  const auto encoded = encodeNativeRequestEnvelope(input.inspected.descriptor, application, runtime.contract,
    input.context.requestId, 1, input.context.deadlineMs);
  ndn_service_framework::CollaborationAckClosure closure;
  closure.requestId = ndn::Name(input.context.requestId); closure.candidates = input.acks; closure.digest = input.ackDigest;
  auto cancelled = std::make_shared<std::atomic<bool>>(false);
  NativeRequestControl control{input.context.requestId, 1, std::chrono::steady_clock::now() + std::chrono::seconds(30),
    [cancelled] { return cancelled->load(); }};
  const auto planned = planNativeRequestCooperative(runtime, {}, input.inspected, encoded, splitter,
    NativePreSplitFirstPlacement(), preparation, admission, closure, control, input.context.deadlineMs, cancelled);
  BOOST_CHECK_EQUAL(publications, 1U);
  BOOST_CHECK_EQUAL(grantPublications, 1U);
  BOOST_REQUIRE_EQUAL(planned.corePlan.roles.size(), 1U);
  BOOST_CHECK(planned.corePlan.roles.front().terminalResponseOwner);
  BOOST_CHECK_EQUAL(planned.sealed.core.modelDigest, encoded.modelIntentDigest);
  BOOST_CHECK(planned.sealed.core.modelDigest != planned.sealed.core.sourceContentDigest);
  BOOST_REQUIRE(planned.sealed.core.fixedCoreOwner);
  BOOST_CHECK(planned.sealed.core.assemblyByRole.empty());
  BOOST_CHECK_EQUAL(runtime.fixedRoleAssignments->placementCore(runtime.requesterIdentity, runtime.contract.serviceName).get(),
                    planned.sealed.core.fixedCoreOwner.get());
  const auto selected = planned.corePlan.participantSelector->select(closure.candidates, planned.corePlan.roles);
  BOOST_REQUIRE_EQUAL(selected.size(), 1U);
  BOOST_CHECK_EQUAL(selected.front().provider.toUri(), planned.terminalProvider);
  BOOST_CHECK_EQUAL(selected.front().artifactDataName.toUri(), ndn::Name("/catalog/root").toUri());
  BOOST_CHECK(!selected.front().assignmentPayload.empty());

  // Both candidates hold the same source graph. A malformed later proposal
  // must leave the already validated assignment available for sealing.
  {
    class RejectSecondPlacement final : public CooperativePlacementStrategy {
    public:
      NativeStrategyIdentity identity() const override { return m_baseline.identity(); }

      NativeRolePlacementProposalV3
      proposeRoles(const NativeOfferBindingContext& context, const std::string& ackClosedDigest,
                   const std::vector<NativeSelectionRoleV3>& roles,
                   const std::vector<NativeAdmittedOfferV3>& offers, std::uint64_t nowMs,
                   const ExtensionControl& control) const override
      {
        auto proposal = m_baseline.proposeRoles(context, ackClosedDigest, roles, offers, nowMs, control);
        if (++calls == 2) {
          proposal.providerByRole.begin()->second = "/unadmitted-provider";
          proposal.placementDecisionV4 = NativeJson{
            {"status", "SCORED"}, {"score_ms", 1.0}, {"score_mode", "network-only"}};
        }
        return proposal;
      }

      mutable unsigned calls = 0;

    private:
      NativePreSplitFirstPlacement m_baseline;
    } placement;
    splitter.alternative = splitter.value;
    auto& weightBytes = splitter.alternative->requirementsByRole.begin()->second.weightBytes;
    weightBytes = weightBytes.value_or(0) + 1;
    splitter.alternative->candidateDigest = splitter.alternative->computedDigest();
    BOOST_REQUIRE_NE(splitter.value.candidateDigest, splitter.alternative->candidateDigest);
    BOOST_REQUIRE_NO_THROW(splitter.alternative->validate(input.inspected.graph));
    auto compareRuntime = runtime;
    compareRuntime.budget.maxCandidates = 2;
    compareRuntime.fixedRoleAssignments = std::make_shared<NativeFixedRoleAssignmentCache>();
    preparedCandidates.clear();
    const auto before = publications;
    const auto beforeGrants = grantPublications;
    const auto compared = planNativeRequestCooperative(compareRuntime, {}, input.inspected, encoded, splitter,
      placement, preparation, admission, closure, control, input.context.deadlineMs, cancelled);
    BOOST_CHECK_EQUAL(placement.calls, 2U);
    BOOST_CHECK(preparedCandidates == (std::vector<std::string>{
      splitter.value.candidateDigest, splitter.alternative->candidateDigest}));
    BOOST_CHECK_EQUAL(compared.sealed.core.candidateDigest, splitter.value.candidateDigest);
    BOOST_CHECK_EQUAL(publications, before + 1);
    BOOST_CHECK_EQUAL(grantPublications, beforeGrants + 1);
    const auto participants = compared.corePlan.participantSelector->select(
      closure.candidates, compared.corePlan.roles);
    BOOST_REQUIRE_EQUAL(participants.size(), 1U);
    BOOST_CHECK_EQUAL(participants.front().provider.toUri(), selected.front().provider.toUri());

    class ProbeBothCandidatesPlacement final : public CooperativePlacementStrategy
    {
    public:
      explicit ProbeBothCandidatesPlacement(std::string first) : m_first(std::move(first)) {}

      NativeStrategyIdentity identity() const override
      {
        return {"fixture-probe-both-candidates", "1", nativePlanningDigest("probe-both")};
      }

      NativeRolePlacementProposalV3
      proposeRoles(const NativeOfferBindingContext& context, const std::string& ackClosedDigest,
                   const std::vector<NativeSelectionRoleV3>&,
                   const std::vector<NativeAdmittedOfferV3>&, std::uint64_t,
                   const ExtensionControl& control) const override
      {
        control.requireActive();
        const auto& a = context.candidateProviders.at(0);
        const auto& b = context.candidateProviders.at(1);
        NativePlacementProbeIntentV1 intent;
        if (context.placementCandidateDigest == m_first)
          intent.observers.push_back({b, {{b, a}}, {{a, b}}});
        else {
          intent.observers.push_back({a, {}, {{b, a}}});
          intent.observers.push_back({b, {{b, a}}, {}});
        }
        return {context, ackClosedDigest, identity(), {}, {}, {}, std::nullopt, std::move(intent)};
      }

    private:
      std::string m_first;
    } probeBoth(splitter.value.candidateDigest);

    auto probeEncoded = encoded;
    const auto a = ndn::Name("/provider/a").toUri();
    const auto b = ndn::Name("/provider/b").toUri();
    probeEncoded.candidateProviders = {a, b};
    const auto probeEdge = [] (const std::string& source, const std::string& destination) {
      return NativeJson{{"src_provider", source}, {"dst_provider", destination}};
    };
    probeEncoded.allowedRttPairs = {probeEdge(b, a)};
    probeEncoded.allowedGoodputEdges = {probeEdge(a, b), probeEdge(b, a)};
    preparedCandidates.clear();
    const auto deferred = planNativeRequestCooperative(compareRuntime, {}, input.inspected, probeEncoded,
      splitter, probeBoth, preparation, admission, closure, control, input.context.deadlineMs,
      cancelled);
    BOOST_REQUIRE(deferred.placementProbeIntent);
    BOOST_CHECK(preparedCandidates == (std::vector<std::string>{
      splitter.value.candidateDigest, splitter.alternative->candidateDigest}));
    BOOST_CHECK_EQUAL(publications, before + 1);
    BOOST_CHECK_EQUAL(grantPublications, beforeGrants + 1);
    const auto& observers = deferred.placementProbeIntent->observers;
    BOOST_REQUIRE_EQUAL(observers.size(), 2U);
    BOOST_CHECK_EQUAL(observers[0].observerProvider, a);
    BOOST_CHECK_EQUAL(observers[1].observerProvider, b);
    BOOST_REQUIRE_EQUAL(observers[0].goodputEdges.size(), 1U);
    BOOST_REQUIRE_EQUAL(observers[1].goodputEdges.size(), 1U);
    BOOST_CHECK_EQUAL(observers[0].goodputEdges.front().sourceProvider, b);
    BOOST_CHECK_EQUAL(observers[1].goodputEdges.front().sourceProvider, a);
    BOOST_CHECK(observers[0].rttPairs.empty());
    BOOST_REQUIRE_EQUAL(observers[1].rttPairs.size(), 1U);
    BOOST_CHECK_EQUAL(observers[1].rttPairs.front().destinationProvider, a);
    splitter.alternative.reset();
  }

  // A stored key-table size/preflight failure must occur before the Planner
  // publishes the fixed-role source Data object.
  {
    auto storedIndex = std::make_shared<NativeModelObjectKeyIndexV1>();
    storedIndex->storedPublication = NativeStoredModelReference{
      ndn::Name("/model-owner"), ndn::Name("/repo"),
      ndn::Name("/model-owner/publication/root"),
      "sha256:" + std::string(64, 'a')};
    binding.modelObjectKeyIndex = storedIndex;

    auto boundedRuntime = runtime;
    boundedRuntime.fixedRoleAssignments = std::make_shared<NativeFixedRoleAssignmentCache>();
    std::size_t keyTablePreflights = 0;
    std::size_t fixedSourcePublications = 0;
    ndn::Name publishedRecipient;
    boundedRuntime.modelObjectKeyPublisher = [&](const auto&, const auto&, const auto&,
        const auto& recipient, const auto&, const auto&, const auto&) ->
        ndn_service_framework::LargeDataPublishResult {
      publishedRecipient = recipient.certificateName;
      ++keyTablePreflights;
      throw std::runtime_error("stored object key table exceeds its bound");
    };
    boundedRuntime.fixedRoleSourcePublisher = [&](const auto&, const auto&,
        const auto&) -> NativeFixedRoleSourceV1 {
      ++fixedSourcePublications;
      throw std::runtime_error("fixed-role source was published before table preflight");
    };
    BOOST_CHECK_THROW(planNativeRequestCooperative(boundedRuntime, {}, input.inspected, encoded,
      splitter, NativePreSplitFirstPlacement(), preparation, admission, closure,
      control, input.context.deadlineMs, cancelled), std::runtime_error);
    BOOST_CHECK_EQUAL(keyTablePreflights, 1U);
    BOOST_CHECK_EQUAL(fixedSourcePublications, 0U);

    // With no tensor edges, only the stored model requires an encryption recipient.
    BOOST_REQUIRE(input.split.executionPlan.dependencies.empty());
    boundedRuntime.requiresStoredModelRecipient = true;
    BOOST_REQUIRE_GE(closure.candidates.size(), 2U);
    const auto& eligible = closure.candidates.back().providerName;
    const auto planStored = [&] (bool includeRecipient) {
      auto current = closure;
      current.invocationV3 = true;
      for (auto& ack : current.candidates) {
        const auto payload = ack.ack.getPayload();
        auto offer = nativeParseJson(std::string(payload.begin(), payload.end()));
        if (includeRecipient && ack.providerName == eligible) {
          const auto& cert = certificates.at(ack.providerName.toUri()).wireEncode();
          offer["tensor_recipient_v1"] = ndn_service_framework::selectionGatedHex(
            ndn::span<const uint8_t>(cert.data(), cert.size()));
        }
        const auto wire = signOffer(std::move(offer));
        ndn_service_framework::RequestAckMessage message;
        message.setStatus(true);
        message.setUserToken(std::string(32, 'a'));
        message.setProviderToken(std::string(32, 'b'));
        message.setControllerVersion({5, 9});
        message.setAckMetaData(ndn::Buffer(wire.begin(), wire.end()));
        BOOST_REQUIRE(ack.ack.wireDecodeV3(message.wireEncodeV3()));
        BOOST_REQUIRE(!ack.ack.hasSelectionInputKeyOffer());
      }
      planNativeRequestCooperative(boundedRuntime, {}, input.inspected, encoded, splitter,
        NativePreSplitFirstPlacement(), preparation, admission, current, control,
        input.context.deadlineMs, cancelled);
    };
    const auto beforeMissing = grantPublications;
    BOOST_CHECK_THROW(planStored(false), std::runtime_error);
    BOOST_CHECK_EQUAL(grantPublications, beforeMissing);
    BOOST_CHECK_EQUAL(keyTablePreflights, 1U);
    BOOST_CHECK_EXCEPTION(planStored(true), std::runtime_error, [] (const auto& error) {
      return std::string(error.what()) == "stored object key table exceeds its bound";
    });
    BOOST_CHECK_EQUAL(keyTablePreflights, 2U);
    BOOST_CHECK_EQUAL(publishedRecipient, certificates.at(eligible.toUri()).getName());
    binding.modelObjectKeyIndex.reset();
    BOOST_CHECK_EXCEPTION(planStored(true), std::invalid_argument, [] (const auto& error) {
      return std::string(error.what()) == "stored model binding differs from the prepared request";
    });
    BOOST_CHECK_EQUAL(keyTablePreflights, 2U);
    BOOST_CHECK_EQUAL(fixedSourcePublications, 0U);
  }

  // The real planner must reuse the same fixed-source owner. Publication is a
  // controlled port here; actual encrypted publication is a separate runtime check.
  {
    auto observedRuntime = runtime;
    observedRuntime.fixedRoleAssignments = std::make_shared<NativeFixedRoleAssignmentCache>();
    std::size_t fixedPublications = 0;
    observedRuntime.fixedRoleSourcePublisher = [&](const auto& projection, const auto& fixed,
                                                   const NativeRequestControl& current) {
      current.requireActive();
      ++fixedPublications;
      const auto wire = nativeFixedRoleAssignmentV1ToJson(fixed);
      const auto digest = nativePlanningDigest(wire);
      auto name = nativeFixedRoleSourceContentName(projection, fixed)
        .representationPrefix(ndn::Name(observedRuntime.requesterIdentity), std::string(64, 'a'))
        .append("DATA");
      return NativeFixedRoleSourceV1{name.toUri(ndn::name::UriFormat::CANONICAL), digest,
        wire.size(), std::make_shared<int>(1)};
    };
    auto observedControl = control;
    observedControl.workStatistics = std::make_shared<NativeWorkStatistics>();
    const auto first = planNativeRequestCooperative(observedRuntime, {}, input.inspected, encoded, splitter,
      NativePreSplitFirstPlacement(), preparation, admission, closure, observedControl,
      input.context.deadlineMs, cancelled);
    const auto firstStatistics = observedControl.workStatistics->snapshot();
    observedControl.workStatistics = std::make_shared<NativeWorkStatistics>();
    const auto second = planNativeRequestCooperative(observedRuntime, {}, input.inspected, encoded, splitter,
      NativePreSplitFirstPlacement(), preparation, admission, closure, observedControl,
      input.context.deadlineMs, cancelled);
    const auto secondStatistics = observedControl.workStatistics->snapshot();
    BOOST_CHECK_EQUAL(fixedPublications, 1U);
    BOOST_REQUIRE_EQUAL(first.fixedRoleSources.size(), 1U);
    BOOST_REQUIRE_EQUAL(second.fixedRoleSources.size(), 1U);
    BOOST_CHECK_EQUAL(first.fixedRoleSources.front().get(), second.fixedRoleSources.front().get());
    BOOST_CHECK_EQUAL(firstStatistics.counts.at("fixedSource.cacheMisses"), 1U);
    BOOST_CHECK_EQUAL(firstStatistics.counts.at("fixedRole.cacheMisses"), 1U);
    BOOST_CHECK_EQUAL(secondStatistics.counts.at("fixedSource.cacheHits"), 1U);
    BOOST_CHECK_EQUAL(secondStatistics.counts.at("fixedRole.cacheHits"), 1U);
    BOOST_CHECK(firstStatistics.complete);
    BOOST_CHECK(secondStatistics.complete);
    BOOST_CHECK_EQUAL(firstStatistics.activeSpans, 0U);
    BOOST_CHECK_EQUAL(secondStatistics.activeSpans, 0U);
  }

  NativeConversationTurn leaseTurn;
  leaseTurn.parent.conversationId = "conversation-grant-lease-1";
  leaseTurn.parent.parentContextEpoch = 0;
  leaseTurn.parent.serviceName = input.context.serviceName;
  leaseTurn.parent.requestContractDigest = encoded.requestContractDigest;
  leaseTurn.parent.retentionDeadlineMs = 2'000'000'060'000ULL;
  leaseTurn.successorContextEpoch = 1;
  leaseTurn.requestId = input.context.requestId;
  leaseTurn.executionRequestId = input.context.requestId;
  leaseTurn.attempt = 1;
  const auto leaseFirst = planNativeRequestCooperative(runtime, {}, input.inspected, encoded, splitter,
    NativePreSplitFirstPlacement(), preparation, admission, closure, control,
    input.context.deadlineMs, cancelled, &leaseTurn);
  BOOST_REQUIRE(leaseFirst.grantLease.has_value());
  BOOST_REQUIRE(leaseFirst.grantLease->fixedContext);
  BOOST_REQUIRE(leaseFirst.grantLease->projectionLayout);
  auto grantPublicationsAfterFirstLease = grantPublications;
  leaseTurn.grantLease = leaseFirst.grantLease;
  const auto leaseSecond = planNativeRequestCooperative(runtime, {}, input.inspected, encoded, splitter,
    NativePreSplitFirstPlacement(), preparation, admission, closure, control,
    input.context.deadlineMs, cancelled, &leaseTurn);
  BOOST_REQUIRE(leaseSecond.grantLease.has_value());
  BOOST_CHECK(leaseSecond.sealed.core.reusedFixedCore);
  BOOST_CHECK_EQUAL(leaseSecond.sealed.core.fixedCoreOwner.get(), leaseFirst.sealed.core.fixedCoreOwner.get());
  BOOST_CHECK_EQUAL(&leaseSecond.sealed.core.roleContracts(), &leaseFirst.sealed.core.roleContracts());
  BOOST_CHECK(leaseSecond.grantLease->fixedContext == leaseFirst.grantLease->fixedContext);
  BOOST_CHECK_EQUAL(leaseSecond.grantLease->scope.scopeDigest, leaseFirst.grantLease->scope.scopeDigest);
  BOOST_CHECK(leaseSecond.grantLease->projectionLayout == leaseFirst.grantLease->projectionLayout);
  BOOST_CHECK_EQUAL(grantPublications, grantPublicationsAfterFirstLease);
  BOOST_CHECK_EQUAL(leaseSecond.sealed.grants.size(), leaseFirst.sealed.grants.size());

  // An extension can replace the shared cache during publication. This
  // request keeps the immutable owner pinned by its preflight validation.
  unsigned cacheClearsDuringPublication = 0;
  publicationHook = [&] {
    ++cacheClearsDuringPublication;
    runtime.fixedRoleAssignments->clear();
    BOOST_CHECK(!runtime.fixedRoleAssignments->placementCore(
      runtime.requesterIdentity, runtime.contract.serviceName));
  };
  const auto cacheClearedDuringPublication = planNativeRequestCooperative(
    runtime, {}, input.inspected, encoded, splitter,
    NativePreSplitFirstPlacement(), preparation, admission, closure, control,
    input.context.deadlineMs, cancelled, &leaseTurn);
  publicationHook = {};
  BOOST_REQUIRE_EQUAL(cacheClearsDuringPublication, 1U);
  BOOST_CHECK(cacheClearedDuringPublication.sealed.core.reusedFixedCore);
  BOOST_CHECK_EQUAL(cacheClearedDuringPublication.sealed.core.fixedCoreOwner.get(),
                    leaseSecond.sealed.core.fixedCoreOwner.get());
  BOOST_CHECK_EQUAL(grantPublications, grantPublicationsAfterFirstLease);

  auto missingScopeOwner = leaseTurn;
  missingScopeOwner.grantLease->fixedContext.reset();
  const auto upgradedLease = planNativeRequestCooperative(runtime, {}, input.inspected, encoded, splitter,
    NativePreSplitFirstPlacement(), preparation, admission, closure, control,
    input.context.deadlineMs, cancelled, &missingScopeOwner);
  BOOST_REQUIRE(upgradedLease.grantLease);
  BOOST_REQUIRE(upgradedLease.grantLease->fixedContext);
  BOOST_CHECK(upgradedLease.grantLease->fixedContext != leaseFirst.grantLease->fixedContext);
  BOOST_CHECK_EQUAL(upgradedLease.grantLease->scope.scopeDigest, leaseFirst.grantLease->scope.scopeDigest);
  BOOST_CHECK_EQUAL(grantPublications, grantPublicationsAfterFirstLease);

  auto changedPublicScope = leaseTurn;
  changedPublicScope.grantLease->scope.scopeDigest = "sha256:" + std::string(64, 'e');
  const auto repairedLease = planNativeRequestCooperative(runtime, {}, input.inspected, encoded, splitter,
    NativePreSplitFirstPlacement(), preparation, admission, closure, control,
    input.context.deadlineMs, cancelled, &changedPublicScope);
  BOOST_REQUIRE(repairedLease.grantLease);
  BOOST_REQUIRE(repairedLease.grantLease->fixedContext);
  BOOST_CHECK(repairedLease.grantLease->fixedContext != leaseFirst.grantLease->fixedContext);
  BOOST_CHECK_EQUAL(repairedLease.grantLease->scope.scopeDigest, leaseFirst.grantLease->scope.scopeDigest);
  BOOST_CHECK_EQUAL(grantPublications, grantPublicationsAfterFirstLease + 1);

  auto changedConversation = leaseTurn;
  changedConversation.parent.conversationId = "conversation-grant-lease-new-scope";
  const auto independentLease = planNativeRequestCooperative(runtime, {}, input.inspected, encoded, splitter,
    NativePreSplitFirstPlacement(), preparation, admission, closure, control,
    input.context.deadlineMs, cancelled, &changedConversation);
  BOOST_REQUIRE(independentLease.grantLease);
  BOOST_CHECK(independentLease.grantLease->fixedContext != leaseFirst.grantLease->fixedContext);
  BOOST_CHECK_NE(independentLease.grantLease->scope.scopeDigest, leaseFirst.grantLease->scope.scopeDigest);
  BOOST_CHECK_EQUAL(grantPublications, grantPublicationsAfterFirstLease + 2);
  grantPublicationsAfterFirstLease = grantPublications;

  // Exercise real planner forwarding before publication. The probe deliberately
  // stops at the strategy boundary; it is not a successful inference fixture.
  struct PreferenceObserved {};
  class PreferenceProbe final : public CooperativePlacementStrategy {
  public:
    std::map<std::string, std::string> expected;
    std::vector<std::string> expectedCapabilities;
    bool clearRequirements = false;
    mutable std::size_t calls = 0;
    NativeStrategyIdentity identity() const override { return NativePreSplitFirstPlacement().identity(); }
    NativeRolePlacementProposalV3 proposeRoles(const NativeOfferBindingContext& context,
      const std::string& ackDigest, const std::vector<NativeSelectionRoleV3>& roles,
      const std::vector<NativeAdmittedOfferV3>& offers, std::uint64_t nowMs,
      const ExtensionControl& control) const override
    {
      ++calls;
      BOOST_CHECK(context.preferredProvidersByRole == expected);
      BOOST_CHECK(context.requiredExecutionCapabilities == expectedCapabilities);
      if (clearRequirements) {
        auto modified = context;
        modified.requiredExecutionCapabilities.clear();
        return NativePreSplitFirstPlacement().proposeRoles(modified, ackDigest, roles, offers, nowMs, control);
      }
      throw PreferenceObserved{};
    }
  } probe;
  // A complete owner-side continuation reuses the sealed assignment. The
  // controlled parent receipt map exercises projection binding; runtime
  // receipt authentication is covered by the Conversation integration path.
  auto pinned = leaseTurn;
  pinned.parent.parentContextEpoch = 1;
  pinned.successorContextEpoch = 2;
  pinned.providersByRole = leaseFirst.sealed.core.assignment.providerByRole;
  pinned.parent.expectedRoles = leaseFirst.sealed.core.executionPlan.roles;
  NativeJson roleMap = NativeJson::array();
  NativeJson receipts = NativeJson::object();
  for (const auto& [role, provider] : pinned.providersByRole) {
    roleMap.push_back(NativeJson::array({role, provider}));
    receipts[role] = input.inspected.modelManifestDigest;
  }
  pinned.parent.planRoleMapDigest = nativePlanningDigest(nativeCanonicalJson(roleMap));
  pinned.parent.parentCheckpointDigest = input.inspected.modelManifestDigest;
  pinned.parent.parentCheckpointWire = nativeCanonicalJson(
    NativeJson{{"roleReceiptDigests", receipts}});
  probe.expected = pinned.providersByRole;
  for (auto& ack : closure.candidates) {
    auto fields = ack.ack.hasProviderCapabilityOffer()
      ? ack.ack.getProviderCapabilityOffer() : ndn_service_framework::ProviderCapabilityOffer{};
    BOOST_REQUIRE(!fields.hasField(NATIVE_PROVIDER_OFFER_V4_FIELD));
    fields.setField(NATIVE_PROVIDER_TENSOR_TRANSPORT_V1_FIELD, nativeCanonicalJson(NativeJson{
      {"schema", "ndnsf-di-tensor-transport-v1"}, {"boot_epoch", "current-provider-boot"},
      {"segment_payload_bytes", std::uint64_t{7000}}}));
    ack.ack.setProviderCapabilityOffer(fields);
  }
  // A long cold turn can outlive the requester-wide placement cache while
  // the authenticated conversation lease still owns the exact placement.
  runtime.fixedRoleAssignments->clear();
  BOOST_REQUIRE(!runtime.fixedRoleAssignments->placementCore(
    runtime.requesterIdentity, runtime.contract.serviceName));
  const auto reused = planNativeRequestCooperative(runtime, {}, input.inspected, encoded, splitter,
    probe, preparation, admission, closure, control, input.context.deadlineMs, cancelled, &pinned);
  BOOST_CHECK(reused.sealed.core.assignment.providerByRole == pinned.providersByRole);
  BOOST_CHECK_EQUAL(reused.sealed.core.fixedCoreOwner.get(), leaseFirst.sealed.core.fixedCoreOwner.get());
  BOOST_REQUIRE(reused.grantLease.has_value());
  BOOST_CHECK(reused.grantLease->fixedContext == pinned.grantLease->fixedContext);
  BOOST_CHECK(reused.grantLease->projectionLayout == pinned.grantLease->projectionLayout);
  BOOST_CHECK(!reused.placementProbeIntent);
  BOOST_CHECK_EQUAL(grantPublications, grantPublicationsAfterFirstLease);
  const auto successfulPublications = publications;
  const auto successfulGrantPublications = grantPublications;
  const auto leaseExpiry = pinned.grantLease->scope.expiresAtMs;
  pinned.grantLease->scope.expiresAtMs = input.context.deadlineMs;
  BOOST_CHECK_THROW(planNativeRequestCooperative(runtime, {}, input.inspected, encoded, splitter,
    probe, preparation, admission, closure, control, input.context.deadlineMs, cancelled,
    &pinned), PreferenceObserved);
  pinned.grantLease->scope.expiresAtMs = leaseExpiry;
  const auto roleMapDigest = pinned.parent.planRoleMapDigest;
  pinned.parent.planRoleMapDigest = input.inspected.modelManifestDigest;
  BOOST_CHECK_THROW(planNativeRequestCooperative(runtime, {}, input.inspected, encoded, splitter,
    probe, preparation, admission, closure, control, input.context.deadlineMs, cancelled,
    &pinned), PreferenceObserved);
  pinned.parent.planRoleMapDigest = roleMapDigest;
  pinned.attempt = 2;
  probe.expected.clear();
  BOOST_CHECK_THROW(planNativeRequestCooperative(runtime, {}, input.inspected, encoded, splitter,
    probe, preparation, admission, closure, control, input.context.deadlineMs, cancelled,
    &pinned), PreferenceObserved);
  NativeConversationTurn continuation;
  continuation.parent.parentContextEpoch = 1;
  continuation.providersByRole = {{input.roles.front().role, "/provider/b"}};
  probe.expected = continuation.providersByRole;
  BOOST_CHECK_THROW(planNativeRequestCooperative(runtime, {}, input.inspected, encoded, splitter,
    probe, preparation, admission, closure, control, input.context.deadlineMs, cancelled,
    &continuation), PreferenceObserved);
  continuation.attempt = 2;
  probe.expected.clear();
  BOOST_CHECK_THROW(planNativeRequestCooperative(runtime, {}, input.inspected, encoded, splitter,
    probe, preparation, admission, closure, control, input.context.deadlineMs, cancelled,
    &continuation), PreferenceObserved);
  continuation.attempt = 1;
  continuation.parent.parentContextEpoch = 0;
  BOOST_CHECK_THROW(planNativeRequestCooperative(runtime, {}, input.inspected, encoded, splitter,
    probe, preparation, admission, closure, control, input.context.deadlineMs, cancelled,
    &continuation), PreferenceObserved);
  {
    auto stepInput = input;
    makeStepCapabilityCandidate(stepInput);
    Splitter stepSplitter(stepInput.split);
    auto stepRuntime = runtime;
    stepRuntime.planningCache.reset();
    stepRuntime.fixedRoleAssignments = std::make_shared<NativeFixedRoleAssignmentCache>();
    PreferenceProbe capabilityProbe;
    capabilityProbe.expectedCapabilities = {NATIVE_STEP_PLAN_CAPABILITY_V2, NATIVE_SUM_CAPABILITY_V1};
    BOOST_CHECK_THROW(planNativeRequestCooperative(stepRuntime, {}, stepInput.inspected, encoded,
      stepSplitter, capabilityProbe, preparation, admission, closure, control,
      input.context.deadlineMs, cancelled), PreferenceObserved);
    capabilityProbe.clearRequirements = true;
    BOOST_CHECK_EXCEPTION(planNativeRequestCooperative(stepRuntime, {}, stepInput.inspected, encoded,
      stepSplitter, capabilityProbe, preparation, admission, closure, control,
      input.context.deadlineMs, cancelled), std::invalid_argument,
      [] (const std::invalid_argument& error) {
        return std::string(error.what()) == "native placement modified the admitted request snapshot";
      });
    BOOST_CHECK_EQUAL(capabilityProbe.calls, 2u);
    BOOST_CHECK_EQUAL(publications, successfulPublications);
    BOOST_CHECK_EQUAL(grantPublications, successfulGrantPublications);
  }
  cancelled->store(true);
  BOOST_CHECK_THROW(planNativeRequestCooperative(runtime, {}, input.inspected, encoded, splitter,
    NativePreSplitFirstPlacement(), preparation, admission, closure, control, input.context.deadlineMs, cancelled), std::runtime_error);
  BOOST_CHECK_EQUAL(publications, successfulPublications);
  BOOST_CHECK_EQUAL(grantPublications, successfulGrantPublications);

  cancelled->store(false);
  auto multipartRuntime = runtime;
  multipartRuntime.requiresStoredModelParts = true;
  multipartRuntime.fixedRoleAssignments = std::make_shared<NativeFixedRoleAssignmentCache>();
  BOOST_CHECK_EXCEPTION(planNativeRequestCooperative(multipartRuntime, {}, input.inspected, encoded,
    splitter, NativePreSplitFirstPlacement(), preparation, admission, closure, control,
    input.context.deadlineMs, cancelled), std::runtime_error, [](const auto& error) {
      return std::string(error.what()) == "DI_STORED_MODEL_PROVIDER_CAPABILITY_MISSING";
    });
  BOOST_CHECK_EQUAL(publications, successfulPublications);
  BOOST_CHECK_EQUAL(grantPublications, successfulGrantPublications);

  auto qualified = closure;
  const auto next = std::find_if(qualified.candidates.begin(), qualified.candidates.end(),
    [&](const auto& candidate) { return candidate.providerName == selected.front().provider; });
  BOOST_REQUIRE(next != qualified.candidates.end());
  const auto payload = next->ack.getPayload();
  auto offer = nativeParseJson(std::string(payload.begin(), payload.end()));
  if (!offer.contains("capabilities")) offer["capabilities"] = NativeJson::array();
  offer["capabilities"].push_back(NATIVE_STORED_MODEL_PARTS_CAPABILITY);
  const auto wire = resignOfferAcceptingRole(nativeCanonicalJson(offer), input.roles.front().role);
  ndn::Buffer signedPayload(wire.begin(), wire.end());
  next->ack.setPayload(signedPayload, signedPayload.size());
  const auto multipart = planNativeRequestCooperative(multipartRuntime, {}, input.inspected, encoded,
    splitter, NativePreSplitFirstPlacement(), preparation, admission, qualified, control,
    input.context.deadlineMs, cancelled);
  BOOST_CHECK_EQUAL(multipart.terminalProvider, next->providerName.toUri());
}

BOOST_AUTO_TEST_CASE(SharedTpPlanningUsesSignedAckAndReopensFixedSelections)
{
  auto f = oracle();
  auto sample = f.at("seal_cases").front();
  const std::vector<std::string> rankRoles{"/spec252/rank/0", "/spec252/rank/1", "/spec252/rank/2"};
  ndn_service_framework::test::BootstrapProfile profile;
  profile.providerCount = rankRoles.size();
  profile.serviceName = ndn::Name("/service");
  profile.userIdentity = ndn::Name("/requester");
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  ndn_service_framework::test::installSignedFixtureStatus(environment);
  environment.enableProductionIngressForTest();
  environment.disconnectProviderPeerTransportForTest();

  const auto policyTemplate = f.at("policy").at("entries").at(1);
  f["policy"]["entries"] = NativeJson::array();
  const auto offerTemplate = sample.at("offers").front().get<std::string>();
  sample["offers"] = NativeJson::array();
  for (std::size_t index = 0; index < rankRoles.size(); ++index) {
    const auto provider = environment.provider(index).getName().toUri();
    auto policy = policyTemplate;
    policy["provider"] = provider;
    policy["keyLocatorPrefix"] = provider + "/KEY/fixture";
    policy["certificateName"] = provider + "/KEY/fixture/issuer/v=1";
    f["policy"]["entries"].push_back(std::move(policy));
    auto offer = nativeParseJson(offerTemplate);
    offer["provider"] = offer["topology"]["provider"] = provider;
    offer["accepted_roles"] = {rankRoles[index]};
    offer["capabilities"] = {NATIVE_STEP_PLAN_CAPABILITY_V1, NATIVE_SUM_CAPABILITY_V1,
                             NATIVE_SHARED_TP_PARTIAL_CAPABILITY_V1};
    sample["offers"].push_back(resignOfferAcceptingRole(nativeCanonicalJson(offer), rankRoles[index]));
  }
  Input input(f, sample, true);
  ndn::security::KeyChain keychain("pib-memory:spec252-acks", "tpm-memory:spec252-acks");
  const auto certificates = groupCertificates(input, keychain);
  NativeOfferAdmission admission(uriProfileFixturePolicy(f),
    {{f.at("key_id"), f.at("public_pem")}}, f.at("candidate"));

  auto role = input.roles.front();
  input.roles.clear();
  std::vector<qwen::QwenTpUnit> units;
  std::map<std::string, NativeRoleResourceRequirement> requirements;
  NativeArtifactBinding artifacts;
  artifacts.manifestDigest = input.inspected.modelManifestDigest;
  artifacts.recipeDigest = role.recipeDigest;
  qwen::QwenTpShape shape;
  shape.hidden = 2048; shape.layers = 1; shape.queryHeads = 48;
  shape.kvHeads = 12; shape.headDim = 128; shape.ffn = 3072; shape.vocab = 151936;
  for (std::size_t rank = 0; rank < rankRoles.size(); ++rank) {
    const auto& name = rankRoles[rank];
    auto& unit = units.emplace_back();
    unit.roleId = name;
    unit.rank = rank;
    unit.layerEnd = 1;
    role.role = role.selectedRole = name;
    role.artifactDigest = nativePlanningDigest(name);
    role.expectedInputs = {{"input_ids", "int64", {1, 1}}, {"state", "float32", {1}}};
    role.expectedOutputs = {{"logits", "float32", {1, 1, static_cast<std::int64_t>(shape.vocab)}},
                            {"next_state", "float32", {1}}};
    input.roles.push_back(role);
    artifacts.sourceByRole[name] = "/catalog/root";
    artifacts.artifactNameByRole[name] = "/catalog/artifact";
    artifacts.artifactDigestByRole[name] = role.artifactDigest;
    requirements[name] = {{"onnxruntime"}, 1, 0, 0, 0, 0, 1.0};
  }
  input.split = qwen::buildQwenTpCandidate(input.inspected.graph, shape, units, "entry",
    rankRoles.front(), input.inspected.descriptor, artifacts.artifactDigestByRole, requirements);

  class Splitter final : public CooperativeModelSplitStrategy
  {
  public:
    explicit Splitter(const NativeSplitCandidate& value) : m_value(value) {}
    NativeStrategyIdentity identity() const override { return m_value.splitter; }
    std::vector<NativeSplitCandidate>
    enumerate(const NativeModelDescriptor&, const NativeGraphSnapshot&,
              const NativeCandidateBudget&, const ExtensionControl& control) const override
    {
      control.requireActive();
      return {m_value};
    }
  private:
    const NativeSplitCandidate& m_value;
  } splitter(input.split);
  auto registry = std::make_shared<NativeAdapterRegistry>();
  registry->freeze();
  NativeRequestPreparation preparation(registry, {},
    [&](const auto&, const auto&, const auto&, const auto&) { return artifacts; },
    [&](const auto&, const auto&, const auto&) { return input.roles; });
  const auto key = [] (unsigned char seed) {
    std::array<unsigned char, 32> bytes;
    bytes.fill(seed);
    return std::shared_ptr<EVP_PKEY>(EVP_PKEY_new_raw_private_key(
      EVP_PKEY_ED25519, nullptr, bytes.data(), bytes.size()), EVP_PKEY_free);
  };
  NativeGrantIssuerConfig issuer;
  issuer.authorityIdentity = "/authority";
  issuer.requesterIdentity = "/requester";
  issuer.protectionEpoch = role.protectionEpoch;
  issuer.keyId = "spec252";
  issuer.authorityPrivateKey = key('a');
  issuer.requesterPublicKey = key('b');
  issuer.allowedModelManifests = {artifacts.manifestDigest};
  issuer.contentKey = [] (const auto&, const auto&) { return std::vector<std::uint8_t>(32, 42); };
  for (const auto& offer : input.offers)
    issuer.recipientPublicKeys[offer.observation().provider] = key('c');
  std::string publicKey(32, '\0');
  std::size_t publicSize = publicKey.size();
  BOOST_REQUIRE_EQUAL(EVP_PKEY_get_raw_public_key(issuer.authorityPrivateKey.get(),
    reinterpret_cast<unsigned char*>(publicKey.data()), &publicSize), 1);

  NativeRequestRuntime runtime;
  const auto& adapter = input.inspected.descriptor.adapter;
  runtime.contract = {input.context.serviceName, "task", input.inspected.descriptor.adapterId,
    adapter.descriptorDigest(), nativePlanningDigest("spec252-contract"), nativePlanningDigest("task")};
  runtime.contract.generationMode = "TOKEN_STREAMING";
  runtime.contract.tokenizerDigest = nativePlanningDigest("tokenizer");
  runtime.requesterIdentity = issuer.requesterIdentity;
  runtime.protectionEpoch = issuer.protectionEpoch;
  runtime.inputLayoutDigest = nativePlanningDigest("spec252-input-layout");
  runtime.security = {nativePlanningDigest("spec252-policy"), true};
  runtime.budget.maxPolicyMs = 1000;
  std::map<std::string, std::string> publishedGrants;
  std::mutex publishedGrantsMutex;
  runtime.grants = std::make_shared<NativeAuthenticatedGrantClient>(
    issuer.requesterIdentity, key('b'), issuer.authorityIdentity, publicKey,
    std::make_shared<NativeArtifactGrantIssuer>(issuer),
    [&] (const auto& name, const auto& bytes, const auto&) {
      std::lock_guard<std::mutex> lock(publishedGrantsMutex);
      publishedGrants[name] = bytes;
      return name;
    });
  runtime.fixedRoleSourcePublisher = [&](const auto& projection, const auto& fixed,
                                         const NativeRequestControl& control) {
    control.requireActive();
    const auto wire = nativeFixedRoleAssignmentV1ToJson(fixed);
    ndn_service_framework::PreparedServiceRequest publicationContext;
    publicationContext.serviceName = profile.serviceName;
    publicationContext.requestId = ndn::Name(projection.requestId);
    ndn_service_framework::LargeDataPublishOptions publicationOptions;
    publicationOptions.contentName = nativeFixedRoleSourceContentName(projection, fixed);
    const auto key = environment.user().prepareHybridSendKeyForTest(profile.serviceName,
                                                                    "REQUEST-LARGE");
    for (std::size_t rank = 0; rank < rankRoles.size(); ++rank) {
      environment.provider(rank).cacheHybridReceiveKeyForTest(key.keyId, key.epochId, key.key);
    }
    auto publication = environment.user().publishEncryptedLargeData(publicationContext,
      std::vector<std::uint8_t>(wire.begin(), wire.end()), "spec252-fixed-" + fixed.digest().substr(7),
      ndn::DEFAULT_FRESHNESS_PERIOD, true, publicationOptions);
    if (!publication.success || !publication.servingLease)
      throw std::runtime_error("Spec252 could not publish the encrypted fixed role: " +
                               publication.errorMessage);
    return NativeFixedRoleSourceV1{publication.encryptedDataName.toUri(
      ndn::name::UriFormat::CANONICAL), nativePlanningDigest(wire), wire.size(),
      publication.servingLease};
  };
  NativeApplicationInput application;
  application.taskName = "task";
  application.payload = {1};
  application.inputSchemaDigest = adapter.inputSchemaDigest;
  application.optionsSchemaDigest = adapter.optionsSchemaDigest;
  const auto options = nativeCanonicalJson(NativeJson{{"useCache", true},
    {"outputMode", "TOKEN_STREAMING"}, {"maxNewTokens", 2}, {"eosTokenIds", {2}},
    {"tokenizerDigest", runtime.contract.tokenizerDigest}, {"tokenInputName", "input_ids"},
    {"stateInputNames", {"state"}}, {"stateOutputNames", {"next_state"}}});
  application.options.assign(options.begin(), options.end());
  NativeRequestOptions requestOptions;
  requestOptions.stream = ndn_service_framework::StreamRequestOptions{};
  requestOptions.stream->generationId.fill(0x11);
  requestOptions.stream->deadlineEpochMs = input.context.deadlineMs;
  requestOptions.stream->streamEpoch = 1;
  requestOptions.stream->eventKeyCommitment.fill(0x12);
  requestOptions.generation = nativeGenerationFromOptions(application.options, std::string(32, '1'));

  ndn_service_framework::CollaborationAckClosure closure;
  closure.requestId = ndn::Name(input.context.requestId);
  closure.candidates = input.acks;
  closure.digest = input.ackDigest;
  const auto encoded = encodeNativeRequestEnvelope(input.inspected.descriptor, application,
    runtime.contract, input.context.requestId, 1, input.context.deadlineMs);
  NativeRequestControl control{input.context.requestId, 1,
    std::chrono::steady_clock::now() + std::chrono::seconds(30), {}};
  const auto cancelled = std::make_shared<std::atomic<bool>>(false);
  const auto plan = [&] {
    return planNativeRequestCooperative(runtime, requestOptions, input.inspected, encoded, splitter,
      NativePreSplitFirstPlacement(), preparation, admission, closure, control,
      input.context.deadlineMs, cancelled);
  };
  const auto shared = plan();
  const auto sharedCount = [] (const auto& planned) {
    const auto& dependencies = planned.sealed.core.executionPlan.dependencies;
    return std::count_if(dependencies.begin(), dependencies.end(), isSharedTensorPartial);
  };
  BOOST_REQUIRE_EQUAL(sharedCount(shared), 6U);
  const auto selection = shared.corePlan.participantSelector->select(closure.candidates,
    shared.corePlan.roles);
  BOOST_REQUIRE_EQUAL(selection.size(), 3U);
  BOOST_REQUIRE_EQUAL(shared.fixedAssignments.size(), selection.size());

  std::vector<ndn::signal::ScopedConnection> bridges;
  for (std::size_t rank = 0; rank < rankRoles.size(); ++rank) {
    auto& source = environment.providerFace(rank);
    for (std::size_t peer = 0; peer < rankRoles.size(); ++peer) {
      if (rank == peer) continue;
      auto& destination = environment.providerFace(peer);
      const auto prefix = environment.provider(peer).getName();
      bridges.emplace_back(source.onSendInterest.connect(
        [&destination, prefix] (const ndn::Interest& interest) {
          if (prefix.isPrefixOf(interest.getName())) destination.receive(interest);
        }));
      bridges.emplace_back(source.onSendData.connect(
        [&destination] (const ndn::Data& data) { destination.receive(data); }));
    }
  }
  using Context = ndn_service_framework::ServiceProvider::CollaborationContext;
  std::vector<std::unique_ptr<Context>> contexts;
  std::vector<std::shared_ptr<NdnsfCollaborationDependencyIo>> transports;
  std::vector<std::shared_ptr<ProtectedRuntime>> protectedRuntimes;
  std::vector<std::shared_ptr<NativeWorkStatistics>> statistics;
  std::vector<std::future<ProviderRoleResult>> results;
  std::vector<std::function<std::future<ProviderRoleResult>()>> pending;
  std::atomic<unsigned> sums{0};
  unsigned handlerAdmissions = 0;
  ProviderRoleWorker worker(1, 3, 16, std::chrono::seconds(5));
  std::map<std::string, NativeRoleProjectionInputs> expandedInputs;
  std::map<std::string, NativeSelectionProjectionV3> compactByRole;
  std::map<std::string, std::shared_ptr<const NativeFixedRoleAssignmentV1>> fixedByRole;
  const auto valueForSlot = [] (const NativeStepSlotSpec& slot, float value) {
    NamedTensor tensor;
    tensor.name = slot.slotId;
    tensor.elementType = tensorElementTypeFromName(slot.dtype);
    for (const auto& extent : slot.shape) {
      const auto* fixed = std::get_if<std::int64_t>(&extent);
      tensor.shape.push_back(fixed ? *fixed : 1);
    }
    tensor.payload.resize(tensorStorageByteSize(tensor.elementType, tensor.shape));
    if (tensor.elementType == TensorElementType::Float32) {
      const auto scalar = float32Payload({value});
      for (std::size_t offset = 0; offset < tensor.payload.size(); offset += scalar.size())
        std::memcpy(tensor.payload.data() + offset, scalar.data(), scalar.size());
    }
    return makeEncodedTensorBundle(slot.slotId, {std::move(tensor)});
  };
  for (const auto& selected : selection) {
    const auto fixed = std::find_if(shared.fixedAssignments.begin(), shared.fixedAssignments.end(),
      [&](const auto& value) { return ndn::Name(value->provider()) == selected.provider; });
    BOOST_REQUIRE(fixed != shared.fixedAssignments.end());
    std::istringstream fixedWire(nativeFixedRoleAssignmentV1ToJson(**fixed));
    const auto reopened = nativeFixedRoleAssignmentV1FromJson(fixedWire);
    const auto& roleId = reopened->roleOwner()->selectedRole;
    std::istringstream invocation(std::string(selected.assignmentPayload.begin(),
      selected.assignmentPayload.end()));
    const auto compact = nativeSelectionInvocationV1FromJson(invocation, roleId, *reopened);
    BOOST_REQUIRE(compact.dataflow.endpointRange.has_value());
    const auto range = *compact.dataflow.endpointRange;
    const auto expand = [&] (const auto& base) {
      std::vector<NativeTensorEndpointV3> endpoints;
      for (const auto& endpoint : base) {
        if (endpoint.sourceKind != "ROLE") {
          endpoints.push_back(endpoint);
          continue;
        }
        for (std::uint64_t epoch = 0; epoch < range.epochCount; ++epoch) {
          endpoints.push_back(NativePlanProjectionBuilder::deriveGenerationEndpoint(
            endpoint, range, epoch));
        }
      }
      return endpoints;
    };
    auto& expanded = expandedInputs[roleId];
    expanded.executionRole = compact.executionRole;
    expanded.dataflow = compact.dataflow;
    expanded.dataflow.endpointRange.reset();
    expanded.dataflow.mayPublish = expand(compact.dataflow.mayPublish);
    expanded.dataflow.mustFetch = expand(compact.dataflow.mustFetch);
    compactByRole.emplace(roleId, compact);
    fixedByRole.emplace(roleId, reopened);
    auto roleSpec = roleSpecFromSelectionProjectionV3(compact, compact.provider, 0);
    BOOST_CHECK_EQUAL(std::count_if(roleSpec.outputs.begin(), roleSpec.outputs.end(),
      [](const auto& edge) { return edge.operationKind == "TENSOR_PARTIAL"; }), 2U);
    BOOST_CHECK_EQUAL(std::count_if(roleSpec.inputs.begin(), roleSpec.inputs.end(),
      [](const auto& edge) { return edge.operationKind == "TENSOR_PARTIAL"; }), 4U);
    const auto rank = std::find(rankRoles.begin(), rankRoles.end(), roleId) - rankRoles.begin();
    BOOST_REQUIRE_LT(static_cast<std::size_t>(rank), rankRoles.size());
    auto& provider = environment.provider(rank);
    BOOST_REQUIRE_EQUAL(provider.getName(), selected.provider);
    ndn_service_framework::ServiceProvider::CollaborationAssignment assignment;
    assignment.service = profile.serviceName;
    assignment.role = roleId;
    assignment.assignmentPayload = selected.assignmentPayload;
    assignment.assignedArtifact = selected.artifactDataName;
    assignment.workDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    assignment.workCurrent = [] { return true; };
    contexts.push_back(std::make_unique<Context>(provider, profile.userIdentity,
      closure.requestId, ndn_service_framework::RequestMessage(), assignment));
    statistics.push_back(makeNativeWorkStatistics());
    roleSpec.workStatistics = statistics.back();
    NativeProviderHandlerConfig config;
    config.plan = compact.plan;
    config.planDigest = compact.planDigest;
    installNativeProviderGroupCoordinatorFactory(config, compact.provider,
      certificates.at(compact.provider).getName().toUri(), &keychain);
    auto group = config.groupCoordinatorFactory(*contexts.back(),
      {{"groupCapabilityV1", compact.groupCapabilityV1},
       {"executionPlanDigest", compact.planDigest}}, statistics.back());
    const auto fields = parseNativeProviderAssignmentFields(selected.assignmentPayload, roleId,
                                                            &compact);
    NativeProtectedGrantConfig grant;
    grant.authorityIdentity = issuer.authorityIdentity;
    grant.authorityPublicKeyRaw = publicKey;
    grant.publicationIdentity = issuer.requesterIdentity;
    grant.recipientKey.material = std::string(32, 'c');
    const auto fetchGrant = [&](const auto& name, int timeout, const auto&) {
      BOOST_REQUIRE_GT(timeout, 0);
      return publishedGrants.at(name);
    };
    const auto offer = std::find_if(input.offers.begin(), input.offers.end(),
      [&](const auto& value) { return value.observation().provider == compact.provider; });
    BOOST_REQUIRE(offer != input.offers.end());
    const auto& boot = offer->observation().bootEpoch;
    auto authorized = ndnsf::di::detail::verifySelectedProviderGrant(
      compact, group, fields, boot, grant, fetchGrant, statistics.back());
    BOOST_REQUIRE(authorized->state() == ProtectedRuntimeState::GrantVerified);
    if (rank == 1) {
      config.localProviderName = compact.provider;
      config.providerBootId = boot;
      config.runnerFactory = std::make_shared<RegistryNativeModelRunnerFactory>();
      config.protectedRuntimeFactory = [grant, fetchGrant, boot] (
          Context& context, const NativeSelectionProjectionV3& projection,
          const std::shared_ptr<ProviderGroupCoordinator>& coordinator,
          const std::shared_ptr<NativeWorkStatistics>& work) {
        const auto localFields = parseNativeProviderAssignmentFields(
          context.assignment().assignmentPayload, context.role(), &projection);
        return ndnsf::di::detail::verifySelectedProviderGrant(
          projection, coordinator, localFields, boot, grant, fetchGrant, work);
      };
      config.runnerPreparationFactory = [&handlerAdmissions] (
          Context&, const NativeSelectionProjectionV3&,
          const std::shared_ptr<ProtectedRuntime>& checked) -> NativeModelRunnerSpec {
        if (!checked || checked->state() != ProtectedRuntimeState::GrantVerified)
          throw std::runtime_error("Spec252 handler authorization missing at preparation");
        ++handlerAdmissions;
        throw std::runtime_error("Spec252 admission observation complete");
      };
      std::string handlerFailure;
      config.requestStatisticsObserver =
        std::make_shared<std::function<void(const NativeRequestStatistics&)>>(
          [&handlerFailure] (const NativeRequestStatistics& result) {
            handlerFailure = result.failureReason;
          });
      auto handler = makeNativeProviderCollaborationHandler(config);
      ndn_service_framework::RequestMessage request;
      ndn::Buffer requestWire(encoded.wire.begin(), encoded.wire.end());
      request.setPayload(requestWire, requestWire.size());
      // The deliberate preparation failure publishes a terminal response
      // which echoes the request's one-time token.
      request.setUserToken("0123456789abcdef0123456789abcdef");
      request.setStreamRequestOptions(*requestOptions.stream);
      assignment.selectionDigest = nativePlanningDigest(selected.assignmentPayload.data(),
                                                        selected.assignmentPayload.size());
      ndn_service_framework::ServiceProviderTestAccess::recordSelectionReceived(
        provider, assignment.selectionDigest, profile.serviceName, closure.requestId);
      Context ingress(provider, profile.userIdentity, closure.requestId, request, assignment);
      auto done = std::async(std::launch::async, [&] { handler(ingress, request); });
      const auto finished = [&] {
        return done.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready;
      };
      environment.pumpUntil(finished);
      if (!finished()) {
        ingress.revokeCurrentWorkAuthority();
        environment.pumpUntil(finished);
      }
      BOOST_REQUIRE(finished());
      done.get();
      BOOST_REQUIRE_MESSAGE(handlerAdmissions == 1,
                            "TP3 Handler stopped before preparation: " + handlerFailure);
    }
    protectedRuntimes.push_back(authorized);
    transports.push_back(std::make_shared<NdnsfCollaborationDependencyIo>(
      *contexts.back(), 5000, 4096, 60000, group, authorized, 0, statistics.back()));
    std::map<std::string, TensorBundle> initial;
    for (const auto& step : *roleSpec.steps)
      for (const auto& slot : step.inputSlots)
        if (slot.source == "EPOCH_INPUT")
          initial.try_emplace(slot.slotId, valueForSlot(slot, 0));

    GenerationEpochLineageV1 lineage;
    lineage.requestId = compact.requestId;
    lineage.attemptEpoch = compact.attempt;
    lineage.planDigest = compact.planDigest;
    lineage.generationId = compact.generationContract.generationId;
    lineage.streamEpoch = 1;
    lineage.transitionKind = GenerationEpochLineageV1::PREFILL;
    lineage.logicalPrefixDigest = nativePlanningDigest("spec252-prefill-prefix");
    lineage.logicalPrefixTokenCount = 1;
    lineage.positionDigest = nativePlanningDigest("spec252-prefill-position");
    roleSpec.generationLineage = std::move(lineage);

    // The fixture supplies sealed prefill inputs in-process. The count oracle
    // concerns the rank DAG and excludes next-epoch feedback.
    const auto feedback = [](const auto& edge) { return edge.operationKind == "TOKEN_FEEDBACK"; };
    roleSpec.inputs.erase(std::remove_if(roleSpec.inputs.begin(), roleSpec.inputs.end(),
      [&](const auto& edge) { return feedback(edge) || edge.operationKind == "APPLICATION_INPUT"; }),
                          roleSpec.inputs.end());
    roleSpec.outputs.erase(std::remove_if(roleSpec.outputs.begin(), roleSpec.outputs.end(), feedback),
                           roleSpec.outputs.end());
    const auto run = [&, rank, valueForSlot] (const RoleExecutionContext& context) {
      const auto& step = *context.activeStep;
      if (step.stepId.find("/MLP/") != std::string::npos ||
          step.stepId.find("/HEAD") != std::string::npos) {
        const auto tensors = decodeTensorBundleViews(context.stepInputsBySlot.at("merged"));
        if (tensors.size() != 1 || tensors.front().elementType != TensorElementType::Float32 ||
            tensors.front().payload.size() != shape.hidden * sizeof(float)) {
          throw std::runtime_error("TP3 SUM output violates the sealed type or width");
        }
        for (std::size_t offset = 0; offset < tensors.front().payload.size(); offset += sizeof(float)) {
          float actual;
          std::memcpy(&actual, tensors.front().payload.data() + offset, sizeof(actual));
          if (actual != 1.0f) throw std::runtime_error("TP3 SUM differs from the rank-order oracle");
        }
        ++sums;
      }
      constexpr std::array<float, 3> partial{16777216.0f, -16777216.0f, 1.0f};
      std::map<std::string, TensorBundle> outputs;
      for (const auto& slot : step.outputSlots)
        outputs.emplace(slot.slotId, valueForSlot(slot, partial[rank]));
      return outputs;
    };
    pending.emplace_back([&, session = closure.requestId.toUri() + "/" + roleId,
      roleSpec = std::move(roleSpec), io = transports.back(),
      run, initial = std::move(initial)] () mutable {
      return worker.executeAsync(std::move(session), std::move(roleSpec),
                                 std::move(io), run, std::move(initial));
    });
  }
  for (auto& start : pending) results.push_back(start());
  const auto ready = [&] {
    return std::all_of(results.begin(), results.end(), [](const auto& result) {
      return result.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready;
    });
  };
  environment.pumpUntil(ready);
  if (!ready()) {
    for (const auto& transport : transports) transport->cancelPendingPrefetches();
    environment.pumpUntil(ready);
  }
  BOOST_REQUIRE(ready());
  std::set<std::string> published;
  std::map<std::string, unsigned> fetched;
  for (auto& result : results) {
    const auto execution = result.get();
    BOOST_REQUIRE_EQUAL(execution.inputTimings.size(), 4U);
    for (const auto& input : execution.inputTimings) {
      BOOST_CHECK(!input.preSatisfied);
      BOOST_CHECK_GT(input.bytes, 0U);
      ++fetched[input.plannedDataName];
    }
    BOOST_REQUIRE_EQUAL(execution.outputTimings.size(), 2U);
    for (const auto& output : execution.outputTimings) {
      BOOST_CHECK_GT(output.bytes, 0U);
      BOOST_CHECK(published.insert(output.plannedDataName).second);
    }
  }
  BOOST_REQUIRE_EQUAL(published.size(), 6U);
  BOOST_REQUIRE_EQUAL(fetched.size(), published.size());
  // Every published and fetched tensor name was admitted through the N5 schema, so the shape is asserted here:
  // the projection carries a phase, a step, a layer interval and a port for each of these endpoints.
  for (const auto& name : published) {
    const ndn::Name object(name);
    const auto index = [&object](const std::string& marker) {
      for (std::size_t position = 0; position + 1 < object.size(); ++position)
        if (object[position] == ndn::name::Component(marker))
          return position;
      return object.size();
    };
    BOOST_CHECK_LT(index("phase"), object.size());
    // The published name is the object prefix, so its last two components are `rep` and the identity.
    BOOST_REQUIRE_GE(object.size(), 2U);
    BOOST_CHECK(object[-2] == ndn::name::Component("rep"));
    BOOST_CHECK_EQUAL(object[-1].value_size(), 32U);
  }
  for (const auto& name : published) BOOST_CHECK_EQUAL(fetched.at(name), 2U);
  BOOST_CHECK_EQUAL(sums.load(), 4U);
  for (const auto& work : statistics) {
    BOOST_CHECK_EQUAL(work->snapshot().counts.at("tensor.objectManifestCalls"), 2U);
    BOOST_CHECK_EQUAL(work->snapshot().counts.at("sum.accumulators"), 2U);
  }
  auto cancelledRuntime = protectedRuntimes.front();
  bool zeroized = false;
  cancelledRuntime->registerHostPlaintextLease("fixture-cancel", [&] { zeroized = true; });
  cancelledRuntime->cancel("fixture cancellation");
  BOOST_CHECK(zeroized);
  BOOST_CHECK(cancelledRuntime->state() == ProtectedRuntimeState::Zeroized);
  for (std::size_t i = 1; i < protectedRuntimes.size(); ++i)
    protectedRuntimes[i]->complete();

  // The same consumer reads multiple partials from each of two peers.
  // A match for one publisher must never cover the other or a later endpoint.
  {
    std::vector<NativeSelectionProjectionV3> peers;
    for (const auto& entry : compactByRole)
      peers.push_back(entry.second);
    BOOST_REQUIRE_EQUAL(peers.size(), 3U);
    validateNativeSelectionProjectionSetV3(peers);
    auto& inputs = peers.front().dataflow.mustFetch;
    std::vector<std::string> publishers;
    for (const auto& input : inputs) {
      if (input.operation == "TENSOR_PARTIAL" &&
          std::find(publishers.begin(), publishers.end(), input.producerRole) == publishers.end())
        publishers.push_back(input.producerRole);
    }
    BOOST_REQUIRE_EQUAL(publishers.size(), 2U);
    const auto second = std::find_if(peers.begin(), peers.end(), [&](const auto& peer) {
      return peer.executionRole.roleId == publishers.back();
    });
    BOOST_REQUIRE(second != peers.end());
    ++second->generationContract.samplingSeed;
    BOOST_CHECK_EXCEPTION(validateNativeSelectionProjectionSetV3(peers),
                          std::invalid_argument, [] (const auto& error) {
      return std::string(error.what()) == "paired compact endpoints have unequal generation ranges";
    });
    --second->generationContract.samplingSeed;
    validateNativeSelectionProjectionSetV3(peers);
    const auto later = std::find_if(inputs.rbegin(), inputs.rend(), [&](const auto& input) {
      return input.operation == "TENSOR_PARTIAL" && input.producerRole == publishers.front();
    });
    BOOST_REQUIRE(later != inputs.rend());
    later->dependencyId.clear();
    BOOST_CHECK_EXCEPTION(validateNativeSelectionProjectionSetV3(peers),
                          std::invalid_argument, [] (const auto& error) {
      return std::string(error.what()) == "V3 shared TP partial has an invalid reader projection";
    });
  }

  NativePlanProjectionBuilder::certify(expandedInputs, shared.sealed);
  for (const auto& [roleId, expanded] : expandedInputs) {
    const auto& compact = compactByRole.at(roleId);
    auto full = compact;
    full.dataflow = expanded.dataflow;
    const auto& fixed = *fixedByRole.at(roleId);
    std::istringstream fullWire(nativeSelectionInvocationV2ToJson(full, fixed));
    const auto decoded = nativeSelectionInvocationV1FromJson(fullWire, roleId, fixed);
    BOOST_CHECK(!decoded.dataflow.endpointRange.has_value());
    const auto binding = [] (const auto& edges) {
      std::set<std::tuple<std::string, std::string, std::string, std::string>> result;
      for (const auto& edge : edges)
        result.emplace(edge.manifestDataName, edge.endpointDigest,
                       edge.consumerStepId, edge.consumerSlotId);
      return result;
    };
    for (std::uint64_t epoch = 0; epoch < compact.dataflow.endpointRange->epochCount; ++epoch) {
      const auto a = roleSpecFromSelectionProjectionV3(compact, compact.provider, epoch);
      const auto b = roleSpecFromSelectionProjectionV3(decoded, decoded.provider, epoch);
      BOOST_CHECK(binding(a.inputs) == binding(b.inputs));
      BOOST_CHECK(binding(a.outputs) == binding(b.outputs));
      // A protected feedback object is produced by the epoch preceding its consumer.
      std::size_t named = 0;
      for (const auto& edge : a.outputs) {
        if (edge.plannedDataName.empty()) continue;
        const bool fromPreviousEpoch = edge.operationKind == "TOKEN_FEEDBACK" &&
                                        !edge.namingCapabilityDigest.empty() && epoch > 0;
        const auto producerEpoch = fromPreviousEpoch ? epoch - 1 : epoch;
        const auto* expectedPhase = producerEpoch == 0 ? "prefill" : "continuation";
        const ndn::Name name(edge.plannedDataName);
        for (std::size_t index = 0; index + 1 < name.size(); ++index) {
          if (name[index] != ndn::name::Component("phase")) continue;
          ++named;
          BOOST_CHECK_EQUAL(name[index + 1].toUri(), expectedPhase);
          break;
        }
      }
      BOOST_CHECK_GT(named, 0U);
    }
  }

  const auto warm = plan();
  BOOST_CHECK_EQUAL(sharedCount(warm), 6U);
  BOOST_REQUIRE_EQUAL(warm.fixedRoleSources.size(), shared.fixedRoleSources.size());
  for (std::size_t i = 0; i < warm.fixedRoleSources.size(); ++i)
    BOOST_CHECK_EQUAL(warm.fixedRoleSources[i].get(), shared.fixedRoleSources[i].get());

  auto& oldAck = closure.candidates.back();
  const auto oldPayload = oldAck.ack.getPayload();
  auto oldOffer = nativeParseJson(std::string(oldPayload.begin(), oldPayload.end()));
  oldOffer["capabilities"] = {NATIVE_STEP_PLAN_CAPABILITY_V1, NATIVE_SUM_CAPABILITY_V1};
  const auto oldWire = resignOfferAcceptingRole(nativeCanonicalJson(oldOffer), rankRoles.back());
  ndn::Buffer oldBytes(oldWire.begin(), oldWire.end());
  oldAck.ack.setPayload(oldBytes, oldBytes.size());
  oldAck.authenticationEvidence.wireDigest = nativePlanningDigest(oldWire);
  runtime.fixedRoleAssignments = std::make_shared<NativeFixedRoleAssignmentCache>();
  const auto baseline = plan();
  BOOST_CHECK_EQUAL(sharedCount(baseline), 0U);
  const auto& baselineDeps = baseline.sealed.core.executionPlan.dependencies;
  BOOST_CHECK_EQUAL(std::count_if(baselineDeps.begin(), baselineDeps.end(),
    [](const auto& edge) { return edge.operationKind == "TENSOR_PARTIAL"; }), 12U);

  // Replan from a real token bundle. A 2,048-wide float32 partial is already
  // larger than a source segment at one token, and the prefill has two tokens.
  NamedTensor tokenInput;
  tokenInput.name = "input_ids";
  tokenInput.elementType = TensorElementType::Int64;
  tokenInput.shape = {1, 2};
  tokenInput.payload.resize(2 * sizeof(std::int64_t));
  application.payload = encodeTensorBundle({tokenInput});
  const auto withTokens = encodeNativeRequestEnvelope(input.inspected.descriptor, application,
    runtime.contract, input.context.requestId, 1, input.context.deadlineMs);
  for (auto& ack : closure.candidates) {
    const auto offer = std::find_if(input.offers.begin(), input.offers.end(), [&](const auto& item) {
      return ndn::Name(item.observation().provider) == ack.providerName;
    });
    BOOST_REQUIRE(offer != input.offers.end());
    ndn_service_framework::ProviderCapabilityOffer fields;
    fields.setField(NATIVE_PROVIDER_TENSOR_TRANSPORT_V1_FIELD, nativeCanonicalJson(NativeJson{
      {"schema", "ndnsf-di-tensor-transport-v1"}, {"boot_epoch", offer->observation().bootEpoch},
      {"segment_payload_bytes", std::uint64_t{7000}}}));
    fields.setField(NATIVE_PROVIDER_SEGMENT_MANIFEST_V1_FIELD,
      &ack == &closure.candidates.back() ? NATIVE_PROVIDER_SEGMENT_MANIFEST_V1_VALUE :
                                           NATIVE_GENERATION_SEGMENT_MANIFEST_CAPABILITY);
    ack.ack.setProviderCapabilityOffer(fields);
  }
  const auto manifestPlan = planNativeRequestCooperative(runtime, requestOptions, input.inspected, withTokens,
    splitter, NativePreSplitFirstPlacement(), preparation, admission, closure, control,
    input.context.deadlineMs, cancelled);
  const auto manifestSelection = manifestPlan.corePlan.participantSelector->select(
    closure.candidates, manifestPlan.corePlan.roles);
  BOOST_REQUIRE_EQUAL(manifestSelection.size(), rankRoles.size());
  std::size_t manifests = 0;
  std::size_t legacy = 0;
  const auto& legacyProvider = closure.candidates.back().providerName;
  for (const auto& selected : manifestSelection) {
    const auto fixed = std::find_if(manifestPlan.fixedAssignments.begin(),
      manifestPlan.fixedAssignments.end(), [&](const auto& value) {
        return ndn::Name(value->provider()) == selected.provider;
      });
    BOOST_REQUIRE(fixed != manifestPlan.fixedAssignments.end());
    std::istringstream invocation(std::string(selected.assignmentPayload.begin(),
                                              selected.assignmentPayload.end()));
    const auto projection = nativeSelectionInvocationV1FromJson(
      invocation, (*fixed)->roleOwner()->selectedRole, **fixed);
    BOOST_REQUIRE(projection.dataflow.endpointRange);
    const auto prefill = roleSpecFromSelectionProjectionV3(projection, projection.provider, 0);
    const auto decode = roleSpecFromSelectionProjectionV3(projection, projection.provider, 1);
    for (const auto& edge : prefill.inputs) {
      if (edge.operationKind != "TENSOR_PARTIAL") continue;
      BOOST_REQUIRE_EQUAL(edge.bundleTensorNames.size(), 1U);
      BOOST_CHECK_EQUAL(edge.bundleTensorNames.front(), edge.producerSlotId);
      const auto next = std::find_if(decode.inputs.begin(), decode.inputs.end(), [&](const auto& input) {
        return input.producerStepId == edge.producerStepId && input.producerRole == edge.producerRole;
      });
      BOOST_REQUIRE(next != decode.inputs.end());
      if (selected.provider == legacyProvider || ndn::Name(edge.producerProvider) == legacyProvider) {
        BOOST_CHECK(!edge.segmentManifest && !next->segmentManifest);
        ++legacy;
      }
      else {
        BOOST_REQUIRE(edge.segmentManifest && next->segmentManifest);
        BOOST_CHECK_EQUAL(edge.segmentManifest->sourceSegments, 3U);
        BOOST_CHECK_EQUAL(next->segmentManifest->sourceSegments, 2U);
        BOOST_CHECK_NE(edge.plannedDataName, next->plannedDataName);
        ++manifests;
      }
    }
  }
  BOOST_CHECK_EQUAL(manifests, 4U);
  BOOST_CHECK_EQUAL(legacy, 8U);
}

BOOST_AUTO_TEST_CASE(RequestPlannerAcquiresIndependentRoleGrantsConcurrently)
{
  const auto f = oracle();
  const auto sample = std::find_if(f.at("seal_cases").begin(), f.at("seal_cases").end(),
    [](const auto& value) { return value.at("name") == "rank_cover"; });
  BOOST_REQUIRE(sample != f.at("seal_cases").end());
  Input input(f, *sample);
  BOOST_REQUIRE_EQUAL(input.roles.size(), 2U);
  auto preparedRoles = input.roles;
  for (auto& role : preparedRoles)
    role.selectedRole = role.role + "#" + std::to_string(role.rank);

  class Splitter final : public CooperativeModelSplitStrategy {
  public:
    explicit Splitter(NativeSplitCandidate candidate) : value(std::move(candidate)) {}
    NativeStrategyIdentity identity() const override { return value.splitter; }
    std::vector<NativeSplitCandidate> enumerate(const NativeModelDescriptor&, const NativeGraphSnapshot&,
        const NativeCandidateBudget&, const ExtensionControl& control) const override
    {
      control.requireActive();
      return {value};
    }
    NativeSplitCandidate value;
  } splitter(input.split);

  NativeArtifactBinding binding;
  binding.manifestDigest = input.inspected.modelManifestDigest;
  binding.recipeDigest = preparedRoles.front().recipeDigest;
  for (const auto& role : preparedRoles) {
    binding.sourceByRole[role.selectedRole] = "/catalog/root";
    binding.artifactNameByRole[role.selectedRole] = "/catalog/artifact";
    binding.artifactDigestByRole[role.selectedRole] = role.artifactDigest;
  }
  auto registry = std::make_shared<NativeAdapterRegistry>();
  registry->freeze();
  NativeRequestPreparation preparation(registry, {},
    [&](const auto&, const auto&, const auto& roles, const auto&) {
      auto result = binding;
      result.sourceByRole.clear();
      result.artifactNameByRole.clear();
      result.artifactDigestByRole.clear();
      for (const auto& role : roles) {
        result.sourceByRole[role.selectedRole] = "/catalog/root";
        result.artifactNameByRole[role.selectedRole] = "/catalog/artifact";
        result.artifactDigestByRole[role.selectedRole] = role.artifactDigest;
      }
      return result;
    },
    [&](const auto&, const auto&, const auto&) { return preparedRoles; });
  NativeOfferAdmission admission(f.at("policy").dump(), {{f.at("key_id"), f.at("public_pem")}},
                                 f.at("candidate"));
  const auto key = [](char c) {
    const std::string bytes(32, c);
    return std::shared_ptr<EVP_PKEY>(EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr,
      reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size()), EVP_PKEY_free);
  };
  NativeGrantIssuerConfig issuerConfig;
  issuerConfig.authorityIdentity = "/authority";
  issuerConfig.requesterIdentity = "/requester";
  issuerConfig.protectionEpoch = input.roles.front().protectionEpoch;
  issuerConfig.keyId = "fixture-key";
  issuerConfig.authorityPrivateKey = key('a');
  issuerConfig.requesterPublicKey = key('b');
  issuerConfig.allowedModelManifests = {binding.manifestDigest};
  for (const auto& offer : input.offers)
    issuerConfig.recipientPublicKeys[offer.observation().provider] = key('c');
  issuerConfig.contentKey = [](const auto&, const auto&) {
    return std::vector<std::uint8_t>(32, 42);
  };
  std::string authorityPublic(32, '\0');
  std::size_t publicSize = authorityPublic.size();
  BOOST_REQUIRE_EQUAL(EVP_PKEY_get_raw_public_key(issuerConfig.authorityPrivateKey.get(),
    reinterpret_cast<unsigned char*>(authorityPublic.data()), &publicSize), 1);
  auto issuer = std::make_shared<NativeArtifactGrantIssuer>(issuerConfig);
  std::atomic<unsigned> activeIssues{0};
  std::atomic<unsigned> peakIssues{0};
  std::atomic<unsigned> issueCalls{0};
  const auto updatePeak = [&peakIssues](unsigned value) {
    auto observed = peakIssues.load(std::memory_order_relaxed);
    while (observed < value &&
           !peakIssues.compare_exchange_weak(observed, value, std::memory_order_relaxed)) {}
  };
  NativeAuthenticatedGrantClient::Issue issue =
    [issuer, &activeIssues, &issueCalls, updatePeak]
    (const auto& request, const auto& manifest, std::uint64_t expiresAtMs,
     const auto&) {
      ++issueCalls;
      const auto active = activeIssues.fetch_add(1) + 1;
      updatePeak(active);
      struct Guard {
        std::atomic<unsigned>& active;
        ~Guard() { active.fetch_sub(1); }
      } guard{activeIssues};
      std::this_thread::sleep_for(std::chrono::milliseconds(80));
      return issuer->issue(request, request.issuedAtMs, expiresAtMs, manifest);
    };
  std::atomic<unsigned> grantPublications{0};
  auto grants = std::make_shared<NativeAuthenticatedGrantClient>(
    "/requester", key('b'), "/authority", authorityPublic,
    issuerConfig.protectionEpoch, std::move(issue),
    [&grantPublications](const auto& name, const auto&, const auto&) {
      ++grantPublications;
      return name;
    });
  NativeRequestRuntime runtime;
  runtime.contract = {input.context.serviceName, "task", input.inspected.descriptor.adapterId,
    input.inspected.descriptor.adapter.descriptorDigest(), nativePlanningDigest("composition"),
    nativePlanningDigest("task")};
  runtime.requesterIdentity = "/requester";
  runtime.protectionEpoch = issuerConfig.protectionEpoch;
  runtime.security = {nativePlanningDigest("runtime-policy"), true};
  runtime.budget.maxPolicyMs = 1000;
  runtime.grants = std::move(grants);
  NativeApplicationInput application;
  application.taskName = "task";
  application.payload = {1};
  application.inputSchemaDigest = input.inspected.descriptor.adapter.inputSchemaDigest;
  application.optionsSchemaDigest = input.inspected.descriptor.adapter.optionsSchemaDigest;
  const auto encoded = encodeNativeRequestEnvelope(input.inspected.descriptor, application,
    runtime.contract, input.context.requestId, 1, input.context.deadlineMs);
  ndn_service_framework::CollaborationAckClosure closure;
  closure.requestId = ndn::Name(input.context.requestId);
  closure.candidates = input.acks;
  closure.digest = input.ackDigest;
  auto cancelled = std::make_shared<std::atomic<bool>>(false);
  NativeRequestControl control{input.context.requestId, 1,
    std::chrono::steady_clock::now() + std::chrono::seconds(30),
    [cancelled] { return cancelled->load(); }};

  std::string rejection;
  try {
    (void)planNativeRequestCooperative(runtime, {}, input.inspected, encoded, splitter,
      NativePreSplitFirstPlacement(), preparation, admission, closure, control,
      input.context.deadlineMs, cancelled);
  }
  catch (const std::exception& error) {
    rejection = error.what();
  }
  BOOST_CHECK_EQUAL(rejection, "projection has no unique terminal response owner");
  BOOST_CHECK_EQUAL(issueCalls.load(), input.roles.size());
  BOOST_CHECK_EQUAL(grantPublications.load(), input.roles.size());
  BOOST_CHECK_GE(peakIssues.load(), 2U);
}

enum class ProbeRemeasurementFixture { None, Stable, Unstable, Timeout };

void runPublicClientScenario(int scenario, bool spoofTargetedSigner,
                             bool timeoutTargetedMeasurement = false,
                             bool cancelAfterTargetedMeasurement = false,
                             bool spoofMeasurementSigner = false,
                             bool verifyLateBootstrapRelease = false,
                             bool timeoutCacheQuery = false,
                             bool cancelDuringCacheQuery = false,
                             ProbeRemeasurementFixture remeasurement = ProbeRemeasurementFixture::None)
{
  using namespace ndn_service_framework;
  class User final : public test::LocalServiceUser {
  public:
    using test::LocalServiceUser::LocalServiceUser;
    std::map<std::string, SelectionInputKeyOffer> groupKeys;
    std::map<std::string, std::string> providerBootEpochs;
    void seedAckTelemetry(const std::string& provider, const std::string& bootEpoch)
    {
      NetworkTelemetryKey key;
      key.providerName = ndn::Name(provider);
      key.serviceName = ndn::Name("/service");
      key.kind = NetworkTelemetrySampleKind::AckRtt;
      NetworkTelemetrySample sample;
      sample.kind = NetworkTelemetrySampleKind::AckRtt;
      sample.rttMs = 5.0;
      sample.elapsedMs = 5.0;
      sample.peerBootEpoch = bootEpoch;
      m_networkTelemetry.update(key, sample);
    }
    void offer(const ndn::Name& id, const std::string& wire,
               const std::string& v4Capability = {}, bool closeAckWindow = true) {
      auto& call = m_pendingCalls.at(id);
      RequestAckMessage ack;
      ack.setStatus(true); ack.setUserToken(call.requestMessage.getUserToken());
      ack.setProviderToken("provider-token");
      ndn::Buffer bytes(wire.begin(), wire.end()); ack.setPayload(bytes, bytes.size());
      if (!v4Capability.empty()) {
        ProviderCapabilityOffer capabilities;
        capabilities.setField(NATIVE_PROVIDER_OFFER_V4_FIELD, v4Capability);
        ack.setProviderCapabilityOffer(capabilities);
      }
      const auto decoded = decodeNativeProviderOfferV3(wire);
      providerBootEpochs[decoded.provider] = decoded.bootEpoch;
      seedAckTelemetry(decoded.provider, v4Capability.empty() ? decoded.bootEpoch :
                       "stale-boot-for-" + decoded.provider);
      if (groupKeys.count(decoded.provider)) ack.setSelectionInputKeyOffer(groupKeys.at(decoded.provider));
      // This supplies the Core authentication boundary as a local fixture.
      // Offer admission still verifies the actual Ed25519 signature below.
      call.requestAcks.push_back({ndn::Name(decoded.provider), call.serviceName, id, ack,
        {decoded.provider, decoded.provider + "/KEY/fixture/issuer/v=1", nativePlanningDigest(wire), true},
        v4Capability.empty() ? std::nullopt : std::optional<double>{5.0},
        v4Capability.empty() ? 0 : static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count())});
      call.providerTokens[decoded.provider] = "provider-token";
      if (closeAckWindow)
        closeOffers(id);
    }
    void closeOffers(const ndn::Name& id) {
      auto& call = m_pendingCalls.at(id);
      call.ackWindowExpired = true;
      closeDeferredCollaborationAcks(id, call);
    }
    bool committed(const ndn::Name& id) const {
      const auto it = m_pendingCalls.find(id);
      return it != m_pendingCalls.end() && it->second.collaborationPlanCommitted;
    }
    ndn::Name terminalResponseProvider(const ndn::Name& id) const {
      const auto it = m_pendingCalls.find(id);
      if (it == m_pendingCalls.end()) return {};
      for (const auto& role : it->second.collaborationPlan.roles) {
        if (!role.terminalResponseOwner) continue;
        const auto participant = std::find_if(
          it->second.collaborationCommittedParticipants.begin(),
          it->second.collaborationCommittedParticipants.end(),
          [&role](const auto& value) { return value.role == role.role; });
        if (participant != it->second.collaborationCommittedParticipants.end())
          return ndn::Name(participant->provider);
      }
      return {};
    }
    ResponseHandler responseCallback(const ndn::Name& id) { return m_pendingCalls.at(id).responseHandler; }
    TimeoutHandler timeoutCallback(const ndn::Name& id) { return m_pendingCalls.at(id).timeoutHandler; }
    auto streamCallbacks(const ndn::Name& id) { return m_streamStates.at(id); }
    std::vector<ndn::Name> pendingIds() const {
      std::vector<ndn::Name> result;
      for (const auto& pair : m_pendingCalls) result.push_back(pair.first);
      return result;
    }
    std::vector<std::pair<ndn::Name, ndn::Name>> pendingTargetedCalls() const {
      std::vector<std::pair<ndn::Name, ndn::Name>> result;
      for (const auto& pair : m_pendingCalls) {
        const auto provider = pair.second.requestMessage.getTargetProvider();
        if (!provider.empty()) result.emplace_back(pair.first, provider);
      }
      return result;
    }
    std::string requestWire(const ndn::Name& id) {
      const auto bytes = m_pendingCalls.at(id).requestMessage.getPayload();
      return std::string(bytes.begin(), bytes.end());
    }
    std::string privateRequestWire(const ndn::Name& id) const
    {
      const auto& plaintext = m_pendingCalls.at(id).requestScopedPlaintext.value();
      return std::string(plaintext.begin(), plaintext.end());
    }
    void deliver(const ndn::Name& id, const ndn::Name& provider, const ResponseMessage& response) {
      handleResponse(id, provider, response);
    }
    void seedConversationScope(const ndn::Name& id, const std::string& scope,
                               const ndn::Buffer& key) {
      std::lock_guard<std::mutex> lock(m_verifiedCollaborationMutex);
      m_userCollaborationScopeKeys[id][scope] = key;
    }
    void seedConversationData(VerifiedCollaborationData data) {
      std::lock_guard<std::mutex> lock(m_verifiedCollaborationMutex);
      m_verifiedCollaborationData[data.requestId].push_back(std::move(data));
      m_verifiedCollaborationCv.notify_all();
    }
    std::string assignmentField(const ndn::Name& id, const ndn::Name& provider,
                                const char* field) const {
      auto payload = getSelectionAssignmentPayloadForTest(id, provider);
      if (payload.empty()) {
        const auto pending = m_pendingCalls.find(id);
        if (pending != m_pendingCalls.end()) {
          for (const auto& participant : pending->second.collaborationCommittedParticipants) {
            if (participant.provider == provider) {
              const auto role = std::find_if(pending->second.collaborationPlan.roles.begin(),
                pending->second.collaborationPlan.roles.end(),
                [&](const auto& value) { return value.role == participant.role; });
              if (role != pending->second.collaborationPlan.roles.end()) {
                payload = role->assignmentPayload;
                break;
              }
            }
          }
        }
      }
      BOOST_REQUIRE(!payload.empty());
      const auto value = nativeParseJson(std::string(payload.begin(), payload.end()));
      BOOST_REQUIRE(value.is_object());
      return value.value(field, std::string{});
    }
  };
  const auto f = oracle();
  const auto sample = std::find_if(f.at("seal_cases").begin(), f.at("seal_cases").end(),
    [](const auto& value) { return value.at("name") == "cpu"; });
  BOOST_REQUIRE(sample != f.at("seal_cases").end());
  auto probeSample = std::find_if(f.at("seal_cases").begin(), f.at("seal_cases").end(),
    [](const auto& value) { return value.at("name") == "rank_cover"; });
  if (scenario == 16)
  BOOST_REQUIRE(probeSample != f.at("seal_cases").end());
  auto ownedInput = std::make_shared<Input>(f,
    scenario == 16 ? *probeSample : *sample, true);
  if (scenario == 16)
    makeInterRoleProbeInput(*ownedInput);
  const auto& input = *ownedInput;
  class Splitter final : public CooperativeModelSplitStrategy {
  public:
    explicit Splitter(NativeSplitCandidate candidate) : value(std::move(candidate)) {}
    NativeStrategyIdentity identity() const override { return value.splitter; }
    std::vector<NativeSplitCandidate> enumerate(const NativeModelDescriptor&, const NativeGraphSnapshot&,
      const NativeCandidateBudget&, const ExtensionControl& control) const override
    {
      control.requireActive();
      return {value};
    }
    NativeSplitCandidate value;
  };
  class ProbeOncePlacement final : public CooperativePlacementStrategy {
  public:
    explicit ProbeOncePlacement(bool invalidIntent, bool useAllowedRttPair = false,
                                bool useObservationAwareStrategy = false)
      : invalidIntent(invalidIntent), useAllowedRttPair(useAllowedRttPair),
        useObservationAwareStrategy(useObservationAwareStrategy)
    {}
    NativeStrategyIdentity identity() const override
    {
      return useObservationAwareStrategy ? observationAware.identity() : baseline.identity();
    }
    NativeRolePlacementProposalV3 proposeRoles(
      const NativeOfferBindingContext& context, const std::string& ackClosedDigest,
      const std::vector<NativeSelectionRoleV3>& roles,
      const std::vector<NativeAdmittedOfferV3>& offers,
      std::uint64_t nowMs, const ExtensionControl& control) const override
    {
      ++calls;
      auto result = useObservationAwareStrategy ?
        observationAware.proposeRoles(context, ackClosedDigest, roles, offers, nowMs, control) :
        baseline.proposeRoles(context, ackClosedDigest, roles, offers, nowMs, control);
      if (!context.placementProbeRoundCompleted) {
        firstSnapshotDigest = context.placementObservationSnapshotDigest;
        if (result.placementProbeIntent &&
            !result.placementProbeIntent->observers.empty()) {
          const auto& probeObserver = result.placementProbeIntent->observers.front();
          requestedObserver = probeObserver.observerProvider;
          if (!probeObserver.rttPairs.empty())
            requestedRttTarget = probeObserver.rttPairs.front().destinationProvider;
        }
        NativePlacementProbeObserverV1 observer;
        if (useObservationAwareStrategy) {
          // Scenario 16 exercises the production V4 strategy's own bounded
          // intent and scoring path through NativeInferenceClient.
        }
        else if (invalidIntent) {
          observer.observerProvider = ndn::Name("/provider/b").toUri();
          observer.goodputEdges.push_back({ndn::Name("/provider/a").toUri(), ndn::Name("/provider/b").toUri()});
        }
        else if (useAllowedRttPair && !context.allowedRttPairs.empty()) {
          const auto& pair = context.allowedRttPairs.front();
          observer.observerProvider = pair.at("src_provider").get<std::string>();
          requestedRttTarget = pair.at("dst_provider").get<std::string>();
          requestedObserver = observer.observerProvider;
          observer.rttPairs.push_back(
            {observer.observerProvider, requestedRttTarget});
        }
        else {
          observer.observerProvider = ndn::Name("/provider/b").toUri();
          requestedRttTarget = ndn::Name("/provider/a").toUri();
          requestedObserver = observer.observerProvider;
          observer.rttPairs.push_back({ndn::Name("/provider/b").toUri(), ndn::Name("/provider/a").toUri()});
        }
        if (!useObservationAwareStrategy) {
          NativePlacementProbeIntentV1 intent;
          intent.observers.push_back(std::move(observer));
          result.roles.clear();
          result.providerByRole.clear();
          result.offerDigestByProvider.clear();
          result.placementProbeIntent = std::move(intent);
        }
      }
      else {
        finalSnapshotDigest = context.placementObservationSnapshotDigest;
        if (context.placementObservationSnapshot.is_object())
          finalRequesterSamples = context.placementObservationSnapshot.value(
            "requester_provider_samples", NativeJson::array());
        if (context.placementObservationSnapshot.is_object() &&
            context.placementObservationSnapshot.contains("provider_offers")) {
          finalProviderBoots = NativeJson::array();
          for (const auto& offer :
               context.placementObservationSnapshot.at("provider_offers")) {
            finalProviderBoots.push_back({
              {"provider", offer.value("provider", std::string{})},
              {"boot_epoch", offer.value("boot_epoch", std::string{})}});
          }
        }
        if (result.placementDecisionV4)
          finalDecision = *result.placementDecisionV4;
        sawProbeRound.store(true);
      }
      return result;
    }
    std::size_t callCount() const { return calls.load(); }
    bool sawTargetedRound() const { return sawProbeRound.load(); }
    const std::string& initialSnapshotDigest() const { return firstSnapshotDigest; }
    const std::string& mergedSnapshotDigest() const { return finalSnapshotDigest; }
    const std::string& rttTarget() const { return requestedRttTarget; }
    const std::string& observer() const { return requestedObserver; }
    const NativeJson& decision() const { return finalDecision; }
    const NativeJson& requesterSamples() const { return finalRequesterSamples; }
    const NativeJson& providerBoots() const { return finalProviderBoots; }
  private:
    NativePreSplitFirstPlacement baseline;
    NativeObservationAwarePlacementV4 observationAware;
    bool invalidIntent = false;
    bool useAllowedRttPair = false;
    bool useObservationAwareStrategy = false;
    mutable std::atomic<std::size_t> calls{0};
    mutable std::atomic<bool> sawProbeRound{false};
    mutable std::string firstSnapshotDigest;
    mutable std::string finalSnapshotDigest;
    mutable std::string requestedRttTarget;
    mutable std::string requestedObserver;
    mutable NativeJson finalDecision;
    mutable NativeJson finalRequesterSamples;
    mutable NativeJson finalProviderBoots;
  };
  struct BootstrapOwners {
    // Reverse member destruction keeps KeyChain alive through Face teardown.
    test::IsolatedTestTrust trust;
    ndn::security::KeyChain keyChain{"pib-memory:", "tpm-memory:"};
    ndn::DummyClientFace face{keyChain};
  };
  auto owners = std::make_shared<BootstrapOwners>();
  const std::weak_ptr<BootstrapOwners> weakOwners = owners;
  auto& keyChain = owners->keyChain;
  auto& face = owners->face;
  const auto requesterCert = owners->trust.createTestIdentityCertificate(
    keyChain, ndn::Name("/requester"));
  const auto authorityCert = owners->trust.createTestIdentityCertificate(
    keyChain, ndn::Name("/authority"));
  // A derived member dies before the ServiceUser base destructor. Keep both
  // external bootstrap resources in the control-block deleter instead: they
  // survive delete (including base teardown), even on a late worker release.
  auto user = std::shared_ptr<User>(new User(face, ndn::Name("/client"),
    requesterCert, authorityCert, owners->trust.schemaPath()),
    [owners](User* value) mutable {
      delete value;
      // Weak User references may retain its control block after delete.
      // Release the bootstrap resources now, rather than forming a cycle
      // through Face callbacks that keep those weak references.
      owners.reset();
    });
  owners.reset();
  BOOST_REQUIRE(!weakOwners.expired());
  user->setRequestPublisher([] (const auto&, const auto&, const auto&,
                               const auto&, const auto&, std::size_t) {});
  // Every public-client scenario reaches Core plan commit and therefore needs
  // the same existing REQUEST-LARGE wrapped-key and policy state. Without
  // this test-only bootstrap the production path correctly tries NAC-ABE
  // wrapping, but the LocalMock fixture has no Controller/AA to answer it.
  user->prepareHybridSendKeyForTest(ndn::Name("/service"), "REQUEST-LARGE");
  user->prepareHybridSendKeyForTest(ndn::Name("/service"), "SELECTION");
  PermissionResponse permissions;
  if (scenario == 14 || scenario == 15 || scenario == 16) {
    permissions.setTargetIdentity(ndn::Name("/requester").toUri());
    permissions.setPermissionKind(tlv::UserPermission);
    permissions.setPolicyEpoch(1);
    std::vector<ndn::Name> authorizedServices{ndn::Name("/service")};
    if (scenario == 16)
      authorizedServices.emplace_back(NETWORK_PROBE_SERVICE);
    for (const auto& service : authorizedServices) {
      for (const auto& provider : {ndn::Name("/provider/a").toUri(), ndn::Name("/provider/b").toUri()}) {
        PermissionEntry entry;
        entry.setProviderName(provider);
        entry.setServiceName(service.toUri());
        entry.setToken("");
        entry.setTtl(0);
        entry.setVersion(1);
        permissions.addEntry(entry);
      }
    }
  }
  else {
    permissions = test::makePermissionResponse(
      ndn::Name("/requester"), tlv::UserPermission,
      ndn::Name("/provider/a"), ndn::Name("/service"));
  }
  permissions.setControllerVersion({100, 1});
  user->applyPermissionResponse(permissions);
  // This fixture needs the requester key for protected signing, but it does
  // not need the asynchronous NAC consumer/producer bootstrap.  The latter
  // belongs to full integration fixtures and leaves cross-scenario work on
  // the LocalMock Face.
  user->useSigningKeyChainForSigningOnlyForTest(keyChain);
  std::shared_ptr<NativeConversationCoordinator> conversations;
  std::optional<NativeConversationContinuation> conversation;
  if (scenario == 13) {
    NativeConversationConfig conversationConfig;
    conversationConfig.authenticationKeys = {std::vector<std::uint8_t>(32, 0x5a)};
    conversationConfig.requesterIdentity = ndn::Name("/requester").toUri();
    conversationConfig.serviceName = ndn::Name("/service").toUri();
    conversationConfig.securityDomainDigest = nativePlanningDigest("policy");
    conversationConfig.nowMs = [] { return std::uint64_t{2'000'000'000'000}; };
    conversations = std::make_shared<NativeConversationCoordinator>(
      std::move(conversationConfig));
  }
  // LocalServiceUser publishes Selection through its unit handler. Attaching SVS
  // would switch this intercepted request to the Controller-backed invocation path.
  BOOST_REQUIRE(!user->usesInvocationV3());
  if (scenario != 14) {
    std::vector<std::string> recipients{ndn::Name("/provider/a").toUri()};
    if (scenario >= 3)
      recipients.push_back(ndn::Name("/provider/b").toUri());
    for (const auto& provider : recipients) {
      const auto cert = keyChain.createIdentity(ndn::Name(provider), ndn::RsaKeyParams(2048))
        .getDefaultKey().getDefaultCertificate();
      const auto bytes = cert.getPublicKey();
      auto& value = user->groupKeys[provider];
      value.setField("schemaVersion", "1"); value.setField("recipient", provider);
      value.setField("recipientCertName", cert.getName().toUri());
      value.setField("recipientPublicKey", selectionGatedHex(bytes));
      value.setField("recipientCertDigest", nativePlanningDigest(std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size())));
      const auto offer = decodeNativeProviderOfferV3(sample->at("offers").front().get<std::string>());
      value.setField("providerBootEpoch", provider + ":" + offer.bootEpoch);
      value.setField("ndnsfDataV1EndpointPrefix", provider);
    }
  }
  auto registry = std::make_shared<NativeAdapterRegistry>();
  registry->registerAdapter(std::make_shared<NativeCatalogModelAdapter>(
    std::vector<NativeModelDescriptor>{input.inspected.descriptor}, NativeCatalogModelAdapter::Format::OpaqueBytes, 1024));
  registry->freeze();
  NativeArtifactBinding binding;
  binding.manifestDigest = input.inspected.modelManifestDigest; binding.recipeDigest = input.roles.front().recipeDigest;
  for (const auto& role : input.roles) {
    binding.sourceByRole[role.selectedRole] = ndn::Name("/catalog/root").toUri();
    binding.artifactNameByRole[role.selectedRole] = ndn::Name("/catalog/artifact").toUri();
    binding.artifactDigestByRole[role.selectedRole] = role.artifactDigest;
  }
  auto preparation = std::make_shared<NativeRequestPreparation>(registry,
    [ownedInput](const auto&, const auto&) { return ownedInput->inspected; },
    [binding](const auto&, const auto&, const auto&, const auto&) { return binding; },
    [ownedInput](const auto&, const auto&, const auto&) { return ownedInput->roles; });
  auto admission = std::make_shared<NativeOfferAdmission>(uriProfileFixturePolicy(f),
    std::map<std::string, std::string>{{f.at("key_id"), f.at("public_pem")}}, f.at("candidate"));
  const auto key = [](char seed) {
    const std::string bytes(32, seed);
    return std::shared_ptr<EVP_PKEY>(EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr,
      reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size()), EVP_PKEY_free);
  };
  NativeGrantIssuerConfig issuer;
  issuer.authorityIdentity = ndn::Name("/authority").toUri(); issuer.requesterIdentity = ndn::Name("/requester").toUri();
  issuer.protectionEpoch = input.roles.front().protectionEpoch; issuer.keyId = "fixture-key";
  issuer.authorityPrivateKey = key('a'); issuer.requesterPublicKey = key('b');
  issuer.allowedModelManifests = {binding.manifestDigest};
  issuer.recipientPublicKeys = {{ndn::Name("/provider/a").toUri(), key('c')}};
  if ((scenario >= 3 && scenario <= 13) || scenario == 14 || scenario == 15 || scenario == 16)
    issuer.recipientPublicKeys.emplace(ndn::Name("/provider/b").toUri(), key('d'));
  issuer.contentKey = [](const auto&, const auto&) { return std::vector<std::uint8_t>(32, 42); };
  std::string authorityPublic(32, '\0'); std::size_t size = authorityPublic.size();
  BOOST_REQUIRE_EQUAL(EVP_PKEY_get_raw_public_key(issuer.authorityPrivateKey.get(),
    reinterpret_cast<unsigned char*>(authorityPublic.data()), &size), 1);
  NativeRequestRuntime runtime;
  runtime.contract = {ndn::Name("/service").toUri(), "task", input.inspected.descriptor.adapterId,
    input.inspected.descriptor.adapter.descriptorDigest(), nativePlanningDigest("composition"), nativePlanningDigest("task")};
  if (scenario >= 3 && scenario <= 13) {
    runtime.contract.generationMode = "TOKEN_STREAMING";
    runtime.contract.tokenizerDigest = nativePlanningDigest("tokenizer");
  }
  runtime.requesterIdentity = ndn::Name("/requester").toUri(); runtime.protectionEpoch = issuer.protectionEpoch;
  runtime.security = {nativePlanningDigest("policy"), true}; runtime.budget.maxPolicyMs = 1000;
  if (scenario == 16)
    runtime.inputLayoutDigest = nativePlanningDigest("spec196-application-input-layout");
  runtime.grants = std::make_shared<NativeAuthenticatedGrantClient>(ndn::Name("/requester").toUri(), key('b'), ndn::Name("/authority").toUri(), authorityPublic,
    std::make_shared<NativeArtifactGrantIssuer>(issuer),
    [](const auto& name, const auto&, const auto&) { return name; });
  NativeModelRef model; static_cast<NativeModelDescriptor&>(model) = input.inspected.descriptor;
  NativeApplicationInput application; application.taskName = "task"; application.payload = {1};
  application.inputSchemaDigest = model.adapter.inputSchemaDigest;
  application.optionsSchemaDigest = model.adapter.optionsSchemaDigest;
  const auto pumpUntil = [&](const std::function<bool()>& done) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!done() && std::chrono::steady_clock::now() < deadline) {
      face.getIoContext().restart(); face.getIoContext().poll();
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return done();
  };
  auto splitter = std::make_shared<Splitter>(input.split);
  if (scenario == 14 || scenario == 15 || scenario == 16) {
    // Model the prepare-time cache consumed by V4 request encoding. Production
    // NativeRequestCatalog::load creates this cache before client construction.
    auto planningCache = std::make_shared<NativePreparedPlanningCache>();
    planningCache->splitter = splitter->identity();
    planningCache->candidates.push_back({input.split, input.roles});
    runtime.planningCache = std::move(planningCache);
  }
  {
    NativeInferenceClient client(user, registry, runtime, conversations, preparation, admission);
    NativeRequestOptions requestOptions;
    std::shared_ptr<ProbeOncePlacement> probePlacement;
    std::shared_ptr<const CooperativePlacementStrategy> placement;
    if (scenario == 14 || scenario == 15 || scenario == 16) {
      probePlacement = std::make_shared<ProbeOncePlacement>(
        scenario == 14, scenario == 16, scenario == 16);
      placement = probePlacement;
      requestOptions.providerNames = {ndn::Name("/provider/a"), ndn::Name("/provider/b")};
    }
    else {
      placement = std::make_shared<NativePreSplitFirstPlacement>();
    }
    std::atomic<unsigned> accepted{0};
    if (scenario >= 3 && scenario <= 13) {
      const auto values = nativeCanonicalJson(NativeJson{{"useCache", true}, {"outputMode", "TOKEN_STREAMING"},
        {"maxNewTokens", 4}, {"eosTokenIds", {2}}, {"tokenizerDigest", nativePlanningDigest("tokenizer")},
        {"tokenInputName", "x"}, {"stateInputNames", {"x"}}, {"stateOutputNames", {"y"}}});
      application.options.assign(values.begin(), values.end());
      requestOptions.stream = StreamRequestOptions{};
      requestOptions.stream->generationId.fill(0x11);
      requestOptions.stream->allowReplacement = true;
      requestOptions.stream->maxReplacements = 1;
      requestOptions.generation = nativeGenerationFromOptions(application.options, std::string(32, '1'));
      if (scenario == 13) {
        NativeConversationContinuation value;
        value.conversationId = "conv-spec182-public-1";
        value.parentContextEpoch = 0;
        value.serviceName = ndn::Name("/service").toUri();
        const auto role = input.roles.front().selectedRole;
        value.planRoleMapDigest = nativePlanningDigest(nativeCanonicalJson(
          NativeJson::array({NativeJson::array({role, ndn::Name("/provider/a").toUri()})})));
        value.retentionDeadlineMs = 2'000'000'060'000ULL;
        value.mode = "FULL_CONTEXT";
        value.generationId = requestOptions.generation->generationId;
        value.expectedRoles = {role};
        conversation = value;
        requestOptions.conversation = value;
      }
      requestOptions.onGenerationEvent = [&](const auto&) {
        ++accepted;
        if (scenario == 7) throw std::runtime_error("application callback fixture failure");
      };
    }
    auto handle = client.requestCooperative(model, application, splitter, placement, requestOptions);
    std::shared_ptr<std::vector<NativeInferenceEvent>> observedEvents;
    std::shared_ptr<std::promise<void>> observedTerminal;
    std::future<void> observedDone;
    if (scenario >= 3 && scenario <= 13) {
      observedEvents = std::make_shared<std::vector<NativeInferenceEvent>>();
      observedTerminal = std::make_shared<std::promise<void>>();
      observedDone = observedTerminal->get_future();
      handle.observe([observedEvents, observedTerminal](const NativeInferenceEvent& event) {
        observedEvents->push_back(event);
        if (event.terminal)
          observedTerminal->set_value();
      });
    }
    const ndn::Name id(handle.requestId());
    BOOST_REQUIRE(pumpUntil([&] { return user->hasPendingCall(id) || handle.status() != NativeRequestStatus::Pending; }));
    if (handle.status() != NativeRequestStatus::Pending) handle.result(std::chrono::milliseconds(0));
    BOOST_REQUIRE(user->hasPendingCall(id));
    const auto submitOffer = [&](const ndn::Name& attemptId, const std::string& provider, std::uint64_t attempt) {
    auto offer = nativeParseJson(sample->at("offers").front().get<std::string>());
    offer["request_id"] = attemptId.toUri(); offer["provider"] = provider; offer["attempt"] = attempt;
    offer["service"] = ndn::Name("/service").toUri();
    offer["topology"]["provider"] = provider;
    if (scenario == 16) {
      // This transport fixture observes one peer transaction. Placement with
      // multiple legal directions has its own scored and bounded-intent case.
      const auto index = provider == ndn::Name("/provider/a").toUri() ? 0 : 1;
      offer["accepted_roles"] = {input.roles.at(index).selectedRole};
    }
    const auto unsignedWire = nativeCanonicalJson(offer);
    const auto digest = decodeNativeProviderOfferV3(unsignedWire).offerDigest;
    std::array<unsigned char, 32> seed{};
    for (std::size_t i = 0; i < seed.size(); ++i) seed[i] = i;
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> signingKey(
      EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr, seed.data(), seed.size()), EVP_PKEY_free);
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> signing(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    BOOST_REQUIRE_EQUAL(EVP_DigestSignInit(signing.get(), nullptr, nullptr, nullptr, signingKey.get()), 1);
    std::array<unsigned char, 64> signature{}; std::size_t length = signature.size();
    BOOST_REQUIRE_EQUAL(EVP_DigestSign(signing.get(), signature.data(), &length,
      reinterpret_cast<const unsigned char*>(digest.data()), digest.size()), 1);
    std::array<unsigned char, 89> encoded{};
    BOOST_REQUIRE_EQUAL(EVP_EncodeBlock(encoded.data(), signature.data(), length), 88);
    offer["signature"] = std::string(reinterpret_cast<char*>(encoded.data()), 88);
    const auto wire = nativeCanonicalJson(offer);
    std::string v4Capability;
    if (scenario == 16) {
      const auto requestWire = user->requestWire(attemptId);
      const std::vector<std::uint8_t> requestPayload(requestWire.begin(), requestWire.end());
      NativeProviderOfferV4Config config;
      config.provider = provider;
      config.service = ndn::Name("/service").toUri();
      config.bootEpoch = offer.at("boot_epoch").get<std::string>();
      config.signerKeyId = f.at("key_id").get<std::string>();
      config.signDigest = [&signingKey](const std::string& value) {
        std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(
          EVP_MD_CTX_new(), EVP_MD_CTX_free);
        if (!context || EVP_DigestSignInit(context.get(), nullptr, nullptr, nullptr,
                                            signingKey.get()) != 1)
          throw std::runtime_error("V4 fixture signer initialization failed");
        std::array<unsigned char, 64> signature{};
        std::size_t signatureLength = signature.size();
        std::array<unsigned char, 89> encodedSignature{};
        if (EVP_DigestSign(context.get(), signature.data(), &signatureLength,
              reinterpret_cast<const unsigned char*>(value.data()), value.size()) != 1 ||
            signatureLength != signature.size() ||
            EVP_EncodeBlock(encodedSignature.data(), signature.data(),
                            static_cast<int>(signatureLength)) != 88)
          throw std::runtime_error("V4 fixture signing failed");
        return std::string(reinterpret_cast<const char*>(encodedSignature.data()), 88);
      };
      NativeProviderTelemetrySnapshot telemetry;
      const auto nowMs = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch()).count());
      NativeProviderResidencySnapshotV4 residency;
      residency.known = true;
      const auto requestEnvelope = nativeParseJson(requestWire);
      for (const auto& artifact : requestEnvelope.at("candidate_artifacts")) {
        auto row = artifact;
        auto backend = artifact.at("backend").get<std::string>();
        const bool hasCpuSuffix = backend.size() >= 4 &&
          backend.compare(backend.size() - 4, 4, "-cpu") == 0;
        const bool hasCudaSuffix = backend.size() >= 5 &&
          backend.compare(backend.size() - 5, 5, "-cuda") == 0;
        if (!hasCpuSuffix && !hasCudaSuffix)
          backend += "-cpu";
        row["backend"] = std::move(backend);
        row["device_set"] = NativeJson::array();
        row["state"] = "EXACT_LOADED";
        row["process_epoch"] = config.bootEpoch;
        row["captured_at_ms"] = nowMs;
        row["expires_at_ms"] = nowMs + 4000;
        row["missing_verified_bytes"] = std::uint64_t{0};
        row["estimated_assembly_ms"] = nullptr;
        row["estimated_load_ms"] = nullptr;
        row["runtime_generation"] = "spec196-fixture-loaded";
        residency.rows.push_back(std::move(row));
      }
      const auto issued = issueNativeProviderOfferV4(
        requestPayload, config, telemetry, nowMs, {}, residency);
      BOOST_REQUIRE_MESSAGE(issued, "could not issue the V4 placement fixture offer");
      v4Capability = issued->capabilityFieldValue;
    }
    const bool closeAckWindow = scenario != 16;
    user->postToIo([&, attemptId, wire, v4Capability, closeAckWindow] {
      user->offer(attemptId, wire, v4Capability, closeAckWindow);
    });
    };
    submitOffer(id, ndn::Name("/provider/a").toUri(), 1);
    if (scenario == 14 || scenario == 15 || scenario == 16) {
      submitOffer(id, ndn::Name("/provider/b").toUri(), 1);
    }
    if (scenario == 16) {
      user->postToIo([user, id] { user->closeOffers(id); });
    }
    if (scenario == 14) {
      BOOST_REQUIRE(pumpUntil([&] {
        return handle.status() != NativeRequestStatus::Pending;
      }));
      std::string failure;
      try { (void)handle.result(std::chrono::milliseconds(0)); }
      catch (const NativeDiError& error) { failure = error.what(); }
      BOOST_CHECK_MESSAGE(
        failure.find("placement probe intent has an invalid directed edge") !=
          std::string::npos, failure);
      BOOST_CHECK(user->pendingTargetedCalls().empty());
      BOOST_CHECK(!user->committed(id));
      return;
    }
    if (scenario == 15) {
      BOOST_REQUIRE(pumpUntil([&] {
        return handle.status() != NativeRequestStatus::Pending;
      }));
      std::string failure;
      try { (void)handle.result(std::chrono::milliseconds(0)); }
      catch (const NativeDiError& error) { failure = error.what(); }
      BOOST_CHECK_MESSAGE(
        failure.find("placement probe intent has an invalid directed edge") !=
          std::string::npos, failure);
      BOOST_CHECK(user->pendingTargetedCalls().empty());
      BOOST_CHECK(!user->committed(id));
      return;
    }
    if (scenario == 16) {
      std::set<std::string> handledTargetedCalls;
      std::vector<std::pair<std::string, std::string>> targetedActions;
      std::vector<NativeJson> measurementRequests;
      const auto answerTargetedCalls = [&] (bool deferMeasurement = false) {
        for (const auto& pending : user->pendingTargetedCalls()) {
          const auto& targetedId = pending.first;
          const auto& target = pending.second;
          const auto idText = targetedId.toUri();
          if (!handledTargetedCalls.insert(idText).second)
            continue;
          const auto request = nativeParseJson(user->requestWire(targetedId));
          const auto action = request.at("action").get<std::string>();
          targetedActions.emplace_back(action, target.toUri());
          NativeJson payload;
          if (action == "authorize") {
            payload = NativeJson{
              {"schema", "ndnsf-di-placement-probe-scope-ack-v1"},
              {"provider", target.toUri()},
              {"observer_provider", request.at("observer_provider")},
              {"scope_digest", request.at("scope_digest")},
              {"status", "authorized"}};
          }
          else {
            BOOST_REQUIRE(action == "measure" || action == "cache");
            if (action == "measure")
              measurementRequests.push_back(request);
            if (action == "cache" && cancelDuringCacheQuery) continue;
            if (action == "cache" && timeoutCacheQuery) {
              user->timeoutCallback(targetedId)(targetedId);
              ResponseMessage lateUnavailable;
              lateUnavailable.setStatus(false);
              user->deliver(targetedId, target, lateUnavailable);
              continue;
            }
            if (action == "measure" && deferMeasurement)
              continue;
            if (action == "measure" && (timeoutTargetedMeasurement ||
                (remeasurement == ProbeRemeasurementFixture::Timeout &&
                 measurementRequests.size() == 2))) {
              const auto timeout = user->timeoutCallback(targetedId);
              timeout(targetedId);
              ResponseMessage lateUnavailable;
              lateUnavailable.setStatus(false);
              lateUnavailable.setErrorInfo("late fixture response after timeout");
              user->deliver(targetedId, target, lateUnavailable);
              continue;
            }
            const auto completedAtMs = static_cast<std::uint64_t>(
              std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count());
            payload = NativeJson{
              {"schema", "ndnsf-di-placement-probe-response-v1"},
              {"request_id", request.at("request_id")},
              {"attempt", request.at("attempt")},
              {"requester_identity", request.at("requester_identity")},
              {"observer_provider", request.at("observer_provider")},
              {"service", request.at("service")},
              {"observer_boot_epoch", user->providerBootEpochs.at(target.toUri())},
              {"scope_digest", request.at("scope_digest")},
              {"intent_nonce", request.at("intent_nonce")},
              {"deadline_ms", request.at("deadline_ms")},
              {"completed_at_ms", completedAtMs},
              {"requested_rtt_count", request.at("rtt_pairs").size()},
              {"requested_goodput_count", request.at("goodput_edges").size()},
              {"omitted_rtt_count", 0}, {"omitted_goodput_count", 0},
              {"observations", NativeJson::array()}};
            const auto expiresAtMs = std::min(
              request.at("deadline_ms").get<std::uint64_t>(),
              completedAtMs + std::uint64_t{5000});
            for (const auto& pair : request.at("rtt_pairs")) {
              const auto observer = pair.at("src_provider").get<std::string>();
              const auto targetProvider = pair.at("dst_provider").get<std::string>();
              payload["observations"].push_back(NativeJson{
                {"observer", observer}, {"target", targetProvider},
                {"kind", "active_probe_rtt"}, {"value", 40.0},
                {"observed_at_ms", completedAtMs}, {"expires_at_ms", expiresAtMs},
                {"peer_boot_epoch", user->providerBootEpochs.at(targetProvider)},
                {"target_signature_validated", true},
                {"data_name", targetProvider + "/NDNSF-DI/probe/rtt/" +
                  std::to_string(completedAtMs)}});
            }
            for (const auto& edge : request.at("goodput_edges")) {
              const auto source = edge.at("src_provider").get<std::string>();
              const auto destination = edge.at("dst_provider").get<std::string>();
              payload["observations"].push_back(NativeJson{
                {"observer", destination}, {"target", source},
                {"kind", "active_probe_goodput"}, {"value", 8.0},
                {"observed_at_ms", completedAtMs}, {"expires_at_ms", expiresAtMs},
                {"peer_boot_epoch", user->providerBootEpochs.at(source)},
                {"target_signature_validated", true},
                {"probe_profile_validated", true}, {"train_complete", true},
                {"sent_segments", std::uint64_t{16}},
                {"received_segments", std::uint64_t{16}},
                {"payload_bytes", std::uint64_t{69000}}, {"elapsed_ms", 69.0},
                {"profile_digest", ndn_service_framework::NETWORK_PROBE_TRAIN_PROFILE_DIGEST},
                {"probe_source_send_gaps_ms", NativeJson(std::vector<double>(14, 0.01))},
                {"probe_source_timing_validated", true},
                {"probe_train_goodput_mbps", 8.0},
                {"probe_rate_status", "MEASURED_GOODPUT"},
                {"probe_rate_reason", "MEASURED_WARMED_PACKET_TRAIN"},
                {"probe_rtt_ms", NativeJson(std::vector<double>(16, 1.3))},
                {"probe_interest_gaps_ms", NativeJson(std::vector<double>(15, 0.01))},
                {"probe_data_arrival_gaps_ms", NativeJson(std::vector<double>(15, 4.096))},
                {"probe_data_wire_bytes", NativeJson(std::vector<std::uint64_t>(16, 4400))},
                {"data_name", source + "/NDNSF-DI/probe/goodput/" +
                  std::to_string(completedAtMs)}});
              if (action == "measure" && remeasurement != ProbeRemeasurementFixture::None &&
                  (measurementRequests.size() == 1 ||
                   remeasurement == ProbeRemeasurementFixture::Unstable)) {
                auto gaps = std::vector<double>(15, 4.096);
                constexpr auto half = NETWORK_PROBE_WARMED_MEASURED_SEGMENTS / 2;
                for (std::size_t i = 0; i < half; ++i)
                  gaps[NETWORK_PROBE_WARMED_START + half + i] *= 3;
                auto& row = payload["observations"].back();
                row["probe_data_arrival_gaps_ms"] = gaps;
                row["probe_train_goodput_mbps"] = nullptr;
                row["probe_rate_status"] = "UNKNOWN";
                row["probe_rate_reason"] = "ARRIVAL_DISPERSION_UNSTABLE";
              }
            }
            if (action == "cache") {
              BOOST_CHECK_EQUAL(request.at("peer_boot_epochs").at(
                probePlacement->rttTarget()).get<std::string>(),
                user->providerBootEpochs.at(probePlacement->rttTarget()));
              payload["cache_complete"] = false;
              payload["observations"] = NativeJson::array();
              payload["omitted_rtt_count"] = request.at("rtt_pairs").size();
              payload["omitted_goodput_count"] = request.at("goodput_edges").size();
            }
          }
          const auto responseWire = nativeCanonicalJson(payload);
          ndn::Buffer responsePayload(responseWire.begin(), responseWire.end());
          ResponseMessage response;
          response.setStatus(true);
          response.setUserToken("bootstrap-user-token");
          response.setTokens({{"targeted.0.provider", "provider-token-0"},
                               {"targeted.0.user", "user-token-0"},
                               {"targeted.count", "1"}});
          response.setPayload(responsePayload, responsePayload.size());
      const auto signerProvider =
        (spoofTargetedSigner && action == "authorize") ||
        (spoofMeasurementSigner && action == "measure") ?
        (target.toUri() == ndn::Name("/provider/a").toUri() ? ndn::Name("/provider/b").toUri() : ndn::Name("/provider/a").toUri()) :
        target.toUri();
      response.setAuthenticatedTransportEvidence(
        target.toUri() + "/response",
        signerProvider + "/KEY/fixture/issuer/v=1",
        nativePlanningDigest(responseWire));
          user->deliver(targetedId, target, response);
        }
      };
      if (cancelAfterTargetedMeasurement || cancelDuringCacheQuery) {
        const auto findMeasurement = [&] ()
          -> std::optional<std::pair<ndn::Name, ndn::Name>> {
          for (const auto& pending : user->pendingTargetedCalls()) {
            const auto request = nativeParseJson(user->requestWire(pending.first));
            if (request.value("action", std::string{}) ==
                  (cancelDuringCacheQuery ? "cache" : "measure"))
              return pending;
          }
          return std::nullopt;
        };
        BOOST_REQUIRE(pumpUntil([&] {
          answerTargetedCalls(true);
          return findMeasurement().has_value();
        }));
        const auto pending = *findMeasurement();
        handle.cancel();
        BOOST_CHECK(handle.status() == NativeRequestStatus::Cancelled);
        const auto lateTimeout = user->timeoutCallback(pending.first);
        lateTimeout(pending.first);
        ResponseMessage lateUnavailable;
        lateUnavailable.setStatus(false);
        lateUnavailable.setErrorInfo("fixture completion after cancellation");
        user->deliver(pending.first, pending.second, lateUnavailable);
        BOOST_REQUIRE(pumpUntil([&] {
          return !user->hasPendingCall(pending.first);
        }));
        client.close();
        face.getIoContext().restart();
        face.getIoContext().poll();
        BOOST_CHECK(handle.status() == NativeRequestStatus::Cancelled);
        BOOST_CHECK(!user->committed(id));
        BOOST_CHECK_EQUAL(probePlacement->callCount(), 1U);
        if (cancelDuringCacheQuery) {
          BOOST_REQUIRE_EQUAL(targetedActions.size(), 1U);
          BOOST_CHECK_EQUAL(targetedActions.front().first, "cache");
        }
        return;
      }
      BOOST_REQUIRE(pumpUntil([&] {
        answerTargetedCalls();
        return user->committed(id) ||
          handle.status() != NativeRequestStatus::Pending;
      }));
      if (handle.status() != NativeRequestStatus::Pending)
        handle.result(std::chrono::milliseconds(0));
      BOOST_REQUIRE(user->committed(id));
      const auto actionSummary = [&] {
        NativeJson values = NativeJson::array();
        for (const auto& action : targetedActions)
          values.push_back({{"action", action.first}, {"target", action.second}});
        return nativeCanonicalJson(values);
      }();
      BOOST_CHECK_MESSAGE(targetedActions.size() ==
                          (remeasurement != ProbeRemeasurementFixture::None ? 5U :
                           spoofTargetedSigner ? 2U : 3U),
                          "targeted calls=" + actionSummary);
      if (remeasurement != ProbeRemeasurementFixture::None) {
        BOOST_REQUIRE_EQUAL(measurementRequests.size(), 2U);
        const auto& first = measurementRequests[0];
        const auto& second = measurementRequests[1];
        for (const auto* field : {"request_id", "attempt", "requester_identity", "service",
                                  "deadline_ms", "observer_provider", "rtt_pairs", "goodput_edges"})
          BOOST_CHECK_MESSAGE(first.at(field) == second.at(field), field);
        BOOST_CHECK(first.at("intent_nonce") != second.at("intent_nonce"));
        BOOST_CHECK(first.at("scope_digest") != second.at("scope_digest"));
        BOOST_CHECK_EQUAL(targetedActions[3].first, "authorize");
        BOOST_CHECK_EQUAL(targetedActions[4].first, "measure");
      }
      BOOST_REQUIRE(!targetedActions.empty());
      BOOST_CHECK_EQUAL(targetedActions[0].first, "cache");
      BOOST_CHECK_EQUAL(targetedActions[0].second, probePlacement->observer());
      if (!spoofTargetedSigner && targetedActions.size() == 3) {
        BOOST_CHECK_EQUAL(targetedActions[1].first, "authorize");
        BOOST_CHECK_EQUAL(targetedActions[1].second, probePlacement->rttTarget());
        BOOST_CHECK_EQUAL(targetedActions[2].first, "measure");
        BOOST_CHECK_EQUAL(targetedActions[2].second, probePlacement->observer());
      }
      else if (spoofTargetedSigner && targetedActions.size() == 2) {
        BOOST_CHECK_EQUAL(targetedActions[1].first, "authorize");
        BOOST_CHECK_EQUAL(targetedActions[1].second, probePlacement->rttTarget());
      }
      BOOST_CHECK_EQUAL(probePlacement->callCount(), 2U);
      BOOST_CHECK(probePlacement->sawTargetedRound());
      BOOST_CHECK_MESSAGE(!probePlacement->initialSnapshotDigest().empty(),
                          "initial V4 snapshot was unavailable");
      BOOST_CHECK_MESSAGE(!probePlacement->mergedSnapshotDigest().empty(),
                          "merged V4 snapshot was unavailable");
      BOOST_CHECK_MESSAGE(probePlacement->initialSnapshotDigest() !=
                            probePlacement->mergedSnapshotDigest(),
                          "targeted round did not change the snapshot digest");
      if (!spoofTargetedSigner) {
        BOOST_REQUIRE(probePlacement->decision().is_object());
        if (timeoutTargetedMeasurement || spoofMeasurementSigner ||
            remeasurement == ProbeRemeasurementFixture::Unstable ||
            remeasurement == ProbeRemeasurementFixture::Timeout) {
          BOOST_CHECK_EQUAL(probePlacement->decision().at("status")
                              .get<std::string>(), "BASELINE_FALLBACK");
          BOOST_CHECK(probePlacement->decision().at("edge_costs").empty());
        }
        else {
          BOOST_CHECK_MESSAGE(
            probePlacement->decision().at("status").get<std::string>() == "SCORED",
            "V4 placement decision=" + probePlacement->decision().dump() +
              " requester samples=" + probePlacement->requesterSamples().dump() +
              " provider boots=" + probePlacement->providerBoots().dump());
          if (probePlacement->decision().at("status").get<std::string>() == "SCORED") {
            BOOST_REQUIRE_EQUAL(probePlacement->decision().at("edge_costs").size(), 1U);
            BOOST_CHECK_EQUAL(probePlacement->decision().at("edge_costs")[0]
                                .at("rate_method").get<std::string>(),
                              "ACTIVE_PROBE_GOODPUT");
          }
        }
      }
    }
    BOOST_REQUIRE(pumpUntil([&] { return user->committed(id) || handle.status() != NativeRequestStatus::Pending; }));
    if (handle.status() != NativeRequestStatus::Pending) handle.result(std::chrono::milliseconds(0));
    BOOST_REQUIRE(user->committed(id));
    if (scenario == 13) {
      BOOST_REQUIRE(conversation.has_value());
      // The conversation commit publishes control Data through SVS after Selection.
      ndn::svs::SecurityOptions security(keyChain);
      security.interestSigner = std::make_shared<ndn::svs::BaseSigner>();
      security.dataSigner->signingInfo = ndn::security::signingByCertificate(requesterCert);
      security.pubSigner->signingInfo = ndn::security::signingByCertificate(requesterCert);
      security.validator = std::make_shared<ndn::svs::BaseValidator>();
      security.encapsulatedDataValidator = std::make_shared<ndn::svs::BaseValidator>();
      ndn::svs::SVSPubSubOptions svsOptions;
      svsOptions.useTimestamp = false;
      auto pubSub = std::make_shared<ndn::svs::SVSPubSub>(
        ndn::Name("/spec182/public/sync"), ndn::Name("/spec182/public/user/0"), face,
        [] (const std::vector<ndn::svs::MissingDataInfo>&) {}, svsOptions, security);
      user->attachLocalMockPubSubForTest(std::move(pubSub));
      const auto role = input.roles.front().selectedRole;
      const auto planRoleMapDigest = conversation->planRoleMapDigest;
      const auto planDigest = user->assignmentField(id, ndn::Name("/provider/a"), "plan_digest");
      BOOST_REQUIRE(!planDigest.empty());
      ProviderConversationStateReceiptV1 receipt;
      receipt.conversationId = conversation->conversationId;
      receipt.parentContextEpoch = 0;
      receipt.successorContextEpoch = 1;
      receipt.originRequestId = id.toUri();
      receipt.originGenerationId = requestOptions.generation->generationId;
      receipt.serviceName = ndn::Name("/service").toUri();
      receipt.requesterIdentity = ndn::Name("/requester").toUri();
      receipt.securityDomainDigest = runtime.security.policyDigest;
      receipt.modelDigest = model.intentDigest();
      receipt.graphSemanticDigest = model.semanticsDigest;
      receipt.adapterDigest = model.adapter.descriptorDigest();
      receipt.roleName = role;
      receipt.roleSplitDigest = input.roles.front().recipeDigest;
      receipt.layoutDigest = input.roles.front().artifactProfileDigest;
      receipt.planRoleMapDigest = planRoleMapDigest;
      receipt.providerIdentity = ndn::Name("/provider/a").toUri();
      receipt.providerBootId = "/provider/a-boot";
      receipt.cacheEpoch = 1;
      receipt.prefixDigest = nativeConversationPrefixDigest({1, 2});
      receipt.prefixTokenCount = 2;
      receipt.positionDigest = nativePlanningDigest("position");
      receipt.stateSchemaDigest = nativePlanningDigest("state-schema");
      receipt.stateComponentDigests = {nativePlanningDigest("state-component")};
      receipt.expiresAtMs = 2'000'000'060'000ULL;
      BOOST_CHECK_EQUAL(nativeEncodeProviderConversationReceipt(receipt), receipt.toJson());
      BOOST_CHECK_EQUAL(nativeDecodeProviderConversationReceipt(receipt.toJson()).toJson(),
                        receipt.toJson());
      for (std::size_t index = 1; index < 96; ++index) {
        receipt.stateComponentDigests.push_back(
          nativePlanningDigest("state-component-" + std::to_string(index)));
      }
      const auto receiptJson = receipt.toJson();
      const auto receiptWire = nativeEncodeProviderConversationReceipt(receipt);
      BOOST_CHECK_GT(receiptJson.size(), 8192U);
      BOOST_CHECK_LT(receiptWire.size(), 7000U);
      BOOST_CHECK_EQUAL(nativeDecodeProviderConversationReceipt(receiptWire).toJson(), receiptJson);
      auto tampered = nativeParseJson(receiptWire);
      auto& packed = tampered.at("stateComponentDigests").get_ref<std::string&>();
      BOOST_REQUIRE(!packed.empty());
      packed.front() = packed.front() == 'A' ? 'B' : 'A';
      BOOST_CHECK_THROW(nativeDecodeProviderConversationReceipt(nativeCanonicalJson(tampered)),
                        std::invalid_argument);
      const auto seedRecord = [&] (const ndn::Name& topic, const ndn::Buffer& payload) {
        VerifiedCollaborationData value;
        value.dataName = ndn::Name("/provider/a/NDNSF/DI/conversation").append(topic);
        value.requestId = id;
        value.keyScope = "ndnsf-di-conversation-state-v1";
        value.topic = topic;
        value.producer = ndn::Name("/provider/a");
        value.producerRole = role;
        value.sequence = 1;
        value.payload = payload;
        user->seedConversationData(std::move(value));
      };
      const ndn::Buffer receiptPayload(receiptWire.begin(), receiptWire.end());
      user->seedConversationScope(id, "ndnsf-di-conversation-state-v1", ndn::Buffer(32, 0x5a));
      seedRecord(ndn::Name("/ndnsf-di/conversation/receipt").append(role), receiptPayload);

      NativeConversationConfig shadowConfig;
      shadowConfig.authenticationKeys = {std::vector<std::uint8_t>(32, 0x5a)};
      shadowConfig.requesterIdentity = ndn::Name("/requester").toUri();
      shadowConfig.serviceName = ndn::Name("/service").toUri();
      shadowConfig.securityDomainDigest = runtime.security.policyDigest;
      shadowConfig.nowMs = [] { return std::uint64_t{2'000'000'000'000}; };
      NativeConversationCoordinator shadow(std::move(shadowConfig));
      auto shadowContinuation = *conversation;
      shadowContinuation.requestContractDigest = nativePlanningDigest("contract");
      const auto shadowTurn = shadow.beginTurn(shadowContinuation, id.toUri(), 1);
      shadow.acceptTokenPrefix(shadowTurn, {1, 2});
      NativeCompletedAttempt completed;
      completed.requestId = id.toUri();
      completed.attempt = 1;
      completed.tokenIds = {1, 2};
      completed.complete = true;
      completed.generationId = requestOptions.generation->generationId;
      completed.modelContractDigest = model.intentDigest();
      completed.tokenizerDigest = requestOptions.generation->tokenizerDigest;
      completed.chatTemplateDigest = model.semanticsDigest;
      completed.applicationMessages.assign(application.payload.begin(), application.payload.end());
      completed.authenticatedReceipts = {nativeParseJson(receiptJson)};
      completed.commitProviderState = [] (const std::string&) {};
      completed.rollbackProviderState = [] {};
      const auto checkpoint = shadow.prepareCheckpoint(shadowTurn, completed);
      auto ack = nativeCanonicalJson(NativeJson{
        {"schema", "ndnsf-di-provider-conversation-commit-ack-v1"},
        {"requestId", id.toUri()}, {"attemptEpoch", 1},
        {"generationId", requestOptions.generation->generationId}, {"planDigest", planDigest},
        {"conversationId", conversation->conversationId}, {"parentContextEpoch", 0},
        {"successorContextEpoch", 1}, {"serviceName", ndn::Name("/service").toUri()},
        {"planRoleMapDigest", planRoleMapDigest}, {"roleName", role},
        {"receiptDigest", receipt.computedDigest()}, {"checkpointDigest", checkpoint.checkpointDigest},
        {"providerIdentity", ndn::Name("/provider/a").toUri()}, {"providerBootId", receipt.providerBootId},
        {"cacheEpoch", 1}, {"committed", true}});
      seedRecord(ndn::Name("/ndnsf-di/conversation/commit").append(role),
                 ndn::Buffer(ack.begin(), ack.end()));
    }
    if (scenario >= 3 && scenario <= 13) {
      const auto callbacks = user->streamCallbacks(id);
      const auto tokenEvent = [&](std::int64_t token, std::size_t epoch, const std::string& prefix,
                                  const std::string& delta, const std::string& hint) {
        const auto wire = nativeCanonicalJson(NativeJson{{"schema", "GenerationTokenEventV1"},
          {"tokenId", token}, {"tokenEpoch", epoch}, {"acceptedPrefixDigest", nativePlanningDigest(prefix)},
          {"textDelta", delta}, {"finishHint", hint}, {"samplingDigest", requestOptions.generation->samplingDigest}});
        return ndn::Buffer(wire.begin(), wire.end());
      };
      const auto finalPayload = [&](const std::string& text) {
        const auto wire = nativeCanonicalJson(NativeJson{{"schema", "NDNSF-DI-FINAL-V1"},
          {"tokenIds", {1, 2}}, {"text", text}, {"finishHint", "EOS"}, {"finishReason", "eos"}});
        return ndn::Buffer(wire.begin(), wire.end());
      };
      const auto firstToken = tokenEvent(1, 1, "1", "a", scenario == 5 ? "EOS" : "NONE");
      if (scenario != 9) callbacks->onEvent(firstToken);
      if (scenario != 9)
        BOOST_REQUIRE(pumpUntil([&] { return accepted.load() == 1 || handle.status() != NativeRequestStatus::Pending; }));
      if (scenario == 4) callbacks->onEvent(tokenEvent(3, 3, "1,3", "bad", "NONE"));
      else if (scenario >= 10 && scenario != 13) {
        auto invalid = tokenEvent(2, 2, "1,2", "b", "EOS");
        if (scenario == 10) invalid = firstToken; // Duplicate accepted epoch.
        else if (scenario == 11) invalid = tokenEvent(2, 2, "1,9", "b", "EOS");
        else {
          auto value = nativeParseJson(std::string(invalid.begin(), invalid.end()));
          if (scenario == 12) value["requestId"] = "/foreign/request";
          else value["tokenId"] = 2.0; // Numeric equality must not erase the integer wire contract.
          const auto wire = nativeCanonicalJson(value); invalid.assign(wire.begin(), wire.end());
        }
        callbacks->onEvent(invalid);
      }
      else if (scenario == 5 || scenario == 8 || scenario == 9) {
        callbacks->onError(StreamedInvocationError(StreamedInvocationErrorCode::ProviderFailure,
          "provider commit fixture failure", id, 0, ndn::Name("/provider/a")));
        if (scenario != 5) {
          BOOST_REQUIRE(pumpUntil([&] {
            const auto ids = user->pendingIds();
            return std::any_of(ids.begin(), ids.end(), [&](const auto& value) { return value != id; }) ||
              handle.status() != NativeRequestStatus::Pending;
          }));
          if (handle.status() != NativeRequestStatus::Pending) handle.result(std::chrono::milliseconds(0));
          const auto ids = user->pendingIds();
          const auto replacement = std::find_if(ids.begin(), ids.end(), [&](const auto& value) { return value != id; });
          BOOST_REQUIRE(replacement != ids.end());
          const auto nextId = *replacement;
          // Recovery state is private input. The discovery summary omits token IDs.
          const auto recoveryWire = user->privateRequestWire(nextId);
          const auto request = nativeParseJson(recoveryWire);
          if (const auto path = std::getenv("NDNSF_STREAM_REQUEST_WIRE")) {
            std::ofstream output(path, std::ios::app);
            BOOST_REQUIRE(output.good());
            output << recoveryWire << '\n';
          }
          const auto& recovery = request.at("task").at("generation_recovery");
          BOOST_CHECK_EQUAL(recovery.at("attempt"), 2);
          BOOST_CHECK_EQUAL(recovery.at("failed_provider"), ndn::Name("/provider/a").toUri());
          BOOST_CHECK_EQUAL(recovery.at("committed_token_count"), scenario == 9 ? 0 : 1);
          BOOST_CHECK(recovery.at("committed_token_ids") == (scenario == 9 ? NativeJson::array() : NativeJson::array({1})));
          BOOST_CHECK_EQUAL(handle.requestId(), id.toUri());
          // These retained callbacks come from the old Core attempt.
          callbacks->onEvent(tokenEvent(9, 2, "1,9", "stale", "NONE"));
          callbacks->onComplete(finalPayload("stale"));
          submitOffer(nextId, ndn::Name("/provider/b").toUri(), 2);
          BOOST_REQUIRE(pumpUntil([&] { return user->committed(nextId) || handle.status() != NativeRequestStatus::Pending; }));
          if (handle.status() != NativeRequestStatus::Pending) handle.result(std::chrono::milliseconds(0));
          BOOST_REQUIRE(user->committed(nextId));
          const auto next = user->streamCallbacks(nextId);
          if (scenario == 9) next->onEvent(tokenEvent(1, 1, "1", "a", "NONE"));
          next->onEvent(tokenEvent(2, 2, "1,2", "b", "EOS"));
          next->onComplete(finalPayload("ab"));
        }
      }
      else if (scenario != 7) {
        callbacks->onEvent(tokenEvent(2, 2, "1,2", "b", "EOS"));
        callbacks->onComplete(finalPayload(scenario == 6 ? "wrong" : "ab"));
      }
      BOOST_REQUIRE(pumpUntil([&] { return handle.status() != NativeRequestStatus::Pending; }));
      if (scenario == 3 || scenario == 8 || scenario == 9 || scenario == 13) {
        if (handle.status() == NativeRequestStatus::Failed)
          handle.result(std::chrono::milliseconds(0));
        BOOST_CHECK(handle.status() == NativeRequestStatus::Succeeded);
        if (scenario == 13) {
          BOOST_REQUIRE(observedDone.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
          BOOST_REQUIRE_GE(observedEvents->size(), 3U);
          BOOST_CHECK(!observedEvents->at(0).terminal);
          BOOST_CHECK(!observedEvents->at(1).terminal);
          BOOST_CHECK(observedEvents->back().terminal);
          BOOST_CHECK_EQUAL(observedEvents->at(0).requestId, handle.requestId());
          BOOST_CHECK_EQUAL(observedEvents->at(1).requestId, handle.requestId());
          BOOST_CHECK(nativeParseJson(std::string(
            observedEvents->at(0).payload.begin(), observedEvents->at(0).payload.end()))
            .at("schema") == "GenerationTokenEventV1");
          BOOST_CHECK(nativeParseJson(std::string(
            observedEvents->at(1).payload.begin(), observedEvents->at(1).payload.end()))
            .at("schema") == "GenerationTokenEventV1");
        }
        BOOST_CHECK_EQUAL(accepted.load(), 2);
        const auto result = handle.result(std::chrono::milliseconds(0));
        BOOST_CHECK_EQUAL(nativeParseJson(std::string(result.payload.begin(), result.payload.end())).at("text"), "ab");
      }
      else {
        BOOST_CHECK(handle.status() == NativeRequestStatus::Failed);
        BOOST_CHECK_EQUAL(accepted.load(), scenario == 6 ? 2 : 1);
        const auto expected = scenario == 6 ? "StreamFinalMismatch" : scenario == 7 ? "StreamCallbackFailed" :
          scenario == 5 ? "NATIVE_STREAM_FAILED" : "StreamEventLineageMismatch";
        BOOST_CHECK_EXCEPTION(handle.result(std::chrono::milliseconds(0)), NativeDiError,
          [&](const auto& error) { return error.code() == expected; });
      }
      callbacks->onEvent(firstToken); callbacks->onComplete(finalPayload("ab"));
      client.close();
      BOOST_REQUIRE(pumpUntil([&] { return user->pendingIds().empty(); }));
      return;
    }
    auto lateResponse = user->responseCallback(id);
    auto lateTimeout = user->timeoutCallback(id);
    ndn::Name responseProvider(ndn::Name("/provider/a").toUri());
    if (scenario == 16) {
      responseProvider = user->terminalResponseProvider(id);
      BOOST_REQUIRE(!responseProvider.empty());
    }
    ResponseMessage response; response.setStatus(true);
    ndn::Buffer payload{42, 43}; response.setPayload(payload, payload.size());
    response.setAuthenticatedTransportEvidence(
      scenario == 1 ? "/foreign/response" : responseProvider.toUri() + "/response",
      responseProvider.toUri() + "/KEY/fixture/issuer/v=1",
      nativePlanningDigest("response-wire"));
    if (scenario == 2) handle.cancel();
    else user->postToIo([&, responseProvider, response] {
      user->deliver(id, responseProvider, response);
    });
    BOOST_REQUIRE(pumpUntil([&] { return handle.status() != NativeRequestStatus::Pending && !user->hasPendingCall(id); }));
    const auto terminal = handle.status();
    if (scenario == 0 || scenario == 14 || scenario == 15 || scenario == 16) {
      BOOST_CHECK(terminal == NativeRequestStatus::Succeeded);
      const auto result = handle.result(std::chrono::milliseconds(0));
      BOOST_CHECK(result.payload == std::vector<std::uint8_t>({42, 43}));
      BOOST_CHECK_EQUAL(result.modelDigest, model.intentDigest());
      BOOST_CHECK(!result.planDigest.empty());
    }
    else if (scenario == 1) {
      BOOST_CHECK_EXCEPTION(handle.result(std::chrono::milliseconds(0)), NativeDiError,
        [](const auto& error) { return error.code() == "NATIVE_RESPONSE_BINDING_REJECTED"; });
    }
    else BOOST_CHECK(terminal == NativeRequestStatus::Cancelled);
    // Replay callbacks retained before Core erased its PendingCall.
    lateResponse(response); lateTimeout(id); handle.cancel(); client.close();
    face.getIoContext().restart(); face.getIoContext().poll();
    BOOST_CHECK(handle.status() == terminal);
    BOOST_CHECK(!user->hasPendingCall(id));
  }
  if (verifyLateBootstrapRelease) {
    // Exercise the actual fixture User/base teardown on a late worker,
    // with no outer owner keeping either bootstrap resource alive.
    // Client close can finish before its final queued Face callback releases
    // the User. Drain that actual work within the existing fixture budget.
    BOOST_REQUIRE(pumpUntil([&] { return user.use_count() == 1; }));
    const std::weak_ptr<User> weakUser = user;
    std::promise<void> parked;
    std::promise<void> release;
    auto parkedSignal = parked.get_future();
    auto releaseSignal = release.get_future();
    std::thread worker([held = std::move(user), signal = std::move(releaseSignal),
                        &parked]() mutable {
      parked.set_value();
      signal.wait();
      held.reset();
    });
    const auto ready = parkedSignal.wait_for(std::chrono::seconds(2));
    const bool userAlive = !weakUser.expired();
    const bool ownersAlive = !weakOwners.expired();
    release.set_value();
    worker.join();
    BOOST_REQUIRE(ready == std::future_status::ready);
    BOOST_CHECK(userAlive);
    BOOST_CHECK(ownersAlive);
    BOOST_CHECK(weakUser.expired());
    BOOST_CHECK(weakOwners.expired());
  }
}

void runPublicClientScenario(int scenario)
{
  runPublicClientScenario(scenario, false);
}

BOOST_AUTO_TEST_CASE(Spec197PublicClientBootstrapOwnersSurviveLateRelease)
{
  runPublicClientScenario(16, false, false, false, false, true);
}

BOOST_AUTO_TEST_CASE(PublicClientCommitsSignedOfferAndIgnoresLateTerminalCallbacks)
{
  for (int scenario = 0; scenario != 3; ++scenario) runPublicClientScenario(scenario);
}

BOOST_AUTO_TEST_CASE(PublicClientConversationCommitsSeededReceiptAndCheckpoint)
{
  runPublicClientScenario(13);
}

BOOST_AUTO_TEST_CASE(Spec196PublicClientRejectsUnscopedProbeBeforeDispatch)
{
  runPublicClientScenario(14);
}

BOOST_AUTO_TEST_CASE(Spec196PublicClientRejectsUnallowlistedRttBeforeDispatch)
{
  runPublicClientScenario(15);
}

BOOST_AUTO_TEST_CASE(Spec196PublicClientDispatchesTargetedProbeAndPlansMergedSnapshot)
{
  runPublicClientScenario(16);
}

BOOST_AUTO_TEST_CASE(Spec201PublicClientRemeasuresUnstableTrainWithFreshScope)
{
  runPublicClientScenario(16, false, false, false, false, false, false, false,
                        ProbeRemeasurementFixture::Stable);
}

BOOST_AUTO_TEST_CASE(Spec201PublicClientStopsAfterOneUnstableRemeasurement)
{
  runPublicClientScenario(16, false, false, false, false, false, false, false,
                        ProbeRemeasurementFixture::Unstable);
}

BOOST_AUTO_TEST_CASE(Spec201PublicClientRemeasurementTimeoutIgnoresLateReply)
{
  runPublicClientScenario(16, false, false, false, false, false, false, false,
                        ProbeRemeasurementFixture::Timeout);
}

BOOST_AUTO_TEST_CASE(Spec196PublicClientRejectsTargetedAuthorizationFromWrongSigner)
{
  runPublicClientScenario(16, true);
}

BOOST_AUTO_TEST_CASE(Spec196PublicClientFallsBackAfterTargetedMeasurementTimeout)
{
  runPublicClientScenario(16, false, true);
}

BOOST_AUTO_TEST_CASE(Spec196PublicClientIgnoresTargetedCompletionAfterCancellation)
{
  runPublicClientScenario(16, false, false, true);
}

BOOST_AUTO_TEST_CASE(Spec196PublicClientFallsBackOnWrongMeasurementSigner)
{
  runPublicClientScenario(16, false, false, false, true);
}

BOOST_AUTO_TEST_CASE(Spec199PublicClientCacheTimeoutAndLateReplyFallBackOnce)
{
  runPublicClientScenario(16, false, false, false, false, false, true);
}

BOOST_AUTO_TEST_CASE(Spec199PublicClientCancelledCacheDoesNotAuthorizePeers)
{
  runPublicClientScenario(16, false, false, false, false, false, false, true);
}

BOOST_AUTO_TEST_CASE(AdmittedPlacementSealsSdkCoreAndRejectsTampering)
{
  const auto f = oracle();
  const NativeStrategyIdentity identity{f["strategy"]["name"], f["strategy"]["version"], f["strategy"]["state"]};
  for (const auto& sample : f.at("seal_cases")) {
    BOOST_TEST_CONTEXT(sample.at("name").get<std::string>()) {
      Input input(f, sample);
      const auto now = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
      const auto proposal = NativePreSplitFirstPlacement(identity).proposeRoles(
        input.context, input.ackDigest, input.roles, input.offers, now);
      NativeExecutionPlan execution = input.split.executionPlan;
      execution.roles.clear(); execution.serviceName = input.context.serviceName;
      execution.modelName = input.inspected.descriptor.modelName;
      NativePlanSealingInputs inputs;
      inputs.requesterIdentity = "/requester"; inputs.protectionEpoch = input.roles.front().protectionEpoch;
      inputs.expiresAtMs = input.context.deadlineMs;
      inputs.artifacts.requestId = input.context.requestId; inputs.artifacts.attempt = input.context.attempt;
      inputs.artifacts.modelDigest = input.inspected.descriptor.contentDigest; inputs.artifacts.graphDigest = input.context.graphDigest;
      inputs.artifacts.manifestDigest = input.inspected.modelManifestDigest;
      inputs.artifacts.recipeDigest = input.roles.front().recipeDigest;
      for (const auto& role : proposal.roles) {
        execution.roles.push_back(role.selectedRole);
        inputs.artifacts.sourceByRole[role.selectedRole] = "/catalog/source";
        inputs.artifacts.artifactDigestByRole[role.selectedRole] = role.artifactDigest;
      }
      for (std::size_t i = 0; i < input.roles.size(); ++i)
        inputs.assemblyByRole.emplace(std::to_string(i), input.roles[i]);
      unsigned publications = 0;
      auto published = inputs.artifacts;
      if (sample.contains("root_json")) {
        input.inspected.canonicalSourceBytes = 6;
        published.canonicalManifestJson = sample.at("root_json");
        published.manifestDigest = sample.at("published_manifest_digest");
        if (sample.at("name") == "published_rank_cover") {
          input.inspected.canonicalInitializerBytes = 7;
          input.inspected.canonicalInitializerObjectDigest = nativePlanningDigest("weights");
          input.inspected.canonicalInitializerDigest = input.roles.front().canonicalInitializerDigest;
        }
        for (auto& item : published.sourceByRole) {
          published.artifactNameByRole[item.first] = "/artifact/stable/" + nativePlanningDigest(item.first).substr(7);
          item.second = "/encrypted/root";
        }
      }
      published.requestId = "foreign-port-request"; published.attempt = 99;
      NativeRequestPreparation preparation(std::make_shared<NativeAdapterRegistry>(), {},
        [&](const NativeInspectedModel& model, const NativeSplitCandidate& candidate,
            const std::vector<NativeSelectionRoleV3>& selected, const NativeRequestControl&) {
          ++publications;
          BOOST_CHECK_EQUAL(&candidate, &input.split);
          BOOST_CHECK_EQUAL(model.canonicalSourceName, input.inspected.canonicalSourceName);
          BOOST_REQUIRE_EQUAL(selected.size(), proposal.roles.size());
          for (std::size_t i = 0; i < selected.size(); ++i) {
            BOOST_CHECK_EQUAL(selected[i].selectedRole, proposal.roles[i].selectedRole);
            BOOST_CHECK(selected[i].deviceSet == proposal.roles[i].deviceSet);
          }
          return published;
        });
      NativeRequestControl control{input.context.requestId, input.context.attempt,
        std::chrono::steady_clock::now() + std::chrono::seconds(10), {}};
      // Authenticate/validate the placement first, then publish through the
      // actual V3 preparation API. No legacy planning DTO is reconstructed.
      validateNativeRolePlacement(proposal, input.roles, input.offers, now);
      inputs.artifacts = preparation.ensureArtifacts(input.inspected, input.split, proposal, control);
      BOOST_CHECK_EQUAL(inputs.artifacts.requestId, control.requestId);
      BOOST_CHECK_EQUAL(inputs.artifacts.attempt, control.attempt);
      auto badGraph = input.inspected;
      badGraph.graph.nodes.clear();
      BOOST_CHECK_THROW(preparation.ensureArtifacts(badGraph, input.split, proposal, control),
                        std::invalid_argument);
      auto duplicateNodeModel = input.inspected;
      auto duplicateNode = duplicateNodeModel.graph.nodes.front();
      duplicateNode.ordinal = duplicateNodeModel.graph.nodes.size();
      duplicateNodeModel.graph.nodes.push_back(duplicateNode);
      duplicateNodeModel.graph.topologicalOrder.push_back(duplicateNode.id);
      BOOST_CHECK_THROW(preparation.ensureArtifacts(
                          duplicateNodeModel, input.split, proposal, control),
                        std::invalid_argument);
      if (!input.inspected.graph.edges.empty()) {
        auto duplicateEdgeModel = input.inspected;
        const auto edge = duplicateEdgeModel.graph.edges.front();
        duplicateEdgeModel.graph.edges.push_back(edge);
        BOOST_CHECK_THROW(preparation.ensureArtifacts(
                            duplicateEdgeModel, input.split, proposal, control),
                          std::invalid_argument);
        auto duplicateConsumerModel = input.inspected;
        const auto consumer = duplicateConsumerModel.graph.edges.front().consumers.front();
        duplicateConsumerModel.graph.edges.front().consumers.push_back(consumer);
        BOOST_CHECK_THROW(preparation.ensureArtifacts(
                            duplicateConsumerModel, input.split, proposal, control),
                          std::invalid_argument);
      }
      if (!input.inspected.graph.legalCutEdges.empty()) {
        auto duplicateCutModel = input.inspected;
        const auto cut = duplicateCutModel.graph.legalCutEdges.front();
        duplicateCutModel.graph.legalCutEdges.push_back(cut);
        BOOST_CHECK_THROW(preparation.ensureArtifacts(
                            duplicateCutModel, input.split, proposal, control),
                          std::invalid_argument);
      }
      auto badCandidate = input.split;
      badCandidate.graphDigest = nativePlanningDigest("foreign-graph");
      BOOST_CHECK_THROW(preparation.ensureArtifacts(input.inspected, badCandidate, proposal, control),
                        std::invalid_argument);
      BOOST_CHECK_EQUAL(publications, 1);

      // A port is an extension boundary: model checks must run again after it.
      auto portMutatedModel = input.inspected;
      unsigned mutatingPublications = 0;
      NativeRequestPreparation mutatingPreparation(std::make_shared<NativeAdapterRegistry>(), {},
        [&](const NativeInspectedModel&, const NativeSplitCandidate&,
            const std::vector<NativeSelectionRoleV3>&, const NativeRequestControl&) {
          ++mutatingPublications;
          portMutatedModel.graph.nodes.clear();
          return published;
        }, {});
      BOOST_CHECK_THROW(mutatingPreparation.ensureArtifacts(
                          portMutatedModel, input.split, proposal, control),
                        std::invalid_argument);
      BOOST_CHECK_EQUAL(mutatingPublications, 1U);
      auto foreign = proposal;
      foreign.roles[0].artifactDigest = nativePlanningDigest("foreign-artifact");
      BOOST_CHECK_THROW(preparation.ensureArtifacts(input.inspected, input.split, foreign, control),
                        std::runtime_error);
      foreign = proposal; foreign.providerByRole.clear();
      BOOST_CHECK_THROW(preparation.ensureArtifacts(input.inspected, input.split, foreign, control),
                        std::runtime_error);
      BOOST_CHECK_EQUAL(publications, 1);
      published.artifactDigestByRole.begin()->second = nativePlanningDigest("foreign-artifact");
      BOOST_CHECK_THROW(preparation.ensureArtifacts(input.inspected, input.split, proposal, control),
                        std::runtime_error);
      BOOST_CHECK_EQUAL(publications, 2);
      const auto seal = [&](const auto& value) { return NativePlanSealer::sealCore(input.inspected,
        input.split, value, execution, input.offers, input.ackDigest, inputs); };
      if (sample.value("publication_reject", false)) {
        // The previously loaded recipe is not the newly published certificate;
        // ACCEPT_IF_EXACT_REUSE alone cannot authorize its preparation.
        BOOST_CHECK_THROW(seal(proposal), std::invalid_argument);
        auto legacyInputs = inputs;
        legacyInputs.artifacts.canonicalManifestJson.clear();
        legacyInputs.artifacts.manifestDigest = input.inspected.modelManifestDigest;
        const auto legacyCore = NativePlanSealer::shareFixedCore(NativePlanSealer::sealCore(
          input.inspected, input.split, proposal, execution, input.offers, input.ackDigest, legacyInputs));
        auto warmInputs = inputs;
        warmInputs.assemblyByRole.clear();
        warmInputs.borrowedPreparedRoles = &input.roles;
        warmInputs.previousFixedCore = legacyCore.fixedCoreOwner;
        // Original loaded-device admission succeeds above. Its old cache
        // cannot authorize the different newly published recipe below.
        BOOST_CHECK_THROW(NativePlanSealer::sealCore(input.inspected, input.split,
          proposal, execution, input.offers, input.ackDigest, warmInputs), std::invalid_argument);
        continue;
      }
      const auto core = seal(proposal);
      BOOST_CHECK_EQUAL(core.coreDigest, sample.at("core_digest").get<std::string>());
      const auto cachedCore = NativePlanSealer::shareFixedCore(core);
      BOOST_REQUIRE(cachedCore.fixedCoreOwner);
      auto warmInputs = inputs;
      warmInputs.assemblyByRole.clear();
      warmInputs.borrowedPreparedRoles = &input.roles;
      warmInputs.previousFixedCore = cachedCore.fixedCoreOwner;
      const auto warmCore = NativePlanSealer::sealCore(input.inspected, input.split,
        proposal, execution, input.offers, input.ackDigest, warmInputs);
      BOOST_CHECK(warmCore.reusedFixedCore);
      BOOST_CHECK(warmCore.assemblyByRole.empty());
      BOOST_CHECK_EQUAL(warmCore.fixedCoreOwner.get(), cachedCore.fixedCoreOwner.get());
      // The oracle is frozen independently of the warm serializer/cache path.
      BOOST_CHECK_EQUAL(warmCore.coreDigest, sample.at("core_digest").get<std::string>());
      BOOST_CHECK_EQUAL(warmCore.coreDigest, core.coreDigest);
      warmCore.validate();
      auto mixedInputs = warmInputs;
      mixedInputs.assemblyByRole = inputs.assemblyByRole;
      BOOST_CHECK_THROW(NativePlanSealer::sealCore(input.inspected, input.split,
        proposal, execution, input.offers, input.ackDigest, mixedInputs), std::invalid_argument);
      BOOST_CHECK_THROW(NativePlanSealer::sealCore(input.inspected, input.split,
        proposal, execution, {}, input.ackDigest, warmInputs), std::invalid_argument);
      if (sample.contains("root_json")) {
        BOOST_CHECK(cachedCore.fixedCoreOwner->canonicalRecipes());
        auto legacyInputs = inputs;
        legacyInputs.artifacts.canonicalManifestJson.clear();
        legacyInputs.artifacts.manifestDigest = input.inspected.modelManifestDigest;
        const auto legacyCore = NativePlanSealer::shareFixedCore(NativePlanSealer::sealCore(
          input.inspected, input.split, proposal, execution, input.offers, input.ackDigest, legacyInputs));
        BOOST_REQUIRE(legacyCore.fixedCoreOwner);
        BOOST_CHECK(!legacyCore.fixedCoreOwner->canonicalRecipes());
        auto fallbackInputs = warmInputs;
        fallbackInputs.previousFixedCore = legacyCore.fixedCoreOwner;
        const auto fallbackCore = NativePlanSealer::sealCore(input.inspected, input.split,
          proposal, execution, input.offers, input.ackDigest, fallbackInputs);
        BOOST_CHECK(!fallbackCore.reusedFixedCore);
        BOOST_CHECK(!fallbackCore.fixedCoreOwner);
        BOOST_CHECK_EQUAL(fallbackCore.coreDigest, sample.at("core_digest").get<std::string>());
        fallbackCore.validate();

        auto materializedRoles = input.roles;
        auto materializedProposal = proposal;
        for (auto& role : materializedRoles) role.materializedRole = !role.materializedRole;
        for (auto& role : materializedProposal.roles) role.materializedRole = !role.materializedRole;
        auto materializedInputs = warmInputs;
        materializedInputs.borrowedPreparedRoles = &materializedRoles;
        const auto changedCore = NativePlanSealer::sealCore(input.inspected, input.split,
          materializedProposal, execution, input.offers, input.ackDigest, materializedInputs);
        BOOST_CHECK(!changedCore.reusedFixedCore);
        materializedInputs.previousFixedCore.reset();
        const auto changedColdCore = NativePlanSealer::sealCore(input.inspected, input.split,
          materializedProposal, execution, input.offers, input.ackDigest, materializedInputs);
        BOOST_CHECK_EQUAL(changedCore.coreDigest, changedColdCore.coreDigest);
        changedCore.validate();
      }
      if (sample.at("name") == "published_cpu") {
        auto mergeInput = input;
        auto& role = mergeInput.roles.front();
        role.roleKind = "COMPONENT_SET";
        role.layerBegin = role.layerEnd = 0;
        role.mergeKind = "NATIVE_POSTPROCESS";
        role.postprocessIdentity = "fixture-native-merge";
        role.postprocessOutputName = role.expectedOutputs.front().name;
        role.postprocessConfidenceThreshold = 0.25;
        role.postprocessSort = "confidence-desc,class-asc,xyxy-asc";
        mergeInput.split.inputIngressRole = mergeInput.split.resultEgressRole = role.role;
        mergeInput.split.mergeKind = role.mergeKind;
        mergeInput.split.postprocessingJson = nativeCanonicalJson(NativeJson{
          {"identity", role.postprocessIdentity}, {"outputName", role.postprocessOutputName},
          {"confidenceThreshold", role.postprocessConfidenceThreshold}, {"sort", role.postprocessSort}});
        mergeInput.split.candidateDigest = mergeInput.split.computedDigest();
        const auto mergeProposal = NativePreSplitFirstPlacement(identity).proposeRoles(
          mergeInput.context, mergeInput.ackDigest, mergeInput.roles, mergeInput.offers, now);
        auto mergeInputs = inputs;
        mergeInputs.assemblyByRole.clear();
        mergeInputs.borrowedPreparedRoles = &mergeInput.roles;
        const auto mergeCold = NativePlanSealer::sealCore(mergeInput.inspected, mergeInput.split,
          mergeProposal, execution, mergeInput.offers, mergeInput.ackDigest, mergeInputs);
        const auto mergeCached = NativePlanSealer::shareFixedCore(mergeCold);
        BOOST_CHECK(mergeCached.fixedCoreOwner->canonicalRecipes());
        mergeInputs.previousFixedCore = mergeCached.fixedCoreOwner;
        const auto mergeWarm = NativePlanSealer::sealCore(mergeInput.inspected, mergeInput.split,
          mergeProposal, execution, mergeInput.offers, mergeInput.ackDigest, mergeInputs);
        BOOST_CHECK(mergeWarm.reusedFixedCore);
        BOOST_CHECK_EQUAL(mergeWarm.coreDigest, mergeCold.coreDigest);
        BOOST_CHECK_EQUAL(mergeWarm.fixedCoreOwner.get(), mergeCached.fixedCoreOwner.get());
        auto changedProposal = mergeProposal;
        const auto changedRecipe = nativePlanningDigest("changed-native-merge-recipe");
        changedProposal.roles.front().recipeDigest = changedRecipe;
        mergeInput.roles.front().recipeDigest = changedRecipe;
        const auto mergeChanged = NativePlanSealer::sealCore(mergeInput.inspected, mergeInput.split,
          changedProposal, execution, mergeInput.offers, mergeInput.ackDigest, mergeInputs);
        BOOST_CHECK(!mergeChanged.reusedFixedCore);
        BOOST_CHECK_EQUAL(mergeChanged.roleContracts().begin()->second.recipeDigest, changedRecipe);
        BOOST_CHECK_NE(mergeChanged.coreDigest, mergeCold.coreDigest);
        mergeChanged.validate();
      }
      if (sample.at("name") == "cpu") {
        auto snapshotProposal = proposal;
        auto snapshotInputs = inputs;
        const auto expiry = input.context.deadlineMs;
        BOOST_REQUIRE_GT(expiry, now);
        const auto snapshotExpiry = now + (expiry - now) / 2;
        BOOST_REQUIRE_GT(snapshotExpiry, now);
        BOOST_REQUIRE_LT(snapshotExpiry, expiry);
        auto& snapshotContext = snapshotProposal.context;
        snapshotContext.requesterIdentity = "/spec182/requester";
        for (const auto& offer : input.offers)
          snapshotContext.candidateProviders.push_back(offer.observation().provider);
        std::sort(snapshotContext.candidateProviders.begin(),
                  snapshotContext.candidateProviders.end());
        snapshotContext.candidateProviders.erase(std::unique(
          snapshotContext.candidateProviders.begin(),
          snapshotContext.candidateProviders.end()), snapshotContext.candidateProviders.end());
        snapshotContext.candidateSetDigest = nativePlanningDigest(nativeCanonicalJson(
          NativeJson(snapshotContext.candidateProviders)));
        for (const auto& role : input.roles) {
          snapshotContext.candidateArtifacts.push_back(NativeJson{
            {"artifact_digest", role.artifactDigest},
            {"model_manifest_digest", role.modelManifestDigest},
            {"graph_digest", role.graphDigest}, {"role", role.role},
            {"rank", role.rank}, {"backend", role.backend},
            {"protection_epoch", role.protectionEpoch}});
        }
        std::sort(snapshotContext.candidateArtifacts.begin(),
          snapshotContext.candidateArtifacts.end(), [](const auto& left, const auto& right) {
            return nativeCanonicalJson(left) < nativeCanonicalJson(right);
          });
        snapshotContext.candidateArtifactSetDigest = nativePlanningDigest(
          nativeCanonicalJson(NativeJson(snapshotContext.candidateArtifacts)));
        snapshotContext.probeScopeDigest = nativePlanningDigest(nativeCanonicalJson(NativeJson{
          {"schema", "ndnsf-di-placement-probe-scope-v1"},
          {"request_id", snapshotContext.requestId},
          {"attempt", snapshotContext.attempt},
          {"requester_identity", snapshotContext.requesterIdentity},
          {"deadline_ms", snapshotContext.deadlineMs},
          {"service", snapshotContext.serviceName},
          {"model_identity_hash", snapshotContext.modelDigest},
          {"graph_digest", snapshotContext.graphDigest},
          {"candidate_set_digest", snapshotContext.candidateSetDigest},
          {"candidate_artifact_set_digest", snapshotContext.candidateArtifactSetDigest},
          {"rtt_pairs", snapshotContext.allowedRttPairs},
          {"goodput_edges", snapshotContext.allowedGoodputEdges}}));
        NativeJson preparedRoles = NativeJson::array();
        for (const auto& role : input.roles)
          preparedRoles.push_back(nativeAssemblyJson(role));
        NativeJson providerOffers = NativeJson::array();
        for (const auto& offer : input.offers) {
          const auto provider = offer.observation().provider;
          providerOffers.push_back(NativeJson{
            {"provider", provider}, {"signer_identity", provider},
            {"signer_key_locator", provider + "/KEY/fixture/issuer/v=1"},
            {"offer_digest", offer.observation().offerDigest},
            {"ack_wire_digest", nativePlanningDigest("fixture-ack-" + provider)}});
        }
        std::sort(providerOffers.begin(), providerOffers.end(), [](const auto& left, const auto& right) {
          return left.at("provider").template get<std::string>() <
            right.at("provider").template get<std::string>();
        });
        NativeJson requesterSamples = NativeJson::array();
        for (const auto& provider : snapshotContext.candidateProviders)
          requesterSamples.push_back(NativeJson{{"provider", provider}, {"sample", nullptr}});
        snapshotProposal.context.placementObservationSnapshot = NativeJson{
          {"schema", "ndnsf-placement-observation-snapshot-v4"},
          {"request_id", snapshotContext.requestId},
          {"attempt", snapshotContext.attempt},
          {"requester_identity", snapshotContext.requesterIdentity},
          {"service", snapshotContext.serviceName},
          {"model_digest", snapshotContext.modelDigest},
          {"graph_digest", snapshotContext.graphDigest},
          {"ack_closed_digest", proposal.ackClosedDigest},
          {"candidate_set_digest", snapshotContext.candidateSetDigest},
          {"candidate_artifact_set_digest", snapshotContext.candidateArtifactSetDigest},
          {"probe_scope_digest", snapshotContext.probeScopeDigest},
          {"candidate_artifacts", snapshotContext.candidateArtifacts},
          {"provider_roster", snapshotContext.candidateProviders},
          {"rtt_pairs", snapshotContext.allowedRttPairs},
          {"goodput_edges", snapshotContext.allowedGoodputEdges},
          {"prepared_role_graph", NativeJson::array({NativeJson{
            {"candidate_digest", input.split.candidateDigest},
            {"graph_digest", input.split.graphDigest},
            {"node_roles", input.split.nodeRoles}, {"roles", preparedRoles},
            {"dependencies", NativeJson::array()}}})},
          {"requester_provider_samples", requesterSamples},
          {"provider_offers", providerOffers},
          {"eligible_link_observations", NativeJson::array()},
          {"ineligible_link_observation_count", 0},
          {"plan_deadline_ms", snapshotContext.deadlineMs},
          {"captured_at_ms", now}, {"expires_at_ms", snapshotExpiry}};
        snapshotProposal.context.placementObservationSnapshotDigest =
          nativePlanningDigest(nativeCanonicalJson(
            snapshotProposal.context.placementObservationSnapshot));
        snapshotInputs.placementObservationSnapshotDigest =
          snapshotProposal.context.placementObservationSnapshotDigest;
        const auto snapshotCore = NativePlanSealer::sealCore(input.inspected,
          input.split, snapshotProposal, execution, input.offers,
          input.ackDigest, snapshotInputs);
        BOOST_CHECK_EQUAL(snapshotCore.expiresAtMs, expiry);
        BOOST_CHECK_EQUAL(snapshotCore.placementObservationSnapshotDigest,
          snapshotInputs.placementObservationSnapshotDigest);
        BOOST_CHECK(snapshotCore.coreDigest != core.coreDigest);
        // The score fixture isolates cross-candidate ordering and seal binding.
        // Numerical estimation and exhaustive assignment are tested separately.
        auto alternative = input.split;
        auto& weight = alternative.requirementsByRole.begin()->second.weightBytes;
        weight = weight.value_or(0) + 1;
        alternative.candidateDigest = alternative.computedDigest();
        auto winner = snapshotProposal;
        auto& comparison = winner.context;
        auto& graphs = comparison.placementObservationSnapshot.at("prepared_role_graph");
        auto graph = graphs.front();
        graph["candidate_digest"] = alternative.candidateDigest;
        graphs.push_back(std::move(graph));
        comparison.placementObservationSnapshotDigest =
          nativePlanningDigest(nativeCanonicalJson(comparison.placementObservationSnapshot));
        auto assignments = NativeJson::array();
        for (const auto& role : winner.roles) {
          assignments.push_back({{"role_key", role.selectedRole}, {"backend", role.backend},
            {"device", "cpu"}, {"provider", winner.providerByRole.at(role.selectedRole)}});
        }
        const auto scored = [&](const std::string& candidate, double ms) {
          return NativeJson{{"schema", "ndnsf-placement-decision-v4"},
            {"policy_version", "role-dag-beam-v1"}, {"score_mode", "request-cost"},
            {"status", "SCORED"}, {"fallback_reason", ""}, {"score_ms", ms},
            {"score_is_end_to_end_latency", false}, {"candidate_digest", candidate},
            {"snapshot_digest", comparison.placementObservationSnapshotDigest},
            {"selected_assignments", assignments}};
        };
        const auto slow = scored(input.split.candidateDigest, 12.0);
        const auto fast = scored(alternative.candidateDigest, 8.5);
        const auto selectedIndex = chooseNativePlanningCandidate({
          nativeCandidateCostFromDecision(slow), nativeCandidateCostFromDecision(fast)});
        BOOST_REQUIRE(selectedIndex);
        BOOST_REQUIRE_EQUAL(*selectedIndex, 1U);
        comparison.placementCandidateDigest = alternative.candidateDigest;
        winner.placementDecisionV4 = fast;
        auto chosenInputs = snapshotInputs;
        chosenInputs.placementObservationSnapshotDigest = comparison.placementObservationSnapshotDigest;
        const auto chosen = NativePlanSealer::sealCore(input.inspected, alternative, winner,
          execution, input.offers, input.ackDigest, chosenInputs);
        BOOST_REQUIRE(chosen.placementDecisionV4);
        BOOST_CHECK_EQUAL(chosen.candidateDigest, alternative.candidateDigest);
        BOOST_CHECK_EQUAL(chosen.placementDecisionV4->at("candidate_digest"), chosen.candidateDigest);
        BOOST_CHECK_NE(chosen.coreDigest, snapshotCore.coreDigest);
        winner.placementDecisionV4 = slow;
        BOOST_CHECK_THROW(NativePlanSealer::sealCore(input.inspected, alternative, winner,
          execution, input.offers, input.ackDigest, chosenInputs), std::invalid_argument);
        auto tamperedSnapshot = snapshotProposal;
        tamperedSnapshot.context.placementObservationSnapshot["expires_at_ms"] = expiry - 1;
        BOOST_CHECK_THROW(NativePlanSealer::sealCore(input.inspected, input.split,
          tamperedSnapshot, execution, input.offers, input.ackDigest,
          snapshotInputs), std::invalid_argument);
        auto mismatchedExpiry = snapshotInputs;
        mismatchedExpiry.expiresAtMs = expiry + 1;
        BOOST_CHECK_THROW(NativePlanSealer::sealCore(input.inspected, input.split,
          snapshotProposal, execution, input.offers, input.ackDigest,
          mismatchedExpiry), std::invalid_argument);

        auto expiredSnapshotProposal = snapshotProposal;
        expiredSnapshotProposal.context.placementObservationSnapshot["expires_at_ms"] = now;
        expiredSnapshotProposal.context.placementObservationSnapshotDigest =
          nativePlanningDigest(nativeCanonicalJson(
            expiredSnapshotProposal.context.placementObservationSnapshot));
        auto expiredSnapshotInputs = snapshotInputs;
        expiredSnapshotInputs.placementObservationSnapshotDigest =
          expiredSnapshotProposal.context.placementObservationSnapshotDigest;
        BOOST_CHECK_THROW(NativePlanSealer::sealCore(input.inspected, input.split,
          expiredSnapshotProposal, execution, input.offers, input.ackDigest,
          expiredSnapshotInputs), detail::NativePlacementObservationExpired);

        const auto key = [](char value) {
          const std::string seed(32, value);
          return std::shared_ptr<EVP_PKEY>(EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr,
            reinterpret_cast<const unsigned char*>(seed.data()), seed.size()), EVP_PKEY_free);
        };
        const auto authorityKey = key('a');
        std::string authorityPublic(32, '\0'); std::size_t size = authorityPublic.size();
        BOOST_REQUIRE_EQUAL(EVP_PKEY_get_raw_public_key(authorityKey.get(),
          reinterpret_cast<unsigned char*>(authorityPublic.data()), &size), 1);
        NativeGrantIssuerConfig config;
        config.authorityIdentity = "/authority"; config.requesterIdentity = core.requesterIdentity;
        config.protectionEpoch = core.protectionEpoch; config.keyId = "fixture-content-key";
        config.authorityPrivateKey = authorityKey; config.requesterPublicKey = key('b');
        config.allowedModelManifests = {core.artifacts.manifestDigest};
        const auto provider = core.assignment.providerByRole.begin()->second;
        config.recipientPublicKeys = {{provider, key('c')}};
        config.contentKey = [](const auto&, const auto&) { return std::vector<std::uint8_t>(32, 42); };
        auto issuer = std::make_shared<NativeArtifactGrantIssuer>(config);
        auto cancelled = std::make_shared<std::atomic<bool>>(false);
        NativeGrantControl grantControl{std::chrono::system_clock::now() + std::chrono::seconds(5), cancelled};
        unsigned publications = 0; int mode = 0;
        NativeAuthenticatedGrantClient client(core.requesterIdentity, key('b'), "/authority", authorityPublic,
          issuer, [&](const std::string& name, const std::string&, const NativeGrantControl&) {
            ++publications;
            if (mode == 1) cancelled->store(true);
            return mode == 2 ? name + "/wrong" : name;
          }, [now] { return now; });
        const auto admitted = std::find_if(input.offers.begin(), input.offers.end(), [&](const auto& o) {
          return o.observation().provider == provider;
        });
        BOOST_REQUIRE(admitted != input.offers.end());
        NativeSecurityPolicySnapshot policy{nativePlanningDigest("real-issuer-policy"), true};
        const auto binding = client.acquire(core, *admitted, policy, grantControl);
        auto opened = verifyAndUnwrapNativeGrant(binding.wireJson, authorityPublic,
          {NativeRecipientKey::Kind::Ed25519Seed, std::string(32, 'c')}, provider,
          core.requestId, core.attempt, core.coreDigest, core.artifacts.manifestDigest,
          core.protectionEpoch, now, "/authority", binding.grantDigest);
        BOOST_REQUIRE_MESSAGE(opened.verified, opened.reason);
        BOOST_CHECK(opened.contentKey == std::vector<std::uint8_t>(32, 42));
        const auto authorized = NativePlanSealer::finalizeSecurity(core, {binding}, policy);
        const auto projections = NativePlanProjectionBuilder::build(authorized, input.split, input.offers,
          NativeProjectionContext{now, 1000, 4096});
        BOOST_CHECK_NO_THROW(NativePlanSealer::project(authorized, provider, projections.begin()->second));
        mode = 1;
        BOOST_CHECK_THROW(client.acquire(core, *admitted, policy, grantControl), std::runtime_error);
        const auto prior = publications;
        BOOST_CHECK_THROW(client.acquire(core, *admitted, policy, grantControl), std::runtime_error);
        BOOST_CHECK_EQUAL(publications, prior);
        cancelled->store(false); mode = 2;
        BOOST_CHECK_THROW(client.acquire(core, *admitted, policy, grantControl), std::runtime_error);
        auto expired = grantControl; expired.deadline = std::chrono::system_clock::now();
        BOOST_CHECK_THROW(client.acquire(core, *admitted, policy, expired), std::runtime_error);
      }
      if (proposal.roles.size() == 1) {
        std::ifstream expectedFile(ndnsf::test::testFixturePath("spec182/projection-oracle.json").string());
        BOOST_REQUIRE(expectedFile.good());
        const auto expected = NativeJson::parse(expectedFile).at(sample.at("name").get<std::string>());
        const auto sealed = projectionPlan(core);
        NativeProjectionContext context{now, 1000, 4096};
        const auto values = NativePlanProjectionBuilder::build(sealed, input.split, input.offers, context);
        BOOST_REQUIRE_EQUAL(values.size(), 1);
        const auto& value = values.begin()->second;
        BOOST_CHECK_EQUAL(sealed.planDigest, expected.at("plan_digest").get<std::string>());
        BOOST_CHECK_EQUAL(nativeCanonicalJson(nativeDataflowJson(value.dataflow)), nativeCanonicalJson(expected.at("dataflow")));
        BOOST_CHECK_EQUAL(nativeCanonicalJson(nativeDeviceBindingJson(value.deviceBinding)), nativeCanonicalJson(expected.at("device")));
        BOOST_CHECK_EQUAL(value.executionRole.roleId, core.assemblyByRole.begin()->first);
        BOOST_CHECK_EQUAL(value.executionRole.backend, core.assemblyByRole.begin()->second.backend);
        BOOST_CHECK_THROW(NativePlanProjectionBuilder::build(sealed, input.split, {}, context), std::invalid_argument);
        auto expired = context; expired.nowMs = core.expiresAtMs;
        BOOST_CHECK_THROW(NativePlanProjectionBuilder::build(sealed, input.split, input.offers, expired), std::invalid_argument);
        auto extra = context; extra.dependencies[0] = {};
        BOOST_CHECK_THROW(NativePlanProjectionBuilder::build(sealed, input.split, input.offers, extra), std::invalid_argument);
      }
      BOOST_CHECK_EQUAL(core.graphDigest, input.context.graphDigest);
      BOOST_CHECK_EQUAL(core.artifacts.canonicalGraphDigest, input.inspected.canonicalGraphDigest);
      BOOST_CHECK_EQUAL(core.assemblyByRole.begin()->second.graphDigest, input.inspected.canonicalGraphDigest);
      if (sample.contains("root_json")) {
        BOOST_CHECK_NE(core.artifacts.manifestDigest, input.inspected.modelManifestDigest);
        BOOST_CHECK(core.assignment.providerByRole == proposal.providerByRole);
        for (std::size_t i = 0; i < proposal.roles.size(); ++i) {
          const auto& before = proposal.roles[i];
          const auto& after = core.assemblyByRole.at(before.selectedRole);
          BOOST_CHECK_EQUAL(after.recipeDigest, sample.at("published_recipe_digests")[i].get<std::string>());
          BOOST_CHECK_EQUAL(after.modelManifestDigest, core.artifacts.manifestDigest);
          BOOST_CHECK_EQUAL(after.artifactDigest, before.artifactDigest);
          BOOST_CHECK(after.deviceSet == before.deviceSet);
          BOOST_CHECK_NE(core.artifacts.artifactNameByRole.at(before.selectedRole),
                         core.artifacts.sourceByRole.at(before.selectedRole));
        }
        auto bad = inputs.artifacts;
        const auto reject = [&] { NativeRequestPreparation::bindPublishedRoles(input.inspected,
          input.split, proposal.roles, bad); };
        bad.canonicalManifestJson += " ";
        BOOST_CHECK_THROW(reject(), std::invalid_argument);
        for (const auto& field : {"modelIdentityDigest", "modelName", "artifactProfileDigest", "state"}) {
          bad = inputs.artifacts;
          auto root = nativeParseJson(bad.canonicalManifestJson); root[field] = "foreign";
          bad.canonicalManifestJson = root.dump(); bad.manifestDigest = nativePlanningDigest(bad.canonicalManifestJson);
          BOOST_CHECK_THROW(reject(), std::invalid_argument);
        }
        for (const auto& field : {"canonicalSourceDigest", "canonicalSourceBytes", "packageManifestDigest"}) {
          bad = inputs.artifacts;
          auto root = nativeParseJson(bad.canonicalManifestJson); root["metadata"][field] = "foreign";
          bad.canonicalManifestJson = root.dump(); bad.manifestDigest = nativePlanningDigest(bad.canonicalManifestJson);
          BOOST_CHECK_THROW(reject(), std::invalid_argument);
        }
        bad = inputs.artifacts; bad.artifactNameByRole.clear();
        BOOST_CHECK_THROW(reject(), std::invalid_argument);
        bad = inputs.artifacts; bad.canonicalManifestJson.clear();
        BOOST_CHECK_THROW(reject(), std::runtime_error);
        if (sample.at("name") == "published_rank_cover") {
          bad = inputs.artifacts;
          auto root = nativeParseJson(bad.canonicalManifestJson);
          root["metadata"]["canonicalInitializerObjectDigest"] = nativePlanningDigest("foreign");
          bad.canonicalManifestJson = root.dump(); bad.manifestDigest = nativePlanningDigest(bad.canonicalManifestJson);
          BOOST_CHECK_THROW(reject(), std::invalid_argument);
        }
      }
      if (sample.at("name") == "distinct_graph_spaces") {
        BOOST_CHECK_NE(core.graphDigest, core.artifacts.canonicalGraphDigest);
        auto changed = proposal;
        changed.roles[0].graphDigest = input.context.graphDigest;
        BOOST_CHECK_THROW(seal(changed), std::invalid_argument);
        auto changedCore = core;
        changedCore.artifacts.canonicalGraphDigest = input.context.graphDigest;
        BOOST_CHECK_THROW(changedCore.validate(), std::invalid_argument);
      }
      for (const auto& admitted : input.offers) {
        if (!core.offerDigestByProvider.count(admitted.observation().provider)) continue;
        const auto grant = NativePlanSealer::grantView(core, admitted, {nativePlanningDigest("policy"), true});
        BOOST_CHECK_EQUAL(grant.provider, admitted.observation().provider);
        BOOST_CHECK_EQUAL(grant.modelManifestDigest, core.artifacts.manifestDigest);
      }
      auto changed = proposal; changed.roles[0].artifactDigest = nativePlanningDigest("foreign");
      BOOST_CHECK_THROW(seal(changed), std::invalid_argument);
      changed = proposal; changed.ackClosedDigest = nativePlanningDigest("foreign");
      BOOST_CHECK_THROW(seal(changed), std::invalid_argument);
      changed = proposal; changed.offerDigestByProvider.begin()->second = nativePlanningDigest("foreign");
      BOOST_CHECK_THROW(seal(changed), std::invalid_argument);
      if (sample.at("name") == "loaded_second_device") {
        changed = proposal; changed.roles[0].deviceSet = {"cuda:0"};
        BOOST_CHECK_THROW(seal(changed), std::invalid_argument);
      }
      if (sample.at("name") == "cpu") {
        changed = proposal; changed.providerByRole.begin()->second = "/provider/b";
        changed.offerDigestByProvider = {{"/provider/b", input.offers[1].observation().offerDigest}};
        // A feasible custom choice need not equal default cost ordering.
        BOOST_CHECK_NO_THROW(seal(changed));
      }
      if (sample.at("name") == "rank_cover") {
        std::reverse(execution.roles.begin(), execution.roles.end());
        BOOST_CHECK_THROW(seal(proposal), std::invalid_argument);
      }
    }
  }
}
BOOST_AUTO_TEST_CASE(RealSdkPlacementAndExactReuseBoundaries)
{
  const auto f = oracle();
  for (const auto& sample : f.at("cases")) {
    BOOST_TEST_CONTEXT(sample.at("name").get<std::string>()) {
      Input input(f, sample);
      const NativePreSplitFirstPlacement implementation;
      const auto& strategy = implementation;
      if (sample.at("expected").is_null()) {
        BOOST_CHECK_THROW(strategy.proposeRoles(input.context, input.ackDigest, input.roles, input.offers, 200),
                          std::runtime_error);
        continue;
      }
      const auto result = strategy.proposeRoles(input.context, input.ackDigest, input.roles, input.offers, 200);
      const auto expected = sample.at("expected");
      BOOST_CHECK((result.providerByRole == expected.at("providers").get<std::map<std::string, std::string>>()));
      BOOST_REQUIRE_EQUAL(result.roles.size(), expected.at("roles").size());
      for (std::size_t i = 0; i < result.roles.size(); ++i) {
        BOOST_CHECK_EQUAL(result.roles[i].role, expected["roles"][i]["role"].get<std::string>());
        BOOST_CHECK_EQUAL(result.roles[i].rank, expected["roles"][i]["rank"].get<std::uint64_t>());
        BOOST_CHECK_EQUAL(result.providerByRole.count(result.roles[i].selectedRole), 1);
        BOOST_CHECK_EQUAL(result.roles[i].backend, expected["roles"][i]["backend"].get<std::string>());
        BOOST_CHECK(result.roles[i].deviceSet == expected["roles"][i]["device_set"].get<std::vector<std::string>>());
      }
      std::reverse(input.roles.begin(), input.roles.end());
      std::reverse(input.offers.begin(), input.offers.end());
      BOOST_CHECK(result.providerByRole == strategy.proposeRoles(input.context, input.ackDigest,
        input.roles, input.offers, 200).providerByRole);
    }
  }
}

BOOST_AUTO_TEST_CASE(ConversationAffinityPrecedesCostButNotFeasibility)
{
  const auto f = oracle();
  Input input(f, f.at("cases")[0]); // Both CPU Providers feasible; default chooses a.
  NativePreSplitFirstPlacement strategy;
  const auto role = input.roles.front().role;
  BOOST_CHECK_EQUAL(strategy.proposeRoles(input.context, input.ackDigest,
    input.roles, input.offers, 200).providerByRole.at(role), "/provider/a");
  input.context.preferredProvidersByRole = {{role, "/provider/b"}};
  auto result = strategy.proposeRoles(input.context, input.ackDigest, input.roles, input.offers, 200);
  BOOST_CHECK_EQUAL(result.providerByRole.at(role), "/provider/b");
  BOOST_CHECK_NO_THROW(validateNativeRolePlacement(result, input.roles, input.offers, 200));
  input.context.preferredProvidersByRole[role] = "/not-admitted";
  BOOST_CHECK_EQUAL(strategy.proposeRoles(input.context, input.ackDigest,
    input.roles, input.offers, 200).providerByRole.at(role), "/provider/a");
  // A preferred name cannot make an unsupported backend feasible.
  input.context.preferredProvidersByRole[role] = "/provider/b";
  input.roles.front().backend = "unsupported";
  BOOST_CHECK_THROW(strategy.proposeRoles(input.context, input.ackDigest,
    input.roles, input.offers, 200), NativeNoFeasiblePlacement);
}

BOOST_AUTO_TEST_CASE(SharedPartialNegotiationRequiresSelectedSignedOffers)
{
  const auto f = oracle();
  auto sample = f.at("cases")[0];
  Input legacy(f, sample);
  const NativePreSplitFirstPlacement placement;
  const auto proposal = placement.proposeRoles(legacy.context, legacy.ackDigest,
    legacy.roles, legacy.offers, 200);
  BOOST_CHECK(!selectedProvidersSupportCapability(proposal, legacy.offers, NATIVE_SHARED_TP_PARTIAL_CAPABILITY_V1));

  for (auto& wire : sample.at("offers")) {
    auto offer = nativeParseJson(wire.get<std::string>());
    if (offer.at("provider") != "/provider/b") continue;
    offer["capabilities"] = {NATIVE_SHARED_TP_PARTIAL_CAPABILITY_V1};
    wire = resignOfferAcceptingRole(nativeCanonicalJson(offer), legacy.roles.front().role);
  }
  Input mixed(f, sample);
  auto first = placement.proposeRoles(mixed.context, mixed.ackDigest, mixed.roles, mixed.offers, 200);
  BOOST_CHECK(!selectedProvidersSupportCapability(first, mixed.offers, NATIVE_SHARED_TP_PARTIAL_CAPABILITY_V1));
  mixed.context.preferredProvidersByRole[mixed.roles.front().role] = "/provider/b";
  auto capable = placement.proposeRoles(mixed.context, mixed.ackDigest, mixed.roles, mixed.offers, 200);
  BOOST_CHECK(selectedProvidersSupportCapability(capable, mixed.offers, NATIVE_SHARED_TP_PARTIAL_CAPABILITY_V1));
  BOOST_CHECK(!selectedProvidersSupportCapability(capable, mixed.offers,
    NATIVE_RECEIVING_STAGE_SUM_CAPABILITY_V1));
  capable.offerDigestByProvider.at("/provider/b") = nativePlanningDigest("wrong-ack");
  BOOST_CHECK(!selectedProvidersSupportCapability(capable, mixed.offers, NATIVE_SHARED_TP_PARTIAL_CAPABILITY_V1));
}

BOOST_AUTO_TEST_CASE(ExplicitShardPlacementRequiresAnAdmittedCapability)
{
  const auto f = oracle();
  auto sample = f.at("cases")[0];
  Input baseline(f, sample);
  auto& role = baseline.roles.front();
  baseline.context.requiredExecutionCapabilities = {NATIVE_TENSOR_SHARD_CAPABILITY_V1};
  const NativePreSplitFirstPlacement placement;
  BOOST_CHECK_THROW(placement.proposeRoles(baseline.context, baseline.ackDigest,
    baseline.roles, baseline.offers, 200), NativeNoFeasiblePlacement);
  for (auto& wire : sample.at("offers")) {
    auto offer = nativeParseJson(wire.get<std::string>());
    if (offer.at("provider") != "/provider/b") continue;
    offer["capabilities"] = {NATIVE_TENSOR_SHARD_CAPABILITY_V1};
    wire = resignOfferAcceptingRole(nativeCanonicalJson(offer), role.role);
  }
  Input mixed(f, sample);
  mixed.context.requiredExecutionCapabilities = baseline.context.requiredExecutionCapabilities;
  mixed.context.preferredProvidersByRole[role.role] = "/provider/a";
  BOOST_CHECK_EQUAL(placement.proposeRoles(mixed.context, mixed.ackDigest,
    mixed.roles, mixed.offers, 200).providerByRole.at(role.role), "/provider/b");
}

BOOST_AUTO_TEST_CASE(ConversationAffinityPrecedesSpreadingAndPreservesDeviceExclusion)
{
  const auto f = oracle();
  Input input(f, f.at("cases")[11]); // rank_cover: two devices per Provider.
  for (const auto& role : input.roles)
    input.context.preferredProvidersByRole[role.role + "#" + std::to_string(role.rank)] = "/provider/a";
  const auto result = NativePreSplitFirstPlacement().proposeRoles(
    input.context, input.ackDigest, input.roles, input.offers, 200);
  BOOST_REQUIRE_EQUAL(result.providerByRole.size(), 2);
  for (const auto& item : result.providerByRole) BOOST_CHECK_EQUAL(item.second, "/provider/a");
  BOOST_CHECK(result.roles[0].deviceSet != result.roles[1].deviceSet);
  BOOST_CHECK_NO_THROW(validateNativeRolePlacement(result, input.roles, input.offers, 200));
}

BOOST_AUTO_TEST_CASE(V3PlacementCoLocatesRanksOnDistinctDevicesWhenTopologyIsSmall)
{
  const auto f = oracle();
  Input input(f, f.at("cases")[11]); // rank_cover: two ranks, two GPU devices per offer
  input.offers.erase(input.offers.begin() + 1, input.offers.end());
  const auto now = std::uint64_t{200};
  const auto proposal = NativePreSplitFirstPlacement().proposeRoles(
    input.context, input.ackDigest, input.roles, input.offers, now);
  BOOST_REQUIRE_EQUAL(proposal.roles.size(), 2);
  BOOST_CHECK_EQUAL(proposal.providerByRole.at(proposal.roles[0].selectedRole),
                    input.offers.front().observation().provider);
  BOOST_CHECK_EQUAL(proposal.providerByRole.at(proposal.roles[1].selectedRole),
                    input.offers.front().observation().provider);
  BOOST_REQUIRE_EQUAL(proposal.roles[0].deviceSet.size(), 1);
  BOOST_REQUIRE_EQUAL(proposal.roles[1].deviceSet.size(), 1);
  BOOST_CHECK_NE(proposal.roles[0].deviceSet.front(), proposal.roles[1].deviceSet.front());
  BOOST_CHECK_NO_THROW(validateNativeRolePlacement(
    proposal, input.roles, input.offers, now));
}

BOOST_AUTO_TEST_CASE(RejectForeignSnapshotAndIncompleteRankCover)
{
  const auto f = oracle();
  Input input(f, f.at("cases")[0]);
  NativePreSplitFirstPlacement strategy;
  auto bad = input.context; bad.modelDigest = "sha256:" + std::string(64, '1');
  BOOST_CHECK_THROW(strategy.proposeRoles(bad, input.ackDigest, input.roles, input.offers, 200), std::invalid_argument);
  const auto manifest = input.roles[0].modelManifestDigest;
  input.roles[0].modelManifestDigest = "invalid";
  BOOST_CHECK_THROW(strategy.proposeRoles(input.context, input.ackDigest, input.roles, input.offers, 200), std::invalid_argument);
  input.roles[0].modelManifestDigest = manifest;
  input.roles[0].rank = 1;
  BOOST_CHECK_THROW(strategy.proposeRoles(input.context, input.ackDigest, input.roles, input.offers, 200), std::invalid_argument);
  input.roles[0].rank = 0;
  input.roles.push_back(input.roles[0]);
  BOOST_CHECK_THROW(strategy.proposeRoles(input.context, input.ackDigest, input.roles, input.offers, 200), std::invalid_argument);
  input.roles.pop_back();
  input.offers.push_back(input.offers[0]);
  BOOST_CHECK_THROW(strategy.proposeRoles(input.context, input.ackDigest, input.roles, input.offers, 200), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(Spec194ChirpOnlyReportsConservativeBoundWhenGapsDoNotExpand)
{
  const std::array<double, 3> sendGaps{8.0, 4.0, 2.0};
  const std::array<std::uint64_t, 4> wireBytes{4096, 4096, 4096, 4096};
  const auto clear = estimateNativeChirpBandwidthV4(
    sendGaps, sendGaps, wireBytes, true, true);
  BOOST_CHECK_EQUAL(clear.status, "LOWER_BOUND_ONLY");
  BOOST_CHECK_EQUAL(clear.reason, "NO_OBSERVED_GAP_EXPANSION");
  BOOST_REQUIRE(clear.lowerMbps);
  BOOST_CHECK_CLOSE(*clear.lowerMbps, 16.384, 1e-9);
  BOOST_CHECK(!clear.upperMbps);

  const auto expanded = estimateNativeChirpBandwidthV4(
    sendGaps, std::array<double, 3>{8.0, 5.2, 2.0}, wireBytes, true, true);
  BOOST_CHECK_EQUAL(expanded.status, "UNKNOWN");
  BOOST_CHECK_EQUAL(expanded.reason, "PROVIDER_DELAY_AMBIGUOUS");
  BOOST_CHECK(!expanded.lowerMbps);
  BOOST_CHECK(!expanded.upperMbps);

  const auto invalid = estimateNativeChirpBandwidthV4(
    sendGaps, sendGaps, wireBytes, true, false);
  BOOST_CHECK_EQUAL(invalid.reason, "INCOMPLETE_OR_INVALID_SIGNATURE");
  BOOST_CHECK(!invalid.lowerMbps);
}

BOOST_AUTO_TEST_CASE(Spec194V4FallbackKeepsACompleteValidatedBaselineAssignment)
{
  const auto f = oracle();
  Input input(f, f.at("cases")[0]);
  const NativeObservationAwarePlacementV4 strategy;
  const auto proposal = strategy.proposeRoles(
    input.context, input.ackDigest, input.roles, input.offers, 200);
  BOOST_CHECK_EQUAL(proposal.strategy.name, "native-observation-aware-v4");
  BOOST_REQUIRE(proposal.placementDecisionV4);
  BOOST_CHECK_EQUAL(proposal.placementDecisionV4->at("status").get<std::string>(),
                    "BASELINE_FALLBACK");
  BOOST_CHECK_EQUAL(proposal.placementDecisionV4->at("fallback_reason").get<std::string>(),
                    "SNAPSHOT_UNAVAILABLE");
  BOOST_CHECK(proposal.placementDecisionV4->at("snapshot_digest").is_null());
  BOOST_REQUIRE_EQUAL(proposal.roles.size(), input.roles.size());
  BOOST_CHECK_NO_THROW(validateNativeRolePlacement(
    proposal, input.roles, input.offers, 200));

  auto tampered = proposal;
  tampered.placementDecisionV4->at("selected_assignments")[0]["provider"] = "/provider/foreign";
  BOOST_CHECK_THROW(validateNativeRolePlacement(
    tampered, input.roles, input.offers, 200), std::invalid_argument);
  BOOST_CHECK_EQUAL(strategy.identity().configurationDigest,
                    NativeObservationAwarePlacementV4().identity().configurationDigest);
  BOOST_CHECK_NE(strategy.identity().configurationDigest,
                 NativeObservationAwarePlacementV4(16, 2048).identity().configurationDigest);
}

BOOST_AUTO_TEST_CASE(Spec194V4FallbackUsesFreshAuthenticatedNonNetworkOfferFacts)
{
  const auto f = oracle();
  Input input(f, f.at("cases")[0]);
  const NativeObservationAwarePlacementV4 strategy;
  const auto proposalFor = [&](NativeJson snapshot) {
    input.context.placementObservationSnapshot = std::move(snapshot);
    input.context.placementObservationSnapshotDigest = nativePlanningDigest(
      nativeCanonicalJson(input.context.placementObservationSnapshot));
    return strategy.proposeRoles(
      input.context, input.ackDigest, input.roles, input.offers, 200);
  };
  const auto forceBaseline = [&](NativeJson& snapshot) {
    snapshot["prepared_role_graph"] = NativeJson::array();
  };
  const auto setKnownEmpty = [&](NativeJson& snapshot) {
    for (auto& offer : snapshot["provider_offers"]) {
      offer["values"]["residency_state"] = "KNOWN_EMPTY";
      offer["values"]["residency"] = NativeJson::array();
    }
  };
  const auto setQueueDepth = [](NativeJson& offer, std::uint64_t depth) {
    auto& values = offer["values"];
    values["capacity_state"] = "OBSERVED";
    values["capacity"]["ready_queue_depth"] = depth;
    values["capacity"]["ready_queue_capacity"] = depth;
    values["queue_depth"] = depth;
  };

  auto residencySnapshot = makeV4PlacementSnapshot(
    input, input.roles, NativeJson(nullptr), false);
  forceBaseline(residencySnapshot);
  residencySnapshot["provider_offers"][0]["values"]["residency_state"] = "KNOWN_EMPTY";
  residencySnapshot["provider_offers"][0]["values"]["residency"] = NativeJson::array();
  const auto residencyProposal = proposalFor(residencySnapshot);
  BOOST_REQUIRE(residencyProposal.placementDecisionV4);
  BOOST_CHECK_EQUAL(residencyProposal.placementDecisionV4->at("fallback_reason").get<std::string>(),
                    "PREPARED_ROLE_GRAPH_MISSING");
  BOOST_CHECK_EQUAL(residencyProposal.providerByRole.begin()->second, "/provider/b");
  BOOST_CHECK_NO_THROW(validateNativeRolePlacement(
    residencyProposal, input.roles, input.offers, 200));

  auto knownMissSnapshot = makeV4PlacementSnapshot(
    input, input.roles, NativeJson(nullptr), false);
  forceBaseline(knownMissSnapshot);
  for (auto& offer : knownMissSnapshot["provider_offers"]) {
    const bool preferred = offer.at("provider") == "/provider/b";
    for (auto& row : offer["values"]["residency"]) {
      row["state"] = "KNOWN_MISS";
      row["runtime_generation"] = nullptr;
      row["estimated_assembly_ms"] = preferred ? 1.0 : 50.0;
      row["estimated_load_ms"] = preferred ? 1.0 : 50.0;
    }
  }
  const auto knownMissProposal = proposalFor(knownMissSnapshot);
  BOOST_CHECK_EQUAL(knownMissProposal.providerByRole.begin()->second, "/provider/b");

  auto queueSnapshot = makeV4PlacementSnapshot(
    input, input.roles, NativeJson(nullptr), false);
  forceBaseline(queueSnapshot);
  setKnownEmpty(queueSnapshot);
  setQueueDepth(queueSnapshot["provider_offers"][0], 20);
  setQueueDepth(queueSnapshot["provider_offers"][1], 0);
  const auto queueProposal = proposalFor(queueSnapshot);
  BOOST_CHECK_EQUAL(queueProposal.providerByRole.begin()->second, "/provider/b");

  auto waitSnapshot = makeV4PlacementSnapshot(
    input, input.roles, NativeJson(nullptr), false);
  forceBaseline(waitSnapshot);
  setKnownEmpty(waitSnapshot);
  for (auto& offer : waitSnapshot["provider_offers"]) {
    offer["values"]["capacity_state"] = "UNKNOWN";
    offer["values"]["capacity"] = nullptr;
    offer["values"]["queue_depth"] = nullptr;
    offer["values"]["estimated_wait_ms"] =
      offer.at("provider") == "/provider/a" ? 20.0 : 1.0;
  }
  const auto waitProposal = proposalFor(waitSnapshot);
  BOOST_CHECK_EQUAL(waitProposal.providerByRole.begin()->second, "/provider/b");

  auto unknownResidencySnapshot = makeV4PlacementSnapshot(
    input, input.roles, NativeJson(nullptr), false);
  forceBaseline(unknownResidencySnapshot);
  for (auto& offer : unknownResidencySnapshot["provider_offers"]) {
    if (offer.at("provider") == "/provider/a") {
      offer["values"]["residency_state"] = "UNKNOWN";
      offer["values"]["residency"] = nullptr;
      continue;
    }
    for (auto& row : offer["values"]["residency"]) {
      row["state"] = "KNOWN_MISS";
      row["runtime_generation"] = nullptr;
      row["estimated_assembly_ms"] = 50.0;
      row["estimated_load_ms"] = 50.0;
    }
  }
  const auto unknownResidencyProposal = proposalFor(unknownResidencySnapshot);
  BOOST_CHECK_EQUAL(unknownResidencyProposal.providerByRole.begin()->second, "/provider/b");

  auto unknownQueueSnapshot = makeV4PlacementSnapshot(
    input, input.roles, NativeJson(nullptr), false);
  forceBaseline(unknownQueueSnapshot);
  setKnownEmpty(unknownQueueSnapshot);
  unknownQueueSnapshot["provider_offers"][0]["values"]["capacity_state"] = "UNKNOWN";
  unknownQueueSnapshot["provider_offers"][0]["values"]["capacity"] = nullptr;
  unknownQueueSnapshot["provider_offers"][0]["values"]["queue_depth"] = nullptr;
  setQueueDepth(unknownQueueSnapshot["provider_offers"][1], 5);
  const auto unknownQueueProposal = proposalFor(unknownQueueSnapshot);
  BOOST_CHECK_EQUAL(unknownQueueProposal.providerByRole.begin()->second, "/provider/b");

  auto unknownWaitSnapshot = makeV4PlacementSnapshot(
    input, input.roles, NativeJson(nullptr), false);
  forceBaseline(unknownWaitSnapshot);
  setKnownEmpty(unknownWaitSnapshot);
  for (auto& offer : unknownWaitSnapshot["provider_offers"]) {
    offer["values"]["capacity_state"] = "UNKNOWN";
    offer["values"]["capacity"] = nullptr;
    offer["values"]["queue_depth"] = nullptr;
    offer["values"]["estimated_wait_ms"] = nullptr;
    if (offer.at("provider") == "/provider/b")
      offer["values"]["estimated_wait_ms"] = 5.0;
  }
  const auto unknownWaitProposal = proposalFor(unknownWaitSnapshot);
  BOOST_CHECK_EQUAL(unknownWaitProposal.providerByRole.begin()->second, "/provider/b");

  auto allUnknownSnapshot = makeV4PlacementSnapshot(
    input, input.roles, NativeJson(nullptr), false);
  forceBaseline(allUnknownSnapshot);
  for (auto& offer : allUnknownSnapshot["provider_offers"]) {
    offer["values"]["residency_state"] = "UNKNOWN";
    offer["values"]["residency"] = nullptr;
    offer["values"]["capacity_state"] = "UNKNOWN";
    offer["values"]["capacity"] = nullptr;
    offer["values"]["queue_depth"] = nullptr;
    offer["values"]["estimated_wait_ms"] = nullptr;
  }
  const auto unknownProposal = proposalFor(allUnknownSnapshot);
  BOOST_CHECK_EQUAL(unknownProposal.providerByRole.begin()->second, "/provider/a");

  auto unauthenticatedSnapshot = makeV4PlacementSnapshot(
    input, input.roles, NativeJson(nullptr), false);
  forceBaseline(unauthenticatedSnapshot);
  unauthenticatedSnapshot["provider_offers"][0]["values"]["residency_state"] = "KNOWN_EMPTY";
  unauthenticatedSnapshot["provider_offers"][0]["values"]["residency"] = NativeJson::array();
  unauthenticatedSnapshot["provider_offers"][1]["signer_identity"] = "/provider/attacker";
  const auto unauthenticatedProposal = proposalFor(unauthenticatedSnapshot);
  BOOST_CHECK_EQUAL(unauthenticatedProposal.providerByRole.begin()->second, "/provider/a");
}

BOOST_AUTO_TEST_CASE(Spec194V4RanksCompleteAssignmentsByObservedControlPath)
{
  const auto f = oracle();
  Input input(f, f.at("cases")[0]);
  auto context = input.context;
  context.requesterIdentity = "/requester";
  NativeJson providerOffers = NativeJson::array();
  NativeJson requesterSamples = NativeJson::array();
  for (const auto& admitted : input.offers) {
    const auto& offer = admitted.observation();
    const auto& role = input.roles.front();
    auto backend = role.backend;
    const auto& suffix = offer.devices.empty() ? "-cpu" : "-cuda";
    if (std::find(offer.backends.begin(), offer.backends.end(), backend + suffix) !=
        offer.backends.end())
      backend += suffix;
    constexpr double waitMs = 0.0;
    providerOffers.push_back(NativeJson{
      {"provider", offer.provider}, {"boot_epoch", offer.bootEpoch},
      {"captured_at_ms", std::uint64_t{190}},
      {"expires_at_ms", context.deadlineMs},
      {"offer_digest", offer.offerDigest}, {"signer_identity", offer.provider},
      {"signer_key_locator", offer.provider + "/KEY/fixture/issuer/v=1"},
      {"ack_wire_digest", "sha256:" + std::string(64, '1')},
      {"values", NativeJson{
        {"queue_depth", std::uint64_t{0}}, {"estimated_wait_ms", waitMs},
        {"residency_state", "OBSERVED"},
        {"residency", NativeJson::array({NativeJson{
          {"artifact_digest", role.artifactDigest}, {"role", role.role},
          {"rank", role.rank}, {"model_manifest_digest", role.modelManifestDigest},
          {"graph_digest", role.graphDigest}, {"backend", backend},
          {"device_set", role.deviceSet}, {"protection_epoch", role.protectionEpoch},
          {"state", "EXACT_LOADED"}, {"process_epoch", offer.bootEpoch},
          {"captured_at_ms", std::uint64_t{190}},
          {"expires_at_ms", context.deadlineMs},
          {"runtime_generation", "fixture-runtime"},
          {"missing_verified_bytes", std::uint64_t{0}},
          {"estimated_assembly_ms", nullptr}, {"estimated_load_ms", nullptr}}})}}}});
    const auto rttMs = offer.provider == "/provider/a" ? 10.0 : 3.0;
    requesterSamples.push_back(NativeJson{
      {"provider", offer.provider},
      {"sample", NativeJson{{"provider", offer.provider}, {"service", offer.service},
        {"kind", "ACK_RTT"}, {"rtt_ms", rttMs}, {"observed_at_ms", std::uint64_t{190}},
        {"peer_boot_epoch", offer.bootEpoch}}}});
  }
  NativeJson preparedRoles = NativeJson::array();
  for (const auto& role : input.roles)
    preparedRoles.push_back(nativeAssemblyJson(role));
  context.placementObservationSnapshot = NativeJson{
    {"schema", "ndnsf-placement-observation-snapshot-v4"},
    {"request_id", context.requestId}, {"attempt", context.attempt},
    {"requester_identity", context.requesterIdentity}, {"service", context.serviceName},
    {"model_digest", context.modelDigest}, {"graph_digest", context.graphDigest},
    {"ack_closed_digest", input.ackDigest}, {"provider_roster", {"/provider/a", "/provider/b"}},
    {"prepared_role_graph", NativeJson::array({NativeJson{
      {"candidate_digest", input.split.candidateDigest},
      {"graph_digest", input.split.graphDigest}, {"node_roles", input.split.nodeRoles},
      {"stage_order", input.split.executionPlan.roles}, {"roles", preparedRoles},
      {"dependencies", NativeJson::array()}}})},
    {"provider_offers", providerOffers}, {"requester_provider_samples", requesterSamples},
    {"eligible_link_observations", NativeJson::array()},
    {"captured_at_ms", std::uint64_t{190}}, {"expires_at_ms", context.deadlineMs}};
  context.placementObservationSnapshotDigest = nativePlanningDigest(
    nativeCanonicalJson(context.placementObservationSnapshot));

  const auto proposal = NativeObservationAwarePlacementV4().proposeRoles(
    context, input.ackDigest, input.roles, input.offers, 200);
  BOOST_REQUIRE(proposal.placementDecisionV4);
  BOOST_CHECK_EQUAL(proposal.placementDecisionV4->at("status").get<std::string>(), "SCORED");
  BOOST_CHECK_EQUAL(proposal.providerByRole.begin()->second, "/provider/b");
  BOOST_CHECK_EQUAL(proposal.placementDecisionV4->at("control_path_ms").get<double>(), 3.0);
  BOOST_CHECK_EQUAL(proposal.placementDecisionV4->at("data_flow_critical_path_ms").get<double>(), 0.0);
  BOOST_CHECK_EQUAL(proposal.placementDecisionV4->at("score_ms").get<double>(), 3.0);
  BOOST_CHECK_NO_THROW(validateNativeRolePlacement(proposal, input.roles, input.offers, 200));
  const auto completeCost = nativeCandidateCostFromDecision(*proposal.placementDecisionV4);
  BOOST_REQUIRE(completeCost.complete && completeCost.scoreMs);
  BOOST_CHECK_EQUAL(*completeCost.scoreMs, 3.0);

  auto twoCandidates = context;
  auto& graphs = twoCandidates.placementObservationSnapshot["prepared_role_graph"];
  auto otherGraph = graphs.front();
  const auto otherDigest = nativePlanningDigest("second-layout-with-the-same-role-contracts");
  otherGraph["candidate_digest"] = otherDigest;
  otherGraph["stage_order"] = NativeJson::array({"invalid-stage"});
  graphs.insert(graphs.begin(), otherGraph);
  twoCandidates.placementObservationSnapshotDigest = nativePlanningDigest(
    nativeCanonicalJson(twoCandidates.placementObservationSnapshot));
  twoCandidates.placementCandidateDigest = input.split.candidateDigest;
  const auto exactGraph = NativeObservationAwarePlacementV4().proposeRoles(
    twoCandidates, input.ackDigest, input.roles, input.offers, 200);
  BOOST_REQUIRE(exactGraph.placementDecisionV4);
  BOOST_CHECK_EQUAL(exactGraph.placementDecisionV4->at("status"), "SCORED");
  BOOST_CHECK_EQUAL(exactGraph.placementDecisionV4->at("candidate_digest"),
                    input.split.candidateDigest);
  BOOST_CHECK_NO_THROW(validateNativeRolePlacement(exactGraph, input.roles, input.offers, 200));
  auto tampered = exactGraph;
  (*tampered.placementDecisionV4)["candidate_digest"] = otherDigest;
  BOOST_CHECK_THROW(validateNativeRolePlacement(tampered, input.roles, input.offers, 200),
                    std::invalid_argument);
  twoCandidates.placementCandidateDigest = otherDigest;
  const auto invalidGraph = NativeObservationAwarePlacementV4().proposeRoles(
    twoCandidates, input.ackDigest, input.roles, input.offers, 200);
  BOOST_REQUIRE(invalidGraph.placementDecisionV4);
  BOOST_CHECK_EQUAL(invalidGraph.placementDecisionV4->at("status"), "BASELINE_FALLBACK");
  twoCandidates.placementCandidateDigest.clear();
  const auto ambiguous = NativeObservationAwarePlacementV4().proposeRoles(
    twoCandidates, input.ackDigest, input.roles, input.offers, 200);
  BOOST_REQUIRE(ambiguous.placementDecisionV4);
  BOOST_CHECK_EQUAL(ambiguous.placementDecisionV4->at("fallback_reason"),
                    "PREPARED_ROLE_GRAPH_AMBIGUOUS");

  Input sealInput(f, f.at("seal_cases")[0]);
  auto fallbackContext = sealInput.context;
  fallbackContext.requesterIdentity = "/requester";
  const auto fallbackProposal = NativeObservationAwarePlacementV4().proposeRoles(
    fallbackContext, sealInput.ackDigest, sealInput.roles, sealInput.offers, 200);
  BOOST_REQUIRE(fallbackProposal.placementDecisionV4);
  BOOST_CHECK_EQUAL(fallbackProposal.placementDecisionV4->at("status").get<std::string>(),
                    "BASELINE_FALLBACK");
  const auto sealedWithDecision = sealV4Proposal(sealInput, fallbackProposal);
  auto withoutDecision = fallbackProposal;
  withoutDecision.placementDecisionV4.reset();
  const auto sealedWithoutDecision = sealV4Proposal(sealInput, withoutDecision);
  BOOST_CHECK_NE(sealedWithDecision.coreDigest, sealedWithoutDecision.coreDigest);

  const auto repeated = NativeObservationAwarePlacementV4().proposeRoles(
    context, input.ackDigest, input.roles, input.offers, 200);
  BOOST_CHECK_EQUAL(nativeCanonicalJson(*proposal.placementDecisionV4),
                    nativeCanonicalJson(*repeated.placementDecisionV4));

  auto tiedContext = context;
  for (auto& peerSample : tiedContext.placementObservationSnapshot["requester_provider_samples"])
    peerSample["sample"]["rtt_ms"] = 5.0;
  tiedContext.placementObservationSnapshotDigest = nativePlanningDigest(
    nativeCanonicalJson(tiedContext.placementObservationSnapshot));
  const auto tied = NativeObservationAwarePlacementV4().proposeRoles(
    tiedContext, input.ackDigest, input.roles, input.offers, 200);
  BOOST_REQUIRE(tied.placementDecisionV4);
  BOOST_CHECK_EQUAL(tied.placementDecisionV4->at("score_ms").get<double>(), 5.0);
  BOOST_CHECK_EQUAL(tied.providerByRole.begin()->second, "/provider/a");

  const auto bounded = NativeObservationAwarePlacementV4(32, 2).proposeRoles(
    context, input.ackDigest, input.roles, input.offers, 200);
  BOOST_REQUIRE(bounded.placementDecisionV4);
  BOOST_CHECK_EQUAL(bounded.placementDecisionV4->at("status").get<std::string>(),
                    "BASELINE_FALLBACK");
  BOOST_CHECK_EQUAL(bounded.placementDecisionV4->at("fallback_reason").get<std::string>(),
                    "MAX_ASSIGNMENT_STATES");
  BOOST_CHECK_EQUAL(bounded.roles.size(), input.roles.size());
  BOOST_CHECK_NO_THROW(validateNativeRolePlacement(bounded, input.roles, input.offers, 200));

  const ExtensionControl boundedSearch{
    std::chrono::steady_clock::now() + std::chrono::seconds(2), {}, false};
  BOOST_CHECK_EXCEPTION(NativeObservationAwarePlacementV4(32, 2).proposeRoles(
    context, input.ackDigest, input.roles, input.offers, 200, boundedSearch),
    NativeNoFeasiblePlacement, [] (const auto& error) {
      return std::string(error.what()) == "MAX_ASSIGNMENT_STATES";
    });
  const ExtensionControl exhaustedPolicy{
    std::chrono::steady_clock::now() - std::chrono::milliseconds(1), [] { return false; }};
  const auto timedOut = NativeObservationAwarePlacementV4().proposeRoles(
    context, input.ackDigest, input.roles, input.offers, 200, exhaustedPolicy);
  BOOST_REQUIRE(timedOut.placementDecisionV4);
  BOOST_CHECK_EQUAL(timedOut.placementDecisionV4->at("status").get<std::string>(),
                    "BASELINE_FALLBACK");
  BOOST_CHECK_EQUAL(timedOut.placementDecisionV4->at("fallback_reason").get<std::string>(),
                    "POLICY_BUDGET_EXHAUSTED");
  auto strictDeadline = exhaustedPolicy;
  strictDeadline.allowPlacementBudgetFallback = false;
  BOOST_CHECK_EXCEPTION(NativeObservationAwarePlacementV4().proposeRoles(
    context, input.ackDigest, input.roles, input.offers, 200, strictDeadline),
    NativeNoFeasiblePlacement, [] (const auto& error) {
      return std::string(error.what()) == "POLICY_BUDGET_EXHAUSTED";
    });
  BOOST_CHECK_EQUAL(timedOut.roles.size(), input.roles.size());

  auto requestDeadlineContext = context;
  requestDeadlineContext.deadlineMs = 201;
  requestDeadlineContext.placementObservationSnapshot["expires_at_ms"] = 201;
  requestDeadlineContext.placementObservationSnapshotDigest = nativePlanningDigest(
    nativeCanonicalJson(requestDeadlineContext.placementObservationSnapshot));
  const ExtensionControl requestDeadline{
    std::chrono::steady_clock::now() + std::chrono::milliseconds(1), [] {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      return false;
    }};
  BOOST_CHECK_EXCEPTION(
    NativeObservationAwarePlacementV4().proposeRoles(
      requestDeadlineContext, input.ackDigest, input.roles, input.offers, 200,
      requestDeadline),
    std::runtime_error,
    [] (const std::runtime_error& error) {
      return std::string(error.what()) == "native placement request deadline exceeded";
    });
}

BOOST_AUTO_TEST_CASE(Spec194V4PricesDirectedTransferAndKeepsUnknownInputsUnavailable)
{
  const auto f = oracle();
  Input input(f, f.at("cases")[11]);
  const NativeObservationAwarePlacementV4 strategy;
  const auto estimatedBytes = NativeJson(std::uint64_t{1'000'000});
  const auto baseSnapshot = makeV4PlacementSnapshot(
    input, input.roles, estimatedBytes, true);
  const auto decide = [&] (NativeJson snapshot) {
    input.context.placementObservationSnapshot = std::move(snapshot);
    input.context.placementObservationSnapshotDigest = nativePlanningDigest(
      nativeCanonicalJson(input.context.placementObservationSnapshot));
    return strategy.proposeRoles(input.context, input.ackDigest, input.roles,
                                 input.offers, 200);
  };

  const auto scored = decide(baseSnapshot);
  BOOST_REQUIRE(scored.placementDecisionV4);
  BOOST_CHECK_EQUAL(scored.placementDecisionV4->at("status").get<std::string>(), "SCORED");
  const auto producerKey = input.roles.front().role + "#" +
    std::to_string(input.roles.front().rank);
  const auto consumerKey = input.roles.back().role + "#"+
    std::to_string(input.roles.back().rank);
  BOOST_CHECK_EQUAL(scored.providerByRole.at(producerKey), "/provider/a");
  BOOST_CHECK_EQUAL(scored.providerByRole.at(consumerKey), "/provider/b");
  BOOST_CHECK_EQUAL(scored.placementDecisionV4->at("control_path_ms").get<double>(), 10.0);
  BOOST_CHECK_EQUAL(scored.placementDecisionV4->at("data_flow_critical_path_ms").get<double>(), 1000.0);
  BOOST_CHECK_EQUAL(scored.placementDecisionV4->at("score_ms").get<double>(), 1010.0);
  BOOST_REQUIRE_EQUAL(scored.placementDecisionV4->at("edge_costs").size(), 1U);
  BOOST_CHECK_EQUAL(scored.placementDecisionV4->at("edge_costs")[0]
    .at("rate_method").get<std::string>(), "ACTIVE_PROBE_GOODPUT");
  BOOST_CHECK_EQUAL(scored.placementDecisionV4->at("edge_costs")[0]
    .at("transfer_ms").get<double>(), 1000.0);
  BOOST_CHECK_NO_THROW(validateNativeRolePlacement(
    scored, input.roles, input.offers, 200));

  auto stageEndpointSnapshot = baseSnapshot;
  stageEndpointSnapshot["prepared_role_graph"][0]["dependencies"][0]["producer_role"] =
    input.roles.front().role;
  stageEndpointSnapshot["prepared_role_graph"][0]["dependencies"][0]["consumer_role"] =
    input.roles.back().role;
  const auto sameStageEdge = decide(std::move(stageEndpointSnapshot));
  BOOST_REQUIRE(sameStageEdge.placementDecisionV4);
  BOOST_CHECK_EQUAL(sameStageEdge.placementDecisionV4->at("status").get<std::string>(),
                    "BASELINE_FALLBACK");
  BOOST_CHECK_EQUAL(sameStageEdge.placementDecisionV4->at("fallback_reason").get<std::string>(),
                    "ROLE_DAG_NOT_TOPOLOGICAL");

  auto reversedRankEdgeSnapshot = baseSnapshot;
  reversedRankEdgeSnapshot["prepared_role_graph"][0]["dependencies"][0]["producer_role"] =
    consumerKey;
  reversedRankEdgeSnapshot["prepared_role_graph"][0]["dependencies"][0]["consumer_role"] =
    producerKey;
  const auto reversedRankEdge = decide(std::move(reversedRankEdgeSnapshot));
  BOOST_REQUIRE(reversedRankEdge.placementDecisionV4);
  BOOST_CHECK_EQUAL(reversedRankEdge.placementDecisionV4->at("status").get<std::string>(),
                    "BASELINE_FALLBACK");
  BOOST_CHECK_EQUAL(reversedRankEdge.placementDecisionV4->at("fallback_reason").get<std::string>(),
                    "ROLE_DAG_NOT_TOPOLOGICAL");

  auto activeProbeSnapshot = baseSnapshot;
  auto& activeRow = activeProbeSnapshot["eligible_link_observations"][0]["row"];
  activeRow["kind"] = "ACTIVE_PROBE_GOODPUT";
  activeRow["payload_bytes"] = std::uint64_t{8192};
  activeRow["elapsed_ms"] = 8.192;
  activeRow["probe_complete"] = true;
  activeRow["probe_segments_sent"] = std::uint64_t{16};
  activeRow["probe_profile_digest"] = ndn_service_framework::NETWORK_PROBE_TRAIN_PROFILE_DIGEST;
  activeRow["probe_signature_valid"] = true;
  activeRow["probe_interest_gaps_ms"] = NativeJson(std::vector<double>(15, 0.01));
  activeRow["probe_data_arrival_gaps_ms"] = NativeJson(std::vector<double>(15, 4.096));
  activeRow["probe_data_wire_bytes"] = NativeJson::array(
    {std::uint64_t{4096}, std::uint64_t{4096}, std::uint64_t{4096}, std::uint64_t{4096}});
  const auto activeScored = decide(std::move(activeProbeSnapshot));
  BOOST_REQUIRE(activeScored.placementDecisionV4);
  BOOST_CHECK_EQUAL(activeScored.placementDecisionV4->at("status").get<std::string>(), "SCORED");
  BOOST_CHECK_EQUAL(activeScored.placementDecisionV4->at("edge_costs")[0]
    .at("rate_method").get<std::string>(), "ACTIVE_PROBE_GOODPUT");
  BOOST_CHECK_EQUAL(activeScored.placementDecisionV4->at("score_ms").get<double>(), 1010.0);

  auto invalidSignatureSnapshot = baseSnapshot;
  auto& invalidSignatureRow =
    invalidSignatureSnapshot["eligible_link_observations"][0]["row"];
  invalidSignatureRow["kind"] = "ACTIVE_PROBE_GOODPUT";
  invalidSignatureRow["payload_bytes"] = std::uint64_t{8192};
  invalidSignatureRow["elapsed_ms"] = 8.192;
  invalidSignatureRow["probe_complete"] = true;
  invalidSignatureRow["probe_segments_sent"] = std::uint64_t{4};
  invalidSignatureRow["probe_profile_digest"] =
    nativePlanningDigest("fixture-v4-probe-profile");
  invalidSignatureRow["probe_signature_valid"] = false;
  invalidSignatureRow["probe_interest_gaps_ms"] = NativeJson(std::vector<double>(15, 0.01));
  invalidSignatureRow["probe_data_arrival_gaps_ms"] = NativeJson(std::vector<double>(15, 0.01));
  invalidSignatureRow["probe_data_wire_bytes"] = NativeJson::array(
    {std::uint64_t{4096}, std::uint64_t{4096}, std::uint64_t{4096}, std::uint64_t{4096}});
  const auto invalidSignatureScored = decide(std::move(invalidSignatureSnapshot));
  BOOST_REQUIRE(invalidSignatureScored.placementDecisionV4);
  BOOST_CHECK_EQUAL(invalidSignatureScored.placementDecisionV4->at("status")
                      .get<std::string>(), "BASELINE_FALLBACK");

  auto unknownBytesSnapshot = baseSnapshot;
  unknownBytesSnapshot["prepared_role_graph"][0]["dependencies"][0]["estimated_bytes"] = nullptr;
  unknownBytesSnapshot["prepared_role_graph"][0]["dependencies"][0]["estimated_bytes_source"] = nullptr;
  const auto unknownBytes = decide(std::move(unknownBytesSnapshot));
  BOOST_REQUIRE(unknownBytes.placementDecisionV4);
  BOOST_CHECK_EQUAL(unknownBytes.placementDecisionV4->at("status").get<std::string>(),
                    "BASELINE_FALLBACK");
  BOOST_CHECK_EQUAL(unknownBytes.placementDecisionV4->at("fallback_reason").get<std::string>(),
                    "TRANSFER_BYTES_UNKNOWN");
  BOOST_CHECK_EQUAL(unknownBytes.roles.size(), input.roles.size());
  BOOST_CHECK_NO_THROW(validateNativeRolePlacement(
    unknownBytes, input.roles, input.offers, 200));

  auto unknownRateSnapshot = baseSnapshot;
  unknownRateSnapshot["eligible_link_observations"] = NativeJson::array();
  const auto unknownRate = decide(std::move(unknownRateSnapshot));
  BOOST_REQUIRE(unknownRate.placementDecisionV4);
  BOOST_CHECK_EQUAL(unknownRate.placementDecisionV4->at("status").get<std::string>(),
                    "BASELINE_FALLBACK");
  BOOST_CHECK_EQUAL(unknownRate.placementDecisionV4->at("fallback_reason").get<std::string>(),
                    "TRANSFER_RATE_UNKNOWN");
  BOOST_CHECK_EQUAL(unknownRate.roles.size(), input.roles.size());
}

BOOST_AUTO_TEST_CASE(Spec196NetworkOnlyScoresColdCacheWithoutInventingPreparation)
{
  const auto f = oracle();
  Input input(f, f.at("cases")[11]);
  const NativeObservationAwarePlacementV4 network(32, 4096, "network-only");
  const NativeObservationAwarePlacementV4 combined;
  BOOST_CHECK_NE(network.identity().configurationDigest,
                 combined.identity().configurationDigest);
  BOOST_CHECK_THROW(NativeObservationAwarePlacementV4(32, 4096, "unknown"),
                    std::invalid_argument);
  auto snapshot = makeV4PlacementSnapshot(
    input, input.roles, NativeJson(std::uint64_t{1'000'000}), true);
  for (auto& offer : snapshot["provider_offers"]) {
    offer["values"]["residency_state"] = "KNOWN_EMPTY";
    offer["values"]["residency"] = NativeJson::array();
    offer["values"]["estimated_wait_ms"] = 1000.0;
  }
  const auto decide = [&](const NativeObservationAwarePlacementV4& policy,
                          const NativeJson& facts) {
    input.context.placementObservationSnapshot = facts;
    input.context.placementObservationSnapshotDigest = nativePlanningDigest(
      nativeCanonicalJson(facts));
    return policy.proposeRoles(input.context, input.ackDigest, input.roles,
                               input.offers, 200);
  };
  const auto scored = decide(network, snapshot);
  BOOST_REQUIRE(scored.placementDecisionV4);
  const auto& decision = *scored.placementDecisionV4;
  BOOST_CHECK_EQUAL(decision.at("status").get<std::string>(), "SCORED");
  BOOST_CHECK_EQUAL(decision.at("score_mode").get<std::string>(), "network-only");
  BOOST_CHECK(!decision.at("score_is_end_to_end_latency").get<bool>());
  BOOST_CHECK_EQUAL(decision.at("score_ms").get<double>(), 1010.0);
  BOOST_CHECK_EQUAL(decision.at("data_flow_critical_path_ms").get<double>(), 1000.0);
  for (const auto& assignment : decision.at("selected_assignments")) {
    BOOST_CHECK(assignment.at("preparation_ms").is_null());
    BOOST_CHECK_EQUAL(assignment.at("queue_wait_ms").get<double>(), 1000.0);
  }
  BOOST_CHECK_NO_THROW(validateNativeRolePlacement(
    scored, input.roles, input.offers, 200));
  auto capped = snapshot;
  for (auto& offer : capped["provider_offers"]) {
    const auto limit = offer.at("provider") == "/provider/a" ? 500'000U : 250'000U;
    offer["values"]["resources"]["limits"]["nic_bytes_per_second"] = limit;
  }
  const auto limited = decide(network, capped);
  BOOST_REQUIRE(limited.placementDecisionV4);
  BOOST_CHECK_EQUAL(limited.placementDecisionV4->at("status"), "SCORED");
  BOOST_CHECK_EQUAL(limited.placementDecisionV4->at("data_flow_critical_path_ms"), 4000.0);
  BOOST_REQUIRE_EQUAL(limited.placementDecisionV4->at("edge_costs").size(), 1U);
  const auto& limitedEdge = limited.placementDecisionV4->at("edge_costs").front();
  BOOST_CHECK_EQUAL(limitedEdge.at("goodput_mbps"), 8.0);
  BOOST_CHECK_EQUAL(limitedEdge.at("estimated_transfer_rate_mbps"), 2.0);

  const auto fallback = decide(combined, snapshot);
  BOOST_REQUIRE(fallback.placementDecisionV4);
  BOOST_CHECK_EQUAL(fallback.placementDecisionV4->at("fallback_reason")
                    .get<std::string>(), "PREPARATION_COST_UNKNOWN");

  auto known = makeV4PlacementSnapshot(
    input, input.roles, NativeJson(std::uint64_t{1'000'000}), true);
  for (auto& offer : known["provider_offers"]) {
    offer["values"]["estimated_wait_ms"] = 1000.0;
    for (auto& row : offer["values"]["residency"]) {
      row["state"] = "KNOWN_MISS";
      row["estimated_assembly_ms"] = 10.0;
      row["estimated_load_ms"] = 20.0;
    }
  }
  const auto knownNetwork = decide(network, known);
  const auto knownCombined = decide(combined, known);
  BOOST_REQUIRE(knownNetwork.placementDecisionV4);
  BOOST_REQUIRE(knownCombined.placementDecisionV4);
  BOOST_CHECK_EQUAL(knownNetwork.placementDecisionV4->at("score_ms").get<double>(), 1010.0);
  BOOST_CHECK_EQUAL(knownCombined.placementDecisionV4->at("score_ms").get<double>(), 3070.0);

  // An absent row the Provider cannot acquire must stay unpriced.
  auto notAcquirable = known;
  for (auto& offer : notAcquirable["provider_offers"]) {
    for (auto& row : offer["values"]["residency"]) {
      row["state"] = "ABSENT_ACQUIRABLE";
      row["acquirable"] = false;
      row["estimated_assembly_ms"] = 10.0;
      row["estimated_load_ms"] = 20.0;
    }
  }
  const auto notAcquirableDecision = decide(combined, notAcquirable);
  BOOST_REQUIRE(notAcquirableDecision.placementDecisionV4);
  BOOST_CHECK_EQUAL(notAcquirableDecision.placementDecisionV4->at("fallback_reason")
                    .get<std::string>(), "PREPARATION_COST_UNKNOWN");

  // An acquirable absent row missing an estimate must stay unpriced too.
  auto missingEstimate = known;
  for (auto& offer : missingEstimate["provider_offers"]) {
    for (auto& row : offer["values"]["residency"]) {
      row["state"] = "ABSENT_ACQUIRABLE";
      row["acquirable"] = true;
      row["estimated_assembly_ms"] = nullptr;
      row["estimated_load_ms"] = 20.0;
    }
  }
  const auto missingEstimateDecision = decide(combined, missingEstimate);
  BOOST_REQUIRE(missingEstimateDecision.placementDecisionV4);
  BOOST_CHECK_EQUAL(missingEstimateDecision.placementDecisionV4->at("fallback_reason")
                    .get<std::string>(), "PREPARATION_COST_UNKNOWN");

  // An acquirable absent row with both estimates prices like a known miss.
  auto acquirable = known;
  for (auto& offer : acquirable["provider_offers"]) {
    for (auto& row : offer["values"]["residency"]) {
      row["state"] = "ABSENT_ACQUIRABLE";
      row["acquirable"] = true;
      row["estimated_assembly_ms"] = 10.0;
      row["estimated_load_ms"] = 20.0;
    }
  }
  const auto acquirableDecision = decide(combined, acquirable);
  BOOST_REQUIRE(acquirableDecision.placementDecisionV4);
  BOOST_CHECK_EQUAL(acquirableDecision.placementDecisionV4->at("score_ms").get<double>(), 3070.0);

  input.context.placementProbeRoundCompleted = true;
  auto unavailable = capped;
  unavailable["eligible_link_observations"] = NativeJson::array();
  const auto missingRate = decide(network, unavailable);
  BOOST_REQUIRE(missingRate.placementDecisionV4);
  BOOST_CHECK_EQUAL(missingRate.placementDecisionV4->at("fallback_reason")
                    .get<std::string>(), "TRANSFER_RATE_UNKNOWN");
  unavailable = snapshot;
  unavailable["prepared_role_graph"][0]["dependencies"][0]["estimated_bytes"] = nullptr;
  const auto missingBytes = decide(network, unavailable);
  BOOST_REQUIRE(missingBytes.placementDecisionV4);
  BOOST_CHECK_EQUAL(missingBytes.placementDecisionV4->at("fallback_reason")
                    .get<std::string>(), "TRANSFER_BYTES_UNKNOWN");
}

BOOST_AUTO_TEST_CASE(ScoredV4PlacementAccountsForCoLocatedResourceCharges)
{
  const auto f = oracle();
  Input input(f, f.at("cases")[11]); // Two ranks, each Provider has two devices.
  for (auto& role : input.roles) {
    role.maxSourceBytes = 8192;
    role.maxAssembledBytes = 4096;
    input.context.preferredProvidersByRole[role.role + "#" + std::to_string(role.rank)] =
      "/provider/a";
  }
  const NativeObservationAwarePlacementV4 policy(32, 4096, "network-only");
  const auto makeSnapshot = [&] (std::uint64_t availableHost, std::uint64_t availableStaging,
                                 std::uint64_t cpuLimit = 2000) {
    auto snapshot = makeV4PlacementSnapshot(
      input, input.roles, NativeJson(std::uint64_t{1'000'000}), true);
    for (auto& offer : snapshot["provider_offers"]) {
      if (offer.at("provider") == "/provider/a") {
        offer["values"]["resources"] = NativeJson{
          {"host_total_memory_bytes", std::uint64_t{65536}},
          {"host_available_memory_bytes", availableHost},
          {"staging_available_bytes", availableStaging},
          {"limits", {{"cpu_millicores", cpuLimit}}}};
      }
    }
    return snapshot;
  };
  const auto choose = [&] (NativeJson facts) {
    input.context.placementObservationSnapshot = std::move(facts);
    input.context.placementObservationSnapshotDigest = nativePlanningDigest(
      nativeCanonicalJson(input.context.placementObservationSnapshot));
    return policy.proposeRoles(input.context, input.ackDigest, input.roles, input.offers, 200);
  };
  const auto first = input.roles.front().role + "#0";
  const auto second = input.roles.front().role + "#1";
  const auto enough = choose(makeSnapshot(24576, 8192));
  BOOST_REQUIRE(enough.placementDecisionV4);
  BOOST_CHECK_EQUAL(enough.placementDecisionV4->at("status").get<std::string>(), "SCORED");
  BOOST_CHECK_EQUAL(enough.providerByRole.at(first), "/provider/a");
  BOOST_CHECK_EQUAL(enough.providerByRole.at(second), "/provider/a");

  // A custom strategy may return the same complete mapping on a later turn.
  // The planner must independently apply the current, cumulative charges.
  BOOST_CHECK_NO_THROW(validateNativeRolePlacement(enough, input.roles, input.offers, 200));
  for (auto facts : {makeSnapshot(24575, 8192), makeSnapshot(24576, 8191),
                     makeSnapshot(24576, 8192, 1999)}) {
    const auto limited = choose(facts);
    auto pinned = enough;
    pinned.context = input.context;
    BOOST_CHECK_EXCEPTION(validateNativeRolePlacement(pinned, input.roles, input.offers, 200),
      std::invalid_argument, [] (const auto& error) {
        return std::string(error.what()) == "placement exceeds Provider host, staging or CPU capacity";
      });
    BOOST_REQUIRE(limited.placementDecisionV4);
    BOOST_CHECK_EQUAL(limited.placementDecisionV4->at("status").get<std::string>(), "SCORED");
    BOOST_CHECK_EQUAL(limited.providerByRole.at(first), "/provider/a");
    BOOST_CHECK_EQUAL(limited.providerByRole.at(second), "/provider/b");
    facts["eligible_link_observations"] = NativeJson::array();
    const auto fallback = choose(std::move(facts));
    BOOST_REQUIRE(fallback.placementDecisionV4);
    BOOST_CHECK_EQUAL(fallback.placementDecisionV4->at("status").get<std::string>(),
                      "BASELINE_FALLBACK");
    BOOST_CHECK(fallback.providerByRole == limited.providerByRole);
  }

  for (auto& role : input.roles)
    role.nicBytesPerSecond = 1000;
  auto bandwidth = makeSnapshot(24576, 8192);
  for (auto& offer : bandwidth["provider_offers"]) {
    auto& resources = offer["values"]["resources"];
    resources["limits"]["nic_bytes_per_second"] = 3000U;
    resources["network_interface"] = {
      {"name", "eth0"}, {"index", 2U}, {"link_bytes_per_second", 2000U}};
  }
  const auto exactNic = choose(bandwidth);
  BOOST_CHECK_EQUAL(exactNic.providerByRole.at(first), "/provider/a");
  BOOST_CHECK_EQUAL(exactNic.providerByRole.at(second), "/provider/a");
  BOOST_CHECK_NO_THROW(validateNativeRolePlacement(exactNic, input.roles, input.offers, 200));
  auto downgraded = bandwidth;
  for (auto& offer : downgraded["provider_offers"]) {
    if (offer.at("provider") == "/provider/a")
      offer["values"]["resources"]["network_interface"]["link_bytes_per_second"] = 1999U;
  }
  // Only A survived admission. The signed observation still covers A and B.
  auto eligible = input.offers;
  eligible.erase(std::remove_if(eligible.begin(), eligible.end(), [] (const auto& item) {
    return item.observation().provider != "/provider/a";
  }), eligible.end());
  BOOST_REQUIRE_EQUAL(eligible.size(), 1U);
  const auto filtered = policy.proposeRoles(input.context, input.ackDigest, input.roles, eligible, 200);
  BOOST_REQUIRE(filtered.placementDecisionV4);
  BOOST_CHECK_EQUAL(filtered.placementDecisionV4->at("status"), "SCORED");
  BOOST_CHECK(filtered.providerByRole == exactNic.providerByRole);
  BOOST_CHECK_NO_THROW(validateNativeRolePlacement(filtered, input.roles, eligible, 200));
  const auto direct = NativePreSplitFirstPlacement().proposeRoles(
    input.context, input.ackDigest, input.roles, eligible, 200);
  BOOST_CHECK(direct.providerByRole == exactNic.providerByRole);
  auto fallbackContext = input.context;
  fallbackContext.placementObservationSnapshot["prepared_role_graph"] = NativeJson::array();
  fallbackContext.placementObservationSnapshotDigest = nativePlanningDigest(
    nativeCanonicalJson(fallbackContext.placementObservationSnapshot));
  const auto filteredFallback = policy.proposeRoles(
    fallbackContext, input.ackDigest, input.roles, eligible, 200);
  BOOST_CHECK(filteredFallback.providerByRole == exactNic.providerByRole);
  for (const auto& field : {"provider", "boot_epoch", "expires_at_ms"}) {
    auto broken = fallbackContext;
    auto& row = broken.placementObservationSnapshot["provider_offers"][0];
    BOOST_REQUIRE_EQUAL(row.at("provider"), "/provider/a");
    if (std::string(field) == "provider") row[field] = "/provider/b";
    else if (std::string(field) == "boot_epoch") row[field] = "stale";
    else row[field] = 200U;
    broken.placementObservationSnapshotDigest = nativePlanningDigest(
      nativeCanonicalJson(broken.placementObservationSnapshot));
    BOOST_CHECK_THROW(policy.proposeRoles(broken, input.ackDigest, input.roles, eligible, 200),
                      NativeNoFeasiblePlacement);
  }

  const auto splitNic = choose(downgraded);
  auto pinned = exactNic;
  pinned.context = input.context;
  BOOST_CHECK_EXCEPTION(validateNativeRolePlacement(pinned, input.roles, input.offers, 200),
    std::invalid_argument, [] (const auto& error) {
      return std::string(error.what()) == "placement exceeds Provider NIC capacity or lacks its offer";
    });
  BOOST_CHECK_NE(splitNic.providerByRole.at(first), splitNic.providerByRole.at(second));
  downgraded["eligible_link_observations"] = NativeJson::array();
  const auto fallbackNic = choose(downgraded);
  BOOST_CHECK_NE(fallbackNic.providerByRole.at(first), fallbackNic.providerByRole.at(second));
  for (auto& offer : downgraded["provider_offers"])
    offer["values"]["resources"].erase("network_interface");
  BOOST_CHECK_THROW(choose(downgraded), NativeNoFeasiblePlacement);
}

BOOST_AUTO_TEST_CASE(RefreshUsesOnlySelectedDirectedEdgesAndBacksOff)
{
  using namespace std::chrono_literals;
  using Queue = detail::PlacementProbeRefresh;
  const auto start = Queue::Clock::time_point{};
  const std::map<std::string, std::string> boots{{"/a", "1"}, {"/b", "2"}};
  const NativeJson ab = {{"src_provider", "/a"}, {"dst_provider", "/b"}};
  const NativeJson ac = {{"src_provider", "/a"}, {"dst_provider", "/c"}};
  Queue unselected(boots, {ac}, {ac}, false, start, 0);
  BOOST_CHECK(!unselected.next());
  Queue one(boots, {ab}, {}, false, start, 1);
  Queue two(boots, {ab}, {}, false, start, 2);
  auto* item = one.next();
  BOOST_REQUIRE(item && two.next());
  BOOST_CHECK(item->due != two.next()->due);
  BOOST_CHECK(item->due >= start && item->due <= start + 30s);
  BOOST_CHECK_EQUAL(item->observer.observerProvider, "/a");
  BOOST_CHECK_EQUAL(item->observer.rttPairs.size(), 1U);
  const auto later = start + 300s;
  one.finish(*item, later, false);
  BOOST_CHECK(item->due >= later + 48s && item->due <= later + 72s);
  one.finish(*item, later, false);
  BOOST_CHECK(item->due >= later + 96s && item->due <= later + 120s);
  one.finish(*item, later, true);
  BOOST_CHECK(item->due >= later + 24s && item->due <= later + 36s);
  Queue train(boots, {}, {ab}, true, start, 3);
  BOOST_REQUIRE(train.next());
  BOOST_CHECK_EQUAL(train.next()->observer.observerProvider, "/b");
  BOOST_CHECK_EQUAL(train.next()->observer.goodputEdges.front().sourceProvider, "/a");
  BOOST_CHECK(train.next()->period == 2s);
}

BOOST_AUTO_TEST_CASE(RefreshLeavesRoomForAnOverlappingTrain)
{
  using namespace std::chrono_literals;
  using Queue = detail::PlacementProbeRefresh;
  const auto start = Queue::Clock::time_point{};
  const std::map<std::string, std::string> boots{{"/a", "1"}, {"/b", "2"}};
  const NativeJson ab = {{"src_provider", "/a"}, {"dst_provider", "/b"}};
  const NativeJson ba = {{"src_provider", "/b"}, {"dst_provider", "/a"}};
  for (unsigned seed = 0; seed < 32; ++seed) {
    Queue queue(boots, {ab, ba}, {ab, ba}, true, start, seed);
    auto* first = queue.next();
    BOOST_REQUIRE(first);
    const auto sent = first->due;
    const bool rtt = !first->observer.rttPairs.empty();
    queue.finish(*first, sent, true);
    const auto* second = queue.next();
    BOOST_REQUIRE(second);
    BOOST_CHECK(second->due >= sent + 1500ms);
    if (rtt)
      BOOST_CHECK(!second->observer.goodputEdges.empty());
    else {
      BOOST_CHECK(!second->observer.rttPairs.empty());
      BOOST_CHECK(first->due >= sent + 46s);
    }
  }
}

BOOST_AUTO_TEST_CASE(PairedRefreshRequiresBothDirectionsAndBoundsTheGrantRate)
{
  using namespace std::chrono_literals;
  using Queue = detail::PlacementProbeRefresh;
  const auto start = Queue::Clock::time_point{};
  const std::map<std::string, std::string> boots{{"/a", "1"}, {"/b", "2"}};
  const NativeJson ab = {{"src_provider", "/a"}, {"dst_provider", "/b"}};
  const NativeJson ba = {{"src_provider", "/b"}, {"dst_provider", "/a"}};
  const NativeJson ac = {{"src_provider", "/a"}, {"dst_provider", "/c"}};
  const NativeJson ca = {{"src_provider", "/c"}, {"dst_provider", "/a"}};
  Queue queue(17);
  queue.addInferencePairs(boots, {ab, ca}, {ab, ac}, start);
  BOOST_CHECK(!queue.next());
  queue.addInferencePairs(boots, {ba}, {ab}, start);
  auto* pair = queue.next();
  BOOST_REQUIRE(pair);
  BOOST_CHECK_EQUAL(pair->pairedPeerBoot, "1");
  BOOST_CHECK_EQUAL(pair->observer.observerProvider, "/b");
  BOOST_CHECK_EQUAL(pair->observer.rttPairs.front().destinationProvider, "/a");
  BOOST_CHECK_EQUAL(pair->observer.goodputEdges.front().sourceProvider, "/a");
  BOOST_CHECK(pair->due >= start && pair->due <= start + 3s);
  queue.finish(*pair, start, true);
  BOOST_CHECK(pair->due >= start + 2400ms && pair->due <= start + 3600ms);
  queue.finish(*pair, start, false);
  BOOST_CHECK(pair->due >= start + 4800ms && pair->due <= start + 7200ms);
  queue.addPair("/repo", "/b", "3", start);
  BOOST_REQUIRE(queue.next());
  BOOST_CHECK_EQUAL(queue.next()->pairedPeerBoot, "3");
  Queue shared(23);
  for (int i = 0; i < 8; ++i)
    shared.addPair("/repo", "/p" + std::to_string(i), "3", start);
  std::set<std::string> served;
  auto now = start + 5s;
  for (int i = 0; i < 8; ++i) {
    auto* due = shared.next();
    BOOST_REQUIRE(due);
    if (i > 0)
      BOOST_CHECK(due->dispatchAt() == now + 500ms);
    now = std::max(due->dispatchAt(), now);
    served.insert(due->observer.observerProvider);
    shared.finish(*due, now, true);
  }
  BOOST_CHECK_EQUAL(served.size(), 8U);
  detail::PlacementRefreshBudget budget;
  BOOST_CHECK(!budget.admitPair(start, start));
  BOOST_REQUIRE(budget.admitPair(start, start + 10ms));
  BOOST_CHECK(!budget.admitPair(start + 499ms, start + 1s));
  BOOST_CHECK(!budget.admit(false, start + 499ms, start + 1s));
  BOOST_CHECK(budget.admitPair(start + 500ms, start + 2s));
  BOOST_CHECK(!budget.admitPair(start + 1s, start + 2s));
}

BOOST_AUTO_TEST_CASE(RefreshNonceFencesBothBoots)
{
  using Scope = detail::PlacementRefreshScope;
  const auto nonce = Scope::TAG + Scope::bootTag("123") + Scope::bootTag("456") +
                     std::string(32, 'a');
  BOOST_CHECK(Scope::matches(nonce, "123", false));
  BOOST_CHECK(Scope::matches(nonce, "456", true));
  BOOST_CHECK(!Scope::matches(nonce, "456", false));
  BOOST_CHECK(!Scope::matches(nonce, "457", true));
  BOOST_CHECK(!Scope::matches(nonce.substr(0, 88), "123", false));
}

BOOST_AUTO_TEST_CASE(RefreshBudgetSerializesAndBoundsWarmedTrains)
{
  using namespace std::chrono_literals;
  detail::PlacementRefreshBudget budget;
  const auto start = detail::PlacementRefreshBudget::Clock::time_point{};
  BOOST_CHECK(!budget.admit(true, start, start));
  BOOST_REQUIRE(budget.admit(true, start, start + 1s));
  BOOST_CHECK(!budget.admit(false, start, start + 1s));
  BOOST_CHECK(!budget.admit(true, start + 1s, start + 2s));
  BOOST_CHECK(budget.admit(false, start + 2s, start + 3s));
  BOOST_CHECK(!budget.admit(true, start + 3s, start + 4s));
  BOOST_CHECK(budget.admit(true, start + 2min, start + 121s));
}

static NativeJson
placementWeightsFixture(const std::string& mode)
{
  NativeJson features = NativeJson::array();
  for (const std::string name : {"input_tokens", "generated_tokens", "roles", "control_ms",
       "prepare_ms", "prefill_ms", "decode_ms", "peer_rtt_ms", "missing_link"}) {
    features.push_back({{"name", name}, {"mean", 0.0}, {"scale", 2.0}, {"min", 0.0},
                        {"max", 100000.0}, {"weight", name == "peer_rtt_ms" ? 0.4 : 0.0}});
  }
  return {{"schema", "ndnsf-di-placement-linear-v1"}, {"mode", mode},
          {"training_digest", nativePlanningDigest("train")},
          {"calibration_digest", nativePlanningDigest("calibration")},
          {"features", features}, {"intercept", 0.0}, {"minimum_log_ratio", -2.0},
          {"maximum_log_ratio", 2.0}};
}

BOOST_AUTO_TEST_CASE(AdviceConsumesOnlyOneCompletedAnonymousChoice)
{
  const auto option = [](const std::string& id) {
    return NativeJson{{"id", id}, {"roles", {{1U, 0U, 12U, 1U}, {2U, 12U, 16U, 1U}}},
      {"links", {{1U, 2U, 10U, 6U, 3U}}}, {"timing", {{6U, 4U, 2U}}}};
  };
  NativeJson table{{"input", 5U}, {"output", 6U},
                   {"choices", {option("c12345678"), option("c12345679")}}};
  BOOST_REQUIRE_NO_THROW(validateAdviceTable(table));
  auto injected = table;
  injected["choices"][1]["roles"][0][0] = "/provider/secret";
  BOOST_CHECK_THROW(validateAdviceTable(injected), std::invalid_argument);
  injected = table;
  injected["choices"][0]["token"] = 42U;
  BOOST_CHECK_THROW(validateAdviceTable(injected), std::invalid_argument);
  injected = table;
  injected["choices"][0]["id"] = "c12345679";
  BOOST_CHECK_THROW(validateAdviceTable(injected), std::invalid_argument);
  const auto stream = [](std::string answer, std::string model) {
    NativeJson text{{"type", "output_text"}, {"text", answer}};
    NativeJson message{{"type", "message"}, {"role", "assistant"}, {"status", "completed"},
                       {"content", NativeJson::array({text})}};
    NativeJson response{{"status", "completed"}, {"model", model}, {"output", {message}},
                        {"usage", {{"input_tokens", 42U}, {"output_tokens", 9U}}}};
    NativeJson event{{"type", "response.completed"}, {"response", response}};
    return "data: {\"type\":\"response.output_text.delta\",\"delta\":\"ignored\"}\r\n\r\n"
           "event: response.completed\ndata: " + event.dump() + "\n\ndata: [DONE]\n\n";
  };
  const auto model = "deepseek-v4.1-flash";
  const auto answer = R"({"choice":"c12345679"})";
  const auto valid = stream(answer, model);
  auto result = parseAdviceResponse(table, valid);
  BOOST_REQUIRE(result.choice);
  BOOST_CHECK_EQUAL(*result.choice, "c12345679");
  BOOST_CHECK_EQUAL(result.usage.at("input_tokens"), 42U);
  NativeJson rejection;
  BOOST_CHECK_THROW(parseAdviceResponse(table, stream("untrusted", model), &rejection),
                    std::invalid_argument);
  BOOST_CHECK_EQUAL(rejection.at("stage"), "ANSWER");
  BOOST_CHECK_EQUAL(rejection.at("usage").at("output_tokens"), 9U);
  BOOST_CHECK(rejection.dump().find("untrusted") == std::string::npos);
  for (const auto& invalid : {valid + valid, valid.substr(0, valid.size()/2),
                              stream(answer, "wrong"), stream(R"({"choice":"c12345670"})", model),
                              stream(R"({"choice":"c12345678","choice":"c12345679"})", model),
                              stream(R"({"choice":"c12345678","score":5})", model),
                              std::string("data: {\"type\":\"response.failed\"}\n\n") + valid,
                              std::string(65537, 'x')})
    BOOST_CHECK_THROW(parseAdviceResponse(table, invalid), std::exception);

  NativePlacementAdviceState state;
  unsigned calls = 0;
  state.transport = [&](const auto& input, const ExtensionControl&) {
    ++calls;
    return parseAdviceResponse(input, valid);
  };
  ExtensionControl budget{std::chrono::steady_clock::now() + std::chrono::seconds(2), {}};
  BOOST_CHECK(requestPlacementAdvice(table, state, budget).choice);
  BOOST_CHECK(!requestPlacementAdvice(table, state, budget).choice);
  BOOST_CHECK_EQUAL(calls, 1U);
  for (unsigned status : {401U, 403U, 429U, 500U}) {
    NativePlacementAdviceState rejected;
    rejected.transport = [status](const auto&, const auto&) {
      return NativePlacementAdviceResult{"HTTP", {}, nullptr, status};
    };
    const auto failure = requestPlacementAdvice(table, rejected, budget);
    BOOST_CHECK(!failure.choice);
    BOOST_CHECK_EQUAL(failure.http, status);
  }
  NativePlacementAdviceState foreign;
  foreign.transport = [](const auto&, const auto&) {
    return NativePlacementAdviceResult{"ACCEPTED", "c00000000", nullptr, 200};
  };
  BOOST_CHECK(!requestPlacementAdvice(table, foreign, budget).choice);
  ExtensionControl shortBudget = budget;
  NativePlacementAdviceState late;
  late.transport = [&](const auto& input, const ExtensionControl&) {
    shortBudget.deadline = std::chrono::steady_clock::now();
    return parseAdviceResponse(input, valid);
  };
  const auto expired = requestPlacementAdvice(table, late, shortBudget);
  BOOST_CHECK(!expired.choice);
  BOOST_CHECK_EQUAL(expired.status, "TIMEOUT");
  NativePlacementAdviceState skipped;
  skipped.transport = state.transport;
  BOOST_CHECK_EQUAL(requestPlacementAdvice(table, skipped, shortBudget).status, "TIMEOUT");
  BOOST_CHECK_EQUAL(calls, 1U);
  bool cancelled = false;
  budget.cancelled = [&] { return cancelled; };
  NativePlacementAdviceState interrupted;
  interrupted.transport = [&](const auto&, const auto&) {
    cancelled = true;
    return result;
  };
  BOOST_CHECK_THROW(requestPlacementAdvice(table, interrupted, budget), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(RequestCostLinearWeightsAreBoundedAndAuthenticated)
{
  auto data = placementWeightsFixture("learned-cost");
  const auto parse = [&](const NativeJson& value) {
    const auto wire = nativeCanonicalJson(value);
    return NativePlacementWeights::parse(wire, nativePlanningDigest(wire), "learned-cost",
                                         nativePlanningDigest("calibration"), true);
  };
  const auto weights = parse(data);
  std::vector<double> input(9, 0);
  input[7] = 2;
  BOOST_CHECK_CLOSE(predictPlacementValue(weights, input).value(), std::exp(0.4), 0.0001);
  input[7] = 100;
  BOOST_CHECK_CLOSE(predictPlacementValue(weights, input).value(), std::exp(2.0), 0.0001);
  input[7] = 100001;
  BOOST_CHECK(!predictPlacementValue(weights, input));
  input[7] = std::numeric_limits<double>::infinity();
  BOOST_CHECK(!predictPlacementValue(weights, input));
  BOOST_CHECK(!predictPlacementValue(weights, {}));
  for (const auto& wire : {nativeCanonicalJson(data) + " ", std::string(65537, 'x')}) {
    const auto hash = wire.size() > 65536 ? nativePlanningDigest(wire) : weights.digest;
    BOOST_CHECK_THROW(NativePlacementWeights::parse(wire, hash, "learned-cost",
                      weights.calibrationDigest, true), std::invalid_argument);
  }
  for (const auto& key : {"schema", "mode", "calibration_digest", "training_digest"}) {
    auto changed = data;
    changed[key] = "mismatch";
    BOOST_CHECK_THROW(parse(changed), std::invalid_argument);
  }
  data["features"][0]["scale"] = 0;
  BOOST_CHECK_THROW(parse(data), std::invalid_argument);
  data["features"].erase(0);
  BOOST_CHECK_THROW(parse(data), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(RequestCostReservesCompleteProbeBundles)
{
  using Bundle = ndnsf::di::detail::PlacementProbeBundle;
  Bundle selected;
  Bundle ring;
  ring.rates = ring.rtts = {{"a", "b"}, {"b", "c"}, {"c", "d"}, {"d", "a"}};
  BOOST_REQUIRE(selected.include(ring));
  BOOST_REQUIRE(selected.include(ring));
  Bundle reverse;
  for (const auto& [from, to] : ring.rates)
    reverse.rates.emplace(to, from);
  reverse.rtts = reverse.rates;
  BOOST_REQUIRE(selected.include(reverse));
  BOOST_CHECK(!selected.include(Bundle{{{"a", "c"}}, {{"a", "c"}}}));
  const auto intent = selected.intent();
  BOOST_REQUIRE_EQUAL(intent.observers.size(), 4U);
  for (const auto& observer : intent.observers) {
    BOOST_REQUIRE_EQUAL(observer.goodputEdges.size(), 2U);
    BOOST_REQUIRE_EQUAL(observer.rttPairs.size(), 2U);
    for (size_t i = 0; i < 2; ++i) {
      BOOST_CHECK_EQUAL(observer.goodputEdges[i].destinationProvider, observer.observerProvider);
      BOOST_CHECK_EQUAL(observer.rttPairs[i].sourceProvider, observer.observerProvider);
      BOOST_CHECK_EQUAL(observer.rttPairs[i].destinationProvider,
                        observer.goodputEdges[i].sourceProvider);
    }
  }
}

BOOST_AUTO_TEST_CASE(RequestCostEnumeratesTheSixLayerDomainAndPricesFeedback)
{
  auto f = oracle();
  const auto& samples = f.at("seal_cases");
  const auto cpu = std::find_if(samples.begin(), samples.end(),
    [](const auto& value) { return value.at("name") == "cpu"; });
  BOOST_REQUIRE(cpu != samples.end());
  auto sample = *cpu;
  const std::string first = "/LLM/Pipeline/Stage/0";
  const std::string last = "/LLM/Pipeline/Stage/1";
  auto extra = f["policy"]["entries"].back();
  extra["provider"] = "/provider/c";
  extra["keyLocatorPrefix"] = "/provider/c/KEY/fixture";
  extra["certificateName"] = "/provider/c/KEY/fixture/issuer/v=1";
  f["policy"]["entries"].push_back(extra);
  auto third = nativeParseJson(sample["offers"].back().get<std::string>());
  third["provider"] = third["topology"]["provider"] = "/provider/c";
  sample["offers"].push_back(nativeCanonicalJson(third));
  for (auto& wire : sample["offers"])
    wire = resignOfferAcceptingRole(wire.get<std::string>(), last);
  Input input(f, sample);
  auto suffix = input.roles.front();
  suffix.role = suffix.selectedRole = last;
  suffix.artifactDigest = nativePlanningDigest("suffix");
  input.roles.push_back(suffix);
  input.split.executionPlan.roles = {first, last};
  input.context.distinctProviderPairs = {{first, last}};
  input.context.placementProbeRoundCompleted = true;
  auto calibration = NativeJson{
    {"schema", "ndnsf-di-cpu-calibration-v1"}, {"threads", 1U}, {"unit", "ms"},
    {"source_digest", nativePlanningDigest("source")}, {"precision", "fp32"},
    {"quantization", "int4"}, {"backend", "onnxruntime-cpu"}, {"cpu", "fixture"},
    {"max_input_tokens", 8U}, {"max_context_tokens", 64U}, {"result_ms", 1.0},
    {"rows", NativeJson::array({NativeJson{{"degree", 1U}, {"samples", 3U},
      {"cold_ms", 2.0}, {"warm_ms", 2.0}, {"prefill_ms_per_layer", 3.0},
      {"decode_ms_per_layer", 1.0}}})}};
  const auto profile = NativePlacementCalibration::parse(calibration);
  auto bad = calibration;
  bad["rows"].push_back(calibration["rows"][0]);
  BOOST_CHECK_THROW(NativePlacementCalibration::parse(bad), std::invalid_argument);
  bad = calibration;
  bad["rows"][0]["cold_ms"] = -1.0;
  BOOST_CHECK_THROW(NativePlacementCalibration::parse(bad), std::invalid_argument);
  NativePlacementCostInput cost;
  cost.plan = &input.split.executionPlan;
  cost.sourceDigest = profile.sourceDigest;
  cost.precision = "fp32";
  cost.quantization = "int4";
  cost.inputTokens = 1;
  cost.generatedTokens = 3;
  cost.tokenName = "input_ids";
  cost.outputRole = last;
  cost.tokenConsumers = {first};
  cost.calibration = &profile;
  ExtensionControl control{};
  control.costInput = &cost;
  control.allowPlacementBudgetFallback = false;
  const NativeObservationAwarePlacementV4 strategy(1, 64, "request-cost");
  using Mapping = std::pair<std::string, std::string>;
  std::map<Mapping, double> visited;
  cost.visit = [&](const auto& assignment, const auto& score) {
    BOOST_REQUIRE(score);
    BOOST_REQUIRE(visited.emplace(Mapping{assignment.at(first), assignment.at(last)},
                                  *score).second);
  };
  const auto select = [&](NativeJson snapshot) {
    input.context.placementObservationSnapshotDigest =
      nativePlanningDigest(nativeCanonicalJson(snapshot));
    input.context.placementObservationSnapshot = std::move(snapshot);
    return strategy.proposeRoles(input.context, input.ackDigest, input.roles,
                                 input.offers, 200, control);
  };
  const std::vector<std::string> pool{"/provider/a", "/provider/b", "/provider/c"};
  const auto domain = [&](unsigned cut, std::uint64_t bytes) {
    input.roles[0].layerBegin = 0;
    input.roles[0].layerEnd = input.roles[1].layerBegin = cut;
    input.roles[1].layerEnd = 6;
    auto view = makeV4PlacementSnapshot(input, input.roles, bytes, true);
    auto& links = view["eligible_link_observations"];
    auto train = links[0];
    links.clear();
    for (std::size_t src = 0; src < pool.size(); ++src) {
      for (std::size_t dst = 0; dst < pool.size(); ++dst) {
        if (src == dst) continue;
        const auto& from = view["provider_offers"][src];
        const auto& to = view["provider_offers"][dst];
        train["row"]["src_peer"] = train["src_peer"] = pool[src];
        train["row"]["observer_peer"] = train["row"]["dst_peer"] = train["dst_peer"] = pool[dst];
        const double rate = src == 0 ? 8.0 : 4.0;
        train["row"]["probe_train_goodput_mbps"] = rate;
        train["row"]["probe_data_arrival_gaps_ms"] = std::vector<double>(15, 32.768 / rate);
        links.push_back(train);
        links.push_back(NativeJson{{"reported_by", pool[dst]}, {"row", {
          {"kind", "ACTIVE_PROBE_RTT"}, {"direction_semantics", "REQUESTER_RESPONDER_ROUND_TRIP"},
          {"observer_peer", pool[dst]}, {"observer_boot_epoch", to.at("boot_epoch")},
          {"src_peer", pool[dst]}, {"src_boot_epoch", to.at("boot_epoch")},
          {"dst_peer", pool[src]}, {"dst_boot_epoch", from.at("boot_epoch")},
          {"captured_at_ms", 190U}, {"expires_at_ms", 300U}, {"rtt_ms", src == 0 ? 8.0 : 2.0},
          {"source_digest", nativePlanningDigest(pool[dst] + pool[src])}}}});
      }
    }
    return view;
  };
  auto distinct = calibration;
  distinct["rows"][0]["cold_ms"] = 5000.0;
  const auto priced = NativePlacementCalibration::parse(distinct);
  cost.calibration = &priced;
  auto partial = domain(3, 1000000);
  for (auto& row : partial["provider_offers"][0]["values"]["residency"]) {
    row["state"] = "ASSEMBLED";
    row["runtime_generation"] = nullptr;
    row["estimated_load_ms"] = 0.0;
  }
  const auto warm = select(partial);
  BOOST_CHECK_NE(warm.providerByRole.at(first), pool[0]);
  BOOST_CHECK_NE(warm.providerByRole.at(last), pool[0]);
  // Only the two rows bound to the verified publication are still warm.
  visited.clear();
  input.context.residencyManifestDigest = nativePlanningDigest("published");
  auto published = domain(3, 1000000);
  for (const auto index : {1, 2}) {
    for (auto& row : published["provider_offers"][index]["values"]["residency"])
      row["model_manifest_digest"] = input.context.residencyManifestDigest;
  }
  const auto rebound = select(published);
  BOOST_CHECK_NE(rebound.providerByRole.at(first), pool[0]);
  BOOST_CHECK_NE(rebound.providerByRole.at(last), pool[0]);
  input.context.residencyManifestDigest.clear();
  cost.calibration = &profile;
  for (unsigned cut = 1; cut < 6; ++cut) {
    visited.clear();
    const auto selected = select(domain(cut, 1000000));
    BOOST_REQUIRE_EQUAL(visited.size(), 6U);
    for (const auto& a : pool) {
      for (const auto& b : pool) {
        if (a == b) continue;
        const auto controlMs = a == pool[0] || b == pool[0] ? 10.0 : 3.0;
        const auto activationMs = a == pool[0] ? 1000.0 : 2000.0;
        const auto feedbackMs = b == pool[0] ? 8.0 : 2.0;
        const auto expected = controlMs + 2 + 18 + 3 * activationMs + 2 * (6 + feedbackMs) + 1;
        BOOST_CHECK_CLOSE(visited.at({a, b}), expected, 0.0001);
      }
    }
    BOOST_CHECK_EQUAL(selected.providerByRole.at(first), pool[0]);
    BOOST_REQUIRE(selected.placementDecisionV4);
    BOOST_CHECK_EQUAL(selected.placementDecisionV4->at("score_mode"), "request-cost");
    const auto& prices = selected.placementDecisionV4->at("edge_costs");
    BOOST_REQUIRE_EQUAL(prices.size(), 2U);
    BOOST_CHECK_EQUAL(prices[0].at("estimated_bytes").get<std::uint64_t>(), 3000000U);
    BOOST_CHECK_NO_THROW(validateNativeRolePlacement(selected, input.roles, input.offers, 200));
  }
  visited.clear();
  auto swapped = domain(3, 1000000);
  for (auto& link : swapped["eligible_link_observations"]) {
    auto& row = link["row"];
    if (!row.contains("probe_train_goodput_mbps")) continue;
    const double rate = row.at("src_peer") == pool[1] ? 8.0 : 4.0;
    row["probe_train_goodput_mbps"] = rate;
    row["probe_data_arrival_gaps_ms"] = std::vector<double>(15, 32.768 / rate);
  }
  BOOST_CHECK_EQUAL(select(swapped).providerByRole.at(first), pool[1]);

  // The CPU hosts have six MiB in total for either layout, but the fast
  // sender can host only its local quota. Exchange quotas, keeping links fixed.
  const auto originalRoles = input.roles;
  const auto bestCut = [&](unsigned fastCapacity) {
    std::vector<NativeCandidateCostObservation> scores;
    for (const auto cut : {1U, 5U}) {
      visited.clear();
      for (auto& role : input.roles) {
        role.maxSourceBytes = 8192;
        role.maxAssembledBytes = 4096;
        role.requiredDeviceMemoryMb = role.role == first ? cut : 6 - cut;
      }
      auto view = domain(cut, 1000000);
      for (std::size_t i = 0; i < pool.size(); ++i) {
        const auto capacity = i == 0 ? fastCapacity : i == 1 ? 6 - fastCapacity : 0U;
        view["provider_offers"][i]["values"]["resources"] = {
          {"host_total_memory_bytes", 6U << 20}, {"host_available_memory_bytes", capacity << 20}};
      }
      const auto feasible = select(view);
      BOOST_REQUIRE_EQUAL(visited.size(), 1U);
      scores.push_back(nativeCandidateCostFromDecision(*feasible.placementDecisionV4));
    }
    return chooseNativePlanningCandidate(scores);
  };
  BOOST_CHECK_EQUAL(bestCut(1).value(), 0U);
  BOOST_CHECK_EQUAL(bestCut(5).value(), 1U);
  input.roles = originalRoles;
  cost.generatedTokens = 1;
  visited.clear();
  const auto single = select(domain(3, 1024));
  BOOST_CHECK_EQUAL(single.providerByRole.at(first), pool[1]);
  BOOST_CHECK_CLOSE(single.placementDecisionV4->at("score_ms").get<double>(), 26.048, 0.0001);
  cost.visit = {};
  // Two parallel partials join at a local SUM on the second rank. At the
  // best B/C link the remote partial takes 2 ms and determines the barrier.
  NativeExecutionStepSpec left, right, sum;
  left.unitId = first;
  left.stepId = "left";
  right.unitId = sum.unitId = last;
  right.stepId = "right";
  sum.stepId = "sum";
  sum.operation = "SUM";
  NativeStepSlotSpec slot;
  slot.dtype = "float32";
  slot.shape = {std::string("batch"), std::string("sequence"), std::int64_t{16}};
  slot.producerSlotId = "partial";
  slot.producerStepId = "left";
  slot.source = "REMOTE_STEP";
  sum.inputSlots.push_back(slot);
  slot.producerStepId = "right";
  slot.source = "LOCAL_STEP";
  sum.inputSlots.push_back(slot);
  input.split.executionPlan.steps = {left, right, sum};
  const NativeObservationAwarePlacementV4 parallel(32, 64, "request-cost");
  const auto joined = [&](unsigned tokens) {
    cost.generatedTokens = tokens;
    return parallel.proposeRoles(input.context, input.ackDigest, input.roles,
                                 input.offers, 200, control);
  };
  BOOST_CHECK_CLOSE(joined(1).placementDecisionV4->at("score_ms").get<double>(), 21.5, 0.0001);
  BOOST_CHECK_CLOSE(joined(3).placementDecisionV4->at("score_ms").get<double>(), 38.5, 0.0001);
  auto& shape = input.split.executionPlan.steps.back().inputSlots.front().shape;
  using ndnsf::di::detail::generationStepExtent;
  BOOST_CHECK_EQUAL(generationStepExtent("batch_size", 16, true), 1);
  BOOST_CHECK_EQUAL(generationStepExtent("batch_size", 16, false), 0);
  BOOST_CHECK_EQUAL(generationStepExtent("sequence_length", 16, true), 16);
  BOOST_CHECK_EQUAL(generationStepExtent("sequence_length", 1, true), 1);
  BOOST_CHECK_EQUAL(generationStepExtent("sequence_length", UINT64_MAX, true), 0);
  BOOST_CHECK_EQUAL(generationStepExtent("past_sequence_length", 16, true), 0);
  BOOST_CHECK_EQUAL(generationStepExtent("total_sequence_length", 16, true), 0);
  shape[0] = std::string("batch_size");
  shape[1] = std::string("sequence_length");
  BOOST_CHECK_CLOSE(joined(3).placementDecisionV4->at("score_ms").get<double>(), 38.5, 0.0001);
  shape[1] = std::string("total_sequence_length");
  BOOST_CHECK(joined(3).placementDecisionV4->at("score_ms").is_null());
  shape[1] = std::string("unk__3");
  cost.elementsPerToken[{"right", "partial"}] = 16;
  BOOST_CHECK(joined(3).placementDecisionV4->at("score_ms").is_null());
  cost.elementsPerToken[{"left", "partial"}] = UINT64_MAX;
  BOOST_CHECK(joined(3).placementDecisionV4->at("score_ms").is_null());
  cost.elementsPerToken[{"left", "partial"}] = 16;
  BOOST_CHECK_CLOSE(joined(3).placementDecisionV4->at("score_ms").get<double>(), 38.5, 0.0001);
  cost.elementsPerToken.clear();
  input.split.executionPlan.steps.clear();
  input.roles = originalRoles;
  cost.generatedTokens = 3;
  cost.visit = {};
  select(domain(3, 1000000));
  const auto analytical = joined(3);
  const NativeObservationAwarePlacementV4 online(32, 64, "request-cost", nullptr,
                                                NativePlacementAdvisorMode::Online);
  BOOST_CHECK(!online.identity().deterministic);
  BOOST_CHECK_NE(online.identity().configurationDigest, parallel.identity().configurationDigest);
  const auto candidate = online.proposeRoles(input.context, input.ackDigest, input.roles,
                                             input.offers, 200, control);
  select(domain(4, 1000000));
  const auto other = online.proposeRoles(input.context, input.ackDigest, input.roles,
                                         input.offers, 200, control);
  const auto table = makeAdviceTable({&candidate, &other}, 24, 2);
  const auto encoded = nativeCanonicalJson(table.values);
  BOOST_CHECK_EQUAL(table.indices.size(), 2U);
  BOOST_CHECK(encoded.find("/provider/") == std::string::npos);
  BOOST_CHECK(encoded.find("sha256:") == std::string::npos);
  BOOST_CHECK(encoded.find("score") == std::string::npos);
  BOOST_CHECK(encoded.find("input_ids") == std::string::npos);
  // The network-aware objective accepts an advisor too, and its decisions must
  // yield the same anonymous advice table contract.
  const NativeObservationAwarePlacementV4 networkAdvisor(32, 64, "preparation-and-network",
                                                        nullptr,
                                                        NativePlacementAdvisorMode::Online);
  BOOST_CHECK(!networkAdvisor.identity().deterministic);
  select(domain(3, 1000000));
  const auto networkCandidate = networkAdvisor.proposeRoles(
    input.context, input.ackDigest, input.roles, input.offers, 200, control);
  select(domain(4, 1000000));
  const auto networkOther = networkAdvisor.proposeRoles(
    input.context, input.ackDigest, input.roles, input.offers, 200, control);
  BOOST_CHECK_EQUAL(networkCandidate.placementDecisionV4->at("status").get<std::string>(),
                    "SCORED");
  BOOST_CHECK_EQUAL(networkCandidate.placementDecisionV4->at("score_mode").get<std::string>(),
                    "preparation-and-network");
  const auto networkTable = makeAdviceTable({&networkCandidate, &networkOther}, 24, 2);
  const auto networkEncoded = nativeCanonicalJson(networkTable.values);
  BOOST_CHECK_EQUAL(networkTable.indices.size(), 2U);
  BOOST_CHECK(networkEncoded.find("/provider/") == std::string::npos);
  BOOST_CHECK(networkEncoded.find("sha256:") == std::string::npos);
  select(domain(3, 1000000));
  for (const std::string mode : {"learned-cost", "linear-rank"}) {
    const auto wire = nativeCanonicalJson(placementWeightsFixture(mode));
    const auto weights = std::make_shared<NativePlacementWeights>(NativePlacementWeights::parse(
      wire, nativePlanningDigest(wire), mode, nativePlanningDigest("calibration"), false));
    NativeObservationAwarePlacementV4 experiment(32, 64, mode, weights);
    BOOST_CHECK_NE(experiment.identity().configurationDigest, strategy.identity().configurationDigest);
    NativePlacementPrediction prediction;
    cost.prediction = &prediction;
    const auto baseline = experiment.proposeRoles(input.context, input.ackDigest, input.roles,
                                                  input.offers, 200, control);
    BOOST_CHECK(baseline.providerByRole == analytical.providerByRole);
    BOOST_REQUIRE(prediction.proposal);
    BOOST_CHECK(!prediction.shadow);
    const auto& proposed = *prediction.proposal;
    BOOST_CHECK_NO_THROW(validateNativeRolePlacement(proposed, input.roles, input.offers, 200));
    BOOST_CHECK_EQUAL(proposed.placementDecisionV4->at("score_mode"), mode);
    if (mode == "linear-rank") {
      BOOST_CHECK(proposed.providerByRole == analytical.providerByRole);
    }
    else {
      BOOST_CHECK(proposed.providerByRole != analytical.providerByRole);
      BOOST_CHECK_EQUAL(proposed.providerByRole.at(first), pool[1]);
    }
    const auto oldDigest = experiment.identity().configurationDigest;
    auto narrow = placementWeightsFixture(mode);
    narrow["features"][0]["max"] = 0.0;
    const auto restricted = nativeCanonicalJson(narrow);
    auto outside = std::make_shared<NativePlacementWeights>(NativePlacementWeights::parse(
      restricted, nativePlanningDigest(restricted), mode, weights->calibrationDigest, true));
    NativeObservationAwarePlacementV4 fallback(32, 64, mode, outside);
    BOOST_CHECK_NE(fallback.identity().configurationDigest, oldDigest);
    prediction = {};
    auto original = fallback.proposeRoles(input.context, input.ackDigest, input.roles,
                                          input.offers, 200, control);
    BOOST_CHECK(!prediction.proposal);
    BOOST_CHECK(original.providerByRole == analytical.providerByRole);
    cost.prediction = nullptr;
  }
  cost.inputTokens = 12;
  const auto unknown = select(domain(3, 1024));
  BOOST_CHECK_EQUAL(unknown.placementDecisionV4->at("status"), "BASELINE_FALLBACK");
  BOOST_CHECK(unknown.placementDecisionV4->at("score_ms").is_null());
  cost.inputTokens = 1;
  control.cancelled = [] { return true; };
  BOOST_CHECK_THROW(select(domain(3, 1024)), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(StrictResourceEvidenceRejectsPartialAndStaleOffers)
{
  const auto f = oracle();
  const auto& samples = f.at("seal_cases");
  const auto cpu = std::find_if(samples.begin(), samples.end(),
    [](const auto& value) { return value.at("name") == "cpu"; });
  BOOST_REQUIRE(cpu != samples.end());
  Input input(f, *cpu);
  auto& role = input.roles.front();
  role.maxSourceBytes = 8192;
  role.maxAssembledBytes = 4096;
  role.requiredDeviceMemoryMb = 2;
  input.context.requireResourceEvidence = true;
  constexpr std::uint64_t mib = 1024 * 1024;
  const NativeJson limits{{"cpu_millicores", 1000U}, {"disk_bytes", 4096U},
                          {"host_memory_bytes", 2 * mib}};
  const NativeJson complete{{"host_total_memory_bytes", 4 * mib},
                            {"host_available_memory_bytes", 2 * mib},
                            {"staging_available_bytes", 4096U}, {"limits", limits}};
  const NativeObservationAwarePlacementV4 policy(32, 4096, "network-only");
  const auto bind = [&](const NativeJson& resources, bool fallback) {
    auto snapshot = makeV4PlacementSnapshot(input, input.roles, nullptr, false);
    for (auto& offer : snapshot["provider_offers"])
      offer["values"]["resources"] = resources;
    if (fallback)
      snapshot["requester_provider_samples"] = NativeJson::array();
    input.context.placementObservationSnapshotDigest =
      nativePlanningDigest(nativeCanonicalJson(snapshot));
    input.context.placementObservationSnapshot = std::move(snapshot);
  };
  const auto choose = [&] {
    return policy.proposeRoles(input.context, input.ackDigest, input.roles, input.offers, 200);
  };
  for (bool fallback : {false, true}) {
    bind(complete, fallback);
    const auto accepted = choose();
    BOOST_CHECK_NO_THROW(validateNativeRolePlacement(accepted, input.roles, input.offers, 200));
    for (unsigned bad = 0; bad < 7; ++bad) {
      auto resources = complete;
      switch (bad) {
        case 0: resources.erase("host_available_memory_bytes"); break;
        case 1: resources["limits"].erase("cpu_millicores"); break;
        case 2: resources["limits"]["cpu_millicores"] = 0U; break;
        case 3:
          resources.erase("staging_available_bytes");
          resources["limits"].erase("disk_bytes");
          break;
        case 4: resources["host_available_memory_bytes"] = 2 * mib - 1; break;
        case 5: resources["staging_available_bytes"] = 4095U; break;
        case 6: resources["limits"]["cpu_millicores"] = 999U; break;
      }
      bind(resources, fallback);
      BOOST_CHECK_EXCEPTION(choose(), NativeNoFeasiblePlacement, [bad](const auto& error) {
        const std::string reason = error.what();
        if (bad < 4)
          return reason.find("firstShortfall=") == std::string::npos;
        const auto dimension = bad == 4 ? "host_bytes" :
                               bad == 5 ? "staging_bytes" : "cpu_millicores";
        const auto required = bad == 4 ? 2097152 : bad == 5 ? 4096 : 1000;
        return reason.find(std::string("firstShortfall=") + dimension +
                           " provider=/provider/") != std::string::npos &&
               reason.find(" capacity=" + std::to_string(required - 1) +
                           " assigned=0 requested=" + std::to_string(required)) != std::string::npos;
      });
      auto forged = accepted;
      forged.context = input.context;
      BOOST_CHECK_EXCEPTION(validateNativeRolePlacement(forged, input.roles, input.offers, 200),
        std::invalid_argument, [](const auto& error) {
          return std::string(error.what()) == "placement exceeds Provider host, staging or CPU capacity";
        });
    }
    auto stale = accepted;
    stale.context.placementObservationSnapshot["expires_at_ms"] = 200U;
    BOOST_CHECK_THROW(validateNativeRolePlacement(stale, input.roles, input.offers, 200),
                      std::invalid_argument);
  }

  auto threaded = *cpu;
  for (auto& wire : threaded.at("offers")) {
    auto offer = nativeParseJson(wire.get<std::string>());
    offer["onnx_cpu_threads"] = 4U;
    wire = signOffer(offer);
  }
  Input multi(f, threaded);
  multi.roles = input.roles;
  multi.context.requireResourceEvidence = true;
  const auto select = [&] {
    return policy.proposeRoles(multi.context, multi.ackDigest, multi.roles, multi.offers, 200);
  };
  for (unsigned budget : {3999U, 4000U}) {
    auto snapshot = makeV4PlacementSnapshot(multi, multi.roles, nullptr, false);
    for (auto& offer : snapshot["provider_offers"]) {
      auto& resources = offer["values"]["resources"];
      resources = complete;
      resources["limits"]["cpu_millicores"] = budget;
    }
    multi.context.placementObservationSnapshotDigest =
      nativePlanningDigest(nativeCanonicalJson(snapshot));
    multi.context.placementObservationSnapshot = std::move(snapshot);
    if (budget < 4000U) {
      BOOST_CHECK_THROW(select(), NativeNoFeasiblePlacement);
      continue;
    }
    const auto accepted = select();
    validateNativeRolePlacement(accepted, multi.roles, multi.offers, 200);
    for (const auto& selected : accepted.roles)
      BOOST_CHECK_EQUAL(nativeLeaseResourceCharge(selected, 4).cpuMillicores, 4000U);
  }
}

BOOST_AUTO_TEST_CASE(CpuPlacementAndLeaseUseTheSelectedBackendMemoryBudget)
{
  const auto f = oracle();
  const auto sample = std::find_if(f.at("seal_cases").begin(), f.at("seal_cases").end(),
    [] (const auto& value) { return value.at("name") == "cpu"; });
  BOOST_REQUIRE(sample != f.at("seal_cases").end());
  Input input(f, *sample);
  auto& role = input.roles.front();
  role.maxSourceBytes = 8192;
  role.maxAssembledBytes = 4096;
  constexpr std::uint64_t mib = 1024 * 1024;
  role.requiredDeviceMemoryMb = 2;
  input.context.preferredProvidersByRole[role.role] = "/provider/a";
  const NativeObservationAwarePlacementV4 policy(32, 4096, "network-only");
  const auto choose = [&] (std::uint64_t hostLimit, bool allowScore) {
    auto snapshot = makeV4PlacementSnapshot(input, input.roles, nullptr, false);
    for (auto& offer : snapshot["provider_offers"]) {
      offer["values"]["resources"] = {
        {"host_total_memory_bytes", 4 * mib},
        {"host_available_memory_bytes", offer.at("provider") == "/provider/a" ? hostLimit : 4 * mib}};
    }
    if (!allowScore) snapshot["requester_provider_samples"] = NativeJson::array();
    input.context.placementObservationSnapshot = std::move(snapshot);
    input.context.placementObservationSnapshotDigest = nativePlanningDigest(
      nativeCanonicalJson(input.context.placementObservationSnapshot));
    return policy.proposeRoles(input.context, input.ackDigest, input.roles, input.offers, 200);
  };
  for (const bool allowScore : {true, false}) {
    const auto exact = choose(2 * mib, allowScore);
    BOOST_REQUIRE(exact.placementDecisionV4);
    BOOST_CHECK_EQUAL(exact.placementDecisionV4->at("status").get<std::string>(),
                      allowScore ? "SCORED" : "BASELINE_FALLBACK");
    BOOST_CHECK_EQUAL(exact.providerByRole.at(role.role), "/provider/a");
    const auto limited = choose(2 * mib - 1, allowScore);
    BOOST_CHECK_EQUAL(limited.providerByRole.at(role.role), "/provider/b");
    const auto& selected = limited.roles.front();
    BOOST_CHECK_EQUAL(selected.backend, "onnxruntime-cpu");
    const auto charge = nativeLeaseResourceCharge(selected);
    BOOST_CHECK_EQUAL(charge.hostBytes, 2 * mib);
    BOOST_CHECK_EQUAL(charge.stagingBytes, 4096U);
    BOOST_CHECK_EQUAL(charge.cpuMillicores, 1000U);
  }

  auto cuda = role;
  cuda.backend = "onnxruntime-cuda";
  cuda.deviceSet = {"cuda:0"};
  const auto cudaCharge = nativeLeaseResourceCharge(cuda);
  BOOST_CHECK_EQUAL(cudaCharge.hostBytes, 12288U);
  BOOST_CHECK_EQUAL(cudaCharge.cpuMillicores, 1000U);
  BOOST_CHECK_EQUAL(nativeLeaseResourceCharge(cuda, 4).cpuMillicores, 1000U);
  const auto binding = nativePlanningDigest("lease");
  const NativeLeaseResourceProof proof{binding, {{"role", cudaCharge}}};
  const auto total = NativeLeaseResourceProof::decode(proof.encode()).total();
  BOOST_CHECK_EQUAL(total.cpuMillicores, 1000U);
  BOOST_CHECK_EQUAL(total.deviceMemoryMiB.at("cuda:0"), 2U);
  auto nicCharge = cudaCharge;
  nicCharge.cpuMillicores = 0;
  nicCharge.nicBytesPerSecond = 750;
  const NativeLeaseResourceProof nicProof{binding, {{"first", nicCharge}, {"second", nicCharge}}};
  const auto nicTotal = NativeLeaseResourceProof::decode(nicProof.encode()).total();
  BOOST_CHECK_EQUAL(nicTotal.nicBytesPerSecond, 1500U);
  BOOST_CHECK_EQUAL(nicTotal.cpuMillicores, 0U);
  const NativeLeaseResourceProof legacyProof{binding, {{"role", {12288, 4096, {}}}}};
  BOOST_CHECK_EQUAL(NativeLeaseResourceProof::decode(legacyProof.encode()).total().cpuMillicores,
                    0U);
  role.maxSourceBytes = 3 * mib;
  role.backend = "onnxruntime-cpu";
  BOOST_CHECK_EQUAL(nativeLeaseResourceCharge(role).hostBytes, 3 * mib + 4096);
  role.requiredDeviceMemoryMb = std::numeric_limits<std::uint64_t>::max();
  BOOST_CHECK_THROW(nativeLeaseResourceCharge(role), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(Spec197DecisionReportsTrainGoodputWithoutCapacityBounds)
{
  const auto f = oracle();
  Input input(f, f.at("cases")[11]);
  auto snapshot = makeV4PlacementSnapshot(
    input, input.roles, NativeJson(std::uint64_t{1'000'000}), true);
  // Force the existing stale-snapshot exit to inspect the same production
  // diagnostic builder without depending on assignment search choices.
  snapshot["expires_at_ms"] = std::uint64_t{199};
  const auto inspect = [&] {
    input.context.placementObservationSnapshot = snapshot;
    input.context.placementObservationSnapshotDigest =
      nativePlanningDigest(nativeCanonicalJson(snapshot));
    const auto proposal = NativeObservationAwarePlacementV4(32, 4096, "network-only")
      .proposeRoles(input.context, input.ackDigest, input.roles, input.offers, 200);
    BOOST_REQUIRE(proposal.placementDecisionV4);
    const auto& decision = *proposal.placementDecisionV4;
    BOOST_CHECK(!decision.contains("chirp_estimates"));
    BOOST_REQUIRE_EQUAL(decision.at("probe_train_estimates").size(), 1U);
    return decision.at("probe_train_estimates")[0];
  };
  auto estimate = inspect();
  BOOST_CHECK_EQUAL(estimate.at("status").get<std::string>(), "MEASURED_GOODPUT");
  BOOST_CHECK_CLOSE(estimate.at("goodput_mbps").get<double>(), 8.0, 0.0001);
  BOOST_CHECK_EQUAL(estimate.at("capacity_status").get<std::string>(), "UNKNOWN");
  BOOST_CHECK(!estimate.contains("lower_mbps"));
  BOOST_CHECK(!estimate.contains("upper_mbps"));
  auto& row = snapshot["eligible_link_observations"][0]["row"];
  row["probe_data_arrival_gaps_ms"] = NativeJson(std::vector<double>(15, 0.04));
  row["probe_rate_status"] = "UNKNOWN";
  row["probe_rate_reason"] = "CLOCK_RESOLUTION";
  row["probe_train_goodput_mbps"] = nullptr;
  estimate = inspect();
  BOOST_CHECK_EQUAL(estimate.at("status").get<std::string>(), "UNKNOWN");
  BOOST_CHECK_EQUAL(estimate.at("reason").get<std::string>(), "CLOCK_RESOLUTION");
  BOOST_CHECK(estimate.at("goodput_mbps").is_null());
  BOOST_CHECK_EQUAL(estimate.at("capacity_status").get<std::string>(), "UNKNOWN");
  row["probe_profile_digest"] = "legacy-profile";
  estimate = inspect();
  BOOST_CHECK_EQUAL(estimate.at("status").get<std::string>(), "UNKNOWN");
  BOOST_CHECK_EQUAL(estimate.at("reason").get<std::string>(), "PROBE_PROFILE_INVALID");
}

BOOST_AUTO_TEST_CASE(Spec197DataFetchCannotScoreOrSuppressDedicatedProbe)
{
  const auto f = oracle();
  Input input(f, f.at("cases")[11]);
  input.context.candidateProviders = {"/provider/a", "/provider/b"};
  input.context.allowedGoodputEdges = {
    NativeJson{{"src_provider", "/provider/a"}, {"dst_provider", "/provider/b"}}};
  input.context.allowedRttPairs = input.context.allowedGoodputEdges;
  auto snapshot = makeV4PlacementSnapshot(
    input, input.roles, NativeJson(std::uint64_t{1'000'000}), true);
  BOOST_REQUIRE_EQUAL(snapshot["eligible_link_observations"].size(), 2U);
  snapshot["eligible_link_observations"].erase(
    snapshot["eligible_link_observations"].begin());
  BOOST_CHECK_EQUAL(snapshot["eligible_link_observations"][0]["row"]
    .at("kind").get<std::string>(), "DATA_FETCH");
  for (const bool cold : {true, false}) {
    auto cacheSnapshot = snapshot;
    for (auto& offer : cacheSnapshot["provider_offers"]) {
      if (cold) {
        offer["values"]["residency_state"] = "KNOWN_EMPTY";
        offer["values"]["residency"] = NativeJson::array();
      }
      else {
        BOOST_REQUIRE_EQUAL(offer["values"]["residency_state"].get<std::string>(),
                            "OBSERVED");
        BOOST_REQUIRE(!offer["values"]["residency"].empty());
        for (const auto& entry : offer["values"]["residency"])
          BOOST_CHECK_EQUAL(entry.at("state").get<std::string>(), "EXACT_LOADED");
      }
    }
    input.context.placementObservationSnapshot = cacheSnapshot;
    input.context.placementObservationSnapshotDigest =
      nativePlanningDigest(nativeCanonicalJson(cacheSnapshot));
    const auto proposal = NativeObservationAwarePlacementV4(32, 4096, "network-only")
      .proposeRoles(input.context, input.ackDigest, input.roles, input.offers, 200);
    BOOST_REQUIRE(proposal.placementProbeIntent);
    // A may ping B. Only B may request the A -> B data train.
    const auto& observers = proposal.placementProbeIntent->observers;
    BOOST_REQUIRE_EQUAL(observers.size(), 2U);
    BOOST_CHECK_EQUAL(observers.front().observerProvider, "/provider/a");
    BOOST_CHECK_EQUAL(observers.front().rttPairs.size(), 1U);
    BOOST_CHECK(observers.front().goodputEdges.empty());
    BOOST_CHECK_EQUAL(observers.back().observerProvider, "/provider/b");
    BOOST_CHECK_EQUAL(observers.back().goodputEdges.size(), 1U);
    BOOST_CHECK(observers.back().rttPairs.empty());
    BOOST_CHECK(!proposal.placementDecisionV4 ||
      proposal.placementDecisionV4->at("status") != "SCORED");
  }
}

BOOST_AUTO_TEST_CASE(Spec196PlacementRequestsOnlyItsMissingDirectedGoodputEdges)
{
  const auto f = oracle();
  Input input(f, f.at("cases")[11]);
  input.context.candidateProviders = {"/provider/a", "/provider/b"};
  input.context.allowedGoodputEdges = {
    NativeJson{{"src_provider", "/provider/a"},
               {"dst_provider", "/provider/b"}}};
  input.context.allowedRttPairs = {
    NativeJson{{"src_provider", "/provider/a"},
               {"dst_provider", "/provider/b"}},
    NativeJson{{"src_provider", "/provider/b"},
               {"dst_provider", "/provider/a"}}};
  const NativeObservationAwarePlacementV4 strategy(32, 4096, "network-only");
  auto snapshot = makeV4PlacementSnapshot(
    input, input.roles, NativeJson(std::uint64_t{1'000'000}), false);
  for (auto& offer : snapshot["provider_offers"]) {
    offer["values"]["residency_state"] = "KNOWN_EMPTY";
    offer["values"]["residency"] = NativeJson::array();
  }
  snapshot["prepared_role_graph"][0]["dependencies"][0]["estimated_bytes"] =
    std::uint64_t{1000};
  input.context.placementObservationSnapshot = snapshot;
  input.context.placementObservationSnapshotDigest = nativePlanningDigest(
    nativeCanonicalJson(snapshot));

  const auto firstPass = strategy.proposeRoles(input.context, input.ackDigest,
    input.roles, input.offers, 200);
  BOOST_REQUIRE(firstPass.placementProbeIntent);
  BOOST_CHECK_NO_THROW(validateNativeRolePlacement(
    firstPass, input.roles, input.offers, 200));
  auto assignedProbe = firstPass;
  assignedProbe.providerByRole.emplace("/LLM/Pipeline/Stage/0", "/provider/a");
  BOOST_CHECK_THROW(validateNativeRolePlacement(
    assignedProbe, input.roles, input.offers, 200), std::invalid_argument);
  BOOST_REQUIRE_EQUAL(firstPass.placementProbeIntent->observers.size(), 2U);
  const auto& pingOnly = firstPass.placementProbeIntent->observers.front();
  BOOST_REQUIRE_EQUAL(pingOnly.rttPairs.size(), 1U);
  BOOST_CHECK_EQUAL(pingOnly.observerProvider, "/provider/a");
  BOOST_CHECK(pingOnly.goodputEdges.empty());
  const auto& requested = firstPass.placementProbeIntent->observers.back();
  BOOST_REQUIRE_EQUAL(requested.goodputEdges.size(), 1U);
  BOOST_REQUIRE_EQUAL(requested.rttPairs.size(), 1U);
  BOOST_CHECK_EQUAL(requested.rttPairs.front().sourceProvider,
                    requested.observerProvider);
  BOOST_CHECK_EQUAL(requested.rttPairs.front().destinationProvider,
                    requested.goodputEdges.front().sourceProvider);
  BOOST_CHECK_EQUAL(requested.observerProvider,
                    requested.goodputEdges.front().destinationProvider);
  BOOST_CHECK_NE(requested.goodputEdges.front().sourceProvider,
                 requested.goodputEdges.front().destinationProvider);

  const auto& edge = requested.goodputEdges.front();
  const auto rosterDigest = nativePlanningDigest(
    nativeCanonicalJson(NativeJson(input.context.candidateProviders)));
  const std::string nonce = "spec196-test-probe-nonce-0001";
  NativeJson scope{
    {"schema", "ndnsf-di-placement-probe-scope-v1"},
    {"request_id", input.context.requestId}, {"attempt", input.context.attempt},
    {"requester_identity", input.context.requesterIdentity},
    {"observer_provider", requested.observerProvider},
    {"service", input.context.serviceName},
    {"provider_roster", input.context.candidateProviders},
    {"roster_digest", rosterDigest},
    {"rtt_pairs", NativeJson::array({NativeJson{
      {"src_provider", requested.rttPairs.front().sourceProvider},
      {"dst_provider", requested.rttPairs.front().destinationProvider}}})},
    {"goodput_edges", NativeJson::array({NativeJson{
      {"src_provider", edge.sourceProvider}, {"dst_provider", edge.destinationProvider}}})},
    {"deadline_ms", input.context.deadlineMs}, {"intent_nonce", nonce}};
  const auto scopeDigest = nativePlanningDigest(nativeCanonicalJson(scope));
  const auto bootFor = [&snapshot](const std::string& provider) {
    for (const auto& offer : snapshot["provider_offers"])
      if (offer.at("provider").get<std::string>() == provider)
        return offer.at("boot_epoch").get<std::string>();
    return std::string{};
  };
  NativePlacementProbeRoundV1 round;
  round.intent = *firstPass.placementProbeIntent;
  // No response from the RTT-only observer must leave that direction unknown.
  round.intentNonceByObserver.emplace(pingOnly.observerProvider, "spec196-ping-only-nonce");
  round.intentNonceByObserver.emplace(requested.observerProvider, nonce);
  round.responseByObserver.emplace(requested.observerProvider, NativeJson{
    {"schema", "ndnsf-di-placement-probe-response-v1"},
    {"request_id", input.context.requestId}, {"attempt", input.context.attempt},
    {"requester_identity", input.context.requesterIdentity},
    {"observer_provider", requested.observerProvider},
    {"service", input.context.serviceName},
    {"observer_boot_epoch", bootFor(requested.observerProvider)},
    {"scope_digest", scopeDigest}, {"intent_nonce", nonce},
    {"deadline_ms", input.context.deadlineMs}, {"completed_at_ms", std::uint64_t{200}},
    {"requested_rtt_count", std::uint64_t{1}},
    {"requested_goodput_count", std::uint64_t{1}},
    {"omitted_rtt_count", std::uint64_t{0}},
    {"omitted_goodput_count", std::uint64_t{0}},
    {"observations", NativeJson::array({
      NativeJson{{"observer", requested.observerProvider},
        {"target", edge.sourceProvider}, {"kind", "active_probe_rtt"},
        {"value", 100.0}, {"observed_at_ms", std::uint64_t{200}},
        {"expires_at_ms", std::uint64_t{900}},
        {"peer_boot_epoch", bootFor(edge.sourceProvider)},
        {"target_signature_validated", true},
        {"data_name", "/provider/a/NDNSF-DI/probe/unique-rtt-data"}},
      NativeJson{{"observer", requested.observerProvider},
        {"target", edge.sourceProvider}, {"kind", "active_probe_goodput"},
        {"value", 8.0}, {"observed_at_ms", std::uint64_t{200}},
        {"expires_at_ms", std::uint64_t{900}},
        {"peer_boot_epoch", bootFor(edge.sourceProvider)},
        {"data_name", "/provider/a/NDNSF-DI/probe/unique-goodput-data"},
        {"train_complete", true}, {"target_signature_validated", true},
        {"probe_profile_validated", true},
        {"sent_segments", std::uint64_t{16}},
        {"received_segments", std::uint64_t{16}},
        {"payload_bytes", std::uint64_t{69000}}, {"elapsed_ms", 69.0},
        {"profile_digest", ndn_service_framework::NETWORK_PROBE_TRAIN_PROFILE_DIGEST},
        {"probe_source_timing_validated", true},
        {"probe_source_send_gaps_ms", NativeJson(std::vector<double>(14, 0.01))},
        {"probe_train_goodput_mbps", 8.0},
        {"probe_rate_status", "MEASURED_GOODPUT"},
        {"probe_rate_reason", "MEASURED_WARMED_PACKET_TRAIN"},
        {"probe_rtt_ms", NativeJson(std::vector<double>(16, 1.3))},
        {"probe_interest_gaps_ms", NativeJson(std::vector<double>(15, 0.01))},
        {"probe_data_arrival_gaps_ms", NativeJson(std::vector<double>(15, 4.096))},
        {"probe_data_wire_bytes", NativeJson(std::vector<std::uint64_t>(16, 4400))}}})}});
  const NativePlacementObservationSnapshotV4 typedSnapshot{
    snapshot, nativePlanningDigest(nativeCanonicalJson(snapshot)),
    snapshot.at("captured_at_ms").get<std::uint64_t>(),
    snapshot.at("expires_at_ms").get<std::uint64_t>()};
  auto merged = mergeNativePlacementProbeRoundV1(
    typedSnapshot, round, input.context, 200);
  auto verifiedContext = input.context;
  verifiedContext.placementProbeRoundCompleted = true;
  verifiedContext.placementObservationSnapshot = merged.value;
  verifiedContext.placementObservationSnapshotDigest = merged.digest;
  const auto verifiedPlan = strategy.proposeRoles(verifiedContext,
    input.ackDigest, input.roles, input.offers, 200);
  BOOST_REQUIRE(verifiedPlan.placementDecisionV4);
  BOOST_CHECK_EQUAL(verifiedPlan.placementDecisionV4->at("status")
    .get<std::string>(), "SCORED");
  BOOST_REQUIRE_EQUAL(verifiedPlan.placementDecisionV4->at("edge_costs").size(), 1U);
  BOOST_CHECK_EQUAL(verifiedPlan.placementDecisionV4->at("edge_costs")[0]
    .at("rate_method").get<std::string>(), "ACTIVE_PROBE_GOODPUT");
  const auto rejectForgedMetadata = [&] (const char* field, NativeJson value) {
    auto forged = round;
    forged.responseByObserver.at(requested.observerProvider)["observations"][1][field] =
      std::move(value);
    BOOST_CHECK_MESSAGE(mergeNativePlacementProbeRoundV1(
      typedSnapshot, forged, input.context, 200).value.at("eligible_link_observations").empty(),
      "forged field=" << field);
  };
  rejectForgedMetadata("probe_train_goodput_mbps", 16.0);
  rejectForgedMetadata("probe_rate_status", "UNKNOWN");
  rejectForgedMetadata("probe_rate_reason", "UNBOUND_RATE");
  rejectForgedMetadata("probe_source_send_gaps_ms", NativeJson::array({-1.0, 0.01}));
  rejectForgedMetadata("probe_source_send_gaps_ms", NativeJson::array({500.001, 0.01}));
  rejectForgedMetadata("probe_source_send_gaps_ms", NativeJson::array({0.01}));
  BOOST_CHECK(selectNativePlacementProbeRemeasurementV1(input.context, round, 200).observers.empty());
  auto unstable = round;
  auto& unstableRow = unstable.responseByObserver.at(requested.observerProvider)["observations"][1];
  auto gaps = std::vector<double>(15, 4.096);
  constexpr auto half = ndn_service_framework::NETWORK_PROBE_WARMED_MEASURED_SEGMENTS / 2;
  for (std::size_t i = 0; i < half; ++i)
    gaps[ndn_service_framework::NETWORK_PROBE_WARMED_START + half + i] *= 3;
  unstableRow["probe_data_arrival_gaps_ms"] = gaps;
  unstableRow["probe_train_goodput_mbps"] = nullptr;
  unstableRow["probe_rate_status"] = "UNKNOWN";
  unstableRow["probe_rate_reason"] = "ARRIVAL_DISPERSION_UNSTABLE";
  // A fully validated, unstable train still carries a usable payload span.
  auto spanContext = verifiedContext;
  spanContext.placementObservationSnapshot = mergeNativePlacementProbeRoundV1(
    typedSnapshot, unstable, input.context, 200).value;
  NativeJointSplitPlacementRequest joint;
  for (const auto& name : {edge.sourceProvider, edge.destinationProvider}) {
    NativeJointProviderProfile peer;
    peer.provider = name;
    peer.hostMemoryBytes = peer.stagingBytes = 1ULL << 30;
    peer.cpuMillicores = peer.roleCpuMillicores = 1000;
    peer.prefillMsPerLayer = peer.decodeMsPerLayer = 1;
    joint.providers.push_back(peer);
  }
  bindJointPlacementLinks(joint, spanContext, 200);
  BOOST_REQUIRE_EQUAL(joint.edges.size(), 1U);
  BOOST_CHECK_CLOSE(joint.edges.at({edge.sourceProvider, edge.destinationProvider}).bandwidthMbps,
                    8.0, 1e-6);
  bindJointPlacementLinks(joint, spanContext, 901);
  BOOST_CHECK(joint.edges.empty());

  const auto remeasurement = selectNativePlacementProbeRemeasurementV1(input.context, unstable, 200);
  BOOST_REQUIRE_EQUAL(remeasurement.observers.size(), 1U);
  BOOST_CHECK_EQUAL(remeasurement.observers.front().observerProvider, requested.observerProvider);
  BOOST_CHECK_EQUAL(remeasurement.observers.front().goodputEdges.size(), requested.goodputEdges.size());
  BOOST_CHECK_EQUAL(remeasurement.observers.front().rttPairs.size(), requested.rttPairs.size());
  auto dominated = unstable;
  auto& dominatedRow = dominated.responseByObserver.at(requested.observerProvider)["observations"][1];
  gaps.assign(15, 4.096);
  gaps[ndn_service_framework::NETWORK_PROBE_WARMED_START] = 60.0;
  dominatedRow["probe_data_arrival_gaps_ms"] = gaps;
  dominatedRow["probe_rate_reason"] = "ARRIVAL_GAP_DOMINATED";
  const auto dominatedRetry =
    selectNativePlacementProbeRemeasurementV1(input.context, dominated, 200);
  BOOST_REQUIRE_EQUAL(dominatedRetry.observers.size(), 1U);
  BOOST_CHECK_EQUAL(dominatedRetry.observers.front().observerProvider, requested.observerProvider);
  dominatedRow["probe_data_arrival_gaps_ms"] = std::vector<double>(15, 0.05);
  dominatedRow["probe_rate_reason"] = "CLOCK_RESOLUTION";
  const auto clockRetry = selectNativePlacementProbeRemeasurementV1(input.context, dominated, 200);
  BOOST_REQUIRE_EQUAL(clockRetry.observers.size(), 1U);
  BOOST_CHECK_EQUAL(clockRetry.observers.front().observerProvider, requested.observerProvider);
  auto forgedRetry = unstable;
  forgedRetry.responseByObserver.at(requested.observerProvider)["observations"][1]
    ["probe_source_timing_validated"] = false;
  BOOST_CHECK(selectNativePlacementProbeRemeasurementV1(input.context, forgedRetry, 200).observers.empty());
  auto wrongNonce = unstable;
  wrongNonce.responseByObserver.at(requested.observerProvider)["intent_nonce"] = "foreign";
  BOOST_CHECK(selectNativePlacementProbeRemeasurementV1(input.context, wrongNonce, 200).observers.empty());
  auto missingRow = unstable;
  missingRow.responseByObserver.at(requested.observerProvider)["observations"].erase(0);
  missingRow.responseByObserver.at(requested.observerProvider)["omitted_rtt_count"] = std::uint64_t{1};
  BOOST_CHECK(selectNativePlacementProbeRemeasurementV1(input.context, missingRow, 200).observers.empty());
  BOOST_CHECK(selectNativePlacementProbeRemeasurementV1(input.context, unstable,
    input.context.deadlineMs).observers.empty());
  auto invalidGoodputProfile = round;
  invalidGoodputProfile.responseByObserver.at(requested.observerProvider)
    ["observations"][1]["probe_profile_validated"] = false;
  auto& invalidMetadata = invalidGoodputProfile.responseByObserver.at(requested.observerProvider)
    ["observations"][1];
  invalidMetadata["probe_train_goodput_mbps"] = nullptr;
  invalidMetadata["probe_rate_status"] = "UNKNOWN";
  invalidMetadata["probe_rate_reason"] = "SOURCE_TIMING_UNVERIFIED";
  const auto partial = mergeNativePlacementProbeRoundV1(
    typedSnapshot, invalidGoodputProfile, input.context, 200);
  BOOST_REQUIRE_EQUAL(partial.value.at("eligible_link_observations").size(), 2U);
  BOOST_CHECK_EQUAL(partial.value.at("eligible_link_observations")[0]
                      .at("row").at("kind").get<std::string>(),
                    "ACTIVE_PROBE_RTT");
  BOOST_CHECK_EQUAL(partial.value.at("eligible_link_observations")[0]
                      .at("row").at("rtt_ms").get<double>(), 100.0);
  const auto& measuredRow = partial.value.at("eligible_link_observations")[1].at("row");
  BOOST_CHECK_EQUAL(measuredRow.at("kind").get<std::string>(), "ACTIVE_PROBE_GOODPUT");
  BOOST_CHECK(measuredRow.at("probe_signature_valid").get<bool>());
  BOOST_CHECK(!measuredRow.at("probe_profile_validated").get<bool>());
  auto sampledContext = input.context;
  sampledContext.placementProbeRoundCompleted = true;
  sampledContext.placementObservationSnapshot = partial.value;
  sampledContext.placementObservationSnapshotDigest = partial.digest;
  bindJointPlacementLinks(joint, sampledContext, 200);
  BOOST_CHECK(joint.edges.empty());
  const auto sampledPlan = strategy.proposeRoles(sampledContext,
    input.ackDigest, input.roles, input.offers, 200);
  BOOST_REQUIRE(sampledPlan.placementDecisionV4);
  BOOST_CHECK_EQUAL(sampledPlan.placementDecisionV4->at("status")
                      .get<std::string>(), "BASELINE_FALLBACK");
  auto unauthenticatedGoodput = invalidGoodputProfile;
  unauthenticatedGoodput.responseByObserver.at(requested.observerProvider)
    ["observations"][1]["target_signature_validated"] = false;
  BOOST_CHECK(mergeNativePlacementProbeRoundV1(typedSnapshot, unauthenticatedGoodput,
    input.context, 200).value.at("eligible_link_observations").empty());
  auto truncatedGoodput = invalidGoodputProfile;
  truncatedGoodput.responseByObserver.at(requested.observerProvider)
    ["observations"][1]["received_segments"] = std::uint64_t{3};
  BOOST_CHECK(mergeNativePlacementProbeRoundV1(typedSnapshot, truncatedGoodput,
    input.context, 200).value.at("eligible_link_observations").empty());
  auto underreportedRound = round;
  underreportedRound.responseByObserver.at(requested.observerProvider)
    ["observations"] = NativeJson::array();
  const auto underreported = mergeNativePlacementProbeRoundV1(
    typedSnapshot, underreportedRound, input.context, 200);
  BOOST_CHECK(underreported.value.at("eligible_link_observations").empty());
  auto unauthenticatedRtt = round;
  unauthenticatedRtt.responseByObserver.at(requested.observerProvider)
    ["observations"][0]["target_signature_validated"] = false;
  const auto rejectedRtt = mergeNativePlacementProbeRoundV1(
    typedSnapshot, unauthenticatedRtt, input.context, 200);
  BOOST_CHECK(rejectedRtt.value.at("eligible_link_observations").empty());
  auto unavailableContext = input.context;
  unavailableContext.placementProbeRoundCompleted = true;
  unavailableContext.placementObservationSnapshot = rejectedRtt.value;
  unavailableContext.placementObservationSnapshotDigest = nativePlanningDigest(
    nativeCanonicalJson(rejectedRtt.value));
  const auto unavailablePlan = strategy.proposeRoles(unavailableContext,
    input.ackDigest, input.roles, input.offers, 200);
  BOOST_REQUIRE(unavailablePlan.placementDecisionV4);
  BOOST_CHECK_EQUAL(unavailablePlan.placementDecisionV4->at("status")
                      .get<std::string>(), "BASELINE_FALLBACK");
  BOOST_CHECK_EQUAL(unavailablePlan.placementDecisionV4->at("edge_costs").size(), 0U);
  input.context.placementProbeRoundCompleted = true;
  input.context.placementObservationSnapshot = merged.value;
  input.context.placementObservationSnapshotDigest = nativePlanningDigest(
    nativeCanonicalJson(merged.value));
  const auto finalPass = strategy.proposeRoles(input.context, input.ackDigest,
    input.roles, input.offers, 200);
  BOOST_CHECK(!finalPass.placementProbeIntent);
  BOOST_REQUIRE(finalPass.placementDecisionV4);
  BOOST_CHECK_EQUAL(finalPass.placementDecisionV4->at("status").get<std::string>(), "SCORED");
  BOOST_REQUIRE_EQUAL(finalPass.placementDecisionV4->at("edge_costs").size(), 1U);
  BOOST_CHECK_EQUAL(finalPass.placementDecisionV4->at("edge_costs")[0]
                      .at("rate_method").get<std::string>(), "ACTIVE_PROBE_GOODPUT");
  BOOST_CHECK_EQUAL(finalPass.placementDecisionV4->at("edge_costs")[0]
                      .at("round_trip_ms").get<double>(), 100.0);
  BOOST_CHECK_EQUAL(finalPass.placementDecisionV4->at("edge_costs")[0]
                      .at("transfer_ms").get<double>(), 100.0);
}

BOOST_AUTO_TEST_CASE(Spec196ProbesCandidateLinkWhenTransferSizeIsUnknown)
{
  const auto f = oracle();
  Input input(f, f.at("cases")[11]);
  input.context.candidateProviders = {"/provider/a", "/provider/b"};
  input.context.allowedGoodputEdges = {
    NativeJson{{"src_provider", "/provider/a"},
               {"dst_provider", "/provider/b"}},
    NativeJson{{"src_provider", "/provider/b"},
               {"dst_provider", "/provider/a"}}};
  const NativeObservationAwarePlacementV4 strategy;
  auto snapshot = makeV4PlacementSnapshot(
    input, input.roles, NativeJson(std::uint64_t{1'000'000}), false);
  auto& dependency = snapshot["prepared_role_graph"][0]["dependencies"][0];
  dependency["estimated_bytes"] = nullptr;
  dependency["estimated_bytes_source"] = nullptr;
  input.context.placementObservationSnapshot = snapshot;
  input.context.placementObservationSnapshotDigest = nativePlanningDigest(
    nativeCanonicalJson(snapshot));

  const auto firstPass = strategy.proposeRoles(input.context, input.ackDigest,
    input.roles, input.offers, 200);
  BOOST_REQUIRE(firstPass.placementProbeIntent);
  BOOST_REQUIRE_EQUAL(firstPass.placementProbeIntent->observers.size(), 2U);
  for (const auto& observer : firstPass.placementProbeIntent->observers)
    BOOST_REQUIRE_EQUAL(observer.goodputEdges.size(), 1U);

  input.context.placementProbeRoundCompleted = true;
  const auto finalPass = strategy.proposeRoles(input.context, input.ackDigest,
    input.roles, input.offers, 200);
  BOOST_CHECK(!finalPass.placementProbeIntent);
  BOOST_REQUIRE(finalPass.placementDecisionV4);
  BOOST_CHECK_EQUAL(finalPass.placementDecisionV4->at("status").get<std::string>(),
                    "BASELINE_FALLBACK");
  BOOST_CHECK_EQUAL(finalPass.placementDecisionV4->at("fallback_reason")
                      .get<std::string>(), "TRANSFER_BYTES_UNKNOWN");
}

BOOST_AUTO_TEST_CASE(CompetingV4PlacementsMeasureBothDirectionsAndFollowGoodput)
{
  const auto f = oracle();
  Input input(f, f.at("cases")[11]);
  input.context.candidateProviders = {"/provider/a", "/provider/b"};
  input.context.allowedGoodputEdges = {
    NativeJson{{"src_provider", "/provider/a"}, {"dst_provider", "/provider/b"}},
    NativeJson{{"src_provider", "/provider/b"}, {"dst_provider", "/provider/a"}}};
  const NativeObservationAwarePlacementV4 strategy(32, 4096, "network-only");
  auto snapshot = makeV4PlacementSnapshot(
    input, input.roles, NativeJson(std::uint64_t{1'000'000}), false);
  const auto choose = [&] (const NativeJson& facts) {
    input.context.placementObservationSnapshot = facts;
    input.context.placementObservationSnapshotDigest = nativePlanningDigest(nativeCanonicalJson(facts));
    return strategy.proposeRoles(input.context, input.ackDigest, input.roles, input.offers, 200);
  };
  const auto cold = choose(snapshot);
  BOOST_REQUIRE(cold.placementProbeIntent);
  BOOST_REQUIRE_EQUAL(cold.placementProbeIntent->observers.size(), 2U);
  for (const auto& observer : cold.placementProbeIntent->observers) {
    BOOST_REQUIRE_EQUAL(observer.goodputEdges.size(), 1U);
    BOOST_CHECK_EQUAL(observer.goodputEdges.front().destinationProvider, observer.observerProvider);
  }

  auto measured = makeV4PlacementSnapshot(
    input, input.roles, NativeJson(std::uint64_t{1'000'000}), true);
  auto& observations = measured.at("eligible_link_observations");
  auto reverse = observations.front();
  reverse["row"]["src_peer"] = reverse["src_peer"] = "/provider/b";
  reverse["row"]["observer_peer"] = reverse["row"]["dst_peer"] =
    reverse["dst_peer"] = "/provider/a";
  const auto setGoodput = [] (NativeJson& observation, double mbps) {
    auto& row = observation.at("row");
    row["probe_train_goodput_mbps"] = mbps;
    row["probe_data_arrival_gaps_ms"] = std::vector<double>(15, 32.768 / mbps);
  };
  setGoodput(reverse, 4.0);
  observations.push_back(std::move(reverse));
  input.context.placementProbeRoundCompleted = true;
  const auto first = choose(measured);
  BOOST_REQUIRE(first.placementDecisionV4);
  BOOST_CHECK_EQUAL(first.placementDecisionV4->at("status"), "SCORED");
  const auto rank0 = input.roles.front().role + "#0";
  BOOST_CHECK_EQUAL(first.providerByRole.at(rank0), "/provider/a");
  BOOST_CHECK_EQUAL(first.placementDecisionV4->at("data_flow_critical_path_ms"), 1000.0);
  setGoodput(observations.front(), 2.0);
  const auto second = choose(measured);
  BOOST_REQUIRE(second.placementDecisionV4);
  BOOST_CHECK_EQUAL(second.placementDecisionV4->at("status"), "SCORED");
  BOOST_CHECK_EQUAL(second.providerByRole.at(rank0), "/provider/b");
  BOOST_CHECK_EQUAL(second.placementDecisionV4->at("data_flow_critical_path_ms"), 2000.0);
  BOOST_CHECK(!second.placementProbeIntent);

  // At equal rates the transfer estimate exceeds either RTT. Ping must still
  // break the tie without double-counting the packet train or using ACK RTT.
  setGoodput(observations.front(), 4.0);
  input.context.allowedRttPairs = input.context.allowedGoodputEdges;
  input.context.placementProbeRoundCompleted = false;
  const auto pingOnly = choose(measured);
  BOOST_REQUIRE(pingOnly.placementProbeIntent);
  BOOST_REQUIRE_EQUAL(pingOnly.placementProbeIntent->observers.size(), 2U);
  for (const auto& observer : pingOnly.placementProbeIntent->observers) {
    BOOST_CHECK(observer.goodputEdges.empty());
    BOOST_REQUIRE_EQUAL(observer.rttPairs.size(), 1U);
    BOOST_CHECK_EQUAL(observer.rttPairs.front().sourceProvider, observer.observerProvider);
  }
  input.context.placementProbeRoundCompleted = true;
  const auto ping = [&](std::size_t observer, std::size_t target, double ms) {
    const auto& from = measured.at("provider_offers").at(observer);
    const auto& to = measured.at("provider_offers").at(target);
    return NativeJson{{"reported_by", from.at("provider")}, {"row", {
      {"kind", "ACTIVE_PROBE_RTT"}, {"direction_semantics", "REQUESTER_RESPONDER_ROUND_TRIP"},
      {"observer_peer", from.at("provider")}, {"observer_boot_epoch", from.at("boot_epoch")},
      {"src_peer", from.at("provider")}, {"src_boot_epoch", from.at("boot_epoch")},
      {"dst_peer", to.at("provider")}, {"dst_boot_epoch", to.at("boot_epoch")},
      {"captured_at_ms", 190U}, {"expires_at_ms", 300U}, {"rtt_ms", ms},
      {"source_digest", nativePlanningDigest("peer-ping-" + std::to_string(observer))}}}};
  };
  observations.push_back(ping(0, 1, 3.0));
  observations.push_back(ping(1, 0, 30.0));
  const auto lower = choose(measured);
  BOOST_CHECK_EQUAL(lower.providerByRole.at(rank0), "/provider/b");
  BOOST_REQUIRE(lower.placementDecisionV4);
  BOOST_CHECK_EQUAL(lower.placementDecisionV4->at("peer_rtt_max_ms"), 3.0);
  BOOST_CHECK_EQUAL(lower.placementDecisionV4->at("edge_costs")[0].at("round_trip_ms"), 3.0);
  auto pingWithoutRate = measured;
  auto& rows = pingWithoutRate["eligible_link_observations"];
  rows.erase(rows.begin(), rows.end() - 2);
  const auto degraded = choose(pingWithoutRate);
  BOOST_CHECK_EQUAL(degraded.providerByRole.at(rank0), "/provider/b");
  BOOST_REQUIRE(degraded.placementDecisionV4);
  BOOST_CHECK_EQUAL(degraded.placementDecisionV4->at("status"), "BASELINE_FALLBACK");
  BOOST_CHECK(degraded.placementDecisionV4->at("score_ms").is_null());
  observations.back()["row"]["rtt_ms"] = 1.0;
  BOOST_CHECK_EQUAL(choose(measured).providerByRole.at(rank0), "/provider/a");
  observations.back()["row"]["dst_boot_epoch"] = "old-boot";
  BOOST_CHECK_EQUAL(choose(measured).providerByRole.at(rank0), "/provider/b");
  observations.back() = ping(1, 0, 1.0);
  observations.back()["row"]["expires_at_ms"] = 200U;
  BOOST_CHECK_EQUAL(choose(measured).providerByRole.at(rank0), "/provider/b");
}

BOOST_AUTO_TEST_CASE(Spec194V4ExpandsStageDependenciesAcrossRanks)
{
  const auto f = oracle();
  Input input(f, f.at("cases")[11]);
  const auto producerStage = input.roles.front().role;
  const std::string consumerStage = "/LLM/Pipeline/Stage/1";
  NativeOfferAdmission admission(f.at("policy").dump(),
    {{f.at("key_id").get<std::string>(), f.at("public_pem").get<std::string>()}},
    f.at("candidate"));
  input.offers.clear();
  for (auto& ack : input.acks) {
    const auto originalPayload = ack.ack.getPayload();
    const std::string originalWire(originalPayload.begin(), originalPayload.end());
    const auto wire = resignOfferAcceptingRole(originalWire, consumerStage);
    ndn::Buffer payload(wire.begin(), wire.end());
    ack.ack.setPayload(payload, payload.size());
    ack.authenticationEvidence.wireDigest = nativePlanningDigest(wire);
    input.offers.push_back(admission.verify(ack, input.context, 200));
  }

  auto roles = input.roles;
  for (auto role : input.roles) {
    role.role = consumerStage;
    role.selectedRole = consumerStage;
    roles.push_back(std::move(role));
  }
  auto snapshot = makeV4PlacementSnapshot(
    input, roles, NativeJson(std::uint64_t{1'000'000}), true);
  auto& candidateGraph = snapshot["prepared_role_graph"][0];
  candidateGraph["stage_order"] = NativeJson::array({producerStage, consumerStage});
  candidateGraph["node_roles"] = NativeJson{
    {"producer-node", producerStage}, {"consumer-node", consumerStage}};
  candidateGraph["dependencies"] = NativeJson::array({NativeJson{
    {"producer_role", producerStage}, {"consumer_role", consumerStage},
    {"tensors", {"hidden"}}, {"estimated_bytes", std::uint64_t{1'000'000}},
    {"estimated_bytes_source", "graph-tensor-contract"},
    {"expected_segments", std::uint64_t{1}}, {"operation_kind", "ACTIVATION"}}});
  input.context.placementObservationSnapshot = snapshot;
  input.context.placementObservationSnapshotDigest = nativePlanningDigest(
    nativeCanonicalJson(snapshot));
  for (const auto& role : roles) {
    input.context.preferredProvidersByRole[role.role + "#" +
      std::to_string(role.rank)] = role.role == producerStage ?
        "/provider/a" : "/provider/b";
  }

  const auto proposal = NativeObservationAwarePlacementV4().proposeRoles(
    input.context, input.ackDigest, roles, input.offers, 200);
  BOOST_REQUIRE(proposal.placementDecisionV4);
  BOOST_CHECK_EQUAL(proposal.placementDecisionV4->at("status").get<std::string>(), "SCORED");
  BOOST_CHECK_EQUAL(proposal.providerByRole.at(producerStage + "#0"), "/provider/a");
  BOOST_CHECK_EQUAL(proposal.providerByRole.at(producerStage + "#1"), "/provider/a");
  BOOST_CHECK_EQUAL(proposal.providerByRole.at(consumerStage + "#0"), "/provider/b");
  BOOST_CHECK_EQUAL(proposal.providerByRole.at(consumerStage + "#1"), "/provider/b");
  BOOST_REQUIRE_EQUAL(proposal.placementDecisionV4->at("edge_costs").size(), 4U);
  for (const auto& edgeCost : proposal.placementDecisionV4->at("edge_costs")) {
    BOOST_CHECK_EQUAL(edgeCost.at("rate_method").get<std::string>(), "ACTIVE_PROBE_GOODPUT");
    BOOST_CHECK_EQUAL(edgeCost.at("transfer_ms").get<double>(), 1000.0);
  }
  BOOST_CHECK_EQUAL(
    proposal.placementDecisionV4->at("data_flow_critical_path_ms").get<double>(), 1000.0);
  BOOST_CHECK_EQUAL(proposal.placementDecisionV4->at("score_ms").get<double>(), 1010.0);
  BOOST_CHECK_NO_THROW(validateNativeRolePlacement(proposal, roles, input.offers, 200));
}

BOOST_AUTO_TEST_CASE(Spec194V4HonorsPreferredProviderAndDeviceReservations)
{
  const auto f = oracle();
  Input input(f, f.at("cases")[11]);
  auto roles = input.roles;
  for (auto& role : roles)
    role.requiredDeviceMemoryMb = 3072;
  const auto snapshot = makeV4PlacementSnapshot(
    input, roles, NativeJson(std::uint64_t{1'000'000}), true);
  input.context.placementObservationSnapshot = snapshot;
  input.context.placementObservationSnapshotDigest = nativePlanningDigest(
    nativeCanonicalJson(snapshot));
  for (const auto& role : roles)
    input.context.preferredProvidersByRole[
      role.role + "#" + std::to_string(role.rank)] = "/provider/a";

  const auto proposal = NativeObservationAwarePlacementV4().proposeRoles(
    input.context, input.ackDigest, roles, input.offers, 200);
  BOOST_REQUIRE(proposal.placementDecisionV4);
  BOOST_CHECK_EQUAL(proposal.placementDecisionV4->at("status").get<std::string>(), "SCORED");
  BOOST_REQUIRE_EQUAL(proposal.roles.size(), 2U);
  BOOST_CHECK_EQUAL(proposal.providerByRole.at(roles.front().role + "#0"), "/provider/a");
  BOOST_CHECK_EQUAL(proposal.providerByRole.at(roles.back().role + "#1"), "/provider/a");
  BOOST_REQUIRE_EQUAL(proposal.roles[0].deviceSet.size(), 1U);
  BOOST_REQUIRE_EQUAL(proposal.roles[1].deviceSet.size(), 1U);
  BOOST_CHECK_NE(proposal.roles[0].deviceSet.front(), proposal.roles[1].deviceSet.front());
  BOOST_CHECK_NO_THROW(validateNativeRolePlacement(proposal, roles, input.offers, 200));
}
BOOST_AUTO_TEST_CASE(TensorRepresentationCommitsToSemanticsNotTransport)
{
  NativeTensorSemanticFacts facts;
  facts.requestId = "/lab/request/5";
  facts.attempt = 1;
  facts.round = 2;
  facts.index = 1;
  facts.phase = "continuation";
  facts.role = "S1R0";
  facts.step = "mlp-7";
  facts.layerBegin = 7;
  facts.layerEnd = 14;
  facts.port = "out";
  facts.operation = "PARTIAL";
  facts.rank = 1;
  facts.microbatch = 0;
  facts.tensorId = "partial";
  facts.tensorDigest = "sha256:" + std::string(64, 'a');
  facts.layoutDigest = "sha256:" + std::string(64, 'b');
  facts.targetLayoutDigest = "sha256:" + std::string(64, 'c');
  facts.securityProfile = "NDNSF_DATA_V1";
  const auto base = computeTensorRepresentationCommitment(facts);
  BOOST_CHECK_EQUAL(base.size(), 64U);

  // Every semantic fact changes the commitment.
  const std::vector<std::pair<std::string, std::function<void(NativeTensorSemanticFacts&)>>> mutations{
    {"step", [](auto& f) { f.step = "mlp-8"; }},
    {"port", [](auto& f) { f.port = "in"; }},
    {"role", [](auto& f) { f.role = "S0R0"; }},
    {"round", [](auto& f) { f.round = 3; }},
    {"index", [](auto& f) { f.index = 2; }},
    {"phase", [](auto& f) { f.phase = "prefill"; }},
    {"layers", [](auto& f) { f.layerEnd = 15; }},
    {"operation", [](auto& f) { f.operation = "ACTIVATION"; }},
    {"rank", [](auto& f) { f.rank = 0; }},
    {"batch", [](auto& f) { f.microbatch = 1; }},
    {"tensor", [](auto& f) { f.tensorId = "other"; }},
    {"tensor digest", [](auto& f) { f.tensorDigest = "sha256:" + std::string(64, 'd'); }},
    {"layout", [](auto& f) { f.layoutDigest = "sha256:" + std::string(64, 'e'); }},
    {"target layout", [](auto& f) { f.targetLayoutDigest = "sha256:" + std::string(64, 'f'); }},
    {"profile", [](auto& f) { f.securityProfile = "OTHER"; }},
    // Framing facts change how the object becomes original packets, so they are part of the representation.
    {"segments", [](auto& f) { f.segmentCount = 9; }},
    {"bundle", [](auto& f) { f.bundleTensorNamesDigest = std::string(64, '9'); }},
    {"inline", [](auto& f) { f.inlineFirstSegment = 1; }}};
  for (const auto& mutation : mutations) {
    auto changed = facts;
    mutation.second(changed);
    BOOST_CHECK_MESSAGE(computeTensorRepresentationCommitment(changed) != base,
                        "commitment did not change for " + mutation.first);
  }
}

BOOST_AUTO_TEST_CASE(TensorObjectNameUsesTheN5SchemaWhenCoordinatesAreSet)
{
  NativeTensorEndpointV3 endpoint;
  endpoint.producerNamespace = "/lab/provider";
  endpoint.requester = "/lab/user";
  endpoint.requestId = "/lab/request/7";
  endpoint.attempt = 1;
  endpoint.planDigest = "sha256:" + std::string(64, 'e');
  endpoint.groupId = "group";
  endpoint.groupEpoch = "epoch";
  endpoint.consumerRole = "region";
  endpoint.consumerRoles = {"region"};
  endpoint.noProgressDeadlineMs = 1000;
  endpoint.hardDeadlineMs = 2000;
  endpoint.operation = "TENSOR_PARTIAL";
  endpoint.round = 3;
  endpoint.namingOperationStride = 2;
  endpoint.sourceKind = "ROLE";
  endpoint.producerRole = "mlp-13";
  endpoint.producerRank = 1;
  endpoint.microbatch = 0;
  endpoint.tensorId = "partial";
  endpoint.tensorDigest = "sha256:" + std::string(64, 'a');
  endpoint.layoutDigest = "sha256:" + std::string(64, 'b');
  endpoint.targetLayoutDigest = "sha256:" + std::string(64, 'c');
  endpoint.manifestDigest = "sha256:" + std::string(64, 'd');
  endpoint.securityProfile = "profile";
  endpoint.segmentCount = 1;
  const auto sealEndpoint = [](NativeTensorEndpointV3& value) {
    auto identity = nativeEndpointJson(value);
    identity.erase("endpoint_digest");
    identity.erase("consumer_role");
    value.endpointDigest = nativePlanningDigest(nativeCanonicalJson(identity));
  };
  sealEndpoint(endpoint);

  // An endpoint without coordinates keeps the legacy schema.
  const auto legacy = ndn::Name(tensorObjectNamePrefix(endpoint));
  BOOST_CHECK(legacy[-18] == ndn::name::Component("REQUEST"));

  endpoint.namingStepId = "mlp-13";
  endpoint.namingLayerBegin = 14;
  endpoint.namingLayerEnd = 28;
  endpoint.namingPortId = "partial";
  sealEndpoint(endpoint);
  const auto name = ndn::Name(tensorObjectNamePrefix(endpoint));
  const auto uri = name.toUri(ndn::name::UriFormat::CANONICAL);
  BOOST_TEST_MESSAGE("N5 NAME " << uri);
  const auto expectedPrefix = ndn::Name("/lab/provider/NDNSF-DI/tensor/request").append(
    ndn::name::Component(endpoint.requestId));
  BOOST_CHECK(expectedPrefix.isPrefixOf(name));
  const auto at = [&name](const std::string& marker) {
    for (std::size_t index = 0; index + 1 < name.size(); ++index)
      if (name[index] == ndn::name::Component(marker))
        return name[index + 1];
    return ndn::name::Component();
  };
  BOOST_CHECK(at("phase") == ndn::name::Component("continuation"));
  BOOST_CHECK(at("round") == ndn_service_framework::makeNamingDecimalComponent(1));  // round 3 with stride 2 -> epoch 1
  BOOST_CHECK(at("step") == ndn::name::Component("mlp-13"));
  BOOST_CHECK(at("port") == ndn::name::Component("partial"));
  BOOST_CHECK_EQUAL(name[-2].toUri(), std::string("rep"));
  BOOST_CHECK_EQUAL(name[-1].value_size(), 32U);

  auto longCoordinates = endpoint;
  const std::string longId = "vae/split/chunk-0/decoder/decoder.upsamples.10/norm1/rank-0/statistics/rank-0";
  longCoordinates.namingStepId = longId;
  longCoordinates.namingPortId = longId + "/output";
  sealEndpoint(longCoordinates);
  BOOST_CHECK_THROW(tensorObjectNamePrefix(longCoordinates), std::invalid_argument);
  longCoordinates.namingStepId = detail::nativeTensorNamingCoordinate(longId);
  longCoordinates.namingPortId = detail::nativeTensorNamingCoordinate(longId + "/output");
  BOOST_CHECK_EQUAL(longCoordinates.namingStepId, nativePlanningDigest(longId));
  BOOST_CHECK_EQUAL(longCoordinates.namingPortId, nativePlanningDigest(longId + "/output"));
  BOOST_CHECK_EQUAL(detail::nativeTensorNamingCoordinate("ordinary/port"), "ordinary/port");
  sealEndpoint(longCoordinates);
  const ndn::Name longName(tensorObjectNamePrefix(longCoordinates));
  BOOST_CHECK(expectedPrefix.isPrefixOf(longName));
  BOOST_CHECK_NE(longName, name);
  BOOST_CHECK(std::find(longName.begin(), longName.end(),
                        ndn::name::Component(longCoordinates.namingStepId)) != longName.end());
  longCoordinates.namingStepId = nativePlanningDigest(longId + "/tampered");
  BOOST_CHECK_THROW(tensorObjectNamePrefix(longCoordinates), std::invalid_argument);

  // A declared layer interval must be non-empty and the phase must be one of the three values.
  // A role with no declared layer interval uses the explicit `none/none` coordinates.
  auto noLayers = endpoint;
  noLayers.namingLayerEnd = 0;
  sealEndpoint(noLayers);
  const auto noneName = ndn::Name(tensorObjectNamePrefix(noLayers));
  const auto layersAt = [&noneName] {
    for (std::size_t index = 0; index + 2 < noneName.size(); ++index)
      if (noneName[index] == ndn::name::Component("layers"))
        return index;
    return noneName.size();
  }();
  BOOST_REQUIRE_LT(layersAt + 2, noneName.size());
  BOOST_CHECK(noneName[layersAt + 1] == ndn::name::Component("none"));
  BOOST_CHECK(noneName[layersAt + 2] == ndn::name::Component("none"));
  // The phase is derived from the round and the stride, not stored: a later epoch names continuation.
  auto laterEpoch = endpoint;
  laterEpoch.round = 3 + endpoint.namingOperationStride * 2;
  sealEndpoint(laterEpoch);
  const auto laterName = tensorObjectNamePrefix(laterEpoch);
  BOOST_CHECK(laterName.find("/8=phase/8=continuation/") != std::string::npos);
  auto badPort = endpoint;
  badPort.namingPortId = std::string("partial\x01");
  sealEndpoint(badPort);
  BOOST_CHECK_THROW(tensorObjectNamePrefix(badPort), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(RequestCostV2StepScheduleScoresTp4DagFast)
{
  auto f = oracle();
  const auto& samples = f.at("seal_cases");
  const auto cpu = std::find_if(samples.begin(), samples.end(),
    [](const auto& value) { return value.at("name") == "cpu"; });
  BOOST_REQUIRE(cpu != samples.end());
  auto sample = *cpu;
  const std::vector<std::string> pool{"/provider/a", "/provider/b", "/provider/c", "/provider/d"};
  const std::vector<std::string> ranks{
    "/LLM/Pipeline/Stage/0/Tensor/Rank/0",
    "/LLM/Pipeline/Stage/0/Tensor/Rank/1",
    "/LLM/Pipeline/Stage/0/Tensor/Rank/2",
    "/LLM/Pipeline/Stage/0/Tensor/Rank/3"};
  for (const auto* extraName : {"/provider/c", "/provider/d"}) {
    auto entry = f["policy"]["entries"].back();
    entry["provider"] = extraName;
    entry["keyLocatorPrefix"] = std::string(extraName) + "/KEY/fixture";
    entry["certificateName"] = std::string(extraName) + "/KEY/fixture/issuer/v=1";
    f["policy"]["entries"].push_back(entry);
    auto offer = nativeParseJson(sample["offers"].back().get<std::string>());
    offer["provider"] = offer["topology"]["provider"] = extraName;
    sample["offers"].push_back(nativeCanonicalJson(offer));
  }
  for (auto& wire : sample["offers"]) {
    auto updated = wire.get<std::string>();
    for (const auto& r : ranks)
      updated = resignOfferAcceptingRole(updated, r);
    wire = std::move(updated);
  }
  Input input(f, sample);
  const auto baseRole = input.roles.front();
  input.roles.clear();
  for (std::size_t r = 0; r < ranks.size(); ++r) {
    auto role = baseRole;
    role.role = role.selectedRole = ranks[r];
    role.roleKind = "TENSOR_RANK";
    role.layerBegin = 0;
    role.layerEnd = 64;
    role.artifactDigest = nativePlanningDigest("tp4-rank-" + std::to_string(r));
    input.roles.push_back(std::move(role));
  }
  auto& plan = input.split.executionPlan;
  plan.roles = ranks;
  plan.tensorDegree = 4;
  plan.stepPlanVersion = NATIVE_STEP_PLAN_VERSION_V2;
  plan.stageLayout.clear();
  NativeStageLayout stage;
  stage.stageId = "stage-0";
  stage.unitRoleIds = ranks;
  plan.stageLayout.push_back(std::move(stage));
  plan.dependencies.clear();
  plan.steps.clear();
  NativePlacementCostInput cost;
  cost.elementsPerToken.clear();
  // Build a 64-layer TP-4-shaped multi-wave DAG: INIT + 64 * (ATTN + MLP) * 4 + HEAD = 514 steps.
  const auto addStep = [&](const std::string& id, const std::string& unit,
                           const std::vector<std::pair<std::string, std::string>>& deps) {
    NativeExecutionStepSpec step;
    step.stepId = id;
    step.unitId = unit;
    step.iterations = 1;
    for (const auto& [prodStep, prodSlot] : deps) {
      NativeStepSlotSpec slot;
      slot.producerStepId = prodStep;
      slot.producerSlotId = prodSlot;
      slot.dtype = "float32";
      slot.shape = {std::string("sequence_length"), std::int64_t{5120}};
      cost.elementsPerToken[{prodStep, prodSlot}] = 5120;
      step.inputSlots.push_back(std::move(slot));
    }
    plan.steps.push_back(std::move(step));
  };
  addStep("INIT", ranks[0], {});
  std::vector<std::pair<std::string, std::string>> prevWave{{"INIT", "out"}};
  for (int layer = 0; layer < 64; ++layer) {
    std::vector<std::pair<std::string, std::string>> attnWave;
    for (std::size_t r = 0; r < ranks.size(); ++r) {
      const std::string id = "ATTN/" + std::to_string(layer) + "/r" + std::to_string(r);
      addStep(id, ranks[r], prevWave);
      attnWave.emplace_back(id, "partial");
    }
    std::vector<std::pair<std::string, std::string>> mlpWave;
    for (std::size_t r = 0; r < ranks.size(); ++r) {
      const std::string id = "MLP/" + std::to_string(layer) + "/r" + std::to_string(r);
      addStep(id, ranks[r], attnWave);
      mlpWave.emplace_back(id, "partial");
    }
    prevWave = std::move(mlpWave);
  }
  addStep("HEAD", ranks.back(), prevWave);
  BOOST_REQUIRE_EQUAL(plan.steps.size(), 514U);
  input.context.distinctProviderPairs = {
    {ranks[0], ranks[1]}, {ranks[0], ranks[2]}, {ranks[0], ranks[3]},
    {ranks[1], ranks[2]}, {ranks[1], ranks[3]}, {ranks[2], ranks[3]}};
  input.context.placementProbeRoundCompleted = true;
  const auto calibration = NativePlacementCalibration::parse(NativeJson{
    {"schema", "ndnsf-di-cpu-calibration-v2"}, {"unit", "ms"},
    {"source_digest", nativePlanningDigest("source")}, {"precision", "fp32"},
    {"quantization", "int4"}, {"backend", "onnxruntime-cpu"}, {"cpu", "fixture"},
    {"max_input_tokens", 8U}, {"max_context_tokens", 64U}, {"result_ms", 1.0},
    {"total_layers", 64U},
    {"rows", NativeJson::array({
      NativeJson{{"degree", 4U}, {"threads", 1U}, {"samples", 3U},
        {"cold_ms", 100.0}, {"assembled_ms", 50.0}, {"warm_ms", 2.0},
        {"prefill_ms_per_layer", 49.0}, {"decode_ms_per_layer", 19.7}}})}});
  auto view = makeV4PlacementSnapshot(input, input.roles, 1000000, true);
  auto& links = view["eligible_link_observations"];
  auto train = links[0];
  links.clear();
  for (std::size_t src = 0; src < pool.size(); ++src) {
    for (std::size_t dst = 0; dst < pool.size(); ++dst) {
      if (src == dst) continue;
      const auto& from = view["provider_offers"][src];
      const auto& to = view["provider_offers"][dst];
      train["row"]["src_peer"] = train["src_peer"] = pool[src];
      train["row"]["observer_peer"] = train["row"]["dst_peer"] = train["dst_peer"] = pool[dst];
      train["row"]["probe_train_goodput_mbps"] = 8.0;
      train["row"]["probe_data_arrival_gaps_ms"] = std::vector<double>(15, 4.096);
      train["row"]["wire_bytes"] = 1310720U;
      links.push_back(train);
      links.push_back(NativeJson{{"reported_by", pool[dst]}, {"row", {
        {"kind", "ACTIVE_PROBE_RTT"}, {"direction_semantics", "REQUESTER_RESPONDER_ROUND_TRIP"},
        {"observer_peer", pool[dst]}, {"observer_boot_epoch", to.at("boot_epoch")},
        {"src_peer", pool[dst]}, {"src_boot_epoch", to.at("boot_epoch")},
        {"dst_peer", pool[src]}, {"dst_boot_epoch", from.at("boot_epoch")},
        {"captured_at_ms", 190U}, {"expires_at_ms", 300U}, {"rtt_ms", 0.5},
        {"source_digest", nativePlanningDigest(pool[dst] + pool[src])}}}});
    }
  }
  input.context.placementObservationSnapshotDigest =
    nativePlanningDigest(nativeCanonicalJson(view));
  input.context.placementObservationSnapshot = std::move(view);
  cost.plan = &plan;
  cost.sourceDigest = calibration.sourceDigest;
  cost.precision = "fp32";
  cost.quantization = "int4";
  cost.inputTokens = 4;
  cost.generatedTokens = 24;
  cost.expectedTurns = 10;
  cost.tokenName = "input_ids";
  cost.outputRole = ranks.back();
  cost.tokenConsumers = ranks;
  cost.calibration = &calibration;
  ExtensionControl control{};
  control.costInput = &cost;
  control.allowPlacementBudgetFallback = false;
  const NativeObservationAwarePlacementV4 strategy(32, 4096, "request-cost-v2");
  const auto started = std::chrono::steady_clock::now();
  const auto proposal = strategy.proposeRoles(
    input.context, input.ackDigest, input.roles, input.offers, 200, control);
  const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::steady_clock::now() - started).count();
  BOOST_REQUIRE(proposal.placementDecisionV4);
  BOOST_CHECK_EQUAL(proposal.placementDecisionV4->at("score_mode"), "request-cost-v2");
  BOOST_REQUIRE_EQUAL(proposal.placementDecisionV4->at("status"), "SCORED");
  BOOST_CHECK_EQUAL(proposal.placementDecisionV4->value("fallback_reason", std::string{}), "");
  BOOST_CHECK_GT(proposal.placementDecisionV4->at("score_ms").get<double>(), 0.0);
  BOOST_CHECK_LT(elapsedMs, 200);
  const auto& edgeCosts = proposal.placementDecisionV4->at("edge_costs");
  BOOST_REQUIRE(!edgeCosts.empty());
  for (const auto& edge : edgeCosts) {
    BOOST_CHECK_GT(edge.at("estimated_bytes").get<std::uint64_t>(), 0U);
    BOOST_CHECK_GT(edge.at("transfer_ms").get<double>(), 0.0);
  }

  // Reuse the same TP plan. Parallel preparation charges the slowest receiver
  // once and amortizes it over ten turns; local compute and tensor costs stay fixed.
  auto acquisition = std::make_shared<NativeStoredModelAcquisition>();
  acquisition->repoProvider = "/repo";
  input.context.storedAcquisition = acquisition;
  auto& snapshot = input.context.placementObservationSnapshot;
  auto& paths = snapshot["repo_path_observations"] = NativeJson::array();
  for (auto& offer : snapshot["provider_offers"]) {
    for (auto& entry : offer["values"]["residency"]) {
      entry["state"] = "ABSENT_ACQUIRABLE";
      entry["acquirable"] = true;
      entry["missing_verified_bytes"] = 1001000U;
      entry["runtime_generation"] = nullptr;
    }
    const auto& peer = offer.at("provider");
    paths.push_back({{"reported_by", peer}, {"source_kind", "TARGETED_RESPONSE"},
      {"row", {{"kind", "DATA_FETCH"}, {"src_peer", "/repo"}, {"dst_peer", peer},
               {"src_boot_epoch", "repo-boot"}, {"dst_boot_epoch", offer.at("boot_epoch")},
               {"captured_at_ms", 190U}, {"expires_at_ms", 300U}, {"first_byte_ms", 2.0},
               {"encoded_bytes", 1001000U}, {"tail_bytes", 1000000U}, {"goodput_mbps", 80.0}}}});
  }
  const auto decision = [&] {
    input.context.placementObservationSnapshotDigest =
      nativePlanningDigest(nativeCanonicalJson(snapshot));
    const auto priced = strategy.proposeRoles(
      input.context, input.ackDigest, input.roles, input.offers, 200, control);
    BOOST_REQUIRE(priced.placementDecisionV4);
    return *priced.placementDecisionV4;
  };
  const auto normal = decision();
  BOOST_CHECK_CLOSE(normal.at("provider_prepare_ms").get<double>(), 202.0, 0.001);
  paths.back()["row"]["goodput_mbps"] = 10.0;
  const auto slower = decision();
  BOOST_CHECK_CLOSE(slower.at("provider_prepare_ms").get<double>(), 902.0, 0.001);
  BOOST_CHECK_CLOSE(slower.at("score_ms").get<double>() -
                    normal.at("score_ms").get<double>(), 70.0, 0.001);
  paths.back()["row"]["expires_at_ms"] = 200U;
  const auto incomplete = decision();
  for (const auto& role : incomplete.at("role_costs")) {
    BOOST_CHECK_EQUAL(role.at("repo_rate_source").get<std::string>(), "UNKNOWN");
    BOOST_CHECK(role.at("repo_read_ms").is_null());
  }

  // Partial inventories may not cover a dynamic cut. Unknown is neither
  // a free read nor an error in a V4 offer.
  for (auto& offer : snapshot["provider_offers"]) {
    for (auto& row : offer["values"]["residency"])
      row["missing_verified_bytes"] = nullptr;
  }
  const auto unknown = decision();
  for (const auto& role : unknown.at("role_costs"))
    BOOST_CHECK(!role.contains("missing_verified_bytes"));
  for (auto& offer : snapshot["provider_offers"]) {
    for (auto& row : offer["values"]["residency"]) {
      row["missing_verified_bytes"] = 0U;
      row["state"] = "CANONICAL_ONLY";
    }
  }
  const auto localSource = decision();
  BOOST_CHECK_CLOSE(localSource.at("provider_prepare_ms").get<double>(), 100.0, 0.001);
  for (const auto& role : localSource.at("role_costs")) {
    BOOST_CHECK_EQUAL(role.at("missing_verified_bytes").get<std::uint64_t>(), 0U);
    BOOST_CHECK_EQUAL(role.at("repo_rate_source").get<std::string>(), "LOCAL");
    BOOST_CHECK_EQUAL(role.at("repo_read_ms").get<double>(), 0.0);
  }
  for (auto& offer : snapshot["provider_offers"]) {
    for (auto& row : offer["values"]["residency"]) {
      row["missing_verified_bytes"] = 1001000U;
      row["state"] = "ABSENT_ACQUIRABLE";
    }
  }

  // A generic negative row must not hide a concrete resident copy.
  paths.back()["row"]["expires_at_ms"] = 300U;
  for (auto& offer : snapshot["provider_offers"]) {
    auto& entries = offer["values"]["residency"];
    auto concrete = entries;
    for (auto& entry : entries)
      entry["backend"] = "onnxruntime";
    for (auto& hit : concrete) {
      hit.erase("acquirable");
      hit["state"] = "ASSEMBLED";
      hit["missing_verified_bytes"] = 0U;
      entries.push_back(hit);
    }
  }
  const auto restored = decision();
  BOOST_CHECK_CLOSE(restored.at("provider_prepare_ms").get<double>(), 50.0, 0.001);
  for (const auto& role : restored.at("role_costs")) {
    BOOST_CHECK_EQUAL(role.at("residency_tier").get<std::string>(), "ASSEMBLED");
    BOOST_CHECK(!role.contains("repo_read_ms"));
  }
}

BOOST_AUTO_TEST_CASE(MergeProbeRoundRebuildsConservativeBoundAndAdjustsBarrierRttP90)
{
  const auto f = oracle();
  Input input(f, f.at("cases")[11]);
  input.context.candidateProviders = {"/provider/a", "/provider/b"};
  input.context.allowedGoodputEdges = {
    NativeJson{{"src_provider", "/provider/a"},
               {"dst_provider", "/provider/b"}}};
  input.context.allowedRttPairs = {
    NativeJson{{"src_provider", "/provider/a"},
               {"dst_provider", "/provider/b"}},
    NativeJson{{"src_provider", "/provider/b"},
               {"dst_provider", "/provider/a"}}};
  auto snapshot = makeV4PlacementSnapshot(
    input, input.roles, NativeJson(std::uint64_t{1'000'000}), false);
  for (auto& offer : snapshot["provider_offers"]) {
    offer["values"]["residency_state"] = "KNOWN_EMPTY";
    offer["values"]["residency"] = NativeJson::array();
  }
  snapshot["prepared_role_graph"][0]["dependencies"][0]["estimated_bytes"] =
    std::uint64_t{1000};
  input.context.placementObservationSnapshot = snapshot;
  input.context.placementObservationSnapshotDigest = nativePlanningDigest(
    nativeCanonicalJson(snapshot));
  const NativeObservationAwarePlacementV4 netStrategy(32, 4096, "network-only");
  const auto firstPass = netStrategy.proposeRoles(input.context, input.ackDigest,
    input.roles, input.offers, 200);
  BOOST_REQUIRE(firstPass.placementProbeIntent);
  const auto& pingOnly = firstPass.placementProbeIntent->observers.front();
  const auto& requested = firstPass.placementProbeIntent->observers.back();
  const auto& edge = requested.goodputEdges.front();
  const auto rosterDigest = nativePlanningDigest(
    nativeCanonicalJson(NativeJson(input.context.candidateProviders)));
  const std::string nonce = "spec295-v10-bound-nonce-0001";
  NativeJson scope{
    {"schema", "ndnsf-di-placement-probe-scope-v1"},
    {"request_id", input.context.requestId}, {"attempt", input.context.attempt},
    {"requester_identity", input.context.requesterIdentity},
    {"observer_provider", requested.observerProvider},
    {"service", input.context.serviceName},
    {"provider_roster", input.context.candidateProviders},
    {"roster_digest", rosterDigest},
    {"rtt_pairs", NativeJson::array({NativeJson{
      {"src_provider", requested.rttPairs.front().sourceProvider},
      {"dst_provider", requested.rttPairs.front().destinationProvider}}})},
    {"goodput_edges", NativeJson::array({NativeJson{
      {"src_provider", edge.sourceProvider}, {"dst_provider", edge.destinationProvider}}})},
    {"deadline_ms", input.context.deadlineMs}, {"intent_nonce", nonce}};
  const auto scopeDigest = nativePlanningDigest(nativeCanonicalJson(scope));
  const auto bootFor = [&snapshot](const std::string& provider) {
    for (const auto& offer : snapshot["provider_offers"])
      if (offer.at("provider").get<std::string>() == provider)
        return offer.at("boot_epoch").get<std::string>();
    return std::string{};
  };

  std::array<double, ndn_service_framework::NETWORK_PROBE_WARMED_SEGMENTS - 1> fastArrivals{};
  fastArrivals.fill(0.02);
  std::array<double, ndn_service_framework::NETWORK_PROBE_WARMED_SEGMENTS - 2> fastSource{};
  fastSource.fill(0.002);
  const double expectedBound = ndn_service_framework::conservativeWarmedNetworkProbeTrainRateBound(
    fastArrivals, fastSource, ndn_service_framework::NETWORK_PROBE_WARMED_PAYLOAD_BYTES, true);
  BOOST_REQUIRE_GT(expectedBound, 1500.0);

  // Barrier-released 16-segment train: interest gaps = 1.0 ms, true delivery RTT = 0.7 ms,
  // report segment (index 15) has extra signing delay (4.5 ms).
  std::vector<double> barrierRtts;
  barrierRtts.reserve(16);
  for (int i = 0; i < 15; ++i)
    barrierRtts.push_back(static_cast<double>(15 - i) * 1.0 + 0.7);
  barrierRtts.push_back(4.5);

  NativePlacementProbeRoundV1 round;
  round.intent = *firstPass.placementProbeIntent;
  round.intentNonceByObserver.emplace(pingOnly.observerProvider, "spec295-v10-ping-nonce");
  round.intentNonceByObserver.emplace(requested.observerProvider, nonce);
  round.responseByObserver.emplace(requested.observerProvider, NativeJson{
    {"schema", "ndnsf-di-placement-probe-response-v1"},
    {"request_id", input.context.requestId}, {"attempt", input.context.attempt},
    {"requester_identity", input.context.requesterIdentity},
    {"observer_provider", requested.observerProvider},
    {"service", input.context.serviceName},
    {"observer_boot_epoch", bootFor(requested.observerProvider)},
    {"scope_digest", scopeDigest}, {"intent_nonce", nonce},
    {"deadline_ms", input.context.deadlineMs}, {"completed_at_ms", std::uint64_t{200}},
    {"requested_rtt_count", std::uint64_t{1}},
    {"requested_goodput_count", std::uint64_t{1}},
    {"omitted_rtt_count", std::uint64_t{0}},
    {"omitted_goodput_count", std::uint64_t{0}},
    {"observations", NativeJson::array({
      NativeJson{{"observer", requested.observerProvider},
        {"target", edge.sourceProvider}, {"kind", "active_probe_rtt"},
        {"value", 0.7}, {"observed_at_ms", std::uint64_t{200}},
        {"expires_at_ms", std::uint64_t{900}},
        {"peer_boot_epoch", bootFor(edge.sourceProvider)},
        {"target_signature_validated", true},
        {"data_name", "/provider/a/NDNSF-DI/probe/v10-rtt"}},
      NativeJson{{"observer", requested.observerProvider},
        {"target", edge.sourceProvider}, {"kind", "active_probe_goodput"},
        {"value", 25.0}, {"observed_at_ms", std::uint64_t{200}},
        {"expires_at_ms", std::uint64_t{900}},
        {"peer_boot_epoch", bootFor(edge.sourceProvider)},
        {"data_name", "/provider/a/NDNSF-DI/probe/v10-goodput"},
        {"train_complete", true}, {"target_signature_validated", true},
        {"probe_profile_validated", true},
        {"sent_segments", std::uint64_t{16}},
        {"received_segments", std::uint64_t{16}},
        {"payload_bytes", std::uint64_t{65536}}, {"elapsed_ms", 20.97152},
        {"profile_digest", ndn_service_framework::NETWORK_PROBE_TRAIN_PROFILE_DIGEST},
        {"probe_source_timing_validated", true},
        {"probe_source_send_gaps_ms", NativeJson(fastSource)},
        {"probe_train_goodput_mbps", nullptr},
        {"probe_rate_status", "UNKNOWN"},
        {"probe_rate_reason", "CLOCK_RESOLUTION"},
        {"probe_rtt_ms", NativeJson(barrierRtts)},
        {"probe_interest_gaps_ms", NativeJson(std::vector<double>(15, 1.0))},
        {"probe_data_arrival_gaps_ms", NativeJson(fastArrivals)},
        {"probe_data_wire_bytes", NativeJson(std::vector<std::uint64_t>(16, 4400))}}})}});
  const NativePlacementObservationSnapshotV4 typedSnapshot{
    snapshot, nativePlanningDigest(nativeCanonicalJson(snapshot)),
    snapshot.at("captured_at_ms").get<std::uint64_t>(),
    snapshot.at("expires_at_ms").get<std::uint64_t>()};
  const auto merged = mergeNativePlacementProbeRoundV1(
    typedSnapshot, round, input.context, 200);
  const auto& obs = merged.value.at("eligible_link_observations");
  BOOST_REQUIRE_EQUAL(obs.size(), 2U);
  const auto& rebuiltRow = obs[1].at("row");
  BOOST_CHECK_EQUAL(rebuiltRow.at("probe_rate_status").get<std::string>(), "CONSERVATIVE_BOUND");
  BOOST_CHECK_CLOSE(rebuiltRow.at("probe_train_goodput_mbps").get<double>(), expectedBound, 1e-6);

  // Confirm bindJointPlacementLinks consumes Tier 1 bound (~1638 Mbps) and trigger-adjusted RTT (0.7 ms).
  auto boundContext = input.context;
  boundContext.placementProbeRoundCompleted = true;
  boundContext.placementObservationSnapshot = merged.value;
  boundContext.placementObservationSnapshotDigest = merged.digest;
  NativeJointSplitPlacementRequest joint;
  for (const auto& name : {edge.sourceProvider, edge.destinationProvider}) {
    NativeJointProviderProfile peer;
    peer.provider = name;
    peer.hostMemoryBytes = peer.stagingBytes = 1ULL << 30;
    peer.cpuMillicores = peer.roleCpuMillicores = 1000;
    peer.prefillMsPerLayer = peer.decodeMsPerLayer = 1;
    joint.providers.push_back(peer);
  }
  bindJointPlacementLinks(joint, boundContext, 200);
  BOOST_REQUIRE_EQUAL(joint.edges.size(), 1U);
  const auto& boundEdge = joint.edges.at({edge.sourceProvider, edge.destinationProvider});
  BOOST_CHECK_CLOSE(boundEdge.bandwidthMbps, expectedBound, 1e-6);
  BOOST_CHECK_CLOSE(boundEdge.rttMs, 0.7, 1e-6);

  // Confirm NativeObservationAwarePlacementV4("request-cost-v2") also sees Tier 1 & rtt_p90_ms=0.7.
  const auto calibration = NativePlacementCalibration::parse(NativeJson{
    {"schema", "ndnsf-di-cpu-calibration-v2"}, {"unit", "ms"},
    {"source_digest", input.context.modelDigest}, {"precision", "fp32"},
    {"quantization", "int4"}, {"backend", "onnxruntime-cpu"}, {"cpu", "fixture"},
    {"max_input_tokens", 8U}, {"max_context_tokens", 64U}, {"result_ms", 1.0},
    {"total_layers", 4U},
    {"rows", NativeJson::array({
      NativeJson{{"degree", 1U}, {"threads", 1U}, {"samples", 3U},
        {"cold_ms", 10.0}, {"assembled_ms", 5.0}, {"warm_ms", 1.0},
        {"prefill_ms_per_layer", 2.0}, {"decode_ms_per_layer", 1.0}}})}});
  NativePlacementCostInput cost;
  cost.plan = &input.split.executionPlan;
  cost.sourceDigest = calibration.sourceDigest;
  cost.precision = "fp32";
  cost.quantization = "int4";
  cost.inputTokens = 1;
  cost.generatedTokens = 2;
  cost.expectedTurns = 1;
  cost.tokenName = "input_ids";
  cost.outputRole = input.roles.back().role;
  cost.tokenConsumers = {input.roles.front().role};
  cost.calibration = &calibration;
  ExtensionControl ext{};
  ext.costInput = &cost;
  ext.allowPlacementBudgetFallback = false;
  const NativeObservationAwarePlacementV4 v2Strategy(32, 4096, "request-cost-v2");
  const auto v2Plan = v2Strategy.proposeRoles(boundContext, input.ackDigest,
    input.roles, input.offers, 200, ext);
  BOOST_REQUIRE(v2Plan.placementDecisionV4);
  if (v2Plan.placementDecisionV4->at("status") == "SCORED") {
    BOOST_REQUIRE_EQUAL(v2Plan.placementDecisionV4->at("edge_costs").size(), 1U);
    const auto& ec = v2Plan.placementDecisionV4->at("edge_costs")[0];
    BOOST_CHECK_EQUAL(ec.at("rate_source").get<std::string>(), "ACTIVE_PROBE_GOODPUT");
    BOOST_CHECK_CLOSE(ec.at("goodput_mbps").get<double>(), expectedBound, 1e-6);
    BOOST_CHECK_CLOSE(ec.at("rtt_p90_ms").get<double>(), 0.7, 1e-6);
  }

  // Confirm barrier-released source validation bias (+15 ms) cancels out while
  // real network jitter (+5 ms on last 2 burst segments) is preserved.
  const auto checkBarrierStats = [&](const std::vector<double>& rtts,
                                     double expectedEffectiveRtt,
                                     const char* tag) {
    auto biasedRound = round;
    auto& obsRow = biasedRound.responseByObserver.at(requested.observerProvider)["observations"][1];
    obsRow["probe_rtt_ms"] = rtts;
    obsRow["data_name"] = std::string("/provider/a/NDNSF-DI/probe/v10-goodput-") + tag;
    const auto mergedBiased = mergeNativePlacementProbeRoundV1(
      typedSnapshot, biasedRound, input.context, 200);
    auto ctx = input.context;
    ctx.placementProbeRoundCompleted = true;
    ctx.placementObservationSnapshot = mergedBiased.value;
    ctx.placementObservationSnapshotDigest = mergedBiased.digest;
    NativeJointSplitPlacementRequest req;
    for (const auto& name : {edge.sourceProvider, edge.destinationProvider}) {
      NativeJointProviderProfile peer;
      peer.provider = name;
      peer.hostMemoryBytes = peer.stagingBytes = 1ULL << 30;
      peer.cpuMillicores = peer.roleCpuMillicores = 1000;
      peer.prefillMsPerLayer = peer.decodeMsPerLayer = 1;
      req.providers.push_back(peer);
    }
    bindJointPlacementLinks(req, ctx, 200);
    BOOST_REQUIRE_EQUAL(req.edges.size(), 1U);
    BOOST_CHECK_CLOSE(req.edges.at({edge.sourceProvider, edge.destinationProvider}).rttMs,
                      expectedEffectiveRtt, 1e-6);
    const auto plan = v2Strategy.proposeRoles(ctx, input.ackDigest, input.roles, input.offers, 200, ext);
    BOOST_REQUIRE(plan.placementDecisionV4);
    if (plan.placementDecisionV4->at("status") == "SCORED") {
      BOOST_REQUIRE_EQUAL(plan.placementDecisionV4->at("edge_costs").size(), 1U);
      BOOST_CHECK_CLOSE(plan.placementDecisionV4->at("edge_costs")[0].at("rtt_p90_ms").get<double>(),
                        expectedEffectiveRtt, 1e-6);
    }
  };
  std::vector<double> biasedFlatRtts;
  biasedFlatRtts.reserve(16);
  for (int i = 0; i < 15; ++i)
    biasedFlatRtts.push_back(static_cast<double>(15 - i) * 1.0 + 15.7);
  biasedFlatRtts.push_back(19.5);
  checkBarrierStats(biasedFlatRtts, 0.7, "flat");
  auto biasedJitterRtts = biasedFlatRtts;
  biasedJitterRtts[13] += 5.0;
  biasedJitterRtts[14] += 5.0;
  checkBarrierStats(biasedJitterRtts, 5.7, "jitter");

  // Confirm one-sided OS scheduling spike on forward RTT uses reciprocal signed RTT
  // lower bound while symmetric WAN RTT preserves full path latency plus jitter.
  const auto checkReciprocalRtt = [&](double forwardRtt, double reverseRtt,
                                      double expectedEffectiveRtt, const char* tag) {
    auto spikeRound = round;
    auto& fwdRtt = spikeRound.responseByObserver.at(requested.observerProvider)["observations"][0];
    fwdRtt["value"] = forwardRtt;
    fwdRtt["data_name"] = std::string("/provider/a/NDNSF-DI/probe/v10-rtt-fwd-") + tag;
    auto& obsRow = spikeRound.responseByObserver.at(requested.observerProvider)["observations"][1];
    std::vector<double> rtts = biasedFlatRtts;
    rtts[13] += 0.5;
    rtts[14] += 0.5;
    obsRow["probe_rtt_ms"] = rtts;
    obsRow["data_name"] = std::string("/provider/a/NDNSF-DI/probe/v10-gp-recip-") + tag;
    const auto mergedSpike = mergeNativePlacementProbeRoundV1(
      typedSnapshot, spikeRound, input.context, 200);
    auto ctx = input.context;
    ctx.placementProbeRoundCompleted = true;
    ctx.placementObservationSnapshot = mergedSpike.value;
    ctx.placementObservationSnapshot["eligible_link_observations"].push_back(NativeJson{
      {"reported_by", edge.sourceProvider},
      {"row", NativeJson{
        {"kind", "ACTIVE_PROBE_RTT"},
        {"direction_semantics", "REQUESTER_RESPONDER_ROUND_TRIP"},
        {"observer_peer", edge.sourceProvider},
        {"observer_boot_epoch", bootFor(edge.sourceProvider)},
        {"src_peer", edge.sourceProvider},
        {"src_boot_epoch", bootFor(edge.sourceProvider)},
        {"dst_peer", edge.destinationProvider},
        {"dst_boot_epoch", bootFor(edge.destinationProvider)},
        {"captured_at_ms", std::uint64_t{200}},
        {"expires_at_ms", std::uint64_t{900}},
        {"rtt_ms", reverseRtt},
        {"source_digest", nativePlanningDigest(std::string("recip-rtt-") + tag)}}}});
    ctx.placementObservationSnapshotDigest =
      nativePlanningDigest(nativeCanonicalJson(ctx.placementObservationSnapshot));
    NativeJointSplitPlacementRequest req;
    for (const auto& name : {edge.sourceProvider, edge.destinationProvider}) {
      NativeJointProviderProfile peer;
      peer.provider = name;
      peer.hostMemoryBytes = peer.stagingBytes = 1ULL << 30;
      peer.cpuMillicores = peer.roleCpuMillicores = 1000;
      peer.prefillMsPerLayer = peer.decodeMsPerLayer = 1;
      req.providers.push_back(peer);
    }
    bindJointPlacementLinks(req, ctx, 200);
    BOOST_REQUIRE_EQUAL(req.edges.size(), 1U);
    BOOST_CHECK_CLOSE(req.edges.at({edge.sourceProvider, edge.destinationProvider}).rttMs,
                      expectedEffectiveRtt, 1e-6);
    const auto plan = v2Strategy.proposeRoles(ctx, input.ackDigest, input.roles, input.offers, 200, ext);
    BOOST_REQUIRE(plan.placementDecisionV4);
    if (plan.placementDecisionV4->at("status") == "SCORED") {
      BOOST_REQUIRE_EQUAL(plan.placementDecisionV4->at("edge_costs").size(), 1U);
      BOOST_CHECK_CLOSE(plan.placementDecisionV4->at("edge_costs")[0].at("rtt_p90_ms").get<double>(),
                        expectedEffectiveRtt, 1e-6);
    }
  };
  checkReciprocalRtt(12.0, 2.0, 2.5, "spike");
  checkReciprocalRtt(20.0, 20.0, 20.5, "wan");

  // Confirm ARRIVAL_DISPERSION_UNSTABLE remains UNKNOWN with null probe_train_goodput_mbps.
  auto unstable = round;
  auto& unstableRow = unstable.responseByObserver.at(requested.observerProvider)["observations"][1];
  auto unstableGaps = std::vector<double>(15, 4.096);
  constexpr auto half = ndn_service_framework::NETWORK_PROBE_WARMED_MEASURED_SEGMENTS / 2;
  for (std::size_t i = 0; i < half; ++i)
    unstableGaps[ndn_service_framework::NETWORK_PROBE_WARMED_START + half + i] *= 3.0;
  unstableRow["probe_data_arrival_gaps_ms"] = unstableGaps;
  unstableRow["probe_rate_reason"] = "ARRIVAL_DISPERSION_UNSTABLE";
  const auto mergedUnstable = mergeNativePlacementProbeRoundV1(
    typedSnapshot, unstable, input.context, 200);
  BOOST_REQUIRE_EQUAL(mergedUnstable.value.at("eligible_link_observations").size(), 2U);
  const auto& uRow = mergedUnstable.value.at("eligible_link_observations")[1].at("row");
  BOOST_CHECK_EQUAL(uRow.at("probe_rate_status").get<std::string>(), "UNKNOWN");
  BOOST_CHECK(uRow.at("probe_train_goodput_mbps").is_null());
}

BOOST_AUTO_TEST_CASE(RequestCostV2Tp4PipelinedFanOutBeatsTp2OnFastLink)
{
  auto makeProposal = [&](std::size_t degree, double prefillPerLayer, double decodePerLayer,
                          double coldMs) {
    auto f = oracle();
    const auto& samples = f.at("seal_cases");
    const auto cpu = std::find_if(samples.begin(), samples.end(),
      [](const auto& value) { return value.at("name") == "cpu"; });
    BOOST_REQUIRE(cpu != samples.end());
    auto sample = *cpu;
    std::vector<std::string> pool{"/provider/a", "/provider/b"};
    if (degree == 4) {
      pool.push_back("/provider/c");
      pool.push_back("/provider/d");
      for (const auto* extraName : {"/provider/c", "/provider/d"}) {
        auto entry = f["policy"]["entries"].back();
        entry["provider"] = extraName;
        entry["keyLocatorPrefix"] = std::string(extraName) + "/KEY/fixture";
        entry["certificateName"] = std::string(extraName) + "/KEY/fixture/issuer/v=1";
        f["policy"]["entries"].push_back(entry);
        auto offer = nativeParseJson(sample["offers"].back().get<std::string>());
        offer["provider"] = offer["topology"]["provider"] = extraName;
        sample["offers"].push_back(nativeCanonicalJson(offer));
      }
    }
    std::vector<std::string> ranks;
    for (std::size_t r = 0; r < degree; ++r)
      ranks.push_back("/LLM/Pipeline/Stage/0/Tensor/Rank/" + std::to_string(r));
    for (auto& wire : sample["offers"]) {
      auto updated = wire.get<std::string>();
      for (const auto& r : ranks)
        updated = resignOfferAcceptingRole(updated, r);
      wire = std::move(updated);
    }
    Input input(f, sample);
    const auto baseRole = input.roles.front();
    input.roles.clear();
    for (std::size_t r = 0; r < ranks.size(); ++r) {
      auto role = baseRole;
      role.role = role.selectedRole = ranks[r];
      role.roleKind = "TENSOR_RANK";
      role.layerBegin = 0;
      role.layerEnd = 64;
      role.artifactDigest = nativePlanningDigest("tp-" + std::to_string(degree) + "-r" + std::to_string(r));
      input.roles.push_back(std::move(role));
    }
    auto& plan = input.split.executionPlan;
    plan.roles = ranks;
    plan.tensorDegree = degree;
    plan.stepPlanVersion = NATIVE_STEP_PLAN_VERSION_V2;
    plan.stageLayout.clear();
    NativeStageLayout stage;
    stage.stageId = "stage-0";
    stage.unitRoleIds = ranks;
    plan.stageLayout.push_back(std::move(stage));
    plan.dependencies.clear();
    plan.steps.clear();
    NativePlacementCostInput cost;
    const auto addStep = [&](const std::string& id, const std::string& unit,
                             const std::vector<std::pair<std::string, std::string>>& deps) {
      NativeExecutionStepSpec step;
      step.stepId = id;
      step.unitId = unit;
      step.iterations = 1;
      for (const auto& [prodStep, prodSlot] : deps) {
        NativeStepSlotSpec slot;
        slot.producerStepId = prodStep;
        slot.producerSlotId = prodSlot;
        slot.dtype = "float32";
        slot.shape = {std::string("sequence_length"), std::int64_t{5120}};
        cost.elementsPerToken[{prodStep, prodSlot}] = 5120;
        step.inputSlots.push_back(std::move(slot));
      }
      plan.steps.push_back(std::move(step));
    };
    addStep("INIT", ranks[0], {});
    std::vector<std::pair<std::string, std::string>> prevWave{{"INIT", "out"}};
    for (int layer = 0; layer < 64; ++layer) {
      std::vector<std::pair<std::string, std::string>> attnWave;
      for (std::size_t r = 0; r < ranks.size(); ++r) {
        const std::string id = "ATTN/" + std::to_string(layer) + "/r" + std::to_string(r);
        addStep(id, ranks[r], prevWave);
        attnWave.emplace_back(id, "partial");
      }
      std::vector<std::pair<std::string, std::string>> mlpWave;
      for (std::size_t r = 0; r < ranks.size(); ++r) {
        const std::string id = "MLP/" + std::to_string(layer) + "/r" + std::to_string(r);
        addStep(id, ranks[r], attnWave);
        mlpWave.emplace_back(id, "partial");
      }
      prevWave = std::move(mlpWave);
    }
    addStep("HEAD", ranks.back(), prevWave);
    for (std::size_t i = 0; i < ranks.size(); ++i)
      for (std::size_t j = i + 1; j < ranks.size(); ++j)
        input.context.distinctProviderPairs.emplace_back(ranks[i], ranks[j]);
    input.context.placementProbeRoundCompleted = true;
    const auto calibration = NativePlacementCalibration::parse(NativeJson{
      {"schema", "ndnsf-di-cpu-calibration-v2"}, {"unit", "ms"},
      {"source_digest", nativePlanningDigest("source")}, {"precision", "fp32"},
      {"quantization", "int4"}, {"backend", "onnxruntime-cpu"}, {"cpu", "fixture"},
      {"max_input_tokens", 8U}, {"max_context_tokens", 64U}, {"result_ms", 0.0},
      {"total_layers", 64U},
      {"rows", NativeJson::array({
        NativeJson{{"degree", degree}, {"threads", 1U}, {"samples", 4U},
          {"cold_ms", coldMs}, {"assembled_ms", coldMs}, {"warm_ms", 500.0},
          {"prefill_ms_per_layer", prefillPerLayer},
          {"decode_ms_per_layer", decodePerLayer}}})}});
    auto view = makeV4PlacementSnapshot(input, input.roles, 1000000, true);
    auto& links = view["eligible_link_observations"];
    links.clear();
    std::array<double, ndn_service_framework::NETWORK_PROBE_WARMED_SEGMENTS - 1> fastArrivals{};
    fastArrivals.fill(0.03);
    std::array<double, ndn_service_framework::NETWORK_PROBE_WARMED_SEGMENTS - 2> fastSource{};
    fastSource.fill(0.002);
    const double bound = ndn_service_framework::conservativeWarmedNetworkProbeTrainRateBound(
      fastArrivals, fastSource, ndn_service_framework::NETWORK_PROBE_WARMED_PAYLOAD_BYTES, true);
    for (std::size_t src = 0; src < pool.size(); ++src) {
      for (std::size_t dst = 0; dst < pool.size(); ++dst) {
        if (src == dst) continue;
        const auto& from = view["provider_offers"][src];
        const auto& to = view["provider_offers"][dst];
        links.push_back(NativeJson{{"src_peer", pool[src]}, {"dst_peer", pool[dst]},
          {"reported_by", pool[dst]}, {"source_kind", "TARGETED_RESPONSE"},
          {"row", NativeJson{
            {"kind", "ACTIVE_PROBE_GOODPUT"}, {"src_peer", pool[src]}, {"dst_peer", pool[dst]},
            {"direction_semantics", "PAYLOAD_SOURCE_TO_RECEIVER"},
            {"observer_peer", pool[dst]}, {"captured_at_ms", 190U}, {"expires_at_ms", 300U},
            {"sample_count", 1U}, {"payload_bytes", 65536U}, {"wire_bytes", 81920U},
            {"elapsed_ms", 20.0}, {"goodput_mbps", bound},
            {"source_digest", nativePlanningDigest(pool[src] + "->" + pool[dst])},
            {"probe_complete", true}, {"probe_segments_sent", 16U},
            {"probe_signature_valid", true}, {"probe_profile_validated", true},
            {"probe_profile_digest", ndn_service_framework::NETWORK_PROBE_TRAIN_PROFILE_DIGEST},
            {"probe_source_timing_validated", true},
            {"probe_source_send_gaps_ms", NativeJson(fastSource)},
            {"probe_data_arrival_gaps_ms", NativeJson(fastArrivals)},
            {"probe_rate_status", "CONSERVATIVE_BOUND"},
            {"probe_rate_reason", "CLOCK_RESOLUTION"},
            {"probe_train_goodput_mbps", bound},
            {"probe_rtt_ms", NativeJson(std::vector<double>(16, 4.0))},
            {"probe_data_wire_bytes", NativeJson(std::vector<std::uint64_t>(16, 5120))}}}});
        links.push_back(NativeJson{{"reported_by", pool[dst]}, {"row", {
          {"kind", "ACTIVE_PROBE_RTT"}, {"direction_semantics", "REQUESTER_RESPONDER_ROUND_TRIP"},
          {"observer_peer", pool[dst]}, {"observer_boot_epoch", to.at("boot_epoch")},
          {"src_peer", pool[dst]}, {"src_boot_epoch", to.at("boot_epoch")},
          {"dst_peer", pool[src]}, {"dst_boot_epoch", from.at("boot_epoch")},
          {"captured_at_ms", 190U}, {"expires_at_ms", 300U}, {"rtt_ms", 4.0},
          {"source_digest", nativePlanningDigest(pool[dst] + pool[src])}}}});
      }
    }
    input.context.placementObservationSnapshotDigest =
      nativePlanningDigest(nativeCanonicalJson(view));
    input.context.placementObservationSnapshot = std::move(view);
    cost.plan = &plan;
    cost.sourceDigest = calibration.sourceDigest;
    cost.precision = "fp32";
    cost.quantization = "int4";
    cost.inputTokens = 4;
    cost.generatedTokens = 24;
    cost.expectedTurns = 10;
    cost.tokenName = "input_ids";
    cost.outputRole = ranks.back();
    cost.tokenConsumers = ranks;
    cost.calibration = &calibration;
    ExtensionControl control{};
    control.costInput = &cost;
    control.allowPlacementBudgetFallback = false;
    const NativeObservationAwarePlacementV4 strategy(32, 4096, "request-cost-v2");
    const auto proposal = strategy.proposeRoles(
      input.context, input.ackDigest, input.roles, input.offers, 200, control);
    BOOST_REQUIRE(proposal.placementDecisionV4);
    BOOST_REQUIRE_EQUAL(proposal.placementDecisionV4->at("status"), "SCORED");
    return proposal.placementDecisionV4->at("score_ms").get<double>();
  };
  const double tp4Score = makeProposal(4, 48.98097, 19.741, 298592.736);
  const double tp2Score = makeProposal(2, 81.831049, 30.972512, 308845.725);
  BOOST_CHECK_LT(tp4Score, tp2Score);
  BOOST_CHECK_LT(tp4Score, 120000.0);
}

BOOST_AUTO_TEST_CASE(FourRoleStaticRequestCostProbesFullMeshInTwoRounds)
{
  auto f = oracle();
  const auto& samples = f.at("seal_cases");
  const auto cpu = std::find_if(samples.begin(), samples.end(),
    [](const auto& value) { return value.at("name") == "cpu"; });
  BOOST_REQUIRE(cpu != samples.end());
  auto sample = *cpu;
  const std::vector<std::string> pool{"/provider/a", "/provider/b", "/provider/c", "/provider/d"};
  for (const auto* extraName : {"/provider/c", "/provider/d"}) {
    auto entry = f["policy"]["entries"].back();
    entry["provider"] = extraName;
    entry["keyLocatorPrefix"] = std::string(extraName) + "/KEY/fixture";
    entry["certificateName"] = std::string(extraName) + "/KEY/fixture/issuer/v=1";
    f["policy"]["entries"].push_back(entry);
    auto offer = nativeParseJson(sample["offers"].back().get<std::string>());
    offer["provider"] = offer["topology"]["provider"] = extraName;
    sample["offers"].push_back(nativeCanonicalJson(offer));
  }
  const std::vector<std::string> ranks{
    "/LLM/Pipeline/Stage/0/Tensor/Rank/0",
    "/LLM/Pipeline/Stage/0/Tensor/Rank/1",
    "/LLM/Pipeline/Stage/0/Tensor/Rank/2",
    "/LLM/Pipeline/Stage/0/Tensor/Rank/3"};
  for (auto& wire : sample["offers"]) {
    auto updated = wire.get<std::string>();
    for (const auto& r : ranks)
      updated = resignOfferAcceptingRole(updated, r);
    wire = std::move(updated);
  }
  Input input(f, sample);
  const auto baseRole = input.roles.front();
  input.roles.clear();
  for (std::size_t r = 0; r < ranks.size(); ++r) {
    auto role = baseRole;
    role.role = role.selectedRole = ranks[r];
    role.roleKind = "TENSOR_RANK";
    role.layerBegin = 0;
    role.layerEnd = 64;
    role.artifactDigest = nativePlanningDigest("tp4-probe-r" + std::to_string(r));
    input.roles.push_back(std::move(role));
  }
  auto& plan = input.split.executionPlan;
  plan.roles = ranks;
  plan.tensorDegree = 4;
  plan.stepPlanVersion = NATIVE_STEP_PLAN_VERSION_V2;
  plan.stageLayout.clear();
  NativeStageLayout stage;
  stage.stageId = "stage-0";
  stage.unitRoleIds = ranks;
  plan.stageLayout.push_back(std::move(stage));
  plan.dependencies.clear();
  plan.steps.clear();
  NativePlacementCostInput cost;
  const auto addStep = [&](const std::string& id, const std::string& unit,
                           const std::vector<std::pair<std::string, std::string>>& deps) {
    NativeExecutionStepSpec step;
    step.stepId = id;
    step.unitId = unit;
    step.iterations = 1;
    for (const auto& [prodStep, prodSlot] : deps) {
      NativeStepSlotSpec slot;
      slot.producerStepId = prodStep;
      slot.producerSlotId = prodSlot;
      slot.dtype = "float32";
      slot.shape = {std::string("sequence_length"), std::int64_t{5120}};
      cost.elementsPerToken[{prodStep, prodSlot}] = 5120;
      step.inputSlots.push_back(std::move(slot));
    }
    plan.steps.push_back(std::move(step));
  };
  addStep("INIT", ranks[0], {});
  std::vector<std::pair<std::string, std::string>> prevWave{{"INIT", "out"}};
  for (int layer = 0; layer < 2; ++layer) {
    std::vector<std::pair<std::string, std::string>> attnWave;
    for (std::size_t r = 0; r < ranks.size(); ++r) {
      const std::string id = "ATTN/" + std::to_string(layer) + "/r" + std::to_string(r);
      addStep(id, ranks[r], prevWave);
      attnWave.emplace_back(id, "partial");
    }
    prevWave = std::move(attnWave);
  }
  addStep("HEAD", ranks.back(), prevWave);
  for (std::size_t i = 0; i < ranks.size(); ++i)
    for (std::size_t j = i + 1; j < ranks.size(); ++j)
      input.context.distinctProviderPairs.emplace_back(ranks[i], ranks[j]);
  input.context.allowedGoodputEdges = NativeJson::array();
  input.context.allowedRttPairs = NativeJson::array();
  for (const auto& a : pool) {
    for (const auto& b : pool) {
      if (a == b) continue;
      input.context.allowedGoodputEdges.push_back(
        NativeJson{{"src_provider", a}, {"dst_provider", b}});
      input.context.allowedRttPairs.push_back(
        NativeJson{{"src_provider", a}, {"dst_provider", b}});
    }
  }
  const auto calibration = NativePlacementCalibration::parse(NativeJson{
    {"schema", "ndnsf-di-cpu-calibration-v2"}, {"unit", "ms"},
    {"source_digest", nativePlanningDigest("source")}, {"precision", "fp32"},
    {"quantization", "int4"}, {"backend", "onnxruntime-cpu"}, {"cpu", "fixture"},
    {"max_input_tokens", 8U}, {"max_context_tokens", 64U}, {"result_ms", 0.0},
    {"total_layers", 64U},
    {"rows", NativeJson::array({
      NativeJson{{"degree", 4U}, {"threads", 1U}, {"samples", 4U},
        {"cold_ms", 298592.736}, {"assembled_ms", 298592.736}, {"warm_ms", 500.0},
        {"prefill_ms_per_layer", 48.98097}, {"decode_ms_per_layer", 19.741}}})}});
  auto view = makeV4PlacementSnapshot(input, input.roles, 1000000, false);
  auto& links = view["eligible_link_observations"];
  links.clear();
  std::map<std::string, std::string> bootByProvider;
  for (const auto& offer : view["provider_offers"])
    bootByProvider.emplace(offer.at("provider").get<std::string>(),
                           offer.at("boot_epoch").get<std::string>());
  std::array<double, ndn_service_framework::NETWORK_PROBE_WARMED_SEGMENTS - 1> fastArrivals{};
  fastArrivals.fill(0.03);
  std::array<double, ndn_service_framework::NETWORK_PROBE_WARMED_SEGMENTS - 2> fastSource{};
  fastSource.fill(0.002);
  const double bound = ndn_service_framework::conservativeWarmedNetworkProbeTrainRateBound(
    fastArrivals, fastSource, ndn_service_framework::NETWORK_PROBE_WARMED_PAYLOAD_BYTES, true);
  std::set<std::pair<std::string, std::string>> seenGoodput;
  std::set<std::pair<std::string, std::string>> seenRtt;
  auto mergeIntent = [&](const NativePlacementProbeIntentV1& intent) {
    for (const auto& observer : intent.observers) {
      for (const auto& edge : observer.goodputEdges) {
        const auto key = std::make_pair(edge.sourceProvider, edge.destinationProvider);
        BOOST_CHECK(seenGoodput.insert(key).second);
        links.push_back(NativeJson{{"src_peer", key.first}, {"dst_peer", key.second},
          {"reported_by", key.second}, {"source_kind", "TARGETED_RESPONSE"},
          {"row", NativeJson{
            {"kind", "ACTIVE_PROBE_GOODPUT"}, {"src_peer", key.first}, {"dst_peer", key.second},
            {"direction_semantics", "PAYLOAD_SOURCE_TO_RECEIVER"},
            {"observer_peer", key.second}, {"captured_at_ms", 190U}, {"expires_at_ms", 300U},
            {"sample_count", 1U}, {"payload_bytes", 65536U}, {"wire_bytes", 81920U},
            {"elapsed_ms", 20.0}, {"goodput_mbps", bound},
            {"source_digest", nativePlanningDigest(key.first + "->" + key.second)},
            {"probe_complete", true}, {"probe_segments_sent", 16U},
            {"probe_signature_valid", true}, {"probe_profile_validated", true},
            {"probe_profile_digest", ndn_service_framework::NETWORK_PROBE_TRAIN_PROFILE_DIGEST},
            {"probe_source_timing_validated", true},
            {"probe_source_send_gaps_ms", NativeJson(fastSource)},
            {"probe_data_arrival_gaps_ms", NativeJson(fastArrivals)},
            {"probe_rate_status", "CONSERVATIVE_BOUND"},
            {"probe_rate_reason", "CLOCK_RESOLUTION"},
            {"probe_train_goodput_mbps", bound},
            {"probe_rtt_ms", NativeJson(std::vector<double>(16, 4.0))},
            {"probe_data_wire_bytes", NativeJson(std::vector<std::uint64_t>(16, 5120))}}}});
      }
      for (const auto& pair : observer.rttPairs) {
        const auto key = std::make_pair(pair.sourceProvider, pair.destinationProvider);
        BOOST_CHECK(seenRtt.insert(key).second);
        links.push_back(NativeJson{{"reported_by", key.first}, {"row", {
          {"kind", "ACTIVE_PROBE_RTT"}, {"direction_semantics", "REQUESTER_RESPONDER_ROUND_TRIP"},
          {"observer_peer", key.first}, {"observer_boot_epoch", bootByProvider.at(key.first)},
          {"src_peer", key.first}, {"src_boot_epoch", bootByProvider.at(key.first)},
          {"dst_peer", key.second}, {"dst_boot_epoch", bootByProvider.at(key.second)},
          {"captured_at_ms", 190U}, {"expires_at_ms", 300U}, {"rtt_ms", 4.0},
          {"source_digest", nativePlanningDigest(key.first + "<-" + key.second)}}}});
      }
    }
  };
  auto countIntent = [](const NativePlacementProbeIntentV1& intent) {
    std::size_t g = 0, r = 0;
    for (const auto& o : intent.observers) {
      g += o.goodputEdges.size();
      r += o.rttPairs.size();
    }
    return std::make_pair(g, r);
  };
  cost.plan = &plan;
  cost.sourceDigest = calibration.sourceDigest;
  cost.precision = "fp32";
  cost.quantization = "int4";
  cost.inputTokens = 4;
  cost.generatedTokens = 24;
  cost.expectedTurns = 10;
  cost.tokenName = "input_ids";
  cost.outputRole = ranks.back();
  cost.tokenConsumers = ranks;
  cost.calibration = &calibration;
  ExtensionControl control{};
  control.costInput = &cost;
  control.allowPlacementBudgetFallback = false;
  const NativeObservationAwarePlacementV4 strategy(32, 4096, "request-cost-v2");
  auto runPass = [&](const bool probeCompleted) {
    input.context.placementProbeRoundCompleted = probeCompleted;
    input.context.placementObservationSnapshotDigest =
      nativePlanningDigest(nativeCanonicalJson(view));
    input.context.placementObservationSnapshot = view;
    return strategy.proposeRoles(
      input.context, input.ackDigest, input.roles, input.offers, 200, control);
  };

  // Round 1: full 4-node mesh (12 goodput + 12 rtt = 24 > LIMIT 16) emits 8 complete pairs (16 items).
  const auto round1 = runPass(false);
  BOOST_REQUIRE(round1.placementProbeIntent);
  const auto [g1, r1] = countIntent(*round1.placementProbeIntent);
  BOOST_CHECK_EQUAL(g1, 8U);
  BOOST_CHECK_EQUAL(r1, 8U);
  mergeIntent(*round1.placementProbeIntent);

  // Round 2 (allowed by NativeRequestPlanner RAII guard): remaining 4 pairs (8 items) fit in one bundle.
  const auto round2 = runPass(false);
  BOOST_REQUIRE(round2.placementProbeIntent);
  const auto [g2, r2] = countIntent(*round2.placementProbeIntent);
  BOOST_CHECK_EQUAL(g2, 4U);
  BOOST_CHECK_EQUAL(r2, 4U);
  mergeIntent(*round2.placementProbeIntent);
  BOOST_CHECK_EQUAL(seenGoodput.size(), 12U);
  BOOST_CHECK_EQUAL(seenRtt.size(), 12U);

  // Round 3: all 12 directed edges measured -> SCORED with zero BASELINE_FALLBACK.
  const auto round3 = runPass(true);
  BOOST_CHECK(!round3.placementProbeIntent);
  BOOST_REQUIRE(round3.placementDecisionV4);
  BOOST_CHECK_EQUAL(round3.placementDecisionV4->at("status"), "SCORED");
  BOOST_CHECK_EQUAL(round3.providerByRole.size(), 4U);
  BOOST_CHECK_GT(round3.placementDecisionV4->at("score_ms").get<double>(), 0.0);
}

BOOST_AUTO_TEST_SUITE_END()
