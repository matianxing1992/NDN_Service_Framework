#include "tests/fixtures/test-resource-paths.hpp"
#include "tests/fixtures/spec182/native-sealing-fixture.hpp"
#include "tests/fixtures/spec182/native-model-fixture.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/step-cardinality.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeSelectionJsonValues.hpp"
#include <fstream>
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeV3Placement.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanSealer.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestPreparation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRunnerPreparation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeGrantClient.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/NativeQwenPlanner.hpp"

#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/test/unit_test.hpp>

#include <chrono>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace {

using namespace ndnsf::di;

std::string digest(const std::string& value)
{
  return nativePlanningDigest(value);
}

void checkSha256Format(const std::string& value)
{
  BOOST_REQUIRE_EQUAL(value.size(), 71U);
  BOOST_CHECK_EQUAL(value.substr(0, 7), "sha256:");
}

NativeModelDescriptor model(const std::string& adapter,
                            const std::string& name,
                            const std::string& graphDigest)
{
  return fixture::completeModel({name, digest(name + "-content"), digest(name + "-semantics"),
          graphDigest, "onnx", "float32", adapter, "1"});
}

NativeGraphSnapshot graph(const std::string& graphDigest,
                          std::vector<std::string> nodeIds)
{
  NativeGraphSnapshot result;
  result.graphDigest = graphDigest;
  for (std::size_t i = 0; i < nodeIds.size(); ++i) {
    result.nodes.push_back({nodeIds[i], "op", static_cast<std::uint64_t>(i)});
  }
  result.topologicalOrder = std::move(nodeIds);
  for (std::size_t i = 1; i < result.nodes.size(); ++i) {
    const auto id = result.nodes[i - 1].id.find("layer-") == 0 && result.nodes[i].id.find("layer-") == 0
      ? "hidden-layer-" + std::to_string(i - 2) + "-to-" + std::to_string(i - 1)
      : "cut-" + std::to_string(i - 1);
    result.edges.push_back({id, result.nodes[i - 1].id, {result.nodes[i].id},
      {id, "float32", {std::int64_t(1)}, 4}});
    result.legalCutEdges.push_back(id);
  }
  return result;
}

const std::uint64_t GB = 1024ULL * 1024ULL * 1024ULL;

// Builds a validated snapshot + placement proposal for one qwen stage role.
// The snapshot carries the two ACK offers and the proposal deterministically
// binds the role to "provider-a" (provider-a holds one residency digest).
struct OneRolePlan
{
  NativePlanningSnapshot snapshot;
  NativeSplitCandidate candidate;
  NativePlacementProposal proposal;
  NativePlanSealingInputs inputs;
  std::string role;
};

OneRolePlan oneRolePlan(const std::string& tag, const std::string& ackDigest,
                        const std::string& offerADigest = "")
{
  const auto graphDigest = digest(tag + "-graph");
  auto modelDescriptor = model("qwen", "QwenFixture", graphDigest);
  auto graphSnapshot = graph(graphDigest,
                             {"embedding", "layer-00", "final-norm-head"});
  OneRolePlan result;
  result.role = "/LLM/Pipeline/Stage/0";
  qwen::NativeQwenLayerSplit splitter(
    {{0, 1}}, {{result.role, digest(tag + "-artifact")}}, {{result.role, 1}},
    {result.role}, {1});
  auto candidate =
    splitter.enumerate(modelDescriptor, graphSnapshot,
                       NativeCandidateBudget{1, 100, 1}).front();
  fixture::assignPlacementFixtureResourceBudgets(candidate);
  result.candidate = candidate;
  result.snapshot.model = modelDescriptor;
  result.snapshot.graph = graphSnapshot;
  result.snapshot.requestId = tag + "-request";
  result.snapshot.attempt = 1;
  result.snapshot.ackClosedDigest = ackDigest;
  result.snapshot.deadline =
    std::chrono::steady_clock::now() + std::chrono::seconds(1);
  result.snapshot.offers = {
    {"provider-a", offerADigest.empty() ? digest(tag + "-offer-a") : offerADigest,
     {result.role}, {"onnxruntime"},
     {digest(tag + "-artifact")}, 4 * GB, 1, true, true},
    {"provider-b", digest(tag + "-offer-b"), {result.role}, {"onnxruntime"}, {},
     5 * GB, 1, true, true},
  };
  NativePreSplitFirstPlacement placement;
  result.proposal = placement.propose(result.snapshot, candidate);
  result.inputs.artifacts.sourceByRole = {{result.role, "/canonical/" + tag}};
  result.inputs.artifacts.artifactDigestByRole = {{result.role, digest(tag + "-artifact")}};
  result.inputs.artifacts.manifestDigest = digest(tag + "-manifest");
  result.inputs.artifacts.recipeDigest = digest(tag + "-recipe");
  result.inputs.artifacts.requestId = result.snapshot.requestId;
  result.inputs.artifacts.attempt = result.snapshot.attempt;
  result.inputs.artifacts.modelDigest = result.snapshot.model.contentDigest;
  result.inputs.artifacts.graphDigest = result.snapshot.graph.graphDigest;
  result.inputs.requesterIdentity = "/requester";
  result.inputs.protectionEpoch = "protected-v1";
  result.inputs.expiresAtMs = std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::system_clock::now().time_since_epoch()).count() + 1000;
  BOOST_REQUIRE_EQUAL(result.proposal.assignment.providerByRole.at(result.role),
                      "provider-a");
  ndnsf::di::fixture::assemblies(result.inputs);
  return result;
}

std::string sealedEncodeBytes(const NativeSealedPlan& sealed,
                              const std::string& provider)
{
  const auto bytes = NativePlanSealer::encode(
    NativePlanSealer::project(sealed, provider, ndnsf::di::fixture::projection(sealed, provider)));
  return {bytes.begin(), bytes.end()};
}

} // namespace

BOOST_AUTO_TEST_SUITE(Spec182PlanSealer)

BOOST_AUTO_TEST_CASE(AnonymousReshapeCardinalityIsScopedToOneEdgeAndPrompt)
{
  NativeSplitCandidate candidate;
  auto& fact = candidate.estimatedCosts["elements_per_token/position"];
  fact = std::uint64_t{1};
  BOOST_CHECK_EQUAL(detail::stepElements(candidate, "position", 128), 128);
  BOOST_CHECK_EQUAL(detail::stepElements(candidate, "position", 1), 1);
  BOOST_CHECK_EQUAL(detail::stepElements(candidate, "position", 0), 0);
  BOOST_CHECK_EQUAL(detail::stepElements(candidate, "other", 128), 0);
  fact = std::int64_t{-1};
  BOOST_CHECK_EQUAL(detail::stepElements(candidate, "position", 128), 0);
  fact = std::uint64_t{0};
  BOOST_CHECK_EQUAL(detail::stepElements(candidate, "position", 128), 0);
  fact = std::uint64_t{1} << 56;
  BOOST_CHECK_EQUAL(detail::stepElements(candidate, "position", 128), 0);
}


BOOST_AUTO_TEST_CASE(GgufPipelinePreparationBindsDecoderOwnershipAndLocalArtifacts)
{
  const auto graphDigest = digest("gguf-decoder-layer-graph");
  auto descriptor = model("deepseek-v41", "GgufPipelineFixture", graphDigest);
  descriptor.modelFormat = "gguf";
  descriptor.adapter.modelFormats = {"gguf"};
  descriptor.adapter.backends = {"deepseek-v41-gguf-cpu", "deepseek-v41-gguf-cuda"};
  const NativeInspectedModel inspected{descriptor, graph(graphDigest, {"layer-0", "layer-1"}),
    "/publisher/model/gguf-metadata/v=3", digest("pinned-gguf-inventory"),
    digest("pre-authorized-model-root"), graphDigest};

  NativeSplitCandidate candidate;
  candidate.splitter = {"gguf-pipeline-fixture", "1", digest("splitter")};
  candidate.source = "PRE_SPLIT";
  candidate.model = descriptor;
  candidate.graphDigest = graphDigest;
  candidate.executionPlan.modelFormat = "gguf";
  candidate.executionPlan.roles = {"Stage0", "Stage1"};
  candidate.nodeRoles = {{"layer-0", "Stage0"}, {"layer-1", "Stage1"}};
  const auto& activation = inspected.graph.edges.front().tensor;
  candidate.crossPartitionTensors = {activation.name};
  candidate.executionPlan.dependencies.emplace_back(
    std::vector<std::string>{"Stage0"}, std::vector<std::string>{"Stage1"},
    "fixture", "/fixture/tensors", "activation", 1, 4096,
    std::vector<std::string>{activation.name});
  candidate.inputIngressRole = "Stage0";
  candidate.resultEgressRole = "Stage1";

  std::vector<NativeSelectionRoleV3> roles;
  const auto manifestRecipe = digest("model-recipe");
  NativeArtifactBinding binding;
  binding.manifestDigest = inspected.modelManifestDigest;
  binding.recipeDigest = manifestRecipe;
  binding.artifactPrefetchRequired = false;
  for (const auto& name : candidate.executionPlan.roles) {
    const bool first = name == "Stage0";
    NativeSelectionRoleV3 role;
    role.role = role.selectedRole = name;
    role.roleKind = "PIPELINE_RANGE";
    role.layerBegin = first ? 0 : 1;
    role.layerEnd = role.layerBegin + 1;
    role.backend = first ? "deepseek-v41-gguf-cpu" : "deepseek-v41-gguf-cuda";
    role.adapterId = descriptor.adapterId;
    role.adapterVersion = descriptor.adapterVersion;
    role.adapterDescriptorDigest = descriptor.adapter.descriptorDigest();
    role.graphDigest = graphDigest;
    role.modelManifestDigest = inspected.modelManifestDigest;
    role.ggufMaterialIndexDigest = inspected.canonicalSourceDigest;
    role.artifactDigest = digest("role-material-" + name);
    role.artifactProfileDigest = digest("text-pp-profile");
    role.recipeDigest = digest("role-recipe-" + name);
    role.backendAbi = "gguf-stage-fixture-v1";
    role.precision = "float32";
    role.quantization = "IQ2_XXS";
    role.layout = "native";
    role.padding = "none";
    role.protectionEpoch = "protected-v1";
    role.maxSourceBytes = 4096;
    role.requiredDeviceMemoryMb = 1;
    const NativeAssemblyTensorContractV3 hidden{activation.name, activation.dtype, activation.shape};
    role.expectedInputs = {first ? NativeAssemblyTensorContractV3{"input_ids", "int64",
      {std::int64_t{1}}} : hidden};
    role.expectedOutputs = {first ? hidden : NativeAssemblyTensorContractV3{"logits", "float32",
      {std::int64_t{1}}}};
    candidate.fragmentsByRole[name] = digest("role-fragment-" + name);
    candidate.artifactsByRole[name] = {role.artifactDigest};
    candidate.requirementsByRole[name] = {{role.backend}, 1, 0, 0, 0, 0, 1.0};
    binding.sourceByRole[name] = inspected.canonicalSourceName;
    binding.artifactNameByRole[name] = inspected.canonicalSourceName;
    binding.artifactDigestByRole[name] = role.artifactDigest;
    roles.push_back(role);
  }
  candidate.candidateDigest = candidate.computedDigest();
  const NativeRequestControl control{"gguf-request", 1,
    std::chrono::steady_clock::now() + std::chrono::seconds(10), {}};
  auto artifactCalls = 0;
  NativeRequestPreparation preparation(std::make_shared<NativeAdapterRegistry>(), {},
    [&](const auto&, const auto&, const auto&, const auto&) {
      ++artifactCalls;
      return binding;
    },
    [&](const auto&, const auto&, const auto&) { return roles; });
  NativeRolePlacementProposalV3 proposal;
  proposal.context = {control.requestId, control.attempt, "/fixture/inference",
    descriptor.intentDigest(), graphDigest, 2000000000000ULL};
  proposal.strategy = candidate.splitter;
  proposal.ackClosedDigest = digest("closed-ack");
  proposal.providerByRole = {{"Stage0", "/provider/0"}, {"Stage1", "/provider/1"}};
  proposal.offerDigestByProvider = {{"/provider/0", digest("offer-0")},
                                   {"/provider/1", digest("offer-1")}};
  proposal.roles = preparation.prepareRoles(inspected, candidate, control);
  BOOST_REQUIRE_EQUAL(proposal.roles.size(), 2u);
  BOOST_CHECK(proposal.roles.back().deviceSet.empty());
  const auto ensure = [&] { return preparation.ensureArtifacts(inspected, candidate, proposal,
                                                               control); };
  BOOST_CHECK_THROW(ensure(), std::invalid_argument);
  BOOST_CHECK_EQUAL(artifactCalls, 0);
  proposal.roles.back().deviceSet = {"fixture-cuda-slot"};
  const auto verified = ensure();
  BOOST_CHECK_EQUAL(artifactCalls, 1);
  BOOST_CHECK_EQUAL(verified.requestId, control.requestId);
  BOOST_CHECK(!verified.artifactPrefetchRequired);
  const auto certified = preparation.bindPublishedRoles(inspected, candidate, proposal.roles,
                                                       verified);
  BOOST_REQUIRE_EQUAL(certified.size(), 2u);
  for (std::size_t i = 0; i < certified.size(); ++i)
    BOOST_CHECK(nativeSelectionRoleContractsEqualV3(certified[i], proposal.roles[i]));

  proposal.roles.back().layerBegin = 0;
  BOOST_CHECK_EXCEPTION(ensure(), std::runtime_error, [](const auto& error) {
    return std::string(error.what()) == "DI_GGUF_PIPELINE_ROLE_RANGE_MISMATCH";
  });
  proposal.roles.back().layerBegin = 1;
  proposal.roles.back().ggufMaterialIndexDigest = digest("foreign-inventory");
  BOOST_CHECK_EXCEPTION(ensure(), std::runtime_error, [](const auto& error) {
    return std::string(error.what()) == "DI_GGUF_PIPELINE_ROLE_BINDING_MISMATCH";
  });
  BOOST_CHECK_EQUAL(artifactCalls, 1);
  proposal.roles.back().ggufMaterialIndexDigest = inspected.canonicalSourceDigest;

  const auto rejectsForeignBinding = [&] {
    BOOST_CHECK_EXCEPTION(ensure(), std::runtime_error, [](const auto& error) {
      return std::string(error.what()) == "DI_GGUF_PIPELINE_ARTIFACT_BINDING_MISMATCH";
    });
  };
  binding.artifactPrefetchRequired = true;
  rejectsForeignBinding();
  binding.artifactPrefetchRequired = false;
  binding.artifactNameByRole["Stage1"] = "/another/producer/model";
  rejectsForeignBinding();
  binding.artifactNameByRole["Stage1"] = inspected.canonicalSourceName;
  binding.manifestDigest = digest("foreign-manifest");
  rejectsForeignBinding();
}

BOOST_AUTO_TEST_CASE(GgufPipelineSelectionBindsTheLocalInventoryWithoutAnOnnxRecipe)
{
  auto plan = oneRolePlan("gguf-pipeline", digest("ack"));
  auto& descriptor = plan.snapshot.model;
  descriptor.adapterId = "deepseek-v41";
  descriptor.modelFormat = "gguf";
  descriptor = fixture::completeModel(descriptor);
  auto& role = plan.inputs.assemblyByRole.at(plan.role);
  role.adapterId = descriptor.adapterId;
  role.adapterDescriptorDigest = descriptor.adapter.descriptorDigest();
  role.backend = "deepseek-v41-gguf-cpu";
  role.backendAbi = "gguf-moe-fixture-v1";
  role.quantization = "IQ2_XXS";
  role.ggufMaterialIndexDigest = digest("fixture-gguf-material");
  role.canonicalInitializerDigest.clear();
  role.assemblerDescriptorDigest.clear();
  role.nodeIndices.clear();
  role.maxNodes = role.maxAssembledBytes = 0;
  const auto core = NativePlanSealer::sealCore(plan.snapshot, plan.proposal, plan.inputs);
  const auto sealed = NativePlanSealer::finalizeSecurity(core,
    {{"provider-a", plan.role, "/grant/1", digest("grant"), "provider-a"}},
    {digest("policy"), true});
  const auto wire = sealedEncodeBytes(sealed, "provider-a");
  std::istringstream input(wire);
  const auto parsed = nativeSelectionProjectionV3FromJson(input, plan.role);
  BOOST_CHECK_EQUAL(parsed.assemblyContract().ggufMaterialIndexDigest,
                    role.ggufMaterialIndexDigest);
  BOOST_CHECK_EQUAL(nativeSelectionProjectionV3ToJson(parsed), wire);
  const auto restoredRole = nativeSelectionRoleV3FromJson(nativeSelectionRoleV3ToJson(role),
                                                         plan.role);
  BOOST_CHECK(nativeSelectionRoleContractsEqualV3(restoredRole, role));

  auto wireJson = nativeParseJson(wire);
  wireJson["assembly"]["gguf_material_index_digest"] = digest("different-inventory");
  std::istringstream wrongAssembly(nativeCanonicalJson(wireJson));
  BOOST_CHECK_THROW(nativeSelectionProjectionV3FromJson(wrongAssembly, plan.role),
                    std::invalid_argument);
  auto mixed = role;
  mixed.nodeIndices = {0};
  BOOST_CHECK_THROW(validateNativeAssembly(mixed), std::invalid_argument);
  mixed = role;
  mixed.ggufMaterialIndexDigest.clear();
  BOOST_CHECK_THROW(nativeSelectionRoleV3FromJson(nativeSelectionRoleV3ToJson(mixed), plan.role),
                    std::invalid_argument);

  bool onnxCalled = false;
  BOOST_CHECK_EXCEPTION(prepareMaintainedNativeRole(parsed, [&] {
    onnxCalled = true;
    return NativeModelRunnerSpec{};
  }), std::runtime_error, [](const std::runtime_error& error) {
    return std::string(error.what()) == "DI_GGUF_PIPELINE_RUNNER_NOT_CONFIGURED";
  });
  BOOST_CHECK(!onnxCalled);
}

BOOST_AUTO_TEST_CASE(PlanSealerBindsSnapshotArtifactsAndGrantContext)
{
  const auto plan = oneRolePlan("complete", digest("ack"));
  const auto core = NativePlanSealer::sealCore(plan.snapshot, plan.proposal, plan.inputs);
  const NativeSecurityPolicySnapshot policy{digest("policy"), true};
  const auto view = NativePlanSealer::grantView(core, plan.snapshot.offers.front(), policy);
  BOOST_CHECK_EQUAL(view.artifactDigest, plan.inputs.artifacts.artifactDigestByRole.at(plan.role));
  BOOST_CHECK_EQUAL(view.modelManifestDigest, plan.inputs.artifacts.manifestDigest);
  BOOST_CHECK_EQUAL(view.requesterIdentity, plan.inputs.requesterIdentity);
  BOOST_CHECK_EQUAL(view.requestId, plan.snapshot.requestId);
  BOOST_CHECK_EQUAL(view.expiresAtMs, plan.inputs.expiresAtMs);
  const auto sealed = NativePlanSealer::finalizeSecurity(core,
    {{"provider-a", plan.role, "/grant/1", digest("grant"), "provider-a"}}, policy);
  const auto wire = sealedEncodeBytes(sealed, "provider-a");
  std::istringstream input(wire);
  const auto parsed = nativeSelectionProjectionV3FromJson(input, plan.role);
  BOOST_CHECK_EQUAL(parsed.planCoreDigest, core.coreDigest);
  BOOST_CHECK_EQUAL(parsed.planDigest, sealed.planDigest);
  BOOST_CHECK_EQUAL(parsed.selectedRole.adapterId, "qwen");
  BOOST_CHECK_EQUAL(parsed.selectedRole.roleKind, "PIPELINE_RANGE");
  BOOST_CHECK_EQUAL(parsed.deadlineMs, plan.inputs.expiresAtMs);
  BOOST_CHECK_EQUAL(parsed.grantName, "/grant/1");
  BOOST_CHECK_EQUAL(parsed.deviceBinding.offerDigest, plan.snapshot.offers.front().offerDigest);
  BOOST_CHECK_EQUAL(nativeSelectionProjectionV3ToJson(parsed), wire);
  BOOST_CHECK(nativeParseJson(wire).contains("roles"));
  BOOST_CHECK(!nativeParseJson(wire).contains("selected_role"));
}

BOOST_AUTO_TEST_CASE(FixedCoreOwnerPreservesCanonicalIdentityAndSnapshotBoundary)
{
  auto plan = oneRolePlan("fixed-core", digest("ack"));
  auto original = NativePlanSealer::sealCore(plan.snapshot, plan.proposal, plan.inputs);
  const auto fixed = NativePlanSealer::shareFixedCore(original);
  BOOST_REQUIRE(fixed.fixedCoreOwner);
  BOOST_CHECK(fixed.assemblyByRole.empty());
  BOOST_CHECK_EQUAL(fixed.coreDigest, original.coreDigest);
  BOOST_CHECK_NO_THROW(fixed.validate());
  BOOST_CHECK_EQUAL(fixed.fixedCoreOwner->roleDigest(plan.role),
    nativePlanningDigest(nativeCanonicalJson(nativeAssemblyJson(original.assemblyByRole.at(plan.role)))));
  auto repeated = NativePlanSealer::shareFixedCore(original, fixed.fixedCoreOwner);
  BOOST_CHECK_EQUAL(repeated.fixedCoreOwner.get(), fixed.fixedCoreOwner.get());
  BOOST_CHECK_EQUAL(&repeated.roleContracts(), &fixed.roleContracts());
  original.assemblyByRole.at(plan.role).adapterVersion = "foreign";
  BOOST_CHECK_NE(fixed.roleContracts().at(plan.role).adapterVersion, "foreign");
  BOOST_CHECK_THROW(NativePlanSealer::shareFixedCore(original, fixed.fixedCoreOwner), std::invalid_argument);
  plan.snapshot.requestId += "/next";
  plan.proposal.requestId = plan.snapshot.requestId;
  plan.inputs.artifacts.requestId = plan.snapshot.requestId;
  const auto nextValue = NativePlanSealer::sealCore(plan.snapshot, plan.proposal, plan.inputs);
  const auto next = NativePlanSealer::shareFixedCore(nextValue, fixed.fixedCoreOwner);
  BOOST_CHECK_EQUAL(next.fixedCoreOwner.get(), fixed.fixedCoreOwner.get());
  BOOST_CHECK_EQUAL(next.coreDigest, nextValue.coreDigest);
  BOOST_CHECK_NE(next.coreDigest, fixed.coreDigest);
  // Canonical JSON distinguishes signed zero, even though numeric == does not.
  auto signedZeroPlan = plan;
  signedZeroPlan.inputs.assemblyByRole.at(plan.role).postprocessConfidenceThreshold = -0.0;
  const auto signedZeroValue = NativePlanSealer::sealCore(signedZeroPlan.snapshot,
    signedZeroPlan.proposal, signedZeroPlan.inputs);
  BOOST_CHECK_NE(signedZeroValue.coreDigest, nextValue.coreDigest);
  BOOST_CHECK(!fixed.fixedCoreOwner->matches(signedZeroValue));
  const auto signedZeroOwner = NativePlanSealer::shareFixedCore(signedZeroValue, fixed.fixedCoreOwner);
  BOOST_CHECK_NE(signedZeroOwner.fixedCoreOwner.get(), fixed.fixedCoreOwner.get());
  BOOST_CHECK_EQUAL(signedZeroOwner.coreDigest, signedZeroValue.coreDigest);
  BOOST_CHECK_NO_THROW(signedZeroOwner.validate());
  const auto owned = NativePlanSealer::finalizeSecurityOwned(next,
    {{"provider-a", plan.role, "/grant/1", digest("grant"), "provider-a"}}, {digest("policy"), true});
  const auto invocation = owned.invocationContext();
  BOOST_CHECK_EQUAL(invocation.core.fixedCoreOwner.get(), next.fixedCoreOwner.get());
  BOOST_CHECK(invocation.core.assemblyByRole.empty());
  auto mixed = invocation;
  mixed.core.assemblyByRole = fixed.roleContracts();
  BOOST_CHECK_THROW(mixed.validate(), std::invalid_argument);
  auto snapshot = owned.snapshot();
  BOOST_CHECK(!snapshot.core.fixedCoreOwner);
  BOOST_REQUIRE_EQUAL(snapshot.core.assemblyByRole.size(), 1U);
  BOOST_CHECK_NO_THROW(snapshot.validate());
  snapshot.core.assemblyByRole.at(plan.role).expectedInputs.front().shape[0] = std::string("1");
  BOOST_CHECK_THROW(snapshot.validate(), std::invalid_argument);
  BOOST_CHECK_EQUAL(invocation.core.fixedCoreOwner.get(), fixed.fixedCoreOwner.get());
  NativeFixedRoleAssignmentCache cache(1);
  cache.rememberPlacementCore("/requester", "/service", fixed.fixedCoreOwner);
  BOOST_CHECK_EQUAL(cache.placementCore("/requester", "/service").get(), fixed.fixedCoreOwner.get());
  BOOST_CHECK(!cache.placementCore("/foreign", "/service"));
  BOOST_CHECK(!cache.find("/requester", "/service", "", "", digest("foreign")));
  BOOST_CHECK_THROW(cache.rememberPlacementCore("/requester", "/service", {}), std::invalid_argument);
  const auto replacementPlan = oneRolePlan("replacement", digest("replacement-ack"));
  const auto replacementValue = NativePlanSealer::sealCore(replacementPlan.snapshot, replacementPlan.proposal, replacementPlan.inputs);
  BOOST_CHECK(!fixed.fixedCoreOwner->matches(replacementValue));
  const auto replacement = NativePlanSealer::shareFixedCore(replacementValue, fixed.fixedCoreOwner);
  BOOST_CHECK_NE(replacement.fixedCoreOwner.get(), fixed.fixedCoreOwner.get());
  cache.rememberPlacementCore("/requester", "/service", replacement.fixedCoreOwner);
  cache.clear();
  BOOST_CHECK(!cache.placementCore("/requester", "/service"));
  BOOST_CHECK_EQUAL(&next.roleContracts(), &fixed.roleContracts());
}

BOOST_AUTO_TEST_CASE(PlanSealerMatchesFrozenPythonCoreAndSecurityDigests)
{
  auto plan = oneRolePlan("oracle", digest("oracle-ack"));
  plan.proposal.candidateDigest = digest("candidate");
  plan.proposal.strategy = {"test-placement", "1", digest("strategy")};
  const auto core = NativePlanSealer::sealCore(plan.snapshot, plan.proposal, plan.inputs);
  const auto sealed = NativePlanSealer::finalizeSecurity(core,
    {{"provider-a", plan.role, "/grant/1", digest("grant"), "provider-a"}}, {digest("policy"), true});
  std::ifstream file(ndnsf::test::testFixturePath("spec182/sealer-python-oracle.json").string());
  BOOST_REQUIRE(file.good());
  const auto oracle = NativeJson::parse(file);
  BOOST_CHECK_EQUAL(core.coreDigest, oracle.at("core_digest").get<std::string>());
  BOOST_CHECK_EQUAL(sealed.planDigest, oracle.at("plan_digest").get<std::string>());
  const auto fixed = NativePlanSealer::shareFixedCore(core);
  BOOST_CHECK_NO_THROW(fixed.validate());
  BOOST_CHECK_EQUAL(fixed.coreDigest, oracle.at("core_digest").get<std::string>());
  const auto fixedSealed = NativePlanSealer::finalizeSecurity(fixed,
    {{"provider-a", plan.role, "/grant/1", digest("grant"), "provider-a"}}, {digest("policy"), true});
  BOOST_CHECK_EQUAL(fixedSealed.planDigest, oracle.at("plan_digest").get<std::string>());
}

BOOST_AUTO_TEST_CASE(PlanSealerRejectsTamperedFrozenCoreAndSecurity)
{
  const auto plan = oneRolePlan("tamper", digest("ack"));
  const auto core = NativePlanSealer::sealCore(plan.snapshot, plan.proposal, plan.inputs);
  const std::vector<std::function<void(NativePlacementPlanCore&)>> mutations = {
    [](auto& c) { c.requestId += "foreign"; },
    [](auto& c) { c.candidateDigest = digest("foreign"); },
    [](auto& c) { c.assemblyByRole.begin()->second.adapterVersion = "2"; },
    [](auto& c) { c.assemblyByRole.begin()->second.expectedInputs.front().shape[0] = std::string("1"); },
    [](auto& c) { c.requestContractDigest = digest("contract"); },
  };
  for (const auto& mutate : mutations) {
    auto changed = core;
    mutate(changed);
    BOOST_CHECK_THROW(changed.validate(), std::invalid_argument);
  }
  auto sealed = NativePlanSealer::finalizeSecurity(core,
    {{"provider-a", plan.role, "/grant/1", digest("grant"), "provider-a"}}, {digest("policy"), true});
  sealed.grants.front().grantDigest = digest("substitute");
  BOOST_CHECK_THROW(sealed.validate(), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(PlanSealerRejectsIncompleteSubstitutedOrOutsideGrantCover)
{
  const auto plan = oneRolePlan("grants", digest("ack"));
  const auto core = NativePlanSealer::sealCore(plan.snapshot, plan.proposal, plan.inputs);
  const NativeSecurityPolicySnapshot policy{digest("policy"), true};
  const NativeGrantBinding grant{"provider-a", plan.role, "/grant/1", digest("grant"), "provider-a"};
  BOOST_CHECK_THROW(NativePlanSealer::finalizeSecurity(core, {}, policy), std::invalid_argument);
  BOOST_CHECK_THROW(NativePlanSealer::finalizeSecurity(core, {grant, grant}, policy), std::invalid_argument);
  auto foreign = grant;
  foreign.recipient = "another-provider";
  BOOST_CHECK_THROW(NativePlanSealer::finalizeSecurity(core, {foreign}, policy), std::invalid_argument);
  foreign = grant;
  foreign.provider = foreign.recipient = "another-provider";
  BOOST_CHECK_THROW(NativePlanSealer::finalizeSecurity(core, {foreign}, policy), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(PlanSealerProjectionRejectsForeignRoleDeviceOrDataflow)
{
  const auto plan = oneRolePlan("project", digest("ack"));
  const auto core = NativePlanSealer::sealCore(plan.snapshot, plan.proposal, plan.inputs);
  const auto sealed = NativePlanSealer::finalizeSecurity(core,
    {{"provider-a", plan.role, "/grant/1", digest("grant"), "provider-a"}}, {digest("policy"), true});
  const auto valid = ndnsf::di::fixture::projection(sealed, "provider-a");
  BOOST_CHECK_THROW(NativePlanSealer::project(sealed, "foreign", valid), std::invalid_argument);
  auto changed = valid;
  changed.deviceBinding.offerDigest = digest("foreign");
  BOOST_CHECK_THROW(NativePlanSealer::project(sealed, "provider-a", changed), std::invalid_argument);
  changed = valid;
  changed.executionRole.backend = "onnxruntime-cuda";
  BOOST_CHECK_THROW(NativePlanSealer::project(sealed, "provider-a", changed), std::invalid_argument);
  changed = valid;
  changed.dataflow.attempt += 1;
  BOOST_CHECK_THROW(NativePlanSealer::project(sealed, "provider-a", changed), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(PlanSealerPlaintextPolicyNeedsNoGrantCover)
{
  auto plan = oneRolePlan("plain", digest("ack"));
  plan.inputs.protectionEpoch = "plaintext-v1";
  ndnsf::di::fixture::assemblies(plan.inputs);
  const auto core = NativePlanSealer::sealCore(plan.snapshot, plan.proposal, plan.inputs);
  const auto sealed = NativePlanSealer::finalizeSecurity(core, {}, {digest("policy"), false});
  const auto wire = sealedEncodeBytes(sealed, "provider-a");
  BOOST_CHECK(!nativeParseJson(wire).contains("grant_binding"));
  BOOST_CHECK_THROW(NativePlanSealer::finalizeSecurity(core,
    {{"provider-a", plan.role, "/grant", digest("grant"), "provider-a"}}, {digest("policy"), false}),
    std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(PlanSealerEncodeRejectsIncompleteProjections)
{
  NativeSelectionProjectionV3 incomplete;
  incomplete.provider = "provider-a";
  incomplete.requestId = "request";
  incomplete.attempt = 1;
  incomplete.planDigest = incomplete.planCoreDigest = incomplete.ackClosedDigest = digest("fragment");
  incomplete.selectedRole.role = "/role";
  BOOST_CHECK_THROW(NativePlanSealer::encode(incomplete), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(PreparedArtifactsReachGrantAcquisitionWithoutBackfill)
{
  auto plan = oneRolePlan("t004-prepared", digest("ack"));
  // This case crosses the real grant naming boundary, unlike alias-only
  // placement fixtures. Bind the proposal to complete Producer identities.
  plan.snapshot.offers[0].provider = ndn::Name("/provider/a").toUri();
  plan.snapshot.offers[1].provider = ndn::Name("/provider/b").toUri();
  plan.proposal = NativePreSplitFirstPlacement().propose(plan.snapshot, plan.candidate);
  auto registry = std::make_shared<NativeAdapterRegistry>();
  registry->freeze();
  auto published = plan.inputs.artifacts;
  published.requestId = "untrusted-port-claim";
  published.attempt = 99;
  unsigned publications = 0, issues = 0;
  NativeRequestPreparation preparation(registry, {},
    [&](const NativeInspectedModel&, const NativeSplitCandidate&,
        const std::vector<NativeSelectionRoleV3>&,
        const NativeRequestControl&) { ++publications; return published; });
  NativeInspectedModel inspected{plan.snapshot.model, plan.snapshot.graph,
                                  "/canonical/model", plan.snapshot.model.contentDigest,
                                  published.manifestDigest, plan.snapshot.graph.graphDigest};
  NativeRequestControl control{plan.snapshot.requestId, plan.snapshot.attempt,
                                plan.snapshot.deadline, {}};
  NativeRolePlacementProposalV3 placed;
  placed.context = {control.requestId, control.attempt, "/service", inspected.descriptor.intentDigest(),
    inspected.graph.graphDigest, plan.inputs.expiresAtMs};
  placed.ackClosedDigest = plan.snapshot.ackClosedDigest;
  placed.strategy = plan.proposal.strategy;
  placed.roles = {plan.inputs.assemblyByRole.at(plan.role)};
  // Frozen Qwen budget: ceil((1 byte + 1 GiB + 512 MiB + 512 MiB) * 1.10 / MiB).
  placed.roles[0].requiredDeviceMemoryMb = 2253;
  plan.inputs.assemblyByRole.at(plan.role) = placed.roles[0];
  placed.providerByRole = plan.proposal.assignment.providerByRole;
  placed.offerDigestByProvider = {{plan.snapshot.offers.front().provider,
                                  plan.snapshot.offers.front().offerDigest}};
  plan.inputs.artifacts = preparation.ensureArtifacts(inspected, plan.candidate, placed, control);
  const auto core = NativePlanSealer::sealCore(plan.snapshot, plan.proposal, plan.inputs);
  const NativeSecurityPolicySnapshot security{digest("policy"), true};
  const auto view = NativePlanSealer::grantView(core, plan.snapshot.offers.front(), security);
  auto authority = std::make_shared<NativeArtifactPolicyAuthority>(
    [&](const NativeGrantRequest& request) {
      ++issues;
      BOOST_CHECK_EQUAL(request.requestId, control.requestId);
      BOOST_CHECK_EQUAL(request.attempt, control.attempt);
      BOOST_CHECK_EQUAL(request.requesterIdentity, "/requester");
      BOOST_CHECK_EQUAL(request.modelManifestDigest, published.manifestDigest);
      BOOST_CHECK_EQUAL(request.artifactDigest, published.artifactDigestByRole.at(plan.role));
      BOOST_CHECK_EQUAL(request.expiresAtMs, plan.inputs.expiresAtMs);
      return NativeKeyGrant{"/issued/grant", digest("issued"), request.providerIdentity,
                             "test-issuer-envelope", request.expiresAtMs};
    });
  NativeGrantClient client("/requester", authority,
    [](const std::string& name, const std::string&) { return name; });
  // No caller repairs the grant view between the real preparation, sealer
  // and acquire boundaries. Crypto/actual network publication remain T005/T016.
  const auto grant = client.acquire(view,
    std::chrono::system_clock::time_point(std::chrono::milliseconds(view.expiresAtMs)));
  BOOST_CHECK_EQUAL(publications, 1U);
  BOOST_CHECK_EQUAL(issues, 1U);
  BOOST_CHECK_EQUAL(grant.expiresAtMs, view.expiresAtMs);
  BOOST_CHECK_EQUAL(grant.provider, view.provider);
}

BOOST_AUTO_TEST_CASE(SealCoreRejectsForeignArtifactsAndInexactCover)
{
  const auto plan = oneRolePlan("t004-binding", digest("ack"));
  const std::vector<std::function<void(NativePlanSealingInputs&)>> mutations = {
    [](auto& x) { x.artifacts.requestId = "foreign"; },
    [](auto& x) { ++x.artifacts.attempt; },
    [](auto& x) { x.artifacts.modelDigest = digest("foreign-model"); },
    [](auto& x) { x.artifacts.graphDigest = digest("foreign-graph"); },
    [](auto& x) { x.artifacts.artifactDigestByRole.clear(); },
    [](auto& x) { x.artifacts.sourceByRole.clear(); },
    [](auto& x) { x.artifacts.sourceByRole.emplace("extra", "/canonical/extra");
                  x.artifacts.artifactDigestByRole.emplace("extra", digest("extra")); },
    [](auto& x) { x.requesterIdentity.clear(); },
    [](auto& x) { x.protectionEpoch.clear(); },
    [](auto& x) { x.expiresAtMs = 1; },
  };
  for (const auto& mutate : mutations) {
    auto changed = plan.inputs;
    mutate(changed);
    BOOST_CHECK_THROW(NativePlanSealer::sealCore(plan.snapshot, plan.proposal, changed),
                      std::invalid_argument);
  }
}

BOOST_AUTO_TEST_CASE(RealArtifactIdentityChangesCoreWithoutChangingRole)
{
  const auto plan = oneRolePlan("t004-artifact", digest("ack"));
  const auto before = NativePlanSealer::sealCore(plan.snapshot, plan.proposal, plan.inputs);
  auto revised = plan.inputs;
  revised.artifacts.artifactDigestByRole.at(plan.role) = digest("different-certified-artifact");
  ndnsf::di::fixture::assemblies(revised);
  const auto after = NativePlanSealer::sealCore(plan.snapshot, plan.proposal, revised);
  BOOST_CHECK_NE(before.coreDigest, after.coreDigest);
  BOOST_CHECK_EQUAL(after.artifactDigestByRole.at(plan.role), digest("different-certified-artifact"));
}

BOOST_AUTO_TEST_CASE(GrantViewRejectsChangedOfferAndProtectionPolicy)
{
  auto plan = oneRolePlan("t004-offer", digest("ack"));
  const auto core = NativePlanSealer::sealCore(plan.snapshot, plan.proposal, plan.inputs);
  const NativeSecurityPolicySnapshot security{digest("policy"), true};
  auto changed = plan.snapshot.offers.front();
  changed.offerDigest = digest("changed-offer");
  BOOST_CHECK_THROW(NativePlanSealer::grantView(core, changed, security), std::invalid_argument);
  BOOST_CHECK_THROW(NativePlanSealer::grantView(core, plan.snapshot.offers.front(),
                    NativeSecurityPolicySnapshot{digest("policy"), false}), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(SealCoreAllowsProviderReuseAcrossRoles)
{
  auto plan = oneRolePlan("t004-ownership", digest("ack"));
  plan.proposal.executionPlan.roles.push_back("/other-role");
  plan.proposal.assignment.providerByRole.emplace("/other-role", "provider-a");
  plan.inputs.artifacts.sourceByRole.emplace("/other-role", "/canonical/other");
  plan.inputs.artifacts.artifactDigestByRole.emplace("/other-role", digest("other-artifact"));
  ndnsf::di::fixture::assemblies(plan.inputs);
  BOOST_CHECK_NO_THROW(NativePlanSealer::sealCore(plan.snapshot, plan.proposal, plan.inputs));
}

BOOST_AUTO_TEST_SUITE_END()
