#include "NDNSF-DistributedInference/cpp/adapters/onnx/NativeOnnxRecipeAssembler.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/NativeQwenPlanner.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/native-qwen-tensor-split.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ExecutionLeaseService.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeJointSplitPlacementCoordinator.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeOfferAdmission.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderHandler.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestCatalog.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestEnvelope.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestPlanner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestPreparation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeV3Placement.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/placement-host-memory.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-gguf-folder.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/random-feasible.hpp"
#include "tests/fixtures/test-resource-paths.hpp"

#include <boost/test/unit_test.hpp>
#include <onnx/onnx_pb.h>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

using namespace ndnsf::di;

std::string
fixturePath(const std::string& name)
{
  return ndnsf::test::testFixturePath(std::filesystem::path("spec242") / name).string();
}

/** A four-layer INT4/GQA Qwen source plus a whole-model adaptive catalog that
 * declares the layer resource profile the joint coordinator prices against. */
struct AdaptiveFixture
{
  NativeCanonicalSource source;
  NativeJson configuration;
  NativeAssemblyControl control{std::chrono::steady_clock::now() + std::chrono::seconds(30),
    [] {}, 64U << 20, 64U << 20};
};

NativeModelDescriptor
qwenDescriptor()
{
  const auto digest = nativePlanningDigest("spec295-adaptive-fixture");
  NativeModelDescriptor model;
  model.modelName = "qwen-fixture";
  model.sourceRevision = "fixture-v1";
  model.modelFormat = "onnx";
  model.precision = "int4";
  model.quantizationSubtype = "weight_only_int4";
  model.adapterId = "qwen";
  model.adapterVersion = "1";
  model.contentDigest = digest;
  model.semanticsDigest = digest;
  model.graphDigest = digest;
  model.adapter.name = "qwen";
  model.adapter.version = "1";
  model.adapter.abi = "onnxruntime";
  model.adapter.modelFormats = {"onnx"};
  model.adapter.tasks = {"text-generation"};
  model.adapter.backends = {"onnxruntime"};
  model.adapter.precisions = {"int4"};
  model.adapter.stateDigest = model.adapter.inputSchemaDigest = digest;
  model.adapter.optionsSchemaDigest = model.adapter.resultSchemaDigest = digest;
  model.adapter.graphSchemaDigest = model.adapter.splitSchemaDigest = digest;
  model.adapter.stateSchemaDigest = digest;
  return model;
}

AdaptiveFixture
makeFixture(const std::string& protectionEpoch = "fixture")
{
  AdaptiveFixture fixture;
  {
    std::ifstream input(fixturePath("four-layer-decode.onnx"), std::ios::binary);
    BOOST_REQUIRE(static_cast<bool>(input));
    fixture.source.modelBytes.assign(std::istreambuf_iterator<char>(input),
                                     std::istreambuf_iterator<char>());
  }
  onnx::ModelProto model;
  BOOST_REQUIRE(model.ParseFromArray(fixture.source.modelBytes.data(),
                                     static_cast<int>(fixture.source.modelBytes.size())));
  std::vector<std::string> nodeNames;
  for (const auto& node : model.graph().node()) nodeNames.push_back(node.name());
  auto descriptor = qwenDescriptor();
  const auto identity = canonicalOnnxSourceIdentity(fixture.source, fixture.control);
  const auto role = std::string("/LLM/Pipeline/Stage/0");
  const auto digest = nativePlanningDigest("spec295-adaptive-fixture-model");
  NativeJson configuration = {
    {"schema", "ndnsf-di-native-request-catalog-v1"},
    {"model", nativeParseJson(descriptor.canonicalJson())},
    {"source", {{"data_name", "/fixture/source"},
      {"digest", nativePlanningDigest(fixture.source.modelBytes.data(),
                                      fixture.source.modelBytes.size())},
      {"model_manifest_digest", digest}, {"canonical_graph_digest", identity.graphDigest}}},
    {"recipe", {{"artifact_profile_digest", digest}, {"assembler_descriptor_digest", digest},
      {"backend_abi", "onnxruntime"}, {"precision", "int4"},
      {"quantization", "weight_only_int4"}, {"layout", "BNSH"}, {"padding", "none"},
      {"protection_epoch", protectionEpoch}, {"max_source_bytes", 64U << 20},
      {"max_assembled_bytes", 64U << 20}, {"max_nodes", 512}}},
    {"publication", {{"artifact_root", "/fixture/artifact"}}},
    {"input_format", "OPAQUE"}, {"max_payload_bytes", 1U << 20}};
  const auto resources = nativeParseJson(NativeRoleResourceRequirement{
    {"onnxruntime"}, 64U << 20, 0, 0, 0, 0, 1.0}.canonicalJson());
  configuration["splitter"] = {
    {"kind", "QWEN"}, {"roles", {role}}, {"layer_ranges", {{0, 4}}},
    {"tensor_degrees", {1}},
    {"artifact_digests_by_role", {{role, digest}}},
    {"weight_bytes_by_role", {{role, 64U << 20}}},
    {"resources_by_role", {{role, resources}}},
    {"input_ingress_role", role}, {"result_egress_role", role},
    {"adaptive", true},
    {"layer_resource_profile", {
      {"layers", 4}, {"hidden", 64}, {"vocab", 64}, {"weight_bytes", 64U << 20},
      {"embedding_bytes", 0}, {"kv_bytes_per_token", 4096},
      {"activation_bytes", 0}, {"workspace_bytes", 0}, {"transient_bytes", 0}}}};
  // Planning graph identity for the whole-model adaptive catalog.
  std::vector<std::string> order{"embedding"};
  for (std::uint64_t layer = 0; layer < 4; ++layer)
    order.push_back("layer-" + std::string(layer < 10 ? "0" : "") + std::to_string(layer));
  order.push_back("final-norm-head");
  std::vector<std::string> edges;
  for (std::size_t index = 1; index < order.size(); ++index)
    edges.push_back(index == 1
      ? "hidden-embedding-to-layer-00"
      : index == order.size() - 1
        ? "hidden-layer-3-to-final"
        : "hidden-layer-" + std::to_string(index - 2) + "-to-" +
          std::to_string(index - 1));
  configuration["model"]["graph_digest"] = nativePlanningDigest(nativeCanonicalJson(NativeJson{
    {"model", descriptor.modelName}, {"revision", descriptor.sourceRevision},
    {"precision", descriptor.precision}, {"decode_mode", "single-token-autoregressive"},
    {"modality", "text-only"}, {"mtp_enabled", false}, {"thinking_mode", "disabled"},
    {"layer_ranges", NativeJson::array({NativeJson::array({0, 4})})},
    {"nodes", order}, {"edges", edges}, {"legal_cuts", edges}}));
  for (const auto& entry : qwen::classifyQwenTpEntryNodes(nodeNames, 4)) {
    const auto semantic = entry.kind == "INIT" ? "embedding" : entry.kind == "HEAD"
      ? "final-norm-head" : "layer-0" + std::to_string(entry.layer);
    for (const auto index : entry.nodeIndices)
      configuration["node_mapping"][semantic].push_back(index);
  }
  for (std::uint64_t layer = 0; layer < 4; ++layer) {
    for (const std::string component : {"key", "value"}) {
      const auto layerText = std::to_string(layer);
      configuration["state_inputs"][role]["past_" + component + "." + layerText] =
        {"past_key_values." + layerText + "." + component};
      configuration["state_outputs"][role]["present_" + component + "." + layerText] =
        {"present." + layerText + "." + component};
    }
  }
  fixture.configuration = std::move(configuration);
  return fixture;
}

NativeJson
jointLayout(const std::vector<std::vector<std::uint64_t>>& stages,
            const std::vector<std::uint64_t>& degrees,
            const std::vector<NativeJson>& rankWeights)
{
  NativeJson layout = {
    {"schema", "ndnsf-di-joint-layout-v1"},
    {"stage_layers", NativeJson::array()},
    {"tensor_degrees", degrees},
    {"rank_weights", NativeJson::array()},
    {"stage_providers", NativeJson::array()},
    {"expected_turns", 2}};
  for (const auto& stage : stages)
    layout["stage_layers"].push_back(NativeJson::array({stage[0], stage[1]}));
  for (const auto& weights : rankWeights) layout["rank_weights"].push_back(weights);
  return layout;
}

NativeRequestControl
requestControl()
{
  return NativeRequestControl{"/test/request", 1,
    std::chrono::steady_clock::now() + std::chrono::seconds(10), [] { return false; }};
}

} // namespace

BOOST_AUTO_TEST_SUITE(AdaptiveSplit)

BOOST_AUTO_TEST_CASE(WholeModelFallbackKeepsAdaptiveIdentityAndPreparedRole)
{
  auto fixture = makeFixture();
  const auto loaded = NativeRequestCatalog::load(nativeCanonicalJson(fixture.configuration),
                                                 fixture.source, fixture.control);
  BOOST_REQUIRE(loaded.cooperativeSplitter);
  BOOST_CHECK_EQUAL(loaded.cooperativeSplitter->identity().name, "native-qwen-adaptive-split");
  BOOST_CHECK(loaded.adaptiveSplitter);
  BOOST_CHECK(loaded.dynamicLayoutMaterializer);
  BOOST_CHECK_EQUAL(loaded.jointLayerProfile.totalLayers, 4U);
  BOOST_CHECK_EQUAL(loaded.jointLayerProfile.headBytes, 0U);
  auto withFixed = fixture.configuration;
  withFixed["splitter"]["layer_resource_profile"]["embedding_bytes"] = 1U << 20;
  const auto priced = NativeRequestCatalog::load(nativeCanonicalJson(withFixed),
                                                 fixture.source, fixture.control);
  BOOST_CHECK_GT(priced.jointLayerProfile.headBytes, 0U);
  BOOST_CHECK_EQUAL(priced.jointLayerProfile.headBytes + priced.jointLayerProfile.embeddingBytes,
                    1U << 20);
  BOOST_REQUIRE(loaded.planningCache);
  BOOST_REQUIRE_EQUAL(loaded.planningCache->candidates.size(), 1U);
  const std::vector<std::string> peers{"/p/a", "/p/b"};
  const auto fixed = buildNativePlacementProbeAllowlistV4(*loaded.planningCache, 8, peers);
  BOOST_REQUIRE(fixed);
  BOOST_CHECK(fixed->goodputEdges.empty());
  const auto adaptive = buildNativePlacementProbeAllowlistV4(*loaded.planningCache, 8,
                                                              peers, loaded.adaptiveSplitter);
  BOOST_REQUIRE(adaptive);
  BOOST_CHECK_EQUAL(adaptive->goodputEdges.size(), 2U);
  BOOST_CHECK_EQUAL(adaptive->rttPairs.size(), 2U);
  const auto single = buildNativePlacementProbeAllowlistV4(*loaded.planningCache, 8,
                                                            {"/p/a"}, loaded.adaptiveSplitter);
  BOOST_REQUIRE(single);
  BOOST_CHECK(single->rttPairs.empty());
  BOOST_CHECK(single->goodputEdges.empty());
  const auto& prepared = loaded.planningCache->candidates.front();
  BOOST_CHECK_EQUAL(loaded.jointLayerProfile.sourceLimitBytes, prepared.roles.front().maxSourceBytes);
  BOOST_CHECK_EQUAL(prepared.candidate.splitter.name, "native-qwen-adaptive-split");
  BOOST_REQUIRE_EQUAL(prepared.roles.size(), 1U);
  BOOST_CHECK_EQUAL(prepared.roles.front().role, "/LLM/Pipeline/Stage/0");
  BOOST_CHECK_EQUAL(prepared.roles.front().layerBegin, 0U);
  BOOST_CHECK_EQUAL(prepared.roles.front().layerEnd, 4U);
  const auto candidates = loaded.cooperativeSplitter->enumerate(loaded.model.descriptor,
    loaded.model.graph, NativeCandidateBudget{1}, ExtensionControl{
      std::chrono::steady_clock::now() + std::chrono::seconds(10), [] { return false; }});
  BOOST_REQUIRE_EQUAL(candidates.size(), 1U);
  BOOST_CHECK_EQUAL(candidates.front().splitter.name, "native-qwen-adaptive-split");
  BOOST_CHECK_EQUAL(candidates.front().graphDigest, loaded.model.graph.graphDigest);
}

BOOST_AUTO_TEST_CASE(MaterializesPipelineStagesWithPerStageStateMapping)
{
  auto fixture = makeFixture();
  const auto loaded = NativeRequestCatalog::load(nativeCanonicalJson(fixture.configuration),
                                                 fixture.source, fixture.control);
  const auto control = requestControl();
  const auto layout = jointLayout({{0, 2}, {2, 4}}, {1, 1},
    {NativeJson::array(), NativeJson::array()});
  const auto materialized = loaded.dynamicLayoutMaterializer(
    NativeDynamicLayoutRequest{layout, 2}, control);
  BOOST_REQUIRE(materialized);
  const auto& candidate = materialized->candidate;
  BOOST_CHECK_EQUAL(candidate.splitter.name, "native-qwen-adaptive-split");
  BOOST_CHECK_EQUAL(candidate.graphDigest, loaded.model.graph.graphDigest);
  BOOST_REQUIRE_EQUAL(candidate.executionPlan.roles.size(), 2U);
  BOOST_CHECK_EQUAL(candidate.executionPlan.roles[0], "/LLM/Pipeline/Stage/0");
  BOOST_CHECK_EQUAL(candidate.executionPlan.roles[1], "/LLM/Pipeline/Stage/1");
  BOOST_REQUIRE_EQUAL(materialized->roles.size(), 2U);
  std::map<std::string, std::pair<std::uint64_t, std::uint64_t>> ranges;
  for (const auto& role : materialized->roles) {
    ranges[role.role] = {role.layerBegin, role.layerEnd};
    BOOST_CHECK_EQUAL(role.roleKind, "PIPELINE_RANGE");
    BOOST_CHECK_EQUAL(role.graphDigest, loaded.model.canonicalGraphDigest);
  }
  BOOST_CHECK_EQUAL(ranges.at("/LLM/Pipeline/Stage/0").first, 0U);
  BOOST_CHECK_EQUAL(ranges.at("/LLM/Pipeline/Stage/0").second, 2U);
  BOOST_CHECK_EQUAL(ranges.at("/LLM/Pipeline/Stage/1").first, 2U);
  BOOST_CHECK_EQUAL(ranges.at("/LLM/Pipeline/Stage/1").second, 4U);
  BOOST_CHECK_EQUAL(materialized->roles.front().expectedInputs.size(), 5U);
  BOOST_CHECK_EQUAL(materialized->roles.back().expectedOutputs.size(), 5U);
  // Stage 0 exports the model input plus its four KV inputs; its boundary to
  // stage 1 carries the hidden state and the residual, so the middle frontier
  // is two tensors larger than the model boundaries.
  BOOST_CHECK_EQUAL(materialized->roles.front().expectedOutputs.size(), 6U);
  BOOST_CHECK_EQUAL(materialized->roles.back().expectedInputs.size(), 6U);
  BOOST_CHECK_EQUAL(candidate.roleStateInputsByRole.at("/LLM/Pipeline/Stage/0").size(), 4U);
  BOOST_CHECK_EQUAL(candidate.roleStateOutputsByRole.at("/LLM/Pipeline/Stage/1").size(), 4U);
}

BOOST_AUTO_TEST_CASE(FixedAndAdaptivePipelineUseTheSameStageBudgets)
{
  auto fixture = makeFixture();
  auto& root = fixture.configuration;
  auto& split = root["splitter"];
  const std::string first = "/LLM/Pipeline/Stage/0";
  const std::string last = "/LLM/Pipeline/Stage/1";
  constexpr auto mib = 1ULL << 20;
  split["resources_by_role"][first]["kv_bytes"] = 16 * mib;
  root["recipe"]["max_assembled_bytes"] = 128 * mib;
  const auto adaptive = NativeRequestCatalog::load(nativeCanonicalJson(root), fixture.source,
                                                   fixture.control);
  const auto joint = jointLayout({{0, 1}, {1, 4}}, {1, 1},
                                 {NativeJson::array(), NativeJson::array()});
  const auto dynamic = adaptive.dynamicLayoutMaterializer({joint, 2}, requestControl());
  BOOST_REQUIRE(dynamic);
  split.erase("adaptive");
  split.erase("layer_resource_profile");
  const auto layouts = NativeJson::array({NativeJson{
    {"layer_counts", {1U, 3U}}, {"tensor_degrees", {1U, 1U}}}});
  auto fixed = qwen::deriveQwenLayoutCatalog(root, layouts, 1);
  const auto load = [&] {
    return NativeRequestCatalog::load(nativeCanonicalJson(fixed), fixture.source, fixture.control);
  };
  const auto catalog = load();
  const auto& prepared = catalog.planningCache->candidates.front();
  BOOST_REQUIRE_EQUAL(prepared.roles.size(), 2U);
  for (const auto& role : prepared.roles) {
    const auto& req = prepared.candidate.requirementsByRole.at(role.role);
    BOOST_CHECK_EQUAL(*req.kvBytes, role.role == first ? 4 * mib : 12 * mib);
    BOOST_CHECK_LT(*req.weightBytes, 64 * mib);
    BOOST_CHECK_EQUAL(req.canonicalJson(),
                      dynamic->candidate.requirementsByRole.at(role.role).canonicalJson());
    const auto memory = adaptive.jointLayerProfile.pipelineMemory(role.layerBegin, role.layerEnd);
    BOOST_CHECK_EQUAL(memory.initializerBytes, *req.weightBytes);
    BOOST_CHECK_EQUAL(memory.peakBytes, *req.estimatedPeakGpuMemoryBytes());
    BOOST_CHECK_EQUAL(role.requiredDeviceMemoryMb, (memory.peakBytes + mib - 1) / mib);
  }
  NativeJointProviderProfile peer;
  peer.provider = "/cpu";
  peer.prefillMsPerLayer = peer.decodeMsPerLayer = 1;
  peer.cpuMillicores = 1000;
  peer.hostMemoryBytes = 128 * mib;
  peer.stagingBytes = 64 * mib;
  const auto& profile = adaptive.jointLayerProfile;
  BOOST_REQUIRE(profile.mayFitRole(peer));
  NativeJointSplitPlacementRequest request;
  request.layerProfile = profile;
  request.generatedTokens = 2;
  request.providers.push_back(peer);
  peer.provider = "/other";
  request.providers.push_back(peer);
  request.edges[{"/cpu", "/other"}] = {1000, 1, 0, 1, 4096, true};
  request.edges[{"/other", "/cpu"}] = {1000, 1, 0, 1, 4096, true};
  const NativeJointSplitPlacementCoordinator coordinator;
  request.skeletons = {{NativeJointSkeletonMode::SINGLE, 1, {1}, {}}};
  BOOST_CHECK(coordinator.run(request).candidates.empty());
  request.skeletons = {{NativeJointSkeletonMode::PIPELINE, 2, {1, 1}, {}}};
  BOOST_CHECK(!coordinator.run(request).candidates.empty());
  --request.providers[0].hostMemoryBytes;
  BOOST_CHECK(coordinator.run(request).candidates.empty());
  ++request.providers[0].hostMemoryBytes;
  BOOST_CHECK(!coordinator.run(request).candidates.empty());
  fixed["splitter"]["resources_by_role"][last]["kv_bytes"] = 8 * mib;
  BOOST_CHECK_THROW(load(), std::invalid_argument);
  fixed["splitter"].erase("resources_from_whole_model");
  const auto manual = load();
  BOOST_CHECK_EQUAL(*manual.planningCache->candidates.front().candidate
                      .requirementsByRole.at(last).kvBytes, 8 * mib);
}

BOOST_AUTO_TEST_CASE(MaterializesTensorParallelRanksWithDistinctArtifacts)
{
  auto fixture = makeFixture();
  const auto loaded = NativeRequestCatalog::load(nativeCanonicalJson(fixture.configuration),
                                                 fixture.source, fixture.control);
  const auto control = requestControl();
  const auto layout = jointLayout({{0, 4}}, {2}, {NativeJson::array({1, 1})});
  const auto materialized = loaded.dynamicLayoutMaterializer(
    NativeDynamicLayoutRequest{layout, 2}, control);
  BOOST_REQUIRE(materialized);
  const auto& candidate = materialized->candidate;
  BOOST_CHECK_EQUAL(candidate.graphDigest, loaded.model.graph.graphDigest);
  BOOST_REQUIRE_EQUAL(candidate.executionPlan.roles.size(), 2U);
  BOOST_REQUIRE_EQUAL(materialized->roles.size(), 2U);
  const auto& profile = loaded.jointLayerProfile;
  const auto stage = profile.pipelineMemory(0, 4);
  const auto rank = profile.tensorMemory(0, 4, {1, 1});
  BOOST_CHECK_EQUAL(rank.initializerBytes, stage.initializerBytes);
  // The four-layer fixture has 92,160 bytes of packed projections and scales.
  // The embedding, norms, constants and head stay whole on both ranks.
  BOOST_CHECK_EQUAL(stage.initializerBytes, 129444U);
  BOOST_CHECK_EQUAL(rank.peakBytes, 129444U - 92160U / 2);
  BOOST_CHECK_LT(rank.peakBytes, stage.peakBytes);
  std::set<std::string> artifacts;
  for (const auto& role : materialized->roles) {
    BOOST_CHECK(role.selectedRole.find("/Tensor/Rank/") != std::string::npos);
    BOOST_CHECK_EQUAL(role.roleKind, "TENSOR_RANK");
    BOOST_CHECK_EQUAL(role.layerBegin, 0U);
    BOOST_CHECK_EQUAL(role.layerEnd, 4U);
    BOOST_CHECK_EQUAL(role.tensorParallelDegree, 2U);
    BOOST_CHECK_EQUAL(role.requiredDeviceMemoryMb, (rank.peakBytes + 1048575) / 1048576);
    BOOST_CHECK_EQUAL(role.maxAssembledBytes, detail::roleMaxAssembledBytes(
      stage.initializerBytes, rank.peakBytes, profile.assemblyLimitBytes));
    artifacts.insert(role.artifactDigest);
  }
  BOOST_CHECK_EQUAL(artifacts.size(), 2U);
}

BOOST_AUTO_TEST_CASE(TensorStateBudgetUsesResolvedHeads)
{
  auto fixture = makeFixture();
  auto& profiles = fixture.configuration["splitter"]["resources_by_role"];
  profiles.at("/LLM/Pipeline/Stage/0")["kv_bytes"] = 12000;
  const auto loaded = NativeRequestCatalog::load(nativeCanonicalJson(fixture.configuration),
                                                 fixture.source, fixture.control);
  // The two KV heads cannot be split in thirds. Both ranks own exactly one.
  const auto layout = jointLayout({{0, 2}, {2, 4}}, {2, 1},
    {NativeJson::array({1, 2}), NativeJson::array()});
  const auto materialized = loaded.dynamicLayoutMaterializer(
    NativeDynamicLayoutRequest{layout, 2}, requestControl());
  BOOST_REQUIRE(materialized);
  const auto& profile = loaded.jointLayerProfile;
  const auto rank = profile.tensorMemory(0, 2, {1, 2});
  for (const auto& role : materialized->roles) {
    const auto& req = materialized->candidate.requirementsByRole.at(role.selectedRole);
    BOOST_REQUIRE(req.kvBytes);
    BOOST_CHECK_EQUAL(*req.kvBytes, role.layerBegin == 0 ? 3000U : 6000U);
    if (role.layerBegin == 0)
      BOOST_CHECK_EQUAL(*req.estimatedPeakGpuMemoryBytes(), rank.peakBytes);
  }
}

BOOST_AUTO_TEST_CASE(TensorSearchAndAdmissionReserveTheStageBeforeSlicing)
{
  constexpr auto mib = 1ULL << 20;
  NativeJointSplitPlacementRequest req;
  auto& profile = req.layerProfile;
  profile.totalLayers = 4;
  profile.hiddenBytes = 256;
  profile.weightBytesPerLayer = 64 * mib;
  profile.sourceLimitBytes = 260 * mib;
  profile.assemblyLimitBytes = 512 * mib;
  profile.tensorMemory = [] (auto, auto, const auto&) {
    return NativeJointLayerResourceProfile::PipelineMemory{256ULL << 20, 160ULL << 20};
  };
  // 256 MiB of stage initializers, 45% headroom rounded up, 32 MiB graph margin.
  const auto staging = (256 * mib * 145 + 99) / 100 + 32 * mib;
  req.generatedTokens = 2;
  req.skeletons = {{NativeJointSkeletonMode::TENSOR_PARALLEL, 1, {2}, {{1, 1}}}};
  for (const auto* name : {"/a", "/b"}) {
    NativeJointProviderProfile peer;
    peer.provider = name;
    peer.prefillMsPerLayer = peer.decodeMsPerLayer = 1;
    peer.cpuMillicores = 1000;
    peer.hostMemoryBytes = profile.sourceLimitBytes + staging;
    peer.stagingBytes = staging;
    req.providers.push_back(peer);
  }
  req.edges[{"/a", "/b"}] = req.edges[{"/b", "/a"}] = {1000, 1, 0, 1, 4096, true};
  const NativeJointSplitPlacementCoordinator coordinator;
  const auto check = [&] (bool fits) {
    const auto admitted = coordinator.admit(req, req.skeletons.front(), {4}, {0, 1});
    const auto ranked = coordinator.run(req);
    BOOST_CHECK_EQUAL(admitted.has_value(), fits);
    BOOST_CHECK_EQUAL(!ranked.candidates.empty(), fits);
    if (fits && admitted && !ranked.candidates.empty()) {
      for (const auto& role : admitted->roles)
        BOOST_CHECK_EQUAL(role.stagingBytes, staging);
      for (const auto& role : ranked.candidates.front().roles)
        BOOST_CHECK_EQUAL(role.stagingBytes, staging);
    }
  };
  check(true);
  --req.providers.front().stagingBytes;
  check(false);
  ++req.providers.front().stagingBytes;
  --req.providers.back().hostMemoryBytes;
  check(false);
  ++req.providers.back().hostMemoryBytes;
  check(true);
}

BOOST_AUTO_TEST_CASE(MaterializesHybridLayoutAndRejectsIncompleteLayouts)
{
  auto fixture = makeFixture();
  const auto loaded = NativeRequestCatalog::load(nativeCanonicalJson(fixture.configuration),
                                                 fixture.source, fixture.control);
  const auto control = requestControl();
  const auto hybrid = jointLayout({{0, 2}, {2, 4}}, {2, 1},
    {NativeJson::array({1, 2}), NativeJson::array()});
  const auto materialized = loaded.dynamicLayoutMaterializer(
    NativeDynamicLayoutRequest{hybrid, 2}, control);
  BOOST_REQUIRE(materialized);
  const auto& candidate = materialized->candidate;
  BOOST_CHECK_EQUAL(candidate.graphDigest, loaded.model.graph.graphDigest);
  BOOST_REQUIRE_EQUAL(candidate.executionPlan.roles.size(), 3U);
  BOOST_REQUIRE_EQUAL(materialized->roles.size(), 3U);
  const auto& profile = loaded.jointLayerProfile;
  const auto first = profile.pipelineMemory(0, 2);
  const auto rank = profile.tensorMemory(0, 2, {1, 2});
  BOOST_CHECK_EQUAL(rank.initializerBytes, first.initializerBytes);
  BOOST_CHECK_LT(rank.initializerBytes, profile.pipelineMemory(0, 4).initializerBytes);
  for (const auto& role : materialized->roles)
    BOOST_CHECK_EQUAL(role.graphDigest, loaded.model.canonicalGraphDigest);

  // A layout that leaves a layer gap is refused, not thrown out of the
  // materializer: the planner falls through to the next candidate.
  const auto gap = jointLayout({{0, 2}, {3, 4}}, {1, 1},
    {NativeJson::array(), NativeJson::array()});
  BOOST_CHECK(!loaded.dynamicLayoutMaterializer(NativeDynamicLayoutRequest{gap, 2}, control));
  const auto unknown = NativeJson{{"schema", "ndnsf-di-joint-layout-v1"}};
  BOOST_CHECK(!loaded.dynamicLayoutMaterializer(
    NativeDynamicLayoutRequest{unknown, 2}, control));
}

BOOST_AUTO_TEST_CASE(AdaptiveCatalogRejectsGroupedAndMissingProfiles)
{
  auto fixture = makeFixture();
  auto grouped = fixture.configuration;
  grouped["splitter"]["tensor_degrees"] = NativeJson::array({2});
  grouped["splitter"]["rank_artifact_digests_by_role"] = NativeJson::object();
  BOOST_CHECK_THROW(NativeRequestCatalog::load(nativeCanonicalJson(grouped), fixture.source,
                                               fixture.control), std::invalid_argument);
  auto missing = fixture.configuration;
  missing["splitter"].erase("layer_resource_profile");
  BOOST_CHECK_THROW(NativeRequestCatalog::load(nativeCanonicalJson(missing), fixture.source,
                                               fixture.control), std::invalid_argument);
  auto wrongLayers = fixture.configuration;
  wrongLayers["splitter"]["layer_resource_profile"]["layers"] = 5;
  BOOST_CHECK_THROW(NativeRequestCatalog::load(nativeCanonicalJson(wrongLayers), fixture.source,
                                               fixture.control), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(ScoredPlacementKeepsCutOrderOnlyWithinRoundoff)
{
  const double cost = 155000.0;
  BOOST_CHECK_EQUAL(*chooseNativePlanningCandidate(
    {{cost, true}, {std::nextafter(cost, 0.0), true}}), 0U);
  BOOST_CHECK_EQUAL(*chooseNativePlanningCandidate(
    {{cost, true}, {cost - 0.001, true}}), 1U);
}

NativeJson
samplingConfig()
{
  return NativeJson{
    {"mode", "RANDOM_FEASIBLE"}, {"version", 1}, {"phase", "AFTER_ACK"},
    {"levels", {"mode", "stage_degrees", "partition", "ordered_placement"}},
    {"without_replacement", true}, {"primary_cap", 4},
    {"pair_caps", {{"change_split", 1}, {"change_placement", 1}}},
    {"seed_hex", "1122334455667788"}, {"order_seed_hex", "1122334455667799"},
    {"frozen_only", false}, {"use_policy_scores", false},
    {"environment", "toy"}, {"group", "toy-group"}, {"initial_digest", "init"},
    {"split", "train"}, {"purpose", "primary"}, {"draw", 0},
    {"history", NativeJson::array()}, {"check_budget", 4096}};
}

NativeJointSplitPlacementRequest
samplingToy()
{
  NativeJointSplitPlacementRequest request;
  request.layerProfile.totalLayers = 3;
  request.layerProfile.weightBytesPerLayer = 1024;
  request.layerProfile.hiddenBytes = 4096;
  for (auto id : {"/a", "/b", "/c"}) {
    NativeJointProviderProfile p;
    p.provider = id;
    p.cpuMillicores = 2000;
    p.hostMemoryBytes = p.stagingBytes = 1ULL << 32;
    request.providers.push_back(p);
  }
  request.expectedCostOracle = [](const auto&) -> std::optional<double> {
    throw std::logic_error("sampling must not price an action");
  };
  return request;
}

BOOST_AUTO_TEST_CASE(RandomCollectionCoversUnpricedToyAndReplays)
{
  auto request = samplingToy();
  auto config = samplingConfig();
  std::map<NativeJson, int> counts;
  int singles = 0;
  constexpr int TRIALS = 24000;
  for (int i = 0; i < TRIALS; ++i) {
    config["seed_hex"] = std::to_string(1000000000000000ULL + i);
    const auto draw = NativeFeasibleSampler(config).choose(request, true, [] {});
    const auto& r = draw.receipt;
    BOOST_REQUIRE(r.at("complete") && r.at("unique") == 15 && r.at("checked") == 15);
    const auto& key = r.at("action");
    const bool single = key.at(0) == "Single";
    singles += single;
    BOOST_REQUIRE(r.at("branch_counts") ==
                  NativeJson::array({2, 1, single ? 1 : 2, single ? 3 : 6}));
    BOOST_REQUIRE(r.at("probability") == NativeJson::array({1, single ? 6 : 24}));
    ++counts[key];
  }
  double mass = 0.0;
  const auto check = [&](const NativeJson& key, int denominator) {
    const auto n = counts.at(key);
    const double p = 1.0 / denominator;
    mass += p;
    const double z = (n - TRIALS * p) / std::sqrt(TRIALS * p * (1.0 - p));
    BOOST_TEST_MESSAGE(key.dump() << " count=" << n << " z=" << z);
    BOOST_CHECK_LE(std::abs(z), 5.0);
  };
  BOOST_CHECK_LE(std::abs(singles - TRIALS / 2), 5 * std::sqrt(TRIALS * 0.25));
  BOOST_REQUIRE_EQUAL(counts.size(), 15U);
  for (const auto& a : request.providers) {
    const auto device = [](const auto& p) {
      return NativeJson::array({p.provider, p.backend, p.deviceId});
    };
    const auto single = NativeJson::array({"Single", {1}, {{3}, {NativeJson::array()}},
                                          {device(a)}});
    check(single, 6);
    for (const auto& b : request.providers) {
      if (b.provider == a.provider) continue;
      for (auto cut : {1, 2}) {
        const auto pp = NativeJson::array({"PP", {1, 1},
          {{cut, 3}, {NativeJson::array(), NativeJson::array()}}, {device(a), device(b)}});
        check(pp, 24);
      }
    }
  }
  BOOST_CHECK_CLOSE(mass, 1.0, 0.000001);
  NativeFeasibleSampler sampler(config);
  const auto first = sampler.choose(request, true, [] {}).receipt;
  std::reverse(request.providers.begin(), request.providers.end());
  request.providers.front().estimatedWaitMs = 999999;
  request.providers.back().estimatedWaitMs = 1;
  request.providers.front().decodeMsPerLayer = 777;
  BOOST_CHECK(NativeFeasibleSampler(config).choose(request, true, [] {}).receipt == first);
  std::swap(request.providers.front().estimatedWaitMs, request.providers.back().estimatedWaitMs);
  auto renamed = request;
  for (auto& p : renamed.providers)
    p.provider = "/new" + p.provider;
  auto normalized = NativeFeasibleSampler(config).choose(renamed, true, [] {}).receipt.at("action");
  for (auto& device : normalized[3])
    device[0] = device[0].get<std::string>().substr(4);
  BOOST_CHECK(normalized == first.at("action"));
  const auto warm = sampler.choose(request, true, [] {}).receipt;
  BOOST_CHECK(warm.at("replay") && warm.at("action") == first.at("action"));
  for (auto& p : request.providers) {
    if (p.provider == first.at("action")[3][0][0]) p.acceptsRoles = false;
  }
  BOOST_CHECK_EXCEPTION(sampler.choose(request, true, [] {}),
    std::runtime_error, [](const auto& error) {
      return std::string(error.what()) == "DI_SAMPLING_REPLAY_INFEASIBLE";
    });
}

BOOST_AUTO_TEST_CASE(FixedControlUsesAdmittedPoolAndRechecksReplay)
{
  auto request = samplingToy();
  auto config = samplingConfig();
  config["control_action"] = NativeJson::array({
    "PP", {1, 1}, {{1, 3}, {NativeJson::array(), NativeJson::array()}},
    {{"/b", "onnxruntime-cpu", "cpu"}, {"/a", "onnxruntime-cpu", "cpu"}}});
  BOOST_CHECK_THROW(NativeFeasibleSampler{config}, std::invalid_argument);
  config["mode"] = "FIXED_CONTROL";
  config["purpose"] = "control";
  BOOST_CHECK_THROW(NativeFeasibleSampler{config}, std::invalid_argument);
  config["split"] = "control";
  NativeFeasibleSampler sampler(config);
  const auto first = sampler.choose(request, true, [] {}).receipt;
  BOOST_CHECK(first.at("action") == config.at("control_action"));
  BOOST_CHECK(first.at("unique") == 15 && !first.contains("probability"));
  std::reverse(request.providers.begin(), request.providers.end());
  const auto replay = sampler.choose(request, true, [] {}).receipt;
  BOOST_CHECK(replay.at("replay") && replay.at("action") == first.at("action"));
  request.providers.pop_back();
  BOOST_CHECK_THROW(sampler.choose(request, true, [] {}), std::runtime_error);
  BOOST_CHECK_EXCEPTION(NativeFeasibleSampler(config).choose(request, true, [] {}),
    std::runtime_error, [](const auto& error) {
      return std::string(error.what()) == "DI_CONTROL_ACTION_INFEASIBLE";
    });
}

BOOST_AUTO_TEST_CASE(FixedProbeIncludesBothRemoteStagesBeforeFillingTheRing)
{
  auto f = makeFixture();
  const auto loaded = NativeRequestCatalog::load(nativeCanonicalJson(f.configuration),
                                                 f.source, f.control);
  auto req = samplingToy();
  req.generatedTokens = 16;
  auto provider = req.providers.front();
  req.providers.clear();
  std::vector<std::string> roster;
  for (unsigned i = 0; i < 10; ++i) {
    provider.provider = "/p" + std::to_string(i);
    req.providers.push_back(provider);
    roster.push_back(provider.provider);
  }
  auto config = samplingConfig();
  config["mode"] = "FIXED_CONTROL";
  config["purpose"] = config["split"] = "control";
  config["control_action"] = NativeJson::array({
    "PP", {1, 1}, {{1, 3}, {NativeJson::array(), NativeJson::array()}},
    {{"/p0", "onnxruntime-cpu", "cpu"}, {"/p9", "onnxruntime-cpu", "cpu"}}});
  NativeFeasibleSampler sampler(config);
  BOOST_CHECK(NativeFeasibleSampler(samplingConfig()).fixedProbePairs().empty());
  auto preferred = sampler.fixedProbePairs();
  BOOST_REQUIRE_EQUAL(preferred.size(), 1U);
  preferred.insert(preferred.begin(), {"/outside", "/p9"});
  const auto scope = buildNativePlacementProbeAllowlistV4(*loaded.planningCache, 8, roster,
                                                          true, preferred);
  BOOST_REQUIRE(scope);
  BOOST_CHECK_EQUAL(scope->goodputEdges.size(), 16U);
  NativeOfferBindingContext context;
  context.placementObservationSnapshot =
    NativeJson{{"eligible_link_observations", NativeJson::array()}};
  for (const auto& pair : scope->goodputEdges)
    context.allowedGoodputEdges.push_back(NativeJson{{"src_provider", pair.sourceProvider},
                                                     {"dst_provider", pair.destinationProvider}});
  context.allowedRttPairs = context.allowedGoodputEdges;
  for (const auto& pair : scope->goodputEdges) {
    BOOST_CHECK(pair.sourceProvider != "/outside");
    BOOST_CHECK(pair.destinationProvider != "/outside");
  }
  const auto intent = bindJointPlacementLinks(req, context, 100, true, preferred);
  std::size_t total = 0;
  std::size_t hits = 0;
  for (const auto& observer : intent.observers) {
    total += observer.rttPairs.size() + observer.goodputEdges.size();
    for (const auto* rows : {&observer.rttPairs, &observer.goodputEdges}) {
      for (const auto& edge : *rows) {
        if ((edge.sourceProvider == "/p0" && edge.destinationProvider == "/p9") ||
            (edge.sourceProvider == "/p9" && edge.destinationProvider == "/p0"))
          ++hits;
      }
    }
  }
  BOOST_CHECK_EQUAL(total, 16U);
  BOOST_CHECK_EQUAL(hits, 4U);
  context.allowedRttPairs.clear();
  BOOST_CHECK(bindJointPlacementLinks(req, context, 100, true, preferred).observers.empty());

  auto& key = config["control_action"];
  key[3].push_back(NativeJson::array({"/p4", "onnxruntime-cpu", "cpu"}));
  key[3].push_back(NativeJson::array({"/p5", "onnxruntime-cpu", "cpu"}));
  const auto countPairs = [&](const std::string& mode, NativeJson widths) {
    key[0] = mode;
    key[1] = std::move(widths);
    return NativeFeasibleSampler(config).fixedProbePairs().size();
  };
  BOOST_CHECK_EQUAL(countPairs("TP", {4}), 6U);
  BOOST_CHECK_EQUAL(countPairs("PP", {1, 1, 1, 1}), 4U);
  BOOST_CHECK_EQUAL(countPairs("Hybrid", {1, 2, 1}), 6U);
  BOOST_CHECK_THROW(countPairs("TP", {5}), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(FixedControlChecksExactPlacementWhenDomainIsTruncated)
{
  auto request = samplingToy();
  request.layerProfile.totalLayers = 28;
  for (int i = 3; i < 10; ++i) {
    auto p = request.providers.front();
    p.provider = "/p" + std::to_string(i);
    request.providers.push_back(p);
  }
  auto config = samplingConfig();
  config["mode"] = "FIXED_CONTROL";
  config["purpose"] = config["split"] = "control";
  config["control_action"] = NativeJson::array({
    "PP", {1, 1}, {{14, 28}, {NativeJson::array(), NativeJson::array()}},
    {{"/a", "onnxruntime-cpu", "cpu"}, {"/p9", "onnxruntime-cpu", "cpu"}}});
  for (int budget : {1, 4096}) {
    config["check_budget"] = budget;
    NativeFeasibleSampler sampler(config);
    const auto first = sampler.choose(request, false, [] {}).receipt;
    BOOST_CHECK(first.at("complete") == false && first.at("checked") == 1 &&
                first.at("unique") == 1 && !first.contains("probability"));
    BOOST_CHECK(first.at("action") == config.at("control_action"));
    const auto warm = sampler.choose(request, false, [] {}).receipt;
    BOOST_CHECK(warm.at("replay") && warm.at("action") == first.at("action"));
  }
  auto reject = [&] {
    BOOST_CHECK_EXCEPTION(NativeFeasibleSampler(config).choose(request, false, [] {}),
      std::runtime_error, [](const auto& error) {
        return std::string(error.what()) == "DI_CONTROL_ACTION_INFEASIBLE";
      });
  };
  request.providers.back().acceptsRoles = false;
  reject();
  request.providers.back().acceptsRoles = true;
  config["control_action"][3][1][0] = "/a";
  reject();
  config["control_action"][3][1][0] = "/p9";
  config["control_action"][3][1][2] = "cuda:0";
  reject();
  config["control_action"][3][1][2] = "cpu";
  config["control_action"][2][0][0] = 28;
  reject();
}

BOOST_AUTO_TEST_CASE(PreparedCollectionAdmitsAllPermutationsAndPinsEachChild)
{
  std::vector<NativePreparedPlanningCandidate> layouts(2);
  for (std::size_t i = 0; i < layouts.size(); ++i) {
    auto& layout = layouts[i];
    layout.candidate.candidateDigest = nativePlanningDigest("cut-" + std::to_string(i));
    layout.candidate.executionPlan.stageLayout = {{"first", "left", {"r1"}},
                                                    {"last", "right", {"r0"}}};
    layout.roles.resize(2);
  }
  const std::vector<std::string> peers{"/c", "/a", "/b"};
  auto config = samplingConfig();
  config["primary_cap"] = 2;
  std::size_t calls = 0;
  std::string device = "cuda:0";
  const NativeFeasibleSampler::PreparedAdmission admit =
    [&](std::size_t, const auto& owners) -> std::optional<std::vector<NativeJointRolePlacement>> {
      ++calls;
      BOOST_REQUIRE_EQUAL(owners.size(), 2U);
      BOOST_CHECK_NE(owners.front(), owners.back());
      if (owners.front() == "/c") return std::nullopt;
      std::vector<NativeJointRolePlacement> result(2);
      for (std::size_t i = 0; i < owners.size(); ++i) {
        result[i].role = i == 0 ? "r1" : "r0";
        result[i].provider = owners[i];
        result[i].backend = "onnxruntime-cuda";
        result[i].deviceId = device;
      }
      return result;
    };
  NativeFeasibleSampler sampler(config);
  auto first = sampler.choosePrepared(layouts, peers, admit, [] {}).receipt;
  BOOST_CHECK_EQUAL(calls, 12U);
  BOOST_CHECK(first.at("unique") == 8);
  BOOST_CHECK(first.at("rejected") == 4);
  BOOST_CHECK(first.at("probability") == NativeJson::array({1, 8}));
  BOOST_CHECK(first.at("branch_counts") == NativeJson::array({1, 1, 2, 4}));
  BOOST_CHECK(first.at("action").at(0) == "PP");
  BOOST_CHECK(first.at("prepared_candidate") == first.at("action").at(2));
  BOOST_CHECK(!first.contains("layers"));
  const auto replay = sampler.choosePrepared(layouts, peers, admit, [] {}).receipt;
  BOOST_CHECK_EQUAL(calls, 13U);
  BOOST_CHECK(replay.at("replay") == true);
  BOOST_CHECK(replay.at("action") == first.at("action"));
  BOOST_CHECK(!replay.contains("probability"));
  device = "cuda:1";
  BOOST_CHECK_EXCEPTION(sampler.choosePrepared(layouts, peers, admit, [] {}),
    std::runtime_error, [](const auto& e) {
      return std::string(e.what()) == "DI_SAMPLING_REPLAY_INFEASIBLE";
    });
  device = "cuda:0";
  BOOST_CHECK_THROW(sampler.choosePrepared(layouts, {"/other", "/extra"}, admit, [] {}),
                    std::runtime_error);
  auto changed = layouts;
  for (auto& item : changed)
    item.candidate.candidateDigest += "other";
  BOOST_CHECK_THROW(sampler.choosePrepared(changed, peers, admit, [] {}), std::runtime_error);
  BOOST_CHECK_EQUAL(calls, 14U);

  NativeFeasibleSampler filtered(config);
  filtered.bindPreparedFilter([](const auto&, const auto& owners) {
    return owners[0] == "/a" && owners[1] == "/b";
  });
  const auto conditional = filtered.choosePrepared(layouts, peers, admit, [] {}).receipt;
  BOOST_CHECK(conditional.at("unique") == 2);
  BOOST_CHECK(conditional.at("probability") == NativeJson::array({1, 2}));
  BOOST_CHECK_THROW(filtered.bindPreparedFilter([](const auto&, const auto&) { return true; }),
                    std::invalid_argument);
  auto fixed = config;
  fixed["mode"] = "FIXED_CONTROL";
  fixed["purpose"] = fixed["split"] = "control";
  fixed["control_action"] = first.at("action");
  const auto control =
    NativeFeasibleSampler(fixed).choosePrepared(layouts, peers, admit, [] {}).receipt;
  BOOST_CHECK(control.at("action") == first.at("action"));
  BOOST_CHECK(!control.contains("probability"));
  auto partial = config;
  partial["check_budget"] = 11;
  BOOST_CHECK_EXCEPTION(NativeFeasibleSampler(partial).choosePrepared(layouts, peers, admit, [] {}),
    std::runtime_error, [](const auto& e) {
      return std::string(e.what()) == "DI_SAMPLING_CHECK_BUDGET_EXHAUSTED";
    });

  config["draw"] = 1;
  config["history"].push_back(first.at("action"));
  config["pool_digest"] = first.at("pool_digest");
  const auto next = NativeFeasibleSampler(config).choosePrepared(
    layouts, {"/b", "/a", "/c"}, admit, [] {}).receipt;
  BOOST_CHECK(next.at("action") != first.at("action"));
  config["prior_attempts"] = 2;
  config["purpose"] = "change_split";
  auto split = NativeFeasibleSampler(config).choosePrepared(layouts, peers, admit, [] {}).receipt;
  BOOST_CHECK(split.at("action")[2] != first.at("action")[2]);
  BOOST_CHECK(split.at("action")[3] == first.at("action")[3]);
  config["purpose"] = "change_placement";
  auto moved = NativeFeasibleSampler(config).choosePrepared(layouts, peers, admit, [] {}).receipt;
  BOOST_CHECK(moved.at("action")[2] == first.at("action")[2]);
  BOOST_CHECK(moved.at("action")[3] != first.at("action")[3]);
  BOOST_CHECK(moved.at("probability") == NativeJson::array({1, 3}));
}

BOOST_AUTO_TEST_CASE(RandomCollectionPairsDriftAndExhaustion)
{
  auto request = samplingToy();
  auto config = samplingConfig();
  const auto first = NativeFeasibleSampler(config).choose(request, true, [] {}).receipt;
  config["draw"] = 1;
  config["pool_digest"] = first.at("pool_digest");
  config["history"].push_back(first.at("action"));
  const auto next = NativeFeasibleSampler(config).choose(request, true, [] {}).receipt;
  BOOST_CHECK(next.at("action") != first.at("action"));
  config["primary_cap"] = 1;
  config["purpose"] = "change_placement";
  const auto second = NativeFeasibleSampler(config).choose(request, true, [] {}).receipt;
  BOOST_CHECK(second.at("action")[3] != first.at("action")[3]);
  BOOST_CHECK(second.at("action")[2] == first.at("action")[2]);
  BOOST_CHECK(second.at("probability") ==
              NativeJson::array({1, first.at("action")[0] == "Single" ? 2 : 5}));
  config["purpose"] = "change_split";
  auto& anchor = config["history"][0];
  anchor = NativeJson::array({"PP", {1, 1}, {{1, 3}, {NativeJson::array(), NativeJson::array()}},
    {{"/a", "onnxruntime-cpu", "cpu"}, {"/b", "onnxruntime-cpu", "cpu"}}});
  const auto split = NativeFeasibleSampler(config).choose(request, true, [] {}).receipt;
  BOOST_CHECK(split.at("action")[2][0] == NativeJson::array({2, 3}));
  BOOST_CHECK(split.at("action")[3] == anchor[3]);
  BOOST_CHECK(split.at("probability") == NativeJson::array({1, 1}));
  request.providers.pop_back();
  BOOST_CHECK_EXCEPTION(NativeFeasibleSampler(config).choose(request, true, [] {}),
    std::runtime_error, [](const auto& error) {
      return std::string(error.what()) == "DI_SAMPLING_SNAPSHOT_DRIFT";
    });
  config = samplingConfig();
  config["check_budget"] = 1;
  const auto partial = NativeFeasibleSampler(config).choose(request, true, [] {}).receipt;
  BOOST_CHECK(!partial.at("complete") && partial.at("unique") == 1);
  NativeFeasibleSampler pinned(config);
  const auto chosen = pinned.choose(request, true, [] {}).receipt;
  request.providers.push_back(samplingToy().providers.back());
  request.layerProfile.tensorSlices = [](const auto&) -> std::vector<std::uint64_t> {
    throw std::logic_error("warm replay must not build a new sampling pool");
  };
  const auto replay = pinned.choose(request, true, [] {}).receipt;
  BOOST_CHECK(replay.at("replay") && replay.at("checked") == 1 &&
              replay.at("action") == chosen.at("action") && !replay.contains("probability"));
  request.providers.clear();
  BOOST_CHECK_EXCEPTION(NativeFeasibleSampler(config).choose(request, true, [] {}),
    std::runtime_error, [](const auto& error) {
      return std::string(error.what()) == "DI_SAMPLING_NO_ADMITTED_ACK";
    });
  config["split"] = "test";
  BOOST_CHECK_EXCEPTION(NativeFeasibleSampler{config}, std::invalid_argument, [](const auto& error) {
    return std::string(error.what()) == "DI_INVALID_FEASIBLE_SAMPLING";
  });
}

BOOST_AUTO_TEST_CASE(RandomCollectionUsesHardDeviceLimitsWithoutCalibration)
{
  auto request = samplingToy();
  auto config = samplingConfig();
  request.providers[2].acceptsRoles = false;
  auto& gpu = request.providers[1];
  gpu.backend = "onnxruntime-cuda";
  gpu.deviceId = "cuda:0";
  gpu.deviceMemoryBytes = gpu.totalDeviceMemoryBytes = 1ULL << 30;
  request.layerProfile.tensorUnits = 2;
  request.layerProfile.tensorSlices = [](const auto& weights) { return weights; };
  const auto mixed = NativeFeasibleSampler(config).choose(request, false, [] {}).receipt;
  // Two Single plus two cuts in both directions. Mixed-backend TP is excluded.
  BOOST_CHECK(mixed.at("complete") && mixed.at("unique") == 6);
  gpu.deviceMemoryBytes = 0;
  const auto one = NativeFeasibleSampler(config).choose(request, false, [] {}).receipt;
  BOOST_CHECK(one.at("unique") == 1 && one.at("probability") == NativeJson::array({1, 1}));
  config["pool_digest"] = one.at("pool_digest");
  config["history"].push_back(one.at("action"));
  config["draw"] = 1;
  BOOST_CHECK_EXCEPTION(NativeFeasibleSampler(config).choose(request, false, [] {}),
    std::runtime_error, [](const auto& error) {
      return std::string(error.what()) == "DI_SAMPLING_POOL_EXHAUSTED";
    });
  request.providers.front().hostMemoryBytes = 0;
  BOOST_CHECK_EXCEPTION(NativeFeasibleSampler(samplingConfig()).choose(request, false, [] {}),
    std::runtime_error, [](const auto& error) {
      return std::string(error.what()) == "DI_SAMPLING_NO_FEASIBLE_ACTION";
    });
}

BOOST_AUTO_TEST_CASE(RandomCollectionUsesTensorGridAndChecksDeadlines)
{
  auto request = samplingToy();
  request.layerProfile.tensorUnits = 3;
  request.layerProfile.tensorSlices = [](const auto& weights) { return weights; };
  auto config = samplingConfig();
  // Single: 3. PP: 12 + 6. TP: 3*6 + 6. Hybrid: two orders * 3 * 2 * 6.
  auto draw = NativeFeasibleSampler(config).choose(request, false, [] {});
  BOOST_CHECK(draw.receipt.at("complete") && draw.receipt.at("unique") == 117);
  for (int i = 0; i < 7; ++i) {
    auto p = request.providers[0];
    p.provider = "/peer" + std::to_string(i);
    request.providers.push_back(p);
  }
  request.layerProfile.totalLayers = 64;
  draw = NativeFeasibleSampler(config).choose(request, false, [] {});
  BOOST_CHECK(!draw.receipt.at("complete") && draw.receipt.at("checked") == 4096);
  BOOST_CHECK(draw.receipt.at("domain_size") > 4096 && draw.receipt.at("duplicates") == 0);
  BOOST_CHECK(NativeFeasibleSampler(config).choose(request, false, [] {}).receipt == draw.receipt);
  config["batch"] = 1;
  const auto other = NativeFeasibleSampler(config).choose(request, false, [] {}).receipt;
  BOOST_CHECK(other.at("pool_digest") != draw.receipt.at("pool_digest"));
  int calls = 0;
  BOOST_CHECK_EXCEPTION(NativeFeasibleSampler(config).choose(request, false, [&] {
    if (++calls == 5) throw std::runtime_error("cancelled");
  }), std::runtime_error, [](const auto& e) { return std::string(e.what()) == "cancelled"; });
  BOOST_CHECK_EQUAL(calls, 5);
}

BOOST_AUTO_TEST_CASE(ProbeBudgetReachesTheOnlyFeasiblePair)
{
  constexpr std::uint64_t GiB = 1ULL << 30;
  NativeJointSplitPlacementRequest req;
  req.layerProfile.totalLayers = 4;
  req.layerProfile.weightBytesPerLayer = GiB / 4;
  req.layerProfile.hiddenBytes = 4096;
  req.layerProfile.sourceLimitBytes = GiB;
  req.layerProfile.runtimePeakBytes = GiB;
  req.layerProfile.assemblyLimitBytes = 2 * GiB;
  req.generatedTokens = 2;
  req.skeletons = {{NativeJointSkeletonMode::PIPELINE, 2, {1, 1}, {}}};
  for (const auto* id : {"/a", "/b", "/c", "/d"}) {
    NativeJointProviderProfile p;
    p.provider = id;
    p.cpuMillicores = p.roleCpuMillicores;
    p.hostMemoryBytes = 2 * GiB;
    p.stagingBytes = GiB;
    p.prefillMsPerLayer = p.decodeMsPerLayer = 1;
    req.providers.push_back(p);
  }
  NativeOfferBindingContext context;
  context.placementObservationSnapshot = NativeJson::object();
  for (const auto& from : req.providers) {
    for (const auto& to : req.providers) {
      if (from.provider != to.provider)
        context.allowedGoodputEdges.push_back(
          NativeJson{{"src_provider", from.provider}, {"dst_provider", to.provider}});
    }
  }
  context.allowedRttPairs = context.allowedGoodputEdges;
  const auto full = bindJointPlacementLinks(req, context, 1);
  std::size_t items = 0;
  for (const auto& observer : full.observers)
    items += observer.rttPairs.size() + observer.goodputEdges.size();
  BOOST_CHECK_EQUAL(items, 16U);

  // The two least loaded peers are opposite each other in name order.
  req.providers[1].estimatedWaitMs = 500;
  req.providers[3].queueDepth = 2;
  const auto ranked = bindJointPlacementLinks(req, context, 1);
  std::size_t direct = 0;
  items = 0;
  for (const auto& observer : ranked.observers) {
    items += observer.rttPairs.size() + observer.goodputEdges.size();
    for (const auto& e : observer.goodputEdges) {
      if ((e.sourceProvider == "/a" && e.destinationProvider == "/c") ||
          (e.sourceProvider == "/c" && e.destinationProvider == "/a"))
        ++direct;
    }
  }
  BOOST_CHECK_EQUAL(direct, 2U);
  BOOST_CHECK_EQUAL(items, 16U);

  --req.providers[1].hostMemoryBytes;
  --req.providers[3].stagingBytes;
  const auto intent = bindJointPlacementLinks(req, context, 1);
  BOOST_REQUIRE_EQUAL(intent.observers.size(), 2U);
  NativeJointSplitPlacementCoordinator coordinator;
  BOOST_CHECK(coordinator.run(req).candidates.empty());
  for (const auto& observer : intent.observers) {
    BOOST_REQUIRE_EQUAL(observer.rttPairs.size(), 1U);
    BOOST_REQUIRE_EQUAL(observer.goodputEdges.size(), 1U);
    const auto& rate = observer.goodputEdges.front();
    BOOST_CHECK_EQUAL(observer.rttPairs.front().sourceProvider, rate.destinationProvider);
    BOOST_CHECK_EQUAL(observer.rttPairs.front().destinationProvider, rate.sourceProvider);
    req.edges[{rate.sourceProvider, rate.destinationProvider}] = {1000, 1, 0, 1, 4096, true};
  }
  BOOST_REQUIRE_EQUAL(req.edges.count({"/a", "/c"}), 1U);
  BOOST_REQUIRE_EQUAL(req.edges.count({"/c", "/a"}), 1U);
  BOOST_REQUIRE(!coordinator.run(req).candidates.empty());
  req.edges.erase({"/c", "/a"});
  BOOST_CHECK(coordinator.run(req).candidates.empty());

  ++req.providers[1].hostMemoryBytes;
  BOOST_CHECK_EQUAL(bindJointPlacementLinks(req, context, 1).observers.size(), 3U);
  req.providers[1].acceptsRoles = false;
  context.allowedRttPairs.clear();
  BOOST_CHECK(bindJointPlacementLinks(req, context, 1).observers.empty());
}

BOOST_AUTO_TEST_CASE(CoordinatorCoversSkeletonsMergesAdjacentAndSplitsPrepareWait)
{
  constexpr std::uint64_t GiB = 1ULL << 30;
  NativeJointSplitPlacementRequest req;
  req.layerProfile.totalLayers = 28;
  req.layerProfile.weightBytesPerLayer = 30ULL << 20;
  req.layerProfile.kvBytesPerTokenFullModel = 128ULL << 10;
  req.layerProfile.activationBytesPerLayer = 2ULL << 20;
  req.layerProfile.workspaceBytesPerLayer = 2ULL << 20;
  req.layerProfile.transientBytesPerLayer = 2ULL << 20;
  req.layerProfile.fixedBytes = 100ULL << 20;
  req.layerProfile.embeddingBytes = 50ULL << 20;
  req.layerProfile.headBytes = 50ULL << 20;
  req.layerProfile.perStageOverheadBytes = 16ULL << 20;
  req.layerProfile.hiddenBytes = 4096;
  req.layerProfile.assemblyHeadroomFactor = 1.25;
  req.inputTokens = 24;
  req.generatedTokens = 32;
  req.expectedTurns = 4;
  req.maxCandidates = 8;
  req.maxPolicyMs = 1000.0;

  auto makeProvider = [](const std::string& id, std::uint64_t cpu, std::uint64_t ram,
                         std::uint64_t disk, double prefill, double decode,
                         double cold, double assembled, double warm, double waitMs) {
    NativeJointProviderProfile p;
    p.provider = id;
    p.cpuMillicores = cpu;
    p.roleCpuMillicores = 1000;
    p.hostMemoryBytes = ram;
    p.stagingBytes = disk;
    p.runtimeMemoryBytes = 256ULL << 20;
    p.workerCount = 1;
    p.prefillMsPerLayer = prefill;
    p.decodeMsPerLayer = decode;
    p.coldMs = cold;
    p.assembledMs = assembled;
    p.warmMs = warm;
    p.bandwidthMbps = 1000.0;
    p.rttMs = 1.0;
    p.estimatedWaitMs = waitMs;
    p.artifactBytes = 512ULL << 20;
    return p;
  };

  req.providers = {
    makeProvider("/p/a", 4000, 6ULL * GiB, 6ULL * GiB, 1.0, 0.5, 400.0, 100.0, 5.0, 0.0),
    makeProvider("/p/b", 2000, 6ULL * GiB, 6ULL * GiB, 2.0, 1.0, 400.0, 100.0, 5.0, 0.0),
    makeProvider("/p/c", 2000, 6ULL * GiB, 6ULL * GiB, 2.0, 1.0, 400.0, 100.0, 5.0, 0.0),
  };
  for (const auto& src : req.providers) {
    for (const auto& dst : req.providers) {
      if (src.provider == dst.provider) continue;
      req.edges[{src.provider, dst.provider}] =
        NativeJointEdgeObservation{1000.0, 1.0, 0.0, 1.31, 4096, true};
    }
  }

  NativeJointSplitPlacementCoordinator coordinator(4, 16);
  const auto skeletons = NativeJointSplitPlacementCoordinator::defaultSkeletons(28);
  BOOST_CHECK(!skeletons.empty());
  bool sawPp3 = false, sawTpAsym = false, sawHybrid = false;
  for (const auto& sk : skeletons) {
    if (sk.mode == NativeJointSkeletonMode::PIPELINE && sk.stageCount == 3) sawPp3 = true;
    if (sk.mode == NativeJointSkeletonMode::TENSOR_PARALLEL && !sk.stageRankWeights.empty())
      sawTpAsym = true;
    if (sk.mode == NativeJointSkeletonMode::HYBRID) sawHybrid = true;
  }
  BOOST_CHECK(sawPp3);
  BOOST_CHECK(sawTpAsym);
  BOOST_CHECK(sawHybrid);

  auto pair = req;
  pair.providers.resize(2);
  NativeOfferBindingContext context;
  context.placementObservationSnapshot = NativeJson::object();
  const NativeJson ab{{"src_provider", "/p/a"}, {"dst_provider", "/p/b"}};
  const NativeJson ba{{"src_provider", "/p/b"}, {"dst_provider", "/p/a"}};
  context.allowedGoodputEdges = {ab, ba};
  context.allowedRttPairs = {ab};
  BOOST_CHECK(bindJointPlacementLinks(pair, context, 1).observers.empty());
  context.allowedRttPairs.push_back(ba);
  const auto probe = bindJointPlacementLinks(pair, context, 1);
  BOOST_REQUIRE_EQUAL(probe.observers.size(), 2U);
  BOOST_CHECK_EQUAL(probe.observers[0].rttPairs.size(), 1U);
  BOOST_CHECK_EQUAL(probe.observers[0].goodputEdges.size(), 1U);
  context.placementProbeRoundCompleted = true;
  BOOST_CHECK(bindJointPlacementLinks(pair, context, 1).observers.empty());
  const NativeJointSkeleton pp{NativeJointSkeletonMode::PIPELINE, 2, {1, 1}, {}};
  BOOST_CHECK(!coordinator.solve(pair, pp, {}));
  pair.edges = req.edges;
  const auto split = coordinator.solve(pair, pp, {});
  BOOST_REQUIRE(split);
  BOOST_CHECK_EQUAL(split->stageLayers.size(), 2U);
  BOOST_CHECK_NE(split->stageProviders.front(), split->stageProviders.back());
  pair.providers[0].estimatedWaitMs = 10;
  pair.providers[1].estimatedWaitMs = 20;
  const auto concurrent = coordinator.solve(pair, pp, {});
  BOOST_REQUIRE(concurrent);
  BOOST_CHECK_EQUAL(concurrent->estimatedQueueWaitMs, 20.0);
  pair.layerProfile.sourceLimitBytes = 5 * GiB;
  pair.layerProfile.assemblyLimitBytes = 3 * GiB;
  pair.skeletons = {{NativeJointSkeletonMode::SINGLE, 1, {1}, {}}, pp};
  const auto forced = coordinator.run(pair);
  BOOST_REQUIRE(!forced.candidates.empty());
  for (const auto& candidate : forced.candidates)
    BOOST_CHECK_EQUAL(candidate.stageLayers.size(), 2U);
  pair.providers[1].prefillMsPerLayer = pair.providers[0].prefillMsPerLayer;
  pair.providers[1].decodeMsPerLayer = pair.providers[0].decodeMsPerLayer;
  pair.providers[1].cpuMillicores = pair.providers[0].cpuMillicores;
  const auto tied = coordinator.run(pair);
  BOOST_REQUIRE_EQUAL(tied.candidates.size(), 1U);
  BOOST_CHECK_EQUAL(tied.candidates.front().stageLayers.front().second, 14U);
  auto measured = pair;
  measured.providers[1].prefillMsPerLayer += 0.1;
  for (auto& provider : measured.providers) {
    provider.coldMs = 1000;
    provider.pipelineColdMs[{0, 11}] = 40;
    provider.pipelineColdMs[{11, 28}] = 55;
  }
  const auto priced = coordinator.run(measured);
  BOOST_REQUIRE(!priced.candidates.empty());
  BOOST_CHECK_EQUAL(priced.candidates.front().stageLayers.front().second, 11U);
  BOOST_CHECK_EQUAL(priced.candidates.front().estimatedPrepareMs, 55.0 / pair.expectedTurns);
  // The ingress now carries six extra layers' worth of embedding bytes.
  // Equal compute should favor balanced material while retaining the control.
  pair.layerProfile.embeddingBytes += 6 * pair.layerProfile.weightBytesPerLayer;
  const auto heavyFirst = coordinator.run(pair);
  BOOST_REQUIRE_EQUAL(heavyFirst.candidates.size(), 2U);
  BOOST_CHECK_EQUAL(heavyFirst.candidates.front().stageLayers.front().second, 11U);
  BOOST_CHECK_EQUAL(heavyFirst.candidates.back().stageLayers.front().second, 14U);
  std::swap(pair.layerProfile.embeddingBytes, pair.layerProfile.headBytes);
  const auto heavyLast = coordinator.run(pair);
  BOOST_REQUIRE_EQUAL(heavyLast.candidates.size(), 2U);
  BOOST_CHECK_EQUAL(heavyLast.candidates.front().stageLayers.front().second, 17U);
  pair.providers[1].hostMemoryBytes = 5 * GiB;
  BOOST_CHECK(coordinator.run(pair).candidates.empty());

  auto tinyBudget = req;
  tinyBudget.maxPolicyMs = 1e-9;
  BOOST_CHECK(coordinator.run(tinyBudget).budgetExhausted);
  BOOST_CHECK_THROW(NativeJointSplitPlacementCoordinator(4, 2).run(req), std::invalid_argument);
  const auto runRes = coordinator.run(req);
  BOOST_CHECK(!runRes.budgetExhausted);
  BOOST_REQUIRE(!runRes.candidates.empty());
  for (const auto& cand : runRes.candidates) {
    BOOST_CHECK(std::isfinite(cand.estimatedCostMs));
    // Adjacent PP stages on the same provider must be merged, not kept separate.
    for (std::size_t i = 1; i < cand.stageProviders.size(); ++i) {
      if (cand.mode == NativeJointSkeletonMode::PIPELINE)
        BOOST_CHECK_NE(cand.stageProviders[i - 1], cand.stageProviders[i]);
    }
  }

  // Queue wait is never amortized by expectedTurns; prepareMs is amortized.
  auto waitReq = req;
  waitReq.providers[0].estimatedWaitMs = 2000.0;
  waitReq.expectedTurns = 10;
  NativeJointSkeleton single{NativeJointSkeletonMode::SINGLE, 1, {1}, {}};
  const auto waitCand = coordinator.solve(waitReq, single, {});
  BOOST_REQUIRE(waitCand);
  BOOST_CHECK_GE(waitCand->estimatedQueueWaitMs, 0.0);
  if (waitCand->stageProviders.front() == "/p/a")
    BOOST_CHECK_CLOSE(waitCand->estimatedQueueWaitMs, 2000.0, 1e-6);
  else
    BOOST_CHECK_EQUAL(waitCand->estimatedQueueWaitMs, 0.0);

  waitReq.providers.resize(1);
  auto& busy = waitReq.providers.front();
  busy.queueDepth = 2;
  busy.workerCount = 2;
  busy.estimatedWaitMs = 0;
  const auto ready = coordinator.solve(waitReq, single, {});
  BOOST_REQUIRE(ready);
  BOOST_CHECK_EQUAL(ready->estimatedQueueWaitMs, 0.0);
  busy.estimatedWaitMs.reset();
  const auto queued = coordinator.solve(waitReq, single, {});
  BOOST_REQUIRE(queued);
  BOOST_CHECK_CLOSE(queued->estimatedQueueWaitMs,
                    ready->estimatedPrefillMs + ready->estimatedDecodeMs, 1e-6);

  // Per-role cold ceiling (C11) stays bounded and <= profile ceiling.
  const auto small = detail::roleMaxAssembledBytes(300ULL << 20, 400ULL << 20, 3400ULL << 20);
  const auto large = detail::roleMaxAssembledBytes(900ULL << 20, 1200ULL << 20, 3400ULL << 20);
  BOOST_CHECK_LT(small, large);
  BOOST_CHECK_LE(large, 3400ULL << 20);
  const auto coldCharge = detail::roleHostMemoryCharge(900ULL << 20, small, "onnxruntime-cpu", 256);
  BOOST_REQUIRE(coldCharge);
  BOOST_CHECK_EQUAL(coldCharge->stagingBytes, small);
  BOOST_CHECK_GE(coldCharge->hostBytes, (900ULL << 20) + small);

  // CPU quota scaling and throttling bounds.
  BOOST_CHECK_CLOSE(detail::effectiveCpuQuotaScale(4, 2000, 0.0), 2.0, 1e-6);
  BOOST_CHECK_LT(detail::effectiveCpuQuotaScale(4, 4000, 0.5),
                 detail::effectiveCpuQuotaScale(4, 4000, 0.0));
  BOOST_CHECK_THROW(detail::effectiveCpuQuotaScale(4, 4000, 1.5), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(CalibrationV2ThreeStateAndV1BackwardCompatibility)
{
  const std::string digest =
    "sha256:8eb17a80e52cbf79110c881ecf0fcaa5df36304792666e0a50381333f28a6ad5";
  const NativeJson v1 = nativeParseJson(NativeJson{
    {"schema", "ndnsf-di-cpu-calibration-v1"}, {"unit", "ms"}, {"threads", 1},
    {"source_digest", digest}, {"precision", "float32"},
    {"quantization", "weight_only_int4"}, {"backend", "onnxruntime-cpu"},
    {"cpu", "test-cpu"}, {"max_input_tokens", 256}, {"max_context_tokens", 1024},
    {"result_ms", 1.0},
    {"rows", NativeJson::array({{
      {"degree", 1}, {"samples", 3}, {"cold_ms", 50.0}, {"warm_ms", 5.0},
      {"prefill_ms_per_layer", 3.0}, {"decode_ms_per_layer", 1.0}}})}}.dump());
  const auto p1 = NativePlacementCalibration::parse(v1);
  const auto* t1 = p1.timingFor(1, 1);
  BOOST_REQUIRE(t1);
  BOOST_CHECK_CLOSE(t1->assembledMs, 50.0, 1e-6);

  const NativeJson v2 = nativeParseJson(NativeJson{
    {"schema", "ndnsf-di-cpu-calibration-v2"}, {"unit", "ms"},
    {"source_digest", digest}, {"precision", "float32"},
    {"quantization", "weight_only_int4"}, {"backend", "onnxruntime-cpu"},
    {"cpu", "test-cpu"}, {"max_input_tokens", 256}, {"max_context_tokens", 1024},
    {"result_ms", 1.0}, {"total_layers", 28},
    {"rows", NativeJson::array({
      {{"degree", 1}, {"threads", 1}, {"samples", 3}, {"cold_ms", 50.0},
       {"assembled_ms", 18.0}, {"warm_ms", 5.0},
       {"prefill_ms_per_layer", 3.0}, {"decode_ms_per_layer", 1.0},
       {"embedding_ms", 2.0}, {"head_ms", 4.0}, {"tp_sync_ms", 0.0}},
      {{"degree", 1}, {"threads", 4}, {"samples", 3}, {"cold_ms", 45.0},
       {"assembled_ms", 16.0}, {"warm_ms", 4.0},
       {"prefill_ms_per_layer", 1.2}, {"decode_ms_per_layer", 0.6},
       {"embedding_ms", 1.0}, {"head_ms", 2.0}, {"tp_sync_ms", 0.0}},
    })}}.dump());
  const auto p2 = NativePlacementCalibration::parse(v2);
  const auto* t2 = p2.timingFor(1, 4);
  BOOST_REQUIRE(t2);
  BOOST_CHECK_CLOSE(t2->assembledMs, 16.0, 1e-6);
  BOOST_CHECK_CLOSE(t2->warmMs, 4.0, 1e-6);
  BOOST_CHECK_CLOSE(t2->prefillMsPerLayer, 1.2, 1e-6);
  BOOST_CHECK_CLOSE(t2->embeddingMs, 1.0, 1e-6);
  BOOST_CHECK_CLOSE(t2->headMs, 2.0, 1e-6);
  auto named = v2;
  auto& samples = named["rows"][1]["provider_compute"];
  samples = NativeJson::array({{{"provider", "/test/a"}, {"input_tokens", 4U},
    {"generated_tokens", 4U}, {"observed_at_ms", 100U}, {"expires_at_ms", 200U},
    {"prefill_ms_per_layer", 0.9}, {"decode_ms_per_layer", 0.3}}});
  const auto table = NativePlacementCalibration::parse(named);
  const auto* bucket = table.timingFor(1, 4);
  BOOST_REQUIRE(bucket);
  BOOST_CHECK_EQUAL(bucket->computeFor("/test/a", 4, 4, 4, 100).prefillMsPerLayer, 0.9);
  BOOST_CHECK_EQUAL(bucket->computeFor("/test/a", 4, 4, 4, 199).decodeMsPerLayer, 0.3);
  BOOST_CHECK_EQUAL(bucket->computeFor("/test/b", 4, 4, 4, 101).prefillMsPerLayer, 1.2);
  BOOST_CHECK_EQUAL(bucket->computeFor("/test/a", 2, 4, 4, 101).observedAtMs, 0U);
  BOOST_CHECK_EQUAL(bucket->computeFor("/test/a", 4, 8, 4, 101).observedAtMs, 0U);
  BOOST_CHECK_EQUAL(bucket->computeFor("/test/a", 4, 4, 8, 101).observedAtMs, 0U);
  BOOST_CHECK_EQUAL(bucket->computeFor("/test/a", 4, 4, 4, 99).observedAtMs, 0U);
  BOOST_CHECK_EQUAL(bucket->computeFor("/test/a", 4, 4, 4, 200).observedAtMs, 0U);
  auto benchmarkProfile = named;
  auto& ref = benchmarkProfile["rows"][1]["benchmark_reference_v1"];
  ref = {{"suite_digest", digest}, {"score_ms", 400.0},
         {"prefill_beta", 1.0}, {"decode_beta", 0.5}};
  const auto profile = NativePlacementCalibration::parse(benchmarkProfile);
  const auto* corrected = profile.timingFor(1, 4);
  BOOST_REQUIRE(corrected);
  NativeJson row = {{"device", "cpu"}, {"threads", 4}, {"suite_digest", digest},
                    {"score_ms", 100.0}, {"measured_at_ms", 90}, {"expires_at_ms", 300}};
  NativeJson observed = {{"provider", "/test/a"}, {"captured_at_ms", 100},
                         {"expires_at_ms", 500},
                         {"values", {{"compute_benchmark_v1", NativeJson::array({row})}}}};
  const auto predicted = [&] (unsigned at, const std::string& device = "cpu") {
    return corrected->computeFor("/test/a", 4, 4, 4, at, &observed, device);
  };
  BOOST_CHECK(!predicted(100).fromBenchmark);
  BOOST_CHECK_EQUAL(predicted(100).prefillMsPerLayer, 0.9);
  BOOST_CHECK(predicted(200).fromBenchmark);
  BOOST_CHECK_CLOSE(predicted(200).prefillMsPerLayer, 0.3, 0.00001);
  BOOST_CHECK_CLOSE(predicted(200).decodeMsPerLayer, 0.3, 0.00001);
  BOOST_CHECK(!predicted(200, "cuda:0").fromBenchmark);
  BOOST_CHECK(!predicted(300).fromBenchmark);
  BOOST_CHECK_EQUAL(predicted(300).decodeMsPerLayer, 0.6);
  BOOST_CHECK_EQUAL(corrected->coldMs, 45.0);
  BOOST_CHECK(!bucket->computeFor("/test/a", 4, 4, 4, 200, &observed, "cpu").fromBenchmark);
  observed["values"]["compute_benchmark_v1"][0]["suite_digest"] = nativePlanningDigest("other");
  BOOST_CHECK(!predicted(200).fromBenchmark);
  ref["score_ms"] = 0;
  BOOST_CHECK_THROW(NativePlacementCalibration::parse(benchmarkProfile), std::invalid_argument);
  samples.push_back(samples.front());
  BOOST_CHECK_THROW(NativePlacementCalibration::parse(named), std::invalid_argument);
  samples.erase(1);
  samples[0]["expires_at_ms"] = 100U;
  BOOST_CHECK_THROW(NativePlacementCalibration::parse(named), std::invalid_argument);
  samples[0]["expires_at_ms"] = 200U;
  named["rows"][1]["degree"] = 2U;
  BOOST_CHECK_THROW(NativePlacementCalibration::parse(named), std::invalid_argument);
  auto scoped = v2;
  auto& ranges = scoped["rows"][1]["pipeline_cold_ms"];
  ranges = NativeJson::array({NativeJson::array({0U, 14U, 22.5})});
  const auto calibrated = NativePlacementCalibration::parse(scoped);
  BOOST_CHECK_EQUAL(calibrated.timingFor(1, 4)->pipelineColdMs.at({0, 14}), 22.5);
  BOOST_CHECK(calibrated.timingFor(1, 1)->pipelineColdMs.empty());
  ranges.push_back(ranges.front());
  BOOST_CHECK_THROW(NativePlacementCalibration::parse(scoped), std::invalid_argument);
  ranges = NativeJson::array({NativeJson::array({0U, 28U, 10.0})});
  BOOST_CHECK_THROW(NativePlacementCalibration::parse(scoped), std::invalid_argument);
  ranges[0][1] = 10U;
  scoped["rows"][1]["degree"] = 2U;
  BOOST_CHECK_THROW(NativePlacementCalibration::parse(scoped), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(ParetoFrontierPipelineFindsMaskedOptimum)
{
  constexpr std::uint64_t GiB = 1ULL << 30;
  NativeJointSplitPlacementRequest req;
  req.layerProfile.totalLayers = 12;
  req.layerProfile.weightBytesPerLayer = 10ULL << 20;
  req.layerProfile.hiddenBytes = 1024;
  req.inputTokens = 4;
  req.generatedTokens = 2;
  req.expectedTurns = 1;
  req.maxCandidates = 4;
  req.maxPolicyMs = 1000.0;
  req.skeletons = {{NativeJointSkeletonMode::PIPELINE, 3, {1, 1, 1}, {}}};

  auto makeP = [&](const std::string& id, double prefill, double decode,
                   double cold, double waitMs) {
    NativeJointProviderProfile p;
    p.provider = id;
    p.cpuMillicores = 4000;
    p.roleCpuMillicores = 1000;
    p.hostMemoryBytes = 8ULL * GiB;
    p.stagingBytes = 8ULL * GiB;
    p.runtimeMemoryBytes = 64ULL << 20;
    p.prefillMsPerLayer = prefill;
    p.decodeMsPerLayer = decode;
    p.coldMs = cold;
    p.estimatedWaitMs = waitMs;
    return p;
  };

  // Sequence /p/a -> /p/b -> /p/c with /p/c cold=500 dominating final prepare.
  // /p/a has prefill=1 and pipelineColdMs[{0,end}]=30 for end in [2,10]; /p/b
  // has prefill=2 and cold=0. At (s=2, end=11):
  //   [0,10)+[10,11): compute=12, prepare=30, total=42
  //   [0,1)+[1,11):   compute=21, prepare=0,  total=21
  // A single-prefix DP drops [0,10)+[10,11), even though /p/c's cold=500
  // later masks prepare=30 and makes [0,10)+[10,11)+[11,12) globally optimal.
  req.providers = {
    makeP("/p/a", 1.0, 1e-6, 0.0, 0.0),
    makeP("/p/b", 2.0, 1e-6, 0.0, 0.0),
    makeP("/p/c", 100.0, 1e-6, 500.0, 0.0),
  };
  req.edges[{"/p/a", "/p/b"}] = {1000.0, 1.0, 0.0, 1.0, 1024, true};
  req.edges[{"/p/b", "/p/c"}] = {1000.0, 1.0, 0.0, 1.0, 1024, true};
  req.edges[{"/p/c", "/p/a"}] = {1000.0, 1.0, 0.0, 1.0, 1024, true};
  for (std::uint64_t end = 2; end <= 10; ++end)
    req.providers[0].pipelineColdMs[{0, end}] = 30.0;

  NativeJointSplitPlacementCoordinator coordinator(4, 16);
  const auto res = coordinator.solve(req, req.skeletons.front(), {});
  BOOST_REQUIRE(res);
  BOOST_REQUIRE_EQUAL(res->stageLayers.size(), 3U);
  // Global optimum gives 10 layers to /p/a (prefill 1), 1 to /p/b (prefill 2),
  // 1 to /p/c (prefill 100), because /p/c's cold=500 masks /p/a's prep=30.
  BOOST_CHECK_EQUAL(res->stageLayers[0].second, 10U);
  BOOST_CHECK_EQUAL(res->stageLayers[1].second, 11U);
  BOOST_CHECK_EQUAL(res->stageLayers[2].second, 12U);
}

BOOST_AUTO_TEST_CASE(ProviderScopedResidencyAnchorPricesWarmWithoutRelaxingColdCapacity)
{
  constexpr std::uint64_t GiB = 1ULL << 30;
  NativeJointSplitPlacementRequest req;
  req.layerProfile.totalLayers = 4;
  req.layerProfile.weightBytesPerLayer = 128ULL << 20;
  req.layerProfile.hiddenBytes = 1024;
  req.inputTokens = 4;
  req.generatedTokens = 2;
  req.expectedTurns = 1;
  req.maxCandidates = 4;
  req.maxPolicyMs = 1000.0;
  req.skeletons = {{NativeJointSkeletonMode::SINGLE, 1, {1}, {}}};

  auto makeP = [&](const std::string& id, std::uint64_t ramGiB) {
    NativeJointProviderProfile p;
    p.provider = id;
    p.cpuMillicores = 4000;
    p.roleCpuMillicores = 1000;
    p.hostMemoryBytes = ramGiB * GiB;
    p.stagingBytes = 4ULL * GiB;
    p.runtimeMemoryBytes = 64ULL << 20;
    p.prefillMsPerLayer = 10.0;
    p.decodeMsPerLayer = 5.0;
    p.coldMs = 1000.0;
    p.assembledMs = 300.0;
    p.warmMs = 5.0;
    p.estimatedWaitMs = 0.0;
    return p;
  };
  req.providers = {makeP("/p/a", 4), makeP("/p/b", 4)};

  NativeJointSplitPlacementCoordinator coordinator(4, 16);
  // EXACT_LOADED on /p/b picks /p/b with warmMs=5, leaving /p/a cold.
  const std::vector<NativeJointAnchor> loadedB{
    {"/LLM/Pipeline/Stage/0", 0, 4, 0, "/p/b", detail::RoleResidencyTier::EXACT_LOADED}};
  const auto pickB = coordinator.solve(req, req.skeletons.front(), loadedB);
  BOOST_REQUIRE(pickB);
  BOOST_CHECK_EQUAL(pickB->stageProviders.front(), "/p/b");
  BOOST_CHECK_CLOSE(pickB->estimatedPrepareMs, 5.0, 1e-6);

  // ASSEMBLED on /p/a with EXACT_LOADED absent picks /p/a at assembledMs=300.
  const std::vector<NativeJointAnchor> assembledA{
    {"/LLM/Pipeline/Stage/0", 0, 4, 0, "/p/a", detail::RoleResidencyTier::ASSEMBLED}};
  const auto pickA = coordinator.solve(req, req.skeletons.front(), assembledA);
  BOOST_REQUIRE(pickA);
  BOOST_CHECK_EQUAL(pickA->stageProviders.front(), "/p/a");
  BOOST_CHECK_CLOSE(pickA->estimatedPrepareMs, 300.0, 1e-6);

  // Same workers and bytes. Only A's measured rate changes.
  const auto choose = [&](double aMbps) {
    const NativeRepoReadRate a{2.0, aMbps, 1000};
    const NativeRepoReadRate b{2.0, 80.0, 1000};
    return coordinator.solve(req, req.skeletons.front(), {
      {"/LLM/Pipeline/Stage/0", 0, 4, 0, "/p/a", detail::RoleResidencyTier::COLD,
       1, a.estimateMs(1001000)},
      {"/LLM/Pipeline/Stage/0", 0, 4, 0, "/p/b", detail::RoleResidencyTier::COLD,
       1, b.estimateMs(1001000)}});
  };
  const auto slow = choose(10.0);
  const auto fast = choose(400.0);
  BOOST_REQUIRE(slow && fast);
  BOOST_CHECK_EQUAL(slow->stageProviders.front(), "/p/b");
  BOOST_CHECK_CLOSE(slow->estimatedPrepareMs, 1102.0, 1e-6);
  BOOST_CHECK_EQUAL(fast->stageProviders.front(), "/p/a");
  BOOST_CHECK_CLOSE(fast->estimatedPrepareMs, 1022.0, 1e-6);

  // Warm anchor never relaxes cold capacity: shrink /p/b below cold hostBytes.
  req.providers[1].hostMemoryBytes = 256ULL << 20;
  const auto rejected = coordinator.solve(req, req.skeletons.front(), loadedB);
  BOOST_REQUIRE(rejected);
  BOOST_CHECK_EQUAL(rejected->stageProviders.front(), "/p/a");
  BOOST_CHECK_CLOSE(rejected->estimatedPrepareMs, 1000.0, 1e-6);
}

BOOST_AUTO_TEST_CASE(JointCoordinatorPrefersTp4OverTp2OverSingleOnFastNetwork)
{
  constexpr std::uint64_t GiB = 1ULL << 30;
  const auto skeletons = NativeJointSplitPlacementCoordinator::defaultSkeletons(64);
  bool sawTp3 = false;
  bool sawTp4 = false;
  for (const auto& sk : skeletons) {
    if (sk.mode == NativeJointSkeletonMode::TENSOR_PARALLEL &&
        sk.stageTensorDegrees == std::vector<std::uint64_t>{3})
      sawTp3 = true;
    if (sk.mode == NativeJointSkeletonMode::TENSOR_PARALLEL &&
        sk.stageTensorDegrees == std::vector<std::uint64_t>{4})
      sawTp4 = true;
  }
  BOOST_CHECK(sawTp3);
  BOOST_CHECK(sawTp4);

  NativeJointSplitPlacementRequest req;
  req.layerProfile.totalLayers = 64;
  req.layerProfile.weightBytesPerLayer = 256ULL << 20;
  req.layerProfile.hiddenBytes = 5120;
  req.inputTokens = 16;
  req.generatedTokens = 16;
  req.expectedTurns = 10;
  req.maxCandidates = 8;
  req.maxPolicyMs = 1000.0;
  req.skeletons = {
    {NativeJointSkeletonMode::SINGLE, 1, {1}, {}},
    {NativeJointSkeletonMode::TENSOR_PARALLEL, 1, {2}, {{1, 1}}},
    {NativeJointSkeletonMode::TENSOR_PARALLEL, 1, {4}, {{1, 1, 1, 1}}},
  };
  for (const auto* id : {"/p/0", "/p/1", "/p/2", "/p/3"}) {
    NativeJointProviderProfile p;
    p.provider = id;
    p.cpuMillicores = 3000;
    p.roleCpuMillicores = 3000;
    p.hostMemoryBytes = 64ULL * GiB;
    p.stagingBytes = 90ULL * GiB;
    p.runtimeMemoryBytes = 4ULL * GiB;
    p.prefillMsPerLayer = 55.0;
    p.decodeMsPerLayer = 20.0;
    p.coldMs = 2000.0;
    p.assembledMs = 1000.0;
    p.warmMs = 5.0;
    p.estimatedWaitMs = 0.0;
    p.timingByDegree[2] = {30.0, 12.0, 2000.0, 1000.0, 5.0, 0.0};
    p.timingByDegree[4] = {18.0, 7.0, 2000.0, 1000.0, 5.0, 0.0};
    req.providers.push_back(std::move(p));
  }
  for (const auto& a : req.providers) {
    for (const auto& b : req.providers) {
      if (a.provider == b.provider) continue;
      req.edges[{a.provider, b.provider}] = {1000.0, 0.05, 0.0, 1.31, 4096, true};
    }
  }
  NativeJointSplitPlacementCoordinator coordinator(4, 16);
  const auto fast = coordinator.run(req);
  BOOST_REQUIRE_EQUAL(fast.candidates.size(), 3U);
  BOOST_CHECK_EQUAL(fast.candidates[0].skeletonLabel, "TP-4(1:1:1:1)");
  BOOST_CHECK_EQUAL(fast.candidates[1].skeletonLabel, "TP-2(1:1)");
  BOOST_CHECK_EQUAL(fast.candidates[2].skeletonLabel, "Single");
  BOOST_CHECK_LT(fast.candidates[0].estimatedCostMs, fast.candidates[1].estimatedCostMs);
  BOOST_CHECK_LT(fast.candidates[1].estimatedCostMs, fast.candidates[2].estimatedCostMs);

  // When cross-provider links are missing, TP-2/TP-4 fail closed to Single.
  req.edges.clear();
  const auto isolated = coordinator.run(req);
  BOOST_REQUIRE_EQUAL(isolated.candidates.size(), 1U);
  BOOST_CHECK_EQUAL(isolated.candidates[0].skeletonLabel, "Single");
}

BOOST_AUTO_TEST_CASE(AdaptiveStrategyCachesMaterializedLayout)
{
  using ndnsf::di::qwen::NativeAdaptiveQwenSplitStrategy;
  using ndnsf::di::qwen::QwenLayerResourceProfile;
  QwenLayerResourceProfile profile;
  profile.layers = 4;
  profile.hidden = 128;
  profile.vocab = 256;
  profile.weightBytes = 1024;
  profile.embeddingBytes = 256;
  profile.kvBytesPerToken = 64;
  profile.activationBytes = 128;
  profile.workspaceBytes = 128;
  profile.transientBytes = 64;
  const std::string sourceDigest =
    "sha256:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
  std::size_t calls = 0;
  struct DummySplitter final : public CooperativeModelSplitStrategy
  {
    NativeStrategyIdentity
    identity() const override
    {
      return {"dummy", "1", "sha256:0000000000000000000000000000000000000000000000000000000000000000", true};
    }
    std::vector<NativeSplitCandidate>
    enumerate(const NativeModelDescriptor&, const NativeGraphSnapshot&,
              const NativeCandidateBudget&, const ExtensionControl&) const override
    {
      return {};
    }
  };
  NativeAdaptiveQwenSplitStrategy strategy(
    profile, sourceDigest, std::make_shared<DummySplitter>(),
    [&calls](const NativeJson&, const NativeRequestControl&)
      -> std::optional<NativeDynamicLayoutResult> {
      ++calls;
      NativeDynamicLayoutResult result;
      result.candidate.candidateDigest =
        "sha256:bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
      return result;
    });
  NativeRequestControl control;
  control.requestId = "/req/cache";
  control.attempt = 1;
  control.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  control.cancelled = [] { return false; };
  NativeJson layoutA{
    {"stage_layers", NativeJson::array({NativeJson::array({0, 4})})},
    {"tensor_degrees", NativeJson::array({4})},
    {"rank_weights", NativeJson::array({NativeJson::array({1, 1, 1, 1})})},
    {"stage_providers", NativeJson::array({NativeJson::array({"/a", "/b", "/c", "/d"})})},
    {"expected_turns", 2}};
  NativeJson layoutB = layoutA;
  layoutB["stage_providers"] = NativeJson::array({NativeJson::array({"/d", "/c", "/b", "/a"})});
  layoutB["expected_turns"] = 10;
  const auto first = strategy.materializeLayout(layoutA, control);
  const auto second = strategy.materializeLayout(layoutB, control);
  BOOST_REQUIRE(first.has_value());
  BOOST_REQUIRE(second.has_value());
  BOOST_CHECK_EQUAL(calls, 1U);
  BOOST_CHECK_EQUAL(first->candidate.candidateDigest, second->candidate.candidateDigest);
}

BOOST_AUTO_TEST_CASE(FourNodeBindJointPlacementLinksCoversAllEdgesInTwoRounds)
{
  constexpr std::uint64_t GiB = 1ULL << 30;
  NativeJointSplitPlacementRequest req;
  req.layerProfile.totalLayers = 64;
  req.layerProfile.weightBytesPerLayer = 200ULL << 20;
  req.layerProfile.kvBytesPerTokenFullModel = 128ULL << 10;
  req.layerProfile.activationBytesPerLayer = 8ULL << 20;
  req.layerProfile.workspaceBytesPerLayer = 16ULL << 20;
  req.layerProfile.transientBytesPerLayer = 8ULL << 20;
  req.layerProfile.fixedBytes = 100ULL << 20;
  req.layerProfile.embeddingBytes = 100ULL << 20;
  req.layerProfile.headBytes = 100ULL << 20;
  req.layerProfile.perStageOverheadBytes = 16ULL << 20;
  req.layerProfile.hiddenBytes = 5120;
  req.inputTokens = 4;
  req.generatedTokens = 24;
  req.expectedTurns = 10;
  for (const auto* id : {"/a", "/b", "/c", "/d"}) {
    NativeJointProviderProfile p;
    p.provider = id;
    p.cpuMillicores = 1000;
    p.roleCpuMillicores = 1000;
    p.hostMemoryBytes = 64ULL * GiB;
    p.stagingBytes = 90ULL * GiB;
    p.runtimeMemoryBytes = 4ULL * GiB;
    p.prefillMsPerLayer = 160.0;
    p.decodeMsPerLayer = 55.0;
    p.coldMs = 2000.0;
    p.assembledMs = 1000.0;
    p.warmMs = 5.0;
    p.estimatedWaitMs = 0.0;
    req.providers.push_back(std::move(p));
  }
  NativeOfferBindingContext context;
  context.placementObservationSnapshot = NativeJson{
    {"provider_offers", NativeJson::array({
      NativeJson{{"provider", "/a"}, {"boot_epoch", "boot-a"}},
      NativeJson{{"provider", "/b"}, {"boot_epoch", "boot-b"}},
      NativeJson{{"provider", "/c"}, {"boot_epoch", "boot-c"}},
      NativeJson{{"provider", "/d"}, {"boot_epoch", "boot-d"}}})},
    {"eligible_link_observations", NativeJson::array()}};
  for (const auto& from : req.providers) {
    for (const auto& to : req.providers) {
      if (from.provider != to.provider)
        context.allowedGoodputEdges.push_back(
          NativeJson{{"src_provider", from.provider}, {"dst_provider", to.provider}});
    }
  }
  context.allowedRttPairs = context.allowedGoodputEdges;
  const std::string sampleDigest =
    "sha256:cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc";
  auto mergeIntent = [&](const NativePlacementProbeIntentV1& intent) {
    auto& obs = context.placementObservationSnapshot["eligible_link_observations"];
    for (const auto& observer : intent.observers) {
      for (const auto& edge : observer.goodputEdges) {
        obs.push_back(NativeJson{
          {"reported_by", observer.observerProvider},
          {"source_kind", "TARGETED_RESPONSE"},
          {"row", NativeJson{
            {"kind", "DATA_FETCH"},
            {"src_peer", edge.sourceProvider},
            {"dst_peer", edge.destinationProvider},
            {"direction_semantics", "PAYLOAD_SOURCE_TO_RECEIVER"},
            {"captured_at_ms", 10},
            {"expires_at_ms", 5000},
            {"source_digest", sampleDigest},
            {"payload_bytes", 1000000},
            {"wire_bytes", 1000000},
            {"elapsed_ms", 1.0},
            {"goodput_mbps", 8000.0}}}});
      }
      for (const auto& pair : observer.rttPairs) {
        const std::string bootSrc = "boot-" + pair.sourceProvider.substr(1);
        const std::string bootDst = "boot-" + pair.destinationProvider.substr(1);
        obs.push_back(NativeJson{
          {"reported_by", pair.sourceProvider},
          {"source_kind", "TARGETED_RESPONSE"},
          {"row", NativeJson{
            {"kind", "ACTIVE_PROBE_RTT"},
            {"src_peer", pair.sourceProvider},
            {"dst_peer", pair.destinationProvider},
            {"observer_peer", pair.sourceProvider},
            {"observer_boot_epoch", bootSrc},
            {"src_boot_epoch", bootSrc},
            {"dst_boot_epoch", bootDst},
            {"direction_semantics", "REQUESTER_RESPONDER_ROUND_TRIP"},
            {"captured_at_ms", 10},
            {"expires_at_ms", 5000},
            {"source_digest", sampleDigest},
            {"rtt_ms", 0.5}}}});
      }
    }
  };
  auto countItems = [](const NativePlacementProbeIntentV1& intent) {
    std::size_t n = 0;
    for (const auto& o : intent.observers) n += o.rttPairs.size() + o.goodputEdges.size();
    return n;
  };
  {
    const auto saved = context;
    NativeProviderAssignment placement;
    placement.providerByRole = {{"first", "/a"}, {"last", "/b"}, {"local", "/a"}};
    NativeExecutionPlan plan;
    auto& forward = plan.dependencies.emplace_back();
    forward.producers = {"first", "local"};
    forward.consumers = {"last", "local"};
    NativeJson paths;
    const auto measure = [&](bool available) {
      return sampledDependencyProbes(plan, placement, context, 100, available, paths);
    };
    BOOST_CHECK(measure(false).observers.empty());
    BOOST_REQUIRE_EQUAL(paths.size(), 1U);
    BOOST_CHECK(paths.at(0).at("status") == "BUDGET");
    const auto intent = measure(true);
    BOOST_REQUIRE_EQUAL(countItems(intent), 2U);
    BOOST_REQUIRE_EQUAL(intent.observers.size(), 1U);
    const auto& observer = intent.observers.front();
    BOOST_CHECK_EQUAL(observer.observerProvider, "/b");
    BOOST_CHECK_EQUAL(observer.rttPairs.at(0).destinationProvider, "/a");
    BOOST_CHECK_EQUAL(observer.goodputEdges.at(0).sourceProvider, "/a");
    BOOST_CHECK(saved.placementObservationSnapshot == context.placementObservationSnapshot);
    mergeIntent(intent);
    BOOST_CHECK(measure(true).observers.empty());
    BOOST_CHECK(paths.at(0).at("status") == "COVERED");
    auto& rows = context.placementObservationSnapshot.at("eligible_link_observations");
    const auto rate = rows.front();
    rows.erase(rows.begin());
    const auto rateOnly = measure(true);
    BOOST_REQUIRE_EQUAL(countItems(rateOnly), 1U);
    BOOST_CHECK_EQUAL(rateOnly.observers.at(0).goodputEdges.size(), 1U);
    BOOST_CHECK(paths.at(0).at("had_rtt") == true);
    rows.push_back(rate);
    BOOST_CHECK_EQUAL(countItems(measure(true)), 0U);
    auto& feedback = plan.dependencies.emplace_back();
    feedback.producers = {"last"};
    feedback.consumers = {"first"};
    BOOST_CHECK_EQUAL(countItems(measure(true)), 2U);
    context.allowedRttPairs.clear();
    BOOST_CHECK(measure(true).observers.empty());
    BOOST_CHECK(paths.at(1).at("status") == "OUT_OF_SCOPE");
    for (unsigned n : {2, 3, 4, 6, 10}) {
      context = saved;
      plan.dependencies.clear();
      auto& reduce = plan.dependencies.emplace_back();
      for (unsigned i = 0; i < n; ++i) {
        auto role = std::to_string(i);
        placement.providerByRole[role] = "/" + std::string(1, static_cast<char>('a' + i));
        reduce.producers.push_back(role);
        reduce.consumers.push_back(role);
      }
      const auto probes = measure(true);
      BOOST_CHECK_EQUAL(paths.size(), n * (n - 1));
      BOOST_CHECK_EQUAL(countItems(probes), std::min(16U, 2 * n * (n - 1)));
      if (n > 4)
        BOOST_CHECK(paths.back().at("status") == "OUT_OF_SCOPE");
    }
    context = saved;
  }
  const auto round1 = bindJointPlacementLinks(req, context, 100);
  BOOST_CHECK_EQUAL(countItems(round1), 16U);
  mergeIntent(round1);
  BOOST_CHECK_EQUAL(req.edges.size(), 0U);
  const auto round2 = bindJointPlacementLinks(req, context, 100);
  BOOST_CHECK_EQUAL(countItems(round2), 8U);
  BOOST_CHECK_EQUAL(req.edges.size(), 8U);
  mergeIntent(round2);
  const auto round3 = bindJointPlacementLinks(req, context, 100);
  BOOST_CHECK(round3.observers.empty());
  BOOST_CHECK_EQUAL(req.edges.size(), 12U);

  // Exercise the signed request scope, not an unbounded synthetic allowlist.
  auto fixture = makeFixture();
  const auto loaded = NativeRequestCatalog::load(nativeCanonicalJson(fixture.configuration),
                                                 fixture.source, fixture.control);
  for (unsigned n : {5, 6, 8, 9, 16}) {
    auto prototype = req.providers.front();
    req.providers.clear();
    context = {};
    auto& snapshot = context.placementObservationSnapshot;
    snapshot = NativeJson{{"provider_offers", NativeJson::array()},
                          {"eligible_link_observations", NativeJson::array()}};
    std::vector<std::string> roster;
    for (unsigned i = 0; i < n; ++i) {
      const std::string suffix(1, static_cast<char>('a' + i));
      prototype.provider = "/" + suffix;
      prototype.estimatedWaitMs = (7 * i) % n;
      req.providers.push_back(prototype);
      roster.push_back(prototype.provider);
      snapshot["provider_offers"].push_back(
        NativeJson{{"provider", prototype.provider}, {"boot_epoch", "boot-" + suffix}});
    }
    std::reverse(roster.begin(), roster.end());
    auto scope = buildNativePlacementProbeAllowlistV4(*loaded.planningCache, 8, roster, true);
    BOOST_REQUIRE(scope);
    BOOST_REQUIRE_EQUAL(scope->rttPairs.size(), 16U);
    BOOST_REQUIRE_EQUAL(scope->goodputEdges.size(), 16U);
    BOOST_CHECK(std::is_sorted(scope->rttPairs.begin(), scope->rttPairs.end()));
    auto append = [](auto& output, const auto& pairs) {
      for (const auto& pair : pairs)
        output.push_back(NativeJson{{"src_provider", pair.sourceProvider},
                                    {"dst_provider", pair.destinationProvider}});
    };
    append(context.allowedGoodputEdges, scope->goodputEdges);
    append(context.allowedRttPairs, scope->rttPairs);
    for (unsigned round = 0; round < 2; ++round) {
      const auto intent = bindJointPlacementLinks(req, context, 100);
      BOOST_REQUIRE_EQUAL(countItems(intent), 16U);
      mergeIntent(intent);
    }
    context.placementProbeRoundCompleted = true;
    BOOST_CHECK(bindJointPlacementLinks(req, context, 100).observers.empty());
    BOOST_REQUIRE_EQUAL(req.edges.size(), 16U);
    std::set<std::string> covered;
    for (const auto& [edge, sample] : req.edges) {
      BOOST_CHECK(sample.measured);
      BOOST_CHECK_EQUAL(req.edges.count({edge.second, edge.first}), 1U);
      covered.insert(edge.first);
    }
    BOOST_CHECK_EQUAL(covered.size(), n);
  }
}

namespace {

struct ScopedTempDir
{
  std::filesystem::path root;
  explicit ScopedTempDir(const std::string& tag)
  {
    root = std::filesystem::temp_directory_path() /
      ("ndnsf-adaptive-test-" + tag + "-" + std::to_string(getpid()) + "-" +
       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(root);
  }
  ~ScopedTempDir()
  {
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
  }
};

struct GgufBytes
{
  std::vector<std::uint8_t> value;
  void raw(const char* s)
  {
    value.insert(value.end(), s, s + std::strlen(s));
  }
  void u32(std::uint32_t v)
  {
    for (int i = 0; i < 4; ++i) value.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xff));
  }
  void u64(std::uint64_t v)
  {
    for (int i = 0; i < 8; ++i) value.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xff));
  }
  void str(const std::string& s)
  {
    u64(s.size());
    value.insert(value.end(), s.begin(), s.end());
  }
  void scalarU32(std::uint32_t v)
  {
    u32(4);
    u32(v);
  }
  void scalarU16(std::uint16_t v)
  {
    u32(2);
    value.push_back(static_cast<std::uint8_t>(v & 0xff));
    value.push_back(static_cast<std::uint8_t>((v >> 8) & 0xff));
  }
};

std::vector<std::uint8_t>
makeMinimalGgufQwen4ExpShard(std::uint32_t layerCount)
{
  GgufBytes bytes;
  bytes.raw("GGUF");
  bytes.u32(3);
  bytes.u64(1); // 1 tensor
  bytes.u64(7); // 7 metadata KV pairs
  bytes.str("general.architecture");
  bytes.u32(8);
  bytes.str("qwen4exp");
  bytes.str("qwen4exp.block_count");
  bytes.scalarU32(layerCount);
  bytes.str("qwen4exp.context_length");
  bytes.scalarU32(128);
  bytes.str("qwen4exp.embedding_length");
  bytes.scalarU32(64);
  bytes.str("qwen4exp.hyper_connection.count");
  bytes.scalarU32(4);
  bytes.str("tokenizer.ggml.eos_token_id");
  bytes.scalarU32(1);
  bytes.str("split.count");
  bytes.scalarU16(1);
  // Single embedding tensor [embeddingWidth=2, vocabSize=4] float32.
  bytes.str("token_embd.weight");
  bytes.u32(2);
  bytes.u64(2);
  bytes.u64(4);
  bytes.u32(0); // F32
  bytes.u64(0);
  bytes.value.resize((bytes.value.size() + 31) / 32 * 32 + 8 * sizeof(float), 0);
  return bytes.value;
}

} // namespace

BOOST_AUTO_TEST_CASE(AdaptiveLlamaOnnxDynamicLayoutsAndCoordinator)
{
  auto fixture = makeFixture();
  const auto digest = nativePlanningDigest("spec295-llama-adaptive-fixture");
  auto descriptor = qwenDescriptor();
  descriptor.modelName = "llama-fixture";
  descriptor.adapterId = "llama";
  descriptor.adapter.name = "llama";
  descriptor.contentDigest = digest;
  descriptor.semanticsDigest = digest;
  descriptor.graphDigest = digest;
  fixture.configuration["model"] = nativeParseJson(descriptor.canonicalJson());
  // Recompute planning graph digest for modelName="llama-fixture".
  std::vector<std::string> llamaOrder{"embedding"};
  for (std::uint64_t layer = 0; layer < 4; ++layer)
    llamaOrder.push_back("layer-0" + std::to_string(layer));
  llamaOrder.push_back("final-norm-head");
  std::vector<std::string> llamaEdges;
  for (std::size_t index = 1; index < llamaOrder.size(); ++index)
    llamaEdges.push_back(index == 1
      ? "hidden-embedding-to-layer-00"
      : index == llamaOrder.size() - 1
        ? "hidden-layer-3-to-final"
        : "hidden-layer-" + std::to_string(index - 2) + "-to-" +
          std::to_string(index - 1));
  fixture.configuration["model"]["graph_digest"] = nativePlanningDigest(nativeCanonicalJson(
    NativeJson{
      {"model", descriptor.modelName}, {"revision", descriptor.sourceRevision},
      {"precision", descriptor.precision}, {"decode_mode", "single-token-autoregressive"},
      {"modality", "text-only"}, {"mtp_enabled", false}, {"thinking_mode", "disabled"},
      {"layer_ranges", NativeJson::array({NativeJson::array({0, 4})})},
      {"nodes", llamaOrder}, {"edges", llamaEdges}, {"legal_cuts", llamaEdges}}));
  fixture.configuration["splitter"]["kind"] = "LLAMA";

  const auto loaded = NativeRequestCatalog::load(
    nativeCanonicalJson(fixture.configuration), fixture.source, fixture.control);
  BOOST_REQUIRE(loaded.cooperativeSplitter);
  BOOST_CHECK_EQUAL(loaded.cooperativeSplitter->identity().name, "native-llama-adaptive-split");
  BOOST_CHECK(loaded.adaptiveSplitter);
  BOOST_CHECK(loaded.dynamicLayoutMaterializer);
  BOOST_CHECK_EQUAL(loaded.jointLayerProfile.totalLayers, 4U);

  const auto reqControl = requestControl();
  const auto singleRes = loaded.dynamicLayoutMaterializer(
    {jointLayout({{0, 4}}, {1}, {NativeJson::array()}), 2}, reqControl);
  BOOST_REQUIRE(singleRes);
  BOOST_CHECK_EQUAL(singleRes->roles.size(), 1U);
  BOOST_CHECK(singleRes->candidate.splitter.name == "native-llama-adaptive-split");
  BOOST_CHECK_EQUAL(singleRes->candidate.executionPlan.modelFamily, "llama");
  BOOST_CHECK_NO_THROW(
    NativeRequestPreparation::validateRoles(loaded.model, singleRes->candidate, singleRes->roles));

  const auto pp13Res = loaded.dynamicLayoutMaterializer(
    {jointLayout({{0, 1}, {1, 4}}, {1, 1}, {NativeJson::array(), NativeJson::array()}), 2},
    reqControl);
  BOOST_REQUIRE(pp13Res);
  BOOST_CHECK_EQUAL(pp13Res->roles.size(), 2U);
  BOOST_CHECK_EQUAL(pp13Res->roles[0].layerBegin, 0U);
  BOOST_CHECK_EQUAL(pp13Res->roles[0].layerEnd, 1U);
  BOOST_CHECK_EQUAL(pp13Res->roles[1].layerBegin, 1U);
  BOOST_CHECK_EQUAL(pp13Res->roles[1].layerEnd, 4U);
  BOOST_CHECK_EQUAL(pp13Res->candidate.executionPlan.modelFamily, "llama");
  BOOST_CHECK_NO_THROW(
    NativeRequestPreparation::validateRoles(loaded.model, pp13Res->candidate, pp13Res->roles));

  const auto pp22Res = loaded.dynamicLayoutMaterializer(
    {jointLayout({{0, 2}, {2, 4}}, {1, 1}, {NativeJson::array(), NativeJson::array()}), 2},
    reqControl);
  BOOST_REQUIRE(pp22Res);
  BOOST_CHECK_EQUAL(pp22Res->roles.size(), 2U);
  BOOST_CHECK_NO_THROW(
    NativeRequestPreparation::validateRoles(loaded.model, pp22Res->candidate, pp22Res->roles));

  const auto tp2Res = loaded.dynamicLayoutMaterializer(
    {jointLayout({{0, 4}}, {2}, {NativeJson::array({1, 1})}), 2}, reqControl);
  BOOST_REQUIRE(tp2Res);
  BOOST_CHECK_EQUAL(tp2Res->roles.size(), 2U);
  BOOST_CHECK_EQUAL(tp2Res->candidate.executionPlan.modelFamily, "llama");
  BOOST_CHECK_NO_THROW(
    NativeRequestPreparation::validateRoles(loaded.model, tp2Res->candidate, tp2Res->roles));

  const auto hybridRes = loaded.dynamicLayoutMaterializer(
    {jointLayout({{0, 2}, {2, 4}}, {2, 1}, {NativeJson::array({1, 1}), NativeJson::array()}), 2},
    reqControl);
  BOOST_REQUIRE(hybridRes);
  BOOST_CHECK_EQUAL(hybridRes->roles.size(), 3U);
  BOOST_CHECK_EQUAL(hybridRes->candidate.executionPlan.modelFamily, "llama");
  BOOST_CHECK_NO_THROW(
    NativeRequestPreparation::validateRoles(loaded.model, hybridRes->candidate, hybridRes->roles));

  // Verify coordinator selects regime-appropriate skeletons for Llama.
  NativeJointSplitPlacementCoordinator coordinator(4, 4);
  constexpr std::uint64_t GiB = 1ULL << 30;
  NativeJointSplitPlacementRequest req;
  req.layerProfile = loaded.jointLayerProfile;
  // This capacity test substitutes a synthetic 1 GiB/layer model for the tiny graph.
  req.layerProfile.pipelineMemory = {};
  req.layerProfile.tensorMemory = {};
  req.layerProfile.pipelineBytesPerToken.clear();
  req.layerProfile.weightBytesPerLayer = 1ULL << 30;
  req.layerProfile.hiddenBytes = 4096 * sizeof(float);
  req.layerProfile.sourceLimitBytes = 0;
  req.layerProfile.assemblyLimitBytes = 0;
  req.layerProfile.runtimePeakBytes = 0;
  req.inputTokens = 16;
  req.generatedTokens = 16;
  req.expectedTurns = 2;
  NativeJointProviderProfile p0;
  p0.provider = "/llama/p0";
  p0.cpuMillicores = 4000;
  p0.roleCpuMillicores = 4000;
  p0.hostMemoryBytes = 16 * GiB;
  p0.stagingBytes = 16 * GiB;
  p0.prefillMsPerLayer = 50.0;
  p0.decodeMsPerLayer = 100.0;
  p0.coldMs = 1000.0;
  p0.timingByDegree[2] = {26.0, 52.0, 1000.0, 500.0, 10.0, 2.0};
  auto p1 = p0;
  p1.provider = "/llama/p1";
  req.providers = {p0, p1};
  // Uncalibrated slow WAN (10 Mbps / 20 ms) -> coordinator prices TP from edges, SINGLE wins.
  auto wanReq = req;
  wanReq.providers[0].timingByDegree.clear();
  wanReq.providers[1].timingByDegree.clear();
  wanReq.edges[{"/llama/p0", "/llama/p1"}] = {10.0, 20.0, 0.0, 1.0, 0, true};
  wanReq.edges[{"/llama/p1", "/llama/p0"}] = {10.0, 20.0, 0.0, 1.0, 0, true};
  const auto wanRun = coordinator.run(wanReq);
  BOOST_REQUIRE(!wanRun.candidates.empty());
  BOOST_CHECK(wanRun.candidates.front().mode == NativeJointSkeletonMode::SINGLE);

  // Tight memory (hostBytes(2)~=4.4GiB fits 5GiB, hostBytes(4)~=8.4GiB does not) -> PP-2.
  auto memReq = req;
  memReq.skeletons = {
    {NativeJointSkeletonMode::SINGLE, 1, {1}, {}},
    {NativeJointSkeletonMode::PIPELINE, 2, {1, 1}, {}}};
  memReq.providers[0].timingByDegree.clear();
  memReq.providers[1].timingByDegree.clear();
  memReq.providers[0].hostMemoryBytes = 5 * GiB;
  memReq.providers[1].hostMemoryBytes = 5 * GiB;
  memReq.edges[{"/llama/p0", "/llama/p1"}] = {10000.0, 0.05, 0.0, 1.0, 0, true};
  memReq.edges[{"/llama/p1", "/llama/p0"}] = {10000.0, 0.05, 0.0, 1.0, 0, true};
  const auto memRun = coordinator.run(memReq);
  BOOST_REQUIRE(!memRun.candidates.empty());
  BOOST_CHECK(memRun.candidates.front().mode == NativeJointSkeletonMode::PIPELINE);

  // Fast network + ample memory + TP-2 calibration -> TP-2.
  auto fastReq = req;
  fastReq.edges[{"/llama/p0", "/llama/p1"}] = {10000.0, 0.05, 0.0, 1.0, 0, true};
  fastReq.edges[{"/llama/p1", "/llama/p0"}] = {10000.0, 0.05, 0.0, 1.0, 0, true};
  const auto fastRun = coordinator.run(fastReq);
  BOOST_REQUIRE(!fastRun.candidates.empty());
  BOOST_CHECK(fastRun.candidates.front().mode == NativeJointSkeletonMode::TENSOR_PARALLEL);
}

BOOST_AUTO_TEST_CASE(AdaptiveGgufFolderDynamicSingleAndPp2AndCoordinator)
{
  ScopedTempDir temp("gguf-adaptive");
  const auto source = temp.root / "source";
  std::filesystem::create_directories(source);
  const std::string shardName = "model-00001-of-00001.gguf";
  const auto shardBytes = makeMinimalGgufQwen4ExpShard(8);
  {
    std::ofstream out(source / shardName, std::ios::binary);
    out.write(reinterpret_cast<const char*>(shardBytes.data()),
              static_cast<std::streamsize>(shardBytes.size()));
  }
  const auto shardDigest = nativePlanningDigest(shardBytes.data(), shardBytes.size());
  NativeJson manifest{
    {"schema", GGUF_FOLDER_SCHEMA},
    {"architecture", "qwen4exp"},
    {"tokenizerDigest", nativePlanningDigest("adaptive-gguf-tokenizer")},
    {"shards", NativeJson::array({
      {{"file", shardName}, {"bytes", shardBytes.size()}, {"digest", shardDigest}}})}};
  const auto manifestPath = temp.root / "manifest.json";
  {
    std::ofstream out(manifestPath);
    out << manifest;
  }
  const auto handle = prepareNativeGgufFolder(manifestPath, source, temp.root / "cache");
  const auto pin = handle.at("entryId").get<std::string>();
  const auto entryDir = std::filesystem::path(handle.at("directory").get<std::string>());
  const auto graphDigest = nativePlanningDigest(nativeCanonicalJson(NativeJson{
    {"schema", "ndnsf-di-gguf-folder-graph-v1"}, {"manifest", pin}}));

  NativeModelDescriptor model;
  model.modelName = "llama-gguf-adaptive";
  model.sourceRevision = "v1";
  model.modelFormat = "gguf";
  model.precision = "float32";
  model.quantizationSubtype = "none";
  model.adapterId = GGUF_FOLDER_ADAPTER;
  model.adapterVersion = "1";
  model.contentDigest = pin;
  model.semanticsDigest = nativePlanningDigest("llama-gguf-identity");
  model.graphDigest = graphDigest;
  model.adapter.name = GGUF_FOLDER_ADAPTER;
  model.adapter.version = "1";
  model.adapter.abi = GGUF_FOLDER_WHOLE_ABI;
  model.adapter.modelFormats = {"gguf"};
  model.adapter.tasks = {"text-generation"};
  model.adapter.backends = {GGUF_FOLDER_CPU_BACKEND};
  model.adapter.precisions = {"float32"};
  model.adapter.stateDigest = model.adapter.inputSchemaDigest = model.semanticsDigest;
  model.adapter.optionsSchemaDigest = model.adapter.resultSchemaDigest = model.semanticsDigest;
  model.adapter.graphSchemaDigest = model.adapter.splitSchemaDigest = model.semanticsDigest;
  model.adapter.stateSchemaDigest = model.semanticsDigest;

  constexpr std::uint64_t MIB = 1ULL << 20;
  const NativeRoleResourceRequirement resource{
    {GGUF_FOLDER_CPU_BACKEND}, 8 * MIB, 0, 0, 0, 0, 1.0};
  const std::string baseRole = "/LLM/GGUF/Stage/0";
  const NativeJson catalogJson{
    {"schema", "ndnsf-di-native-request-catalog-v1"},
    {"input_format", "OPAQUE"},
    {"max_payload_bytes", 4096},
    {"model", nativeParseJson(model.canonicalJson())},
    {"splitter", {
      {"kind", GGUF_FOLDER_SPLITTER},
      {"roles", {baseRole}},
      {"resources_by_role", {{baseRole, nativeParseJson(resource.canonicalJson())}}},
      {"adaptive", true},
      {"layer_resource_profile", {
        {"layers", 8}, {"hidden", 64}, {"vocab", 4}, {"weight_bytes", 8U << 20},
        {"embedding_bytes", 0}, {"kv_bytes_per_token", 4096},
        {"activation_bytes", 0}, {"workspace_bytes", 0}, {"transient_bytes", 0}}}}},
    {"source", {
      {"data_name", "/requester/model/gguf/v=1"},
      {"digest", pin},
      {"model_manifest_digest", pin},
      {"canonical_graph_digest", graphDigest},
      {"gguf_folder", entryDir.string()}}},
    {"recipe", {
      {"artifact_profile_digest", nativePlanningDigest("gguf-adaptive-profile")},
      {"backend_abi", GGUF_FOLDER_WHOLE_ABI},
      {"quantization", "none"},
      {"protection_epoch", "protected-v1"},
      {"context_tokens", std::uint64_t{64}}}}};

  const NativeAssemblyControl control{
    std::chrono::steady_clock::now() + std::chrono::seconds(30), [] {}, 64U << 20, 64U << 20};
  const auto loaded = NativeRequestCatalog::load(
    nativeCanonicalJson(catalogJson), {}, control);
  BOOST_REQUIRE(loaded.cooperativeSplitter);
  BOOST_CHECK_EQUAL(loaded.cooperativeSplitter->identity().name,
                    "native-gguf-folder-adaptive-split");
  BOOST_CHECK(loaded.adaptiveSplitter);
  BOOST_CHECK(loaded.dynamicLayoutMaterializer);
  BOOST_CHECK_EQUAL(loaded.jointLayerProfile.totalLayers, 8U);
  BOOST_REQUIRE(loaded.planningCache);
  const auto tmpl = loaded.planningCache->validatedTemplate(
    *loaded.preparation->modelRefFor(loaded.model.descriptor), loaded.cooperativeSplitter.get());
  BOOST_REQUIRE(tmpl);
  BOOST_CHECK(tmpl->ggufGeneration() != nullptr);

  const auto reqControl = requestControl();
  // Exercise delivery before ACK admission. This toy request has no grant client.
  std::ifstream offers(ndnsf::test::testFixturePath("spec182/signed-offer-oracle.json"));
  BOOST_REQUIRE(offers);
  const auto offer = NativeJson::parse(offers);
  NativeOfferAdmission admission(offer.at("policy").dump(),
    {{offer.at("key_id").get<std::string>(), offer.at("public_pem").get<std::string>()}},
    offer.at("candidate").get<std::string>());
  NativeRequestRuntime runtime;
  runtime.contract = {"/inference", model.adapter.tasks.front(), model.adapterId,
    model.adapter.descriptorDigest(), nativePlanningDigest("composition"),
    nativePlanningDigest("task"), "TOKEN_FINAL", manifest.at("tokenizerDigest").get<std::string>()};
  runtime.planningCache = loaded.planningCache;
  const auto preparation = loaded.preparation->makePreparation({}, "/inference");
  const auto inspected = loaded.preparation->modelRefFor(model);
  NativePreSplitFirstPlacement placement;
  ndn_service_framework::CollaborationAckClosure closure;
  closure.invocationV3 = true;
  closure.requestId = ndn::Name(reqControl.requestId);
  closure.digest = nativePlanningDigest("fixture-ack");
  NamedTensor ids;
  ids.name = "input_ids";
  ids.elementType = TensorElementType::Int64;
  ids.shape = {1, 2};
  ids.payload.resize(2 * sizeof(std::int64_t));
  NativeApplicationInput app;
  app.taskName = runtime.contract.taskName;
  app.inputSchemaDigest = model.adapter.inputSchemaDigest;
  app.optionsSchemaDigest = model.adapter.optionsSchemaDigest;
  app.payload = encodeTensorBundle({std::move(ids)});
  const auto json = nativeCanonicalJson(NativeJson{
    {"useCache", true}, {"outputMode", "FULL"}, {"maxNewTokens", 2},
    {"generationId", std::string(32, 'a')},
    {"tokenizerDigest", runtime.contract.tokenizerDigest}, {"eosTokenIds", {1}}});
  app.options.assign(json.begin(), json.end());
  constexpr std::uint64_t DEADLINE_MS = 2000000000000ULL;
  const auto encoded = encodeNativeRequestEnvelope(model, app, runtime.contract,
    reqControl.requestId, reqControl.attempt, DEADLINE_MS);
  NativeRequestOptions final;
  final.generation = nativeGenerationFromOptions(app.options, std::string(32, 'a'), true);
  BOOST_REQUIRE_EQUAL(final.generation->mode, "TOKEN_FINAL");
  const auto check = [&](const NativeRequestOptions& options, const std::string& reason) {
    BOOST_CHECK_EXCEPTION(planNativeRequestCooperative(runtime, options, *inspected, encoded,
      *loaded.cooperativeSplitter, placement, *preparation, admission, closure, reqControl,
      DEADLINE_MS, nullptr), std::invalid_argument,
      [&](const auto& e) {
        BOOST_TEST_MESSAGE("Expected " << reason << ", got " << e.what());
        return std::string(e.what()).find(reason) != std::string::npos;
      });
  };
  const std::string mismatch = "generation mode differs from request delivery";
  check(final, "native request runtime/ACK binding is incomplete");
  closure.invocationV3 = false;
  check(final, mismatch);
  closure.invocationV3 = true;
  auto bad = final;
  bad.stream.emplace();
  bad.stream->allowReplacement = true;
  check(bad, mismatch);
  bad = final;
  bad.conversation.emplace();
  check(bad, mismatch);
  bad = final;
  bad.outputMode = "TOKEN_STREAMING";
  check(bad, mismatch);
  bad = final;
  bad.generation->committedPrefixTokenIds = {2};
  check(bad, mismatch);
  bad = final;
  bad.generation->tokenizerDigest = nativePlanningDigest("wrong-tokenizer");
  check(bad, "request tokenizer differs from the frozen decoder");
  bad = final;
  bad.generation->stateInputNames = {"foreign"};
  check(bad, "DI_GGUF_GENERATION_STATE_FROM_CATALOG");
  bad = final;
  bad.generation->maxGeneratedTokens = 63;
  check(bad, "prefill plus generation budget exceeds the frozen context limit");
  check({}, "DI_GGUF_REQUIRES_GENERATION");

  const auto singleRes = loaded.dynamicLayoutMaterializer(
    {jointLayout({{0, 8}}, {1}, {NativeJson::array()}), 2}, reqControl);
  BOOST_REQUIRE(singleRes);
  BOOST_CHECK_EQUAL(singleRes->roles.size(), 1U);
  BOOST_CHECK_EQUAL(singleRes->roles[0].layerBegin, 0U);
  BOOST_CHECK_EQUAL(singleRes->roles[0].layerEnd, 8U);
  BOOST_CHECK_NO_THROW(
    NativeRequestPreparation::validateRoles(loaded.model, singleRes->candidate, singleRes->roles));

  const auto pp35Res = loaded.dynamicLayoutMaterializer(
    {jointLayout({{0, 3}, {3, 8}}, {1, 1}, {NativeJson::array(), NativeJson::array()}), 2},
    reqControl);
  BOOST_REQUIRE(pp35Res);
  BOOST_CHECK_EQUAL(pp35Res->roles.size(), 2U);
  BOOST_CHECK_EQUAL(pp35Res->roles[0].layerBegin, 0U);
  BOOST_CHECK_EQUAL(pp35Res->roles[0].layerEnd, 3U);
  BOOST_CHECK_EQUAL(pp35Res->roles[1].layerBegin, 3U);
  BOOST_CHECK_EQUAL(pp35Res->roles[1].layerEnd, 8U);
  BOOST_CHECK_NE(pp35Res->roles[0].artifactDigest, pp35Res->roles[1].artifactDigest);
  BOOST_CHECK_EQUAL(pp35Res->candidate.executionPlan.dependencies.size(), 1U);
  BOOST_CHECK_NO_THROW(
    NativeRequestPreparation::validateRoles(loaded.model, pp35Res->candidate, pp35Res->roles));

  const auto pp53Res = loaded.dynamicLayoutMaterializer(
    {jointLayout({{0, 5}, {5, 8}}, {1, 1}, {NativeJson::array(), NativeJson::array()}), 2},
    reqControl);
  BOOST_REQUIRE(pp53Res);
  BOOST_CHECK_EQUAL(pp53Res->roles.size(), 2U);
  BOOST_CHECK_NE(pp53Res->roles[0].artifactDigest, pp35Res->roles[0].artifactDigest);
  BOOST_CHECK_NO_THROW(
    NativeRequestPreparation::validateRoles(loaded.model, pp53Res->candidate, pp53Res->roles));

  // An ACK-selected cut must survive the same artifact port as the original whole model.
  const auto bind = [&](const NativeRequestCatalog& catalog,
                        const NativeDynamicLayoutResult& layout) {
    const auto& source = catalog.model;
    NativeRolePlacementProposalV3 proposal;
    proposal.context.requestId = reqControl.requestId;
    proposal.context.attempt = reqControl.attempt;
    proposal.context.modelDigest = source.descriptor.intentDigest();
    proposal.context.graphDigest = source.graph.graphDigest;
    proposal.context.serviceName = "/inference";
    proposal.context.deadlineMs = DEADLINE_MS;
    proposal.ackClosedDigest = closure.digest;
    proposal.strategy = placement.identity();
    proposal.roles = layout.roles;
    for (auto& role : proposal.roles) {
      if (role.backend == GGUF_STRATA_CUDA_BACKEND)
        role.deviceSet = {"cuda:0"};
      const auto provider = "/test/p" + std::to_string(role.layerBegin);
      proposal.providerByRole.emplace(role.selectedRole, provider);
      proposal.offerDigestByProvider.emplace(provider, nativePlanningDigest(provider));
    }
    const auto port = catalog.preparation->makePreparation({}, "/inference");
    return port->ensureArtifacts(source, layout.candidate, proposal, reqControl);
  };
  for (const auto* layout : {&*singleRes, &*pp35Res, &*pp53Res}) {
    const auto binding = bind(loaded, *layout);
    BOOST_CHECK_EQUAL(binding.recipeDigest, layout->roles.front().recipeDigest);
    const auto roles = preparation->prepareRoles(*inspected, layout->candidate, reqControl);
    BOOST_REQUIRE_EQUAL(roles.size(), layout->roles.size());
    for (const auto& role : roles) {
      BOOST_CHECK_EQUAL(binding.artifactDigestByRole.at(role.selectedRole), role.artifactDigest);
      BOOST_CHECK_EQUAL(binding.sourceByRole.at(role.selectedRole), inspected->canonicalSourceName);
    }
  }
  auto stale = *pp35Res;
  stale.candidate.candidateDigest = pp53Res->candidate.candidateDigest;
  BOOST_CHECK_THROW(bind(loaded, stale), std::exception);
  stale = *pp35Res;
  stale.roles.front().recipeDigest = singleRes->roles.front().recipeDigest;
  BOOST_CHECK_THROW(bind(loaded, stale), std::exception);

  auto cudaJson = catalogJson;
  auto cudaModel = model;
  const std::string ggufQuantization = "UD-IQ4_XS";
  cudaJson["recipe"]["quantization"] = ggufQuantization;
  cudaModel.adapter.abi = GGUF_STRATA_WHOLE_ABI;
  cudaModel.adapter.backends = {GGUF_STRATA_CUDA_BACKEND};
  auto cudaResource = resource;
  cudaResource.backends = cudaModel.adapter.backends;
  cudaJson["model"] = nativeParseJson(cudaModel.canonicalJson());
  cudaJson["splitter"]["resources_by_role"][baseRole] =
    nativeParseJson(cudaResource.canonicalJson());
  cudaJson["recipe"]["backend_abi"] = GGUF_STRATA_WHOLE_ABI;
  const auto cuda = NativeRequestCatalog::load(nativeCanonicalJson(cudaJson), {}, control);
  const auto cudaCut = cuda.dynamicLayoutMaterializer(
    {jointLayout({{0, 3}, {3, 8}}, {1, 1}, {NativeJson::array(), NativeJson::array()}), 2},
    reqControl);
  BOOST_REQUIRE(cudaCut);
  const auto path = nativeModelPathFacts(
    cuda.model.descriptor, cudaCut->candidate.executionPlan.modelFamily,
    cudaCut->roles.front().quantization);
  BOOST_CHECK_EQUAL(path.quantization, ggufQuantization);
  using ndn_service_framework::PublishedContentName;
  PublishedContentName content;
  content.kind = ndn_service_framework::ContentDataKind::ModelFile;
  content.semanticRole = ndn_service_framework::ContentSemanticRole::ModelManifest;
  content.label = "manifest";
  content.modelName = cudaModel.modelName;
  content.modelIdentity = cudaModel.contentDigest.substr(7);
  content.modelFamily = path.family;
  content.modelSize = path.size;
  content.quantization = path.quantization;
  content.sourceRevisionLabel = path.revisionLabel;
  const auto restored = PublishedContentName::decode(content.encode());
  const auto components = restored.modelPathComponents();
  BOOST_CHECK_EQUAL(components.at(2), ggufQuantization);
  content.quantization = "UD-IQ4-XS";
  BOOST_CHECK_NE(restored.objectIdentity(), content.objectIdentity());
  content.quantization = "UD-IQ4/XS";
  BOOST_CHECK_THROW(content.encode(), std::invalid_argument);
  content.quantization = path.quantization;
  content.modelFamily = "invalid_family";
  BOOST_CHECK_THROW(content.encode(), std::invalid_argument);
  const auto cudaBinding = bind(cuda, *cudaCut);
  BOOST_CHECK_EQUAL(cudaBinding.recipeDigest, cudaCut->roles.front().recipeDigest);
  BOOST_CHECK_NE(cudaBinding.recipeDigest, pp35Res->roles.front().recipeDigest);
  BOOST_CHECK_THROW(bind(cuda, *pp35Res), std::exception);

  const std::string wire(encoded.wire.begin(), encoded.wire.end());
  for (const auto* layout : {&*singleRes, &*pp35Res, &*pp53Res}) {
    NativeSelectionProjectionV3 projection;
    projection.attempt = 1;
    projection.plan = layout->candidate.executionPlan;
    auto& generation = projection.generationContract;
    generation = *final.generation;
    for (const auto& role : layout->roles) {
      const auto key = std::to_string(role.layerBegin);
      generation.stateInputNames.push_back("gguf_state_in." + key);
      generation.stateOutputNames.push_back("gguf_state_out." + key);
      if (!generation.stateSuccessorMap.empty())
        generation.stateSuccessorMap += ',';
      generation.stateSuccessorMap += generation.stateInputNames.back() + "=" +
                                      generation.stateOutputNames.back();
    }
    for (const auto& role : layout->roles) {
      projection.assembly = role;
      BOOST_CHECK(matchesFinalGeneration(wire, projection));
      ++generation.maxGeneratedTokens;
      BOOST_CHECK(!matchesFinalGeneration(wire, projection));
      --generation.maxGeneratedTokens;
      ++projection.assembly.layerBegin;
      BOOST_CHECK_THROW(matchesFinalGeneration(wire, projection), std::invalid_argument);
    }
  }

  // Unsupported PP-3 and TP-2 return nullopt cleanly.
  BOOST_CHECK(!loaded.dynamicLayoutMaterializer(
    {jointLayout({{0, 2}, {2, 5}, {5, 8}}, {1, 1, 1},
                 {NativeJson::array(), NativeJson::array(), NativeJson::array()}), 2}, reqControl));
  BOOST_CHECK(!loaded.dynamicLayoutMaterializer(
    {jointLayout({{0, 8}}, {2}, {NativeJson::array({1, 1})}), 2}, reqControl));

  NativeJointSplitPlacementCoordinator coordinator(2, 2);
  // Keep the catalog's source and assembly limits in the sampling path.
  auto gpu = samplingToy();
  gpu.providers.resize(2);
  gpu.layerProfile = loaded.jointLayerProfile;
  NativeObservedProviderOfferV3 offerGpu;
  offerGpu.backends = {GGUF_STRATA_CUDA_BACKEND};
  offerGpu.devices = {"cuda:0"};
  NativeDeviceResourceObservationV3 device;
  device.device = "cuda:0";
  device.totalMemoryMb = device.freeMemoryMb = 5;
  for (auto& p : gpu.providers) {
    offerGpu.resources.clear();
    BOOST_CHECK(!detail::bindJointCudaDevice(p, offerGpu, GGUF_STRATA_CUDA_BACKEND));
    offerGpu.resources.push_back(device);
    BOOST_CHECK(!detail::bindJointCudaDevice(p, offerGpu, "onnxruntime-cuda"));
    BOOST_REQUIRE(detail::bindJointCudaDevice(p, offerGpu, GGUF_STRATA_CUDA_BACKEND));
    BOOST_CHECK_EQUAL(p.deviceMemoryBytes, 5 * MIB);
    p.cpuMillicores = 1000;
    p.hostMemoryBytes = gpu.layerProfile.sourceLimitBytes;
    p.stagingBytes = 1;
    p.prefillMsPerLayer = p.decodeMsPerLayer = 1;
  }
  BOOST_CHECK_EQUAL(gpu.providers.front().roleCpuMillicores, 1000U);
  BOOST_CHECK(gpu.layerProfile.mayFitRole(gpu.providers.front()));
  const NativeJointSkeleton single{NativeJointSkeletonMode::SINGLE, 1, {1}, {{1}}};
  const NativeJointSkeleton pp{NativeJointSkeletonMode::PIPELINE, 2, {1, 1}, {{1}, {1}}};
  BOOST_CHECK(!coordinator.admit(gpu, single, {8}, {0}));
  BOOST_CHECK(!coordinator.admit(gpu, single, {8}, {1}));
  for (std::size_t first : {0, 1}) {
    const auto selected = coordinator.admit(gpu, pp, {3, 8}, {first, 1 - first});
    BOOST_REQUIRE(selected);
    BOOST_REQUIRE_EQUAL(selected->roles.size(), 2U);
    for (std::size_t i = 0; i < 2; ++i) {
      const auto& placed = selected->roles[i];
      BOOST_CHECK_EQUAL(placed.provider, gpu.providers[i ? 1 - first : first].provider);
      BOOST_CHECK_EQUAL(placed.deviceId, "cuda:0");
      auto role = pp35Res->roles[i];
      role.backend = GGUF_STRATA_CUDA_BACKEND;
      role.deviceSet = {"cuda:0"};
      const auto lease = nativeLeaseResourceCharge(role, 0);
      BOOST_CHECK_EQUAL(lease.deviceMemoryMiB.at("cuda:0"), i ? 5U : 3U);
      BOOST_CHECK_EQUAL(placed.hostBytes, lease.hostBytes);
      BOOST_CHECK_EQUAL(placed.stagingBytes, lease.stagingBytes);
      BOOST_CHECK_EQUAL(placed.cpuMillicores, lease.cpuMillicores);
    }
  }
  const auto draw = NativeFeasibleSampler(samplingConfig()).choose(gpu, true, [] {}).receipt;
  BOOST_CHECK_EQUAL(draw.at("unique").get<unsigned>(), 6U);
  auto& second = gpu.providers.back();
  --second.deviceMemoryBytes;
  BOOST_CHECK(!coordinator.admit(gpu, pp, {3, 8}, {0, 1}));
  BOOST_CHECK(coordinator.admit(gpu, pp, {3, 8}, {1, 0}));
  second.deviceId = "cpu";
  BOOST_CHECK(!coordinator.admit(gpu, pp, {3, 8}, {1, 0}));
  second.deviceId = "cuda:0";
  --second.hostMemoryBytes;
  BOOST_CHECK(!coordinator.admit(gpu, pp, {3, 8}, {1, 0}));

  // Coordinator decisions restricted to SINGLE + PP-2 skeletons (matching GGUF_FOLDER).
  constexpr std::uint64_t GiB = 1ULL << 30;
  NativeJointSplitPlacementRequest req;
  req.layerProfile = loaded.jointLayerProfile;
  // The synthetic cases below replace the tiny folder with 1 GiB per layer.
  req.layerProfile.pipelineMemory = {};
  req.layerProfile.weightBytesPerLayer = 1ULL << 30;
  req.layerProfile.hiddenBytes = 4096 * sizeof(float);
  req.layerProfile.sourceLimitBytes = 0;
  req.layerProfile.assemblyLimitBytes = 0;
  req.layerProfile.runtimePeakBytes = 0;
  req.inputTokens = 16;
  req.generatedTokens = 16;
  req.expectedTurns = 2;
  req.skeletons = {
    {NativeJointSkeletonMode::SINGLE, 1, {1}, {}},
    {NativeJointSkeletonMode::PIPELINE, 2, {1, 1}, {}}};
  NativeJointProviderProfile p0;
  p0.provider = "/gguf/p0";
  p0.cpuMillicores = 4000;
  p0.roleCpuMillicores = 4000;
  p0.hostMemoryBytes = 24 * GiB;
  p0.stagingBytes = 24 * GiB;
  p0.prefillMsPerLayer = 50.0;
  p0.decodeMsPerLayer = 100.0;
  p0.coldMs = 1000.0;
  auto p1 = p0;
  p1.provider = "/gguf/p1";
  req.providers = {p0, p1};
  // (a) Slow WAN, ample memory -> SINGLE.
  req.edges[{"/gguf/p0", "/gguf/p1"}] = {10.0, 20.0, 0.0, 1.0, 0, true};
  req.edges[{"/gguf/p1", "/gguf/p0"}] = {10.0, 20.0, 0.0, 1.0, 0, true};
  const auto wanRun = coordinator.run(req);
  BOOST_REQUIRE(!wanRun.candidates.empty());
  BOOST_CHECK(wanRun.candidates.front().mode == NativeJointSkeletonMode::SINGLE);

  // (b) Tight memory (single node cannot hold 8 layers, each holds 4) -> PP-2.
  auto memReq = req;
  memReq.providers[0].hostMemoryBytes = 10 * GiB;
  memReq.providers[1].hostMemoryBytes = 10 * GiB;
  memReq.edges[{"/gguf/p0", "/gguf/p1"}] = {10000.0, 0.05, 0.0, 1.0, 0, true};
  memReq.edges[{"/gguf/p1", "/gguf/p0"}] = {10000.0, 0.05, 0.0, 1.0, 0, true};
  const auto memRun = coordinator.run(memReq);
  BOOST_REQUIRE(!memRun.candidates.empty());
  BOOST_CHECK(memRun.candidates.front().mode == NativeJointSkeletonMode::PIPELINE);

  // (c) Heterogeneous compute (p0 is 2x faster than p1) under per-node memory cap -> asymmetric PP-2.
  auto hetReq = req;
  hetReq.providers[0].hostMemoryBytes = 12 * GiB;
  hetReq.providers[1].hostMemoryBytes = 12 * GiB;
  hetReq.providers[0].prefillMsPerLayer = 25.0;
  hetReq.providers[0].decodeMsPerLayer = 50.0;
  hetReq.providers[1].prefillMsPerLayer = 50.0;
  hetReq.providers[1].decodeMsPerLayer = 100.0;
  hetReq.edges[{"/gguf/p0", "/gguf/p1"}] = {10000.0, 0.05, 0.0, 1.0, 0, true};
  hetReq.edges[{"/gguf/p1", "/gguf/p0"}] = {10000.0, 0.05, 0.0, 1.0, 0, true};
  const auto hetRun = coordinator.run(hetReq);
  BOOST_REQUIRE(!hetRun.candidates.empty());
  BOOST_CHECK(hetRun.candidates.front().mode == NativeJointSkeletonMode::PIPELINE);
  const auto& best = hetRun.candidates.front();
  const auto p0Span = best.stageProviders[0] == "/gguf/p0"
    ? best.stageLayers[0].second - best.stageLayers[0].first
    : best.stageLayers[1].second - best.stageLayers[1].first;
  BOOST_CHECK_GT(p0Span, 4U);
}

BOOST_AUTO_TEST_CASE(JointCoordinatorWithMeasuredTpCalibrationSwitchesToSingleOnSlowWan)
{
  constexpr std::uint64_t GiB = 1ULL << 30;
  NativeJointSplitPlacementRequest req;
  req.layerProfile.totalLayers = 64;
  req.layerProfile.weightBytesPerLayer = 12946796416ULL / 64ULL;
  req.layerProfile.embeddingBytes = 5828163340ULL;
  req.layerProfile.kvBytesPerTokenFullModel = 131072ULL;
  req.layerProfile.activationBytesPerLayer = 536870912ULL / 64ULL;
  req.layerProfile.workspaceBytesPerLayer = 1073741824ULL / 64ULL;
  req.layerProfile.transientBytesPerLayer = 536870912ULL / 64ULL;
  req.layerProfile.hiddenBytes = 5120ULL * sizeof(float);
  req.inputTokens = 4;
  req.generatedTokens = 24;
  req.expectedTurns = 10;
  req.maxCandidates = 3;
  req.maxPolicyMs = 1000.0;
  // Real cal27-tp.json timings (tpSyncMs = 0.0).
  for (const auto* id : {"/p/0", "/p/1", "/p/2", "/p/3"}) {
    NativeJointProviderProfile p;
    p.provider = id;
    p.cpuMillicores = 1000;
    p.roleCpuMillicores = 1000;
    p.hostMemoryBytes = 64ULL * GiB;
    p.stagingBytes = 90ULL * GiB;
    p.prefillMsPerLayer = 167.253767;
    p.decodeMsPerLayer = 57.896012;
    p.coldMs = 285561.564;
    p.assembledMs = 285561.564;
    p.warmMs = 126.891;
    p.estimatedWaitMs = 0.0;
    p.timingByDegree[2] = {81.831049, 30.972512, 308845.725, 308845.725, 211.536, 0.0};
    p.timingByDegree[4] = {48.980970, 19.741000, 298592.736, 298592.736, 568.764, 0.0};
    req.providers.push_back(std::move(p));
  }
  // Match NativeRequestPlanner.cpp skeleton filter (cal27-tp.json supplies degrees 1, 2, 4).
  for (const auto& sk : NativeJointSplitPlacementCoordinator::defaultSkeletons(64)) {
    const bool unsupportedDegree = std::any_of(
      sk.stageTensorDegrees.begin(), sk.stageTensorDegrees.end(),
      [] (std::uint64_t d) { return d == 3; });
    if (!unsupportedDegree)
      req.skeletons.push_back(sk);
  }
  NativeJointSplitPlacementCoordinator coordinator(4, 16);

  // Fast LAN (10 Gbps / 0.05 ms) -> TP-4(1:1:1:1) wins, and Top-3 retains a non-TP fallback.
  auto fastReq = req;
  for (const auto& a : fastReq.providers) {
    for (const auto& b : fastReq.providers) {
      if (a.provider == b.provider) continue;
      fastReq.edges[{a.provider, b.provider}] = {10000.0, 0.05, 0.0, 1.25, 4096, true};
    }
  }
  const auto fastRes = coordinator.run(fastReq);
  BOOST_REQUIRE_EQUAL(fastRes.candidates.size(), 3U);
  BOOST_CHECK_EQUAL(fastRes.candidates.front().skeletonLabel, "TP-4(1:1:1:1)");
  const bool fastHasNonTp = std::any_of(fastRes.candidates.begin(), fastRes.candidates.end(),
    [] (const auto& c) {
      return c.mode == NativeJointSkeletonMode::SINGLE ||
             c.mode == NativeJointSkeletonMode::PIPELINE;
    });
  BOOST_CHECK(fastHasNonTp);

  // Slow WAN matching live probe (8.1 Mbps / 85.4 ms RTT, wire overhead 1.25) -> Single wins.
  auto wanReq = req;
  for (const auto& a : wanReq.providers) {
    for (const auto& b : wanReq.providers) {
      if (a.provider == b.provider) continue;
      wanReq.edges[{a.provider, b.provider}] = {8.1, 85.4, 0.0, 1.25, 7000, true};
    }
  }
  const auto wanRes = coordinator.run(wanReq);
  BOOST_REQUIRE(!wanRes.candidates.empty());
  BOOST_CHECK(wanRes.candidates.front().mode == NativeJointSkeletonMode::SINGLE);
}

BOOST_AUTO_TEST_CASE(HeteroCalibrationParsesCpuAndCudaBackendsAndRejectsInvalid)
{
  const std::string digest =
    "sha256:5f6ebabfc1d433115bcffcf6e8e00717ba1680e9b52859ccb99776f749c1624c";
  const NativeJson valid = nativeParseJson(NativeJson{
    {"schema", "ndnsf-di-hetero-calibration-v1"},
    {"unit", "ms"},
    {"source_digest", digest},
    {"precision", "int4"},
    {"quantization", "b128"},
    {"max_input_tokens", 128},
    {"max_context_tokens", 1024},
    {"result_ms", 1.0},
    {"total_layers", 64},
    {"backends", {
      {"onnxruntime-cpu", {
        {"device", "Xeon-W2295"},
        {"rows", NativeJson::array({
          {{"degree", 1}, {"threads", 4}, {"samples", 2},
           {"cold_ms", 200000.0}, {"assembled_ms", 50000.0}, {"warm_ms", 100.0},
           {"prefill_ms_per_layer", 45.0}, {"decode_ms_per_layer", 16.0}}})}}},
      {"onnxruntime-cuda", {
        {"device", "RTX-6000-24GB"},
        {"rows", NativeJson::array({
          {{"degree", 1}, {"threads", 1}, {"samples", 2},
           {"cold_ms", 12000.0}, {"assembled_ms", 4000.0}, {"warm_ms", 20.0},
           {"prefill_ms_per_layer", 2.5}, {"decode_ms_per_layer", 0.9},
           {"provider_compute", NativeJson::array({
             {{"provider", "/tiger/gpu/h100"}, {"input_tokens", 4}, {"generated_tokens", 24},
              {"observed_at_ms", 1000}, {"expires_at_ms", 86401000},
              {"prefill_ms_per_layer", 0.8}, {"decode_ms_per_layer", 0.3}}})}}})}}}}}}.dump());
  const auto cal = NativePlacementCalibration::parse(valid);
  BOOST_CHECK_EQUAL(cal.backend, "onnxruntime");
  BOOST_CHECK(cal.supportsBackend("onnxruntime-cpu"));
  BOOST_CHECK(cal.supportsBackend("onnxruntime-cuda"));
  BOOST_CHECK(!cal.supportsBackend("onnxruntime-rocm"));
  const auto* cpuT = cal.timingFor("onnxruntime-cpu", 1, 4);
  const auto* cudaT = cal.timingFor("onnxruntime-cuda", 1, 1);
  BOOST_REQUIRE(cpuT != nullptr);
  BOOST_REQUIRE(cudaT != nullptr);
  BOOST_CHECK_CLOSE(cpuT->prefillMsPerLayer, 45.0, 1e-6);
  BOOST_CHECK_CLOSE(cudaT->prefillMsPerLayer, 2.5, 1e-6);
  const auto h100 = cudaT->computeFor("/tiger/gpu/h100", 1, 4, 24, 2000);
  BOOST_CHECK_CLOSE(h100.prefillMsPerLayer, 0.8, 1e-6);
  // No cross-backend fallback.
  BOOST_CHECK(cal.timingFor("onnxruntime-cuda", 2, 1) == nullptr);
  // Unknown backend key is rejected.
  auto bad = valid;
  bad["backends"]["unknown-ep"] = valid["backends"]["onnxruntime-cuda"];
  BOOST_CHECK_THROW(NativePlacementCalibration::parse(bad), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(JointCoordinatorPrefersRemoteGpuOnFastLinkAndLocalCpuOnSlowWan)
{
  constexpr std::uint64_t GiB = 1ULL << 30;
  NativeJointSplitPlacementRequest req;
  req.layerProfile.totalLayers = 64;
  req.layerProfile.weightBytesPerLayer = 200ULL << 20;
  req.layerProfile.embeddingBytes = 4ULL * GiB;
  req.layerProfile.headBytes = 640ULL << 20;
  req.layerProfile.kvBytesPerTokenFullModel = 131072ULL;
  req.layerProfile.runtimeFixedDeviceBytes = 2ULL * GiB;
  req.layerProfile.hiddenBytes = 5120ULL * sizeof(float);
  req.inputTokens = 16;
  req.generatedTokens = 32;
  req.expectedTurns = 10;
  req.maxCandidates = 4;
  req.maxPolicyMs = 1000.0;
  req.skeletons = {
    {NativeJointSkeletonMode::SINGLE, 1, {1}, {}},
    {NativeJointSkeletonMode::PIPELINE, 2, {1, 1}, {}}};

  NativeJointProviderProfile cpu;
  cpu.provider = "/local/cpu";
  cpu.backend = "onnxruntime-cpu";
  cpu.deviceId = "cpu";
  cpu.cpuMillicores = 8000;
  cpu.roleCpuMillicores = 4000;
  cpu.hostMemoryBytes = 64ULL * GiB;
  cpu.stagingBytes = 80ULL * GiB;
  cpu.runtimeMemoryBytes = 24ULL * GiB;
  cpu.prefillMsPerLayer = 40.0;
  cpu.decodeMsPerLayer = 15.0;
  cpu.coldMs = 20000.0;
  cpu.estimatedWaitMs = 0.0;

  NativeJointProviderProfile gpu;
  gpu.provider = "/tiger/gpu";
  gpu.backend = "onnxruntime-cuda";
  gpu.deviceId = "cuda:0";
  gpu.cpuMillicores = 4000;
  gpu.roleCpuMillicores = 1000;
  gpu.hostMemoryBytes = 64ULL * GiB;
  gpu.stagingBytes = 80ULL * GiB;
  gpu.deviceMemoryBytes = 76ULL * GiB;
  gpu.totalDeviceMemoryBytes = 80ULL * GiB;
  gpu.prefillMsPerLayer = 1.5;
  gpu.decodeMsPerLayer = 0.6;
  gpu.coldMs = 10000.0;
  gpu.estimatedWaitMs = 0.0;

  req.providers = {cpu, gpu};
  req.edges[{"/local/cpu", "/tiger/gpu"}] = {1000.0, 1.0, 0.0, 1.25, 4096, true};
  req.edges[{"/tiger/gpu", "/local/cpu"}] = {1000.0, 1.0, 0.0, 1.25, 4096, true};

  NativeJointSplitPlacementCoordinator coordinator(4, 16);
  const auto fast = coordinator.run(req);
  BOOST_REQUIRE(!fast.candidates.empty());
  BOOST_CHECK(fast.candidates.front().mode == NativeJointSkeletonMode::SINGLE);
  BOOST_CHECK_EQUAL(fast.candidates.front().stageProviders.front(), "/tiger/gpu");
  BOOST_CHECK_EQUAL(fast.candidates.front().roles.front().backend, "onnxruntime-cuda");
  BOOST_CHECK_EQUAL(fast.candidates.front().roles.front().deviceId, "cuda:0");

  // Keep capacity, throughput and queue fixed. Only the Requester RTT changes.
  auto close = req;
  close.providers[0].prefillMsPerLayer = 2.0;
  close.providers[0].decodeMsPerLayer = 0.7;
  close.providers[0].coldMs = gpu.coldMs;
  NativeOfferBindingContext context;
  auto& snapshot = context.placementObservationSnapshot;
  snapshot = NativeJson::object();
  for (const auto& p : close.providers) {
    snapshot["provider_offers"].push_back({{"provider", p.provider}, {"boot_epoch", "boot"}});
    snapshot["requester_provider_samples"].push_back({{"provider", p.provider},
      {"sample", {{"provider", p.provider}, {"kind", "ACK_RTT"}, {"peer_boot_epoch", "boot"},
                  {"observed_at_ms", 100U}, {"rtt_ms", 1.0}}}});
  }
  bindJointPlacementLinks(close, context, 101);
  const auto lowDelay = coordinator.run(close);
  BOOST_REQUIRE(!lowDelay.candidates.empty());
  BOOST_CHECK_EQUAL(lowDelay.candidates.front().stageProviders.front(), gpu.provider);
  snapshot["requester_provider_samples"][1]["sample"]["rtt_ms"] = 800.0;
  bindJointPlacementLinks(close, context, 101);
  const auto highDelay = coordinator.run(close);
  BOOST_REQUIRE(!highDelay.candidates.empty());
  BOOST_CHECK_EQUAL(highDelay.candidates.front().stageProviders.front(), cpu.provider);
  snapshot["requester_provider_samples"][1]["sample"]["peer_boot_epoch"] = "old";
  bindJointPlacementLinks(close, context, 101);
  BOOST_CHECK_EQUAL(close.providers[1].rttMs, 0.0);
  BOOST_CHECK_EQUAL(close.providers[0].rttMs, 0.0);

  // When GPU is heavily queued (60s wait), local CPU wins cleanly.
  req.providers[1].estimatedWaitMs = 60000.0;
  const auto queued = coordinator.run(req);
  BOOST_REQUIRE(!queued.candidates.empty());
  BOOST_CHECK(queued.candidates.front().mode == NativeJointSkeletonMode::SINGLE);
  BOOST_CHECK_EQUAL(queued.candidates.front().stageProviders.front(), "/local/cpu");
  BOOST_CHECK_EQUAL(queued.candidates.front().roles.front().backend, "onnxruntime-cpu");
}

BOOST_AUTO_TEST_CASE(JointCoordinatorSplitsGpuPlusCpuPipelineWhenGpuVramTight)
{
  constexpr std::uint64_t GiB = 1ULL << 30;
  NativeJointSplitPlacementRequest req;
  req.layerProfile.totalLayers = 64;
  req.layerProfile.weightBytesPerLayer = 200ULL << 20;
  req.layerProfile.embeddingBytes = 4ULL * GiB;
  req.layerProfile.headBytes = 640ULL << 20;
  req.layerProfile.kvBytesPerTokenFullModel = 131072ULL;
  req.layerProfile.runtimeFixedDeviceBytes = 2ULL * GiB;
  req.layerProfile.deviceHeadroomFactor = 1.10;
  req.layerProfile.hiddenBytes = 5120ULL * sizeof(float);
  req.inputTokens = 16;
  req.generatedTokens = 16;
  req.expectedTurns = 4;
  req.maxCandidates = 4;
  req.maxPolicyMs = 1000.0;
  req.skeletons = {
    {NativeJointSkeletonMode::SINGLE, 1, {1}, {}},
    {NativeJointSkeletonMode::PIPELINE, 2, {1, 1}, {}},
    {NativeJointSkeletonMode::TENSOR_PARALLEL, 1, {2}, {{1, 1}}}};

  // Local CPU is tight too (cannot hold all 64 layers alone), GPU has 14 GiB free VRAM
  // (cannot hold full ~21 GiB model, CAN hold a substantial layer prefix/suffix).
  NativeJointProviderProfile cpu;
  cpu.provider = "/local/cpu";
  cpu.backend = "onnxruntime-cpu";
  cpu.deviceId = "cpu";
  cpu.cpuMillicores = 8000;
  cpu.roleCpuMillicores = 4000;
  cpu.hostMemoryBytes = 30ULL * GiB;
  cpu.stagingBytes = 40ULL * GiB;
  cpu.runtimeMemoryBytes = 12ULL * GiB;
  cpu.prefillMsPerLayer = 40.0;
  cpu.decodeMsPerLayer = 15.0;
  cpu.coldMs = 15000.0;
  cpu.estimatedWaitMs = 0.0;

  NativeJointProviderProfile gpu;
  gpu.provider = "/tiger/rtx5000";
  gpu.backend = "onnxruntime-cuda";
  gpu.deviceId = "cuda:0";
  gpu.cpuMillicores = 4000;
  gpu.roleCpuMillicores = 1000;
  gpu.hostMemoryBytes = 64ULL * GiB;
  gpu.stagingBytes = 80ULL * GiB;
  gpu.deviceMemoryBytes = 14ULL * GiB;
  gpu.totalDeviceMemoryBytes = 16ULL * GiB;
  gpu.prefillMsPerLayer = 2.0;
  gpu.decodeMsPerLayer = 0.8;
  gpu.coldMs = 8000.0;
  gpu.estimatedWaitMs = 0.0;

  req.providers = {cpu, gpu};
  req.edges[{"/local/cpu", "/tiger/rtx5000"}] = {500.0, 2.0, 0.0, 1.25, 4096, true};
  req.edges[{"/tiger/rtx5000", "/local/cpu"}] = {500.0, 2.0, 0.0, 1.25, 4096, true};

  NativeJointSplitPlacementCoordinator coordinator(4, 16);
  const auto res = coordinator.run(req);
  BOOST_REQUIRE(!res.candidates.empty());
  // TP-2 must never mix CPU and CUDA.
  for (const auto& cand : res.candidates)
    BOOST_CHECK(cand.mode != NativeJointSkeletonMode::TENSOR_PARALLEL);
  // Winning candidate must be heterogeneous GPU+CPU PP-2, and GPU stays strictly within 14 GiB VRAM.
  const auto& best = res.candidates.front();
  BOOST_CHECK(best.mode == NativeJointSkeletonMode::PIPELINE);
  BOOST_REQUIRE_EQUAL(best.roles.size(), 2U);
  BOOST_CHECK_NE(best.roles[0].backend, best.roles[1].backend);
  for (const auto& r : best.roles) {
    if (r.backend == "onnxruntime-cuda") {
      const auto need = req.layerProfile.deviceBytes(
        r.layerEnd - r.layerBegin, 32, r.layerBegin == 0, r.layerEnd == 64, 1.0);
      BOOST_CHECK_LE(need, 14ULL * GiB);
    }
  }
}

BOOST_AUTO_TEST_CASE(GpuProviderScopedResidencyAnchorPricesWarmWithoutRelaxingVram)
{
  constexpr std::uint64_t GiB = 1ULL << 30;
  NativeJointSplitPlacementRequest req;
  req.layerProfile.totalLayers = 8;
  req.layerProfile.weightBytesPerLayer = 1ULL << 30;
  req.layerProfile.embeddingBytes = 1ULL << 30;
  req.layerProfile.headBytes = 512ULL << 20;
  req.layerProfile.runtimeFixedDeviceBytes = 512ULL << 20;
  req.layerProfile.deviceHeadroomFactor = 1.10;
  req.layerProfile.hiddenBytes = 1024;
  req.inputTokens = 4;
  req.generatedTokens = 2;
  req.expectedTurns = 1;
  req.maxCandidates = 4;
  req.maxPolicyMs = 1000.0;
  req.skeletons = {{NativeJointSkeletonMode::SINGLE, 1, {1}, {}}};

  auto makeGpu = [&](const std::string& id, std::uint64_t freeGiB) {
    NativeJointProviderProfile p;
    p.provider = id;
    p.backend = "onnxruntime-cuda";
    p.deviceId = "cuda:0";
    p.cpuMillicores = 4000;
    p.roleCpuMillicores = 1000;
    p.hostMemoryBytes = 64ULL * GiB;
    p.stagingBytes = 64ULL * GiB;
    p.deviceMemoryBytes = freeGiB * GiB;
    p.totalDeviceMemoryBytes = 24ULL * GiB;
    p.prefillMsPerLayer = 2.0;
    p.decodeMsPerLayer = 1.0;
    p.coldMs = 1000.0;
    p.assembledMs = 300.0;
    p.warmMs = 5.0;
    p.estimatedWaitMs = 0.0;
    return p;
  };
  req.providers = {makeGpu("/gpu/a", 20), makeGpu("/gpu/b", 20)};
  NativeJointSplitPlacementCoordinator coordinator(4, 16);
  const std::vector<NativeJointAnchor> warmB{
    {"stage-0", 0, 8, 0, "/gpu/b", detail::RoleResidencyTier::EXACT_LOADED}};
  const auto pickB = coordinator.solve(req, req.skeletons.front(), warmB);
  BOOST_REQUIRE(pickB);
  BOOST_CHECK_EQUAL(pickB->stageProviders.front(), "/gpu/b");
  BOOST_CHECK_CLOSE(pickB->estimatedPrepareMs, 5.0, 1e-6);

  // Shrink /gpu/b free VRAM below required cold deviceBytes: warm anchor must NOT bypass VRAM limit.
  req.providers[1].deviceMemoryBytes = 4ULL * GiB;
  const auto pickA = coordinator.solve(req, req.skeletons.front(), warmB);
  BOOST_REQUIRE(pickA);
  BOOST_CHECK_EQUAL(pickA->stageProviders.front(), "/gpu/a");
  BOOST_CHECK_CLOSE(pickA->estimatedPrepareMs, 1000.0, 1e-6);
}

BOOST_AUTO_TEST_CASE(HeteroLeaseChargeSeparatesCudaVramFromHostRamAndRejectsMissingVram)
{
  constexpr std::uint64_t MiB = 1ULL << 20;
  NativeSelectionRoleV3 cudaRole;
  cudaRole.role = "/LLM/Pipeline/Stage/0";
  cudaRole.backend = "onnxruntime-cuda";
  cudaRole.deviceSet = {"cuda:0"};
  cudaRole.maxSourceBytes = 2000 * MiB;
  cudaRole.maxAssembledBytes = 3000 * MiB;
  cudaRole.requiredDeviceMemoryMb = 12000;
  const auto charge = nativeLeaseResourceCharge(cudaRole, 1);
  // CUDA runtime memory lives in VRAM, so hostBytes = source + assembled (5000 MiB).
  BOOST_CHECK_EQUAL(charge.hostBytes, 5000ULL * MiB);
  BOOST_CHECK_EQUAL(charge.stagingBytes, 3000ULL * MiB);
  BOOST_CHECK_EQUAL(charge.cpuMillicores, 1000ULL);
  BOOST_REQUIRE_EQUAL(charge.deviceMemoryMiB.size(), 1U);
  BOOST_CHECK_EQUAL(charge.deviceMemoryMiB.at("cuda:0"), 12000ULL);

  // CPU role keeps hostBytes = max(source + assembled, runtimeMemory).
  auto cpuRole = cudaRole;
  cpuRole.backend = "onnxruntime-cpu";
  cpuRole.deviceSet.clear();
  const auto cpuCharge = nativeLeaseResourceCharge(cpuRole, 4);
  BOOST_CHECK_EQUAL(cpuCharge.hostBytes, 12000ULL * MiB);
  BOOST_CHECK_EQUAL(cpuCharge.cpuMillicores, 4000ULL);
  BOOST_CHECK(cpuCharge.deviceMemoryMiB.empty());
}

BOOST_AUTO_TEST_CASE(DeviceBytesDoesNotDoubleCountRuntimeFixedOverPerLayer)
{
  constexpr std::uint64_t MiB = 1ULL << 20;
  NativeJointLayerResourceProfile profile;
  profile.totalLayers = 28;
  profile.weightBytesPerLayer = 10ULL * MiB;
  profile.embeddingBytes = 100ULL * MiB;
  profile.headBytes = 0;
  profile.kvBytesPerTokenFullModel = 0;
  profile.activationBytesPerLayer = 1ULL * MiB;
  profile.workspaceBytesPerLayer = 2ULL * MiB;
  profile.transientBytesPerLayer = 1ULL * MiB;
  profile.deviceHeadroomFactor = 1.0;

  // Without runtimeFixedDeviceBytes, per-layer act/ws/tr sum to 28 * 4 = 112 MiB.
  BOOST_CHECK_EQUAL(profile.deviceBytes(28, 32, true, true, 1.0), (280ULL + 100ULL + 112ULL) * MiB);

  // With runtimeFixedDeviceBytes set, per-layer act/ws/tr are NOT added on top.
  profile.runtimeFixedDeviceBytes = 2048ULL * MiB;
  BOOST_CHECK_EQUAL(profile.deviceBytes(28, 32, true, true, 1.0), (280ULL + 100ULL + 2048ULL) * MiB);

  // Tied embedding/lm_head weights are charged to a split final stage (!isFirst && isLast),
  // never double-counted on a whole-model stage (isFirst && isLast).
  profile.tiedHeadBytes = 600ULL * MiB;
  BOOST_CHECK_EQUAL(profile.deviceBytes(28, 32, true, true, 1.0), (280ULL + 100ULL + 2048ULL) * MiB);
  BOOST_CHECK_EQUAL(profile.deviceBytes(14, 32, true, false, 1.0), (140ULL + 100ULL + 2048ULL) * MiB);
  BOOST_CHECK_EQUAL(profile.deviceBytes(14, 32, false, true, 1.0), (140ULL + 600ULL + 2048ULL) * MiB);
  BOOST_CHECK_EQUAL(MAX_REQUESTER_SAMPLE_AGE_MS, 15000ULL);
}

BOOST_AUTO_TEST_SUITE_END()
