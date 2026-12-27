// Spec 294 T002: the sealed training replica plan, its full-replica split
// strategy, role preparation, placement, resource charge and Selection wire.
//
// Every case asserts a specific value or a specific rejection. The suite uses
// the pure planning/validation/placement/wire layers; it never runs
// planNativeRequestCooperative.

#include "tests/fixtures/spec294/training-plan-fixture.hpp"
#include "tests/fixtures/spec182/native-model-fixture.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ExecutionLeaseService.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeOfferAdmission.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestPreparation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeV3Placement.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/placement-host-memory.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-checkpoint.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-plan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-replica-strategy.hpp"

#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace {

using namespace ndnsf::di;
using namespace ndnsf::di::training_fixture;

constexpr std::uint64_t PARAMETER_COUNT = 8;
constexpr std::uint64_t SAMPLE_CAPACITY = 64;
constexpr std::uint64_t NOW_MS = 200;
constexpr std::uint64_t DEADLINE_MS = 900;
constexpr char SERVICE[] = "/Inference";
constexpr char REQUEST_ID[] = "/request";
constexpr char REQUESTER[] = "/requester";
constexpr char TEMPLATE_ROLE[] = "/Training/Full";
constexpr char PROVIDER_JIA[] = "/provider-jia";
constexpr char PROVIDER_YI[] = "/provider-yi";

std::string
digestOf(const std::string& value)
{
  return nativePlanningDigest(value);
}

std::string
planDigestOf(const NativeTrainingPlanV1& plan)
{
  return nativePlanningDigest(nativeCanonicalJson(plan.canonicalJson()));
}

std::string
bindingDigestOf(const NativeTrainingRoleBindingV1& binding)
{
  return nativePlanningDigest(binding.canonicalJson());
}

/** Identity digests of one sealed training template. */
struct PlanIdentity
{
  std::string program;
  std::string layout;
  std::string initializer;
  std::string frozenBase;
  std::string source;
  std::string graph;
};

PlanIdentity
planIdentity(const std::string& tag = "spec294-plan")
{
  return {digestOf(tag + "-program"), digestOf(tag + "-layout"), digestOf(tag + "-initializer"),
          digestOf(tag + "-frozen-base"), digestOf(tag + "-source"), digestOf(tag + "-graph")};
}

NativeTrainingPlanV1
buildPlan(const TrainingSpec& spec, const NativeTrainingGeometryV1& geometry,
          const std::vector<std::uint64_t>& sizes, const PlanIdentity& identity = planIdentity())
{
  return buildNativeTrainingPlanV1(spec, geometry, identity.program, identity.layout,
    identity.initializer, identity.frozenBase, identity.source, identity.graph, sizes);
}

NativeTrainingPlanV1
buildSyncDpPlan(std::uint64_t replicas)
{
  return buildPlan(makeSyncDpSpec(replicas, 1, 1),
                   makeTrainingGeometry(PARAMETER_COUNT, SAMPLE_CAPACITY),
                   makeParameterByteSizes(PARAMETER_COUNT));
}

NativeTrainingPlanV1
buildFedAvgPlan(std::uint64_t replicas)
{
  return buildPlan(makeFedAvgSpec(replicas, 2),
                   makeTrainingGeometry(PARAMETER_COUNT, SAMPLE_CAPACITY),
                   makeParameterByteSizes(PARAMETER_COUNT));
}

std::size_t
edgeCount(const NativeTrainingPlanV1& plan, const std::string& kind)
{
  return static_cast<std::size_t>(std::count_if(plan.edges.begin(), plan.edges.end(),
    [&kind] (const auto& edge) { return edge.operationKind == kind; }));
}

std::uint64_t
bucketTotal(const NativeTrainingPlanV1& plan)
{
  std::uint64_t total = 0;
  for (const auto bytes : plan.bucketBytes)
    total += bytes;
  return total;
}

/** One two-node planning graph; `tag` varies the node identity only. */
NativeGraphSnapshot
trainingGraph(const std::string& graphDigest, const std::string& tag)
{
  NativeGraphSnapshot graph;
  graph.graphDigest = graphDigest;
  const std::vector<std::string> nodes{tag + "-node-0", tag + "-node-1"};
  for (std::size_t index = 0; index < nodes.size(); ++index)
    graph.nodes.push_back({nodes[index], "Identity", static_cast<std::uint64_t>(index)});
  graph.topologicalOrder = nodes;
  const NativeTensorContract tensor{tag + "-tensor", "float32", {std::int64_t{1}},
                                    std::uint64_t{1024}};
  graph.edges.push_back({tag + "-tensor", nodes[0], {nodes[1]}, tensor});
  graph.legalCutEdges = {tag + "-tensor"};
  return graph;
}

NativeModelDescriptor
trainingModel(const std::string& graphDigest)
{
  return fixture::completeModel({"TrainingFixture", digestOf("spec294-model-content"),
    digestOf("spec294-model-semantics"), graphDigest, "onnx", "float32",
    "spec294-training-adapter", "1"});
}

NativeRoleResourceRequirement
trainingRequirement()
{
  NativeRoleResourceRequirement requirement;
  requirement.backends = {"onnxruntime-cpu"};
  requirement.weightBytes = 1ULL << 20;
  requirement.workspaceBytes = 1ULL << 20;
  requirement.kvBytes = 0;
  requirement.activationBytes = 1ULL << 20;
  requirement.transientBytes = 1ULL << 20;
  requirement.safetyMargin = 1.1;
  return requirement;
}

/** The prepared FULL single-role source candidate the training strategy reuses. */
NativeSplitCandidate
fullSourceTemplate(const NativeModelDescriptor& model, const NativeGraphSnapshot& graph)
{
  NativeSplitCandidate candidate;
  candidate.source = "PRE_SPLIT";
  candidate.splitter = {"native-source-partition", "1", digestOf("spec294-source-partition")};
  candidate.model = model;
  candidate.graphDigest = graph.graphDigest;
  candidate.executionPlan.version = 1;
  candidate.executionPlan.modelName = model.modelName;
  candidate.executionPlan.modelFamily = "onnx-source";
  candidate.executionPlan.modelFormat = model.modelFormat;
  candidate.executionPlan.plannerKind = "native-source-full";
  candidate.executionPlan.executionPolicy = "DATA_DRIVEN_V2";
  candidate.executionPlan.roles = {TEMPLATE_ROLE};
  for (const auto& node : graph.nodes)
    candidate.nodeRoles[node.id] = TEMPLATE_ROLE;
  candidate.inputIngressRole = TEMPLATE_ROLE;
  candidate.resultEgressRole = TEMPLATE_ROLE;
  candidate.postprocessingJson = "{}";
  candidate.fragmentsByRole[TEMPLATE_ROLE] = digestOf("spec294-template-fragment");
  candidate.artifactsByRole[TEMPLATE_ROLE] = {digestOf("spec294-template-artifact")};
  candidate.requirementsByRole[TEMPLATE_ROLE] = trainingRequirement();
  candidate.candidateDigest = candidate.computedDigest();
  return candidate;
}

/** Planning model, graph, inspection and the reused FULL source template. */
struct TrainingWorld
{
  NativeModelDescriptor model;
  NativeGraphSnapshot graph;
  NativeInspectedModel inspected;
  NativeSplitCandidate fullTemplate;
  NativeCandidateBudget budget;
  ExtensionControl control;
};

TrainingWorld
makeWorld(const std::string& tag = "spec294")
{
  TrainingWorld world;
  world.graph = trainingGraph(digestOf(tag + "-planning-graph"), tag);
  world.model = trainingModel(world.graph.graphDigest);
  world.inspected.descriptor = world.model;
  world.inspected.graph = world.graph;
  world.inspected.canonicalSourceName = "/spec294/training/source";
  world.inspected.canonicalSourceDigest = digestOf(tag + "-canonical-source");
  world.inspected.modelManifestDigest = digestOf(tag + "-model-manifest");
  world.inspected.canonicalGraphDigest = digestOf(tag + "-canonical-graph");
  world.fullTemplate = fullSourceTemplate(world.model, world.graph);
  world.budget = NativeCandidateBudget{4, 1000, 1};
  return world;
}

NativeTrainingRequestBinding
makeBinding(const TrainingSpec& spec, const NativeTrainingGeometryV1& geometry,
            const std::vector<std::uint64_t>& sizes)
{
  return makeTrainingBinding(REQUESTER, spec, geometry, sizes);
}

NativeTrainingRequestBinding
makeSyncDpBinding(std::uint64_t replicas)
{
  return makeBinding(makeSyncDpSpec(replicas, 1, 1),
                     makeTrainingGeometry(PARAMETER_COUNT, SAMPLE_CAPACITY),
                     makeParameterByteSizes(PARAMETER_COUNT));
}

std::vector<NativeSplitCandidate>
enumerateTraining(const TrainingWorld& world, const NativeTrainingRequestBinding& binding,
                  const NativeSplitCandidate& fullTemplate)
{
  TrainingReplicaStrategy strategy(binding, fullTemplate);
  return strategy.enumerate(world.model, world.graph, world.budget, world.control);
}

/** Role port equivalent to the training branch of the canonical role preparer:
 * every replica is a full rank-zero copy of the planning graph. */
std::vector<NativeSelectionRoleV3>
buildTrainingRoles(const NativeInspectedModel& model, const NativeSplitCandidate& candidate)
{
  std::vector<NativeSelectionRoleV3> roles;
  const auto& training = *candidate.executionPlan.training;
  const auto names = training.roles();
  const auto nodeCount = static_cast<std::uint64_t>(model.graph.nodes.size());
  for (std::size_t index = 0; index < names.size(); ++index) {
    const auto& name = names[index];
    const auto& requirement = candidate.requirementsByRole.at(name);
    const auto peak = *requirement.estimatedPeakGpuMemoryBytes();
    NativeSelectionRoleV3 role;
    role.role = name;
    role.selectedRole = name;
    role.rank = 0;
    role.roleKind = "COMPONENT_SET";
    role.layerBegin = 0;
    role.layerEnd = 0;
    role.backend = requirement.backends.front();
    role.requiredDeviceMemoryMb = peak / 1048576 + (peak % 1048576 != 0);
    role.artifactDigest = candidate.artifactsByRole.at(name).front();
    role.recipeDigest = digestOf("spec294-role-recipe-" + name);
    role.adapterId = model.descriptor.adapterId;
    role.adapterVersion = model.descriptor.adapterVersion;
    role.modelManifestDigest = model.modelManifestDigest;
    role.artifactProfileDigest = digestOf("spec294-artifact-profile");
    role.graphDigest = model.canonicalGraphDigest;
    role.canonicalInitializerDigest = digestOf("spec294-initializer");
    role.adapterDescriptorDigest = model.descriptor.adapter.descriptorDigest();
    role.assemblerDescriptorDigest = digestOf("spec294-assembler");
    role.backendAbi = "spec294-training-abi-v1";
    role.protectionEpoch = "spec294-training-epoch";
    role.precision = model.descriptor.precision;
    role.quantization = "none";
    role.layout = "row-major";
    role.padding = "none";
    role.maxSourceBytes = 1ULL << 20;
    role.maxAssembledBytes = 1ULL << 20;
    role.maxNodes = nodeCount;
    for (std::uint64_t node = 0; node < nodeCount; ++node)
      role.nodeIndices.push_back(node);
    role.expectedInputs = {{"X", "float32", {std::int64_t{1}}}};
    role.expectedOutputs = {{"Y", "float32", {std::int64_t{1}}}};
    role.trainingBinding = nativeTrainingRoleBindingFor(training, index);
    roles.push_back(std::move(role));
  }
  return roles;
}

using RoleMutator = std::function<void(std::vector<NativeSelectionRoleV3>&)>;

std::vector<NativeSelectionRoleV3>
prepareTrainingRoles(const NativeInspectedModel& inspected, const NativeSplitCandidate& candidate,
                     const RoleMutator& mutate = {})
{
  NativeRequestPreparation preparation(std::make_shared<NativeAdapterRegistry>(), {}, {},
    [&mutate] (const NativeInspectedModel& model, const NativeSplitCandidate& split,
               const NativeRequestControl&) {
      auto roles = buildTrainingRoles(model, split);
      if (mutate)
        mutate(roles);
      return roles;
    });
  NativeRequestControl control;
  control.requestId = REQUEST_ID;
  control.attempt = 1;
  control.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
  return preparation.prepareRoles(inspected, candidate, control);
}

/** One prepared replica set with its sealed candidate and placement context. */
struct PlacementWorld
{
  TrainingWorld world;
  NativeTrainingRequestBinding binding;
  NativeSplitCandidate candidate;
  std::vector<NativeSelectionRoleV3> roles;
  NativeOfferBindingContext context;
};

PlacementWorld
makePlacementWorld(std::uint64_t replicas)
{
  PlacementWorld result;
  result.world = makeWorld();
  result.binding = makeSyncDpBinding(replicas);
  result.candidate = enumerateTraining(result.world, result.binding,
                                       result.world.fullTemplate).front();
  result.roles = prepareTrainingRoles(result.world.inspected, result.candidate);
  auto& context = result.context;
  context.requestId = REQUEST_ID;
  context.attempt = 1;
  context.serviceName = SERVICE;
  context.modelDigest = result.world.model.contentDigest;
  context.graphDigest = result.world.graph.graphDigest;
  context.deadlineMs = DEADLINE_MS;
  context.requesterIdentity = result.binding.requesterIdentity;
  context.trainingDiscovery = nativeTrainingDiscoveryFor(result.binding);
  context.trainingPlan = result.candidate.executionPlan.training;
  context.requiredExecutionCapabilities = nativePlanRequiredCapabilities(result.candidate);
  context.distinctProviderPairs = nativeDistinctProviderPairs(result.candidate);
  return result;
}

NativeTrainingOfferBlockV1
trainingBlock(const NativeTrainingRequestBinding& binding,
              const std::vector<std::uint64_t>& roleIndexes,
              std::vector<std::string> receivers)
{
  const auto identities = nativeTrainingRoleShardIdentities(binding.spec);
  NativeTrainingOfferBlockV1 block;
  block.requesterIdentity = binding.requesterIdentity;
  block.programDigest = binding.programDigest;
  block.trainingSourceDigest = binding.trainingSourceDigest;
  block.trainingGraphDigest = binding.trainingGraphDigest;
  for (const auto index : roleIndexes) {
    const auto found = identities.find(index);
    BOOST_REQUIRE(found != identities.end());
    for (const auto& shard : found->second)
      block.shards.push_back(shard);
  }
  std::sort(block.shards.begin(), block.shards.end());
  block.shards.erase(std::unique(block.shards.begin(), block.shards.end()), block.shards.end());
  std::sort(receivers.begin(), receivers.end());
  block.updateReceivers = std::move(receivers);
  block.validate();
  return block;
}

NativeAdmittedOfferV3
admitTrainingOffer(const TrainingAdmission& admission, const std::string& provider,
                   const NativeOfferBindingContext& context,
                   const NativeTrainingOfferBlockV1& block,
                   const std::vector<std::string>& acceptedRoles)
{
  TrainingOfferOptions options;
  options.provider = provider;
  options.service = SERVICE;
  options.requestId = REQUEST_ID;
  options.attempt = 1;
  options.modelDigest = context.modelDigest;
  options.graphDigest = context.graphDigest;
  options.backends = {"onnxruntime-cpu"};
  options.acceptedRoles = acceptedRoles;
  options.training = block;
  const auto wire = makeTrainingOfferWire(trainingOfferKey(), options);
  return admission.make(SERVICE).verify(makeTrainingAck(wire), context, NOW_MS);
}

TrainingAdmission
trainingAdmissionFor(const std::vector<std::string>& providers)
{
  return makeTrainingAdmission(trainingOfferKey(), providers, SERVICE);
}

NativeRolePlacementProposalV3
placeTraining(const NativeOfferBindingContext& context,
              const std::vector<NativeSelectionRoleV3>& roles,
              const std::vector<NativeAdmittedOfferV3>& offers)
{
  ExtensionControl control;
  return NativePreSplitFirstPlacement().proposeRoles(context, digestOf("spec294-ack-closed"),
                                                    roles, offers, NOW_MS, control);
}

NativeJson
capacitySnapshotRow(const NativeObservedProviderOfferV3& offer, std::uint64_t hostBytes,
                    std::uint64_t stagingBytes)
{
  return NativeJson{
    {"provider", offer.provider},
    // The snapshot row is bound like a parsed V4 offer: its timestamps must be
    // unsigned integers, exactly as the wire decoder produces them.
    {"captured_at_ms", std::uint64_t{100}}, {"expires_at_ms", std::uint64_t{900}},
    {"signer_identity", offer.provider},
    {"signer_key_locator", offer.provider + "/KEY/fixture/issuer/v=1"},
    {"ack_wire_digest", digestOf("spec294-ack-wire-" + offer.provider)},
    {"offer_digest", offer.offerDigest},
    {"boot_epoch", offer.bootEpoch},
    {"values", NativeJson{{"resources", NativeJson{
      {"host_available_memory_bytes", hostBytes},
      {"host_total_memory_bytes", hostBytes * 2},
      {"staging_available_bytes", stagingBytes}}}}}};
}

/** Bind one signed V4 observation row per admitted offer to the context. */
void
attachCapacitySnapshot(NativeOfferBindingContext& context,
                       const std::vector<NativeAdmittedOfferV3>& offers,
                       std::uint64_t hostBytes, std::uint64_t stagingBytes)
{
  auto rows = NativeJson::array();
  auto roster = NativeJson::array();
  for (const auto& admitted : offers) {
    rows.push_back(capacitySnapshotRow(admitted.observation(), hostBytes, stagingBytes));
    roster.push_back(admitted.observation().provider);
  }
  NativeJson snapshot{{"expires_at_ms", std::uint64_t{900}}, {"provider_offers", std::move(rows)},
                      {"provider_roster", std::move(roster)}};
  context.placementObservationSnapshot = snapshot;
  context.placementObservationSnapshotDigest = digestOf(nativeCanonicalJson(snapshot));
}

/** Minimal V3 Selection root carrying only a sealed training template. */
std::string
selectionWireWithTemplate(const NativeJson& trainingTemplate, bool withStepTemplate)
{
  NativeJson root{
    {"schema", "ndnsf-di-selection-v3"}, {"schema_version", 3},
    {"provider", PROVIDER_JIA}, {"request_id", REQUEST_ID}, {"attempt", 1},
    {"deadline_ms", DEADLINE_MS},
    {"plan_core_digest", digestOf("spec294-core")}, {"plan_digest", digestOf("spec294-plan")},
    {"ack_closed_digest", digestOf("spec294-ack")}, {"offer_digest", digestOf("spec294-offer")},
    {"security_policy_snapshot_digest", digestOf("spec294-policy")},
    {"training_template", trainingTemplate}};
  if (withStepTemplate) {
    root["step_template_v2"] = NativeJson{{"step_plan_version", NATIVE_STEP_PLAN_VERSION_V2},
      {"tensor_degree", 1}, {"stage_layout", NativeJson::array()},
      {"steps", NativeJson::array()}};
  }
  return nativeCanonicalJson(root);
}

} // namespace

BOOST_AUTO_TEST_SUITE(DiTrainingPlan)

BOOST_AUTO_TEST_CASE(PlanEdgesCoverEveryReplicaMode)
{
  {
    const auto plan = buildSyncDpPlan(1);
    BOOST_CHECK_EQUAL(plan.roles().size(), 1U);
    BOOST_CHECK_EQUAL(plan.roles().front(), "trainer-0");
    BOOST_CHECK_EQUAL(plan.coordinatorRole(), "trainer-0");
    BOOST_CHECK(plan.edges.empty());
    BOOST_CHECK_EQUAL(plan.totalSteps(), 1U);
  }
  for (const std::uint64_t replicas : {std::uint64_t{2}, std::uint64_t{4}}) {
    const auto plan = buildSyncDpPlan(replicas);
    BOOST_CHECK_EQUAL(plan.roles().size(), static_cast<std::size_t>(replicas));
    // The coordinator's own READY/APPLIED are local, so only members publish them.
    BOOST_CHECK_EQUAL(plan.edges.size(), static_cast<std::size_t>(4 * replicas));
    BOOST_CHECK_EQUAL(edgeCount(plan, "START"), 1U);
    BOOST_CHECK_EQUAL(edgeCount(plan, "GRADIENT"), static_cast<std::size_t>(replicas));
    BOOST_CHECK_EQUAL(edgeCount(plan, "READY"), static_cast<std::size_t>(replicas - 1));
    BOOST_CHECK_EQUAL(edgeCount(plan, "DECISION"), 1U);
    BOOST_CHECK_EQUAL(edgeCount(plan, "APPLIED"), static_cast<std::size_t>(replicas - 1));
    BOOST_CHECK_EQUAL(edgeCount(plan, "ADVANCE"), 1U);
    BOOST_CHECK_EQUAL(edgeCount(plan, "COMPLETE"), static_cast<std::size_t>(replicas - 1));
    BOOST_CHECK_EQUAL(edgeCount(plan, "DELTA"), 0U);
    BOOST_CHECK_EQUAL(edgeCount(plan, "CANDIDATE"), 0U);
    for (const auto& edge : plan.edges) {
      BOOST_CHECK_EQUAL(edge.writers.size(), 1U);
      BOOST_CHECK_EQUAL(edge.protection, "ecdsa-manifest");
      BOOST_CHECK(!edge.readers.empty());
    }
    // The coordinator writes every broadcast class and reads every member object.
    const auto& start = plan.edges.front();
    BOOST_CHECK_EQUAL(start.operationKind, "START");
    BOOST_CHECK_EQUAL(start.writers.front(), "trainer-0");
    BOOST_CHECK_EQUAL(start.readers.size(), static_cast<std::size_t>(replicas - 1));
    BOOST_CHECK_EQUAL(plan.specDigest, plan.spec.digest());
    BOOST_CHECK_EQUAL(plan.roles().back(), "trainer-" + std::to_string(replicas - 1));
  }
  for (const std::uint64_t replicas : {std::uint64_t{2}, std::uint64_t{4}}) {
    const auto plan = buildFedAvgPlan(replicas);
    BOOST_CHECK_EQUAL(plan.edges.size(), static_cast<std::size_t>(4 * replicas));
    BOOST_CHECK_EQUAL(edgeCount(plan, "START"), 1U);
    BOOST_CHECK_EQUAL(edgeCount(plan, "DELTA"), static_cast<std::size_t>(replicas - 1));
    BOOST_CHECK_EQUAL(edgeCount(plan, "CANDIDATE"), 1U);
    BOOST_CHECK_EQUAL(edgeCount(plan, "READY"), static_cast<std::size_t>(replicas - 1));
    BOOST_CHECK_EQUAL(edgeCount(plan, "DECISION"), 1U);
    BOOST_CHECK_EQUAL(edgeCount(plan, "APPLIED"), static_cast<std::size_t>(replicas - 1));
    BOOST_CHECK_EQUAL(edgeCount(plan, "ADVANCE"), 1U);
    BOOST_CHECK_EQUAL(edgeCount(plan, "COMPLETE"), static_cast<std::size_t>(replicas - 1));
    BOOST_CHECK_EQUAL(edgeCount(plan, "GRADIENT"), 0U);
    BOOST_CHECK_EQUAL(plan.totalSteps(), 2U);
  }
}

BOOST_AUTO_TEST_CASE(HierarchicalPlanSealsTwoPairsAndPreservesTheDefaultDigest)
{
  const auto flat = buildSyncDpPlan(4);
  BOOST_CHECK(!flat.spec.hierarchical);
  BOOST_CHECK(!nativeParseJson(flat.spec.canonicalJson()).contains("hierarchical"));
  // SHA-256 of the four-role, one-step canonical fixture before C11.
  BOOST_CHECK_EQUAL(flat.specDigest,
    "sha256:95e563261e782943bf348e912472771f0873f47441cfc802941796e0a88e1d54");
  auto spec = flat.spec;
  spec.hierarchical = true;
  const auto plan = buildPlan(spec, flat.geometry, makeParameterByteSizes(PARAMETER_COUNT));
  BOOST_CHECK_NE(plan.specDigest, flat.specDigest);
  const auto decoded = nativeTrainingPlanFromJson(nativeTrainingPlanJson(plan));
  BOOST_CHECK(decoded.spec.hierarchical);
  BOOST_CHECK_EQUAL(planDigestOf(decoded), planDigestOf(plan));
  BOOST_CHECK_EQUAL(plan.edges.size(), flat.edges.size() + 2);

  std::map<std::string, std::string> expected{
    {"GRADIENT_UP/trainer-1", "trainer-0"}, {"GRADIENT_UP/trainer-3", "trainer-2"},
    {"GRADIENT_GROUP/trainer-0", "trainer-2"}, {"GRADIENT_GROUP/trainer-2", "trainer-0"},
    {"GRADIENT_DOWN/trainer-0", "trainer-1"}, {"GRADIENT_DOWN/trainer-2", "trainer-3"}};
  for (const auto& edge : plan.edges) {
    if (edge.operationKind.find("GRADIENT") != 0)
      continue;
    BOOST_REQUIRE_EQUAL(edge.writers.size(), 1U);
    BOOST_REQUIRE_EQUAL(edge.readers.size(), 1U);
    const auto key = edge.operationKind + "/" + edge.writers.front();
    BOOST_REQUIRE_EQUAL(expected.count(key), 1U);
    BOOST_CHECK_EQUAL(edge.readers.front(), expected.at(key));
    expected.erase(key);
  }
  BOOST_CHECK(expected.empty());
  auto wrong = plan;
  for (auto& edge : wrong.edges) {
    if (edge.operationKind == "GRADIENT_UP" && edge.writers.front() == "trainer-1")
      edge.readers = {"trainer-2"};
  }
  BOOST_CHECK_THROW(wrong.validate(), std::invalid_argument);
  wrong.edges = flat.edges;
  BOOST_CHECK_THROW(wrong.validate(), std::invalid_argument);

  for (auto invalid : {makeSyncDpSpec(2, 1, 1), makeFedAvgSpec(2, 1), makeFedAvgSpec(5, 1)}) {
    invalid.hierarchical = true;
    BOOST_CHECK_THROW(invalid.validate(), std::invalid_argument);
  }
  auto nonCanonical = nativeParseJson(spec.canonicalJson());
  nonCanonical["hierarchical"] = false;
  BOOST_CHECK_THROW(TrainingSpec::fromCanonicalJson(nativeCanonicalJson(nonCanonical)),
                    std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(HierarchicalFedAvgSealsOnlyOneRemoteGroupAndRetainsTheBroadcast)
{
  const auto flat = buildFedAvgPlan(4);
  auto spec = flat.spec;
  spec.hierarchical = true;
  const auto plan = buildPlan(spec, flat.geometry, makeParameterByteSizes(PARAMETER_COUNT));
  const auto decoded = nativeTrainingPlanFromJson(nativeTrainingPlanJson(plan));
  BOOST_CHECK_EQUAL(planDigestOf(decoded), planDigestOf(plan));
  BOOST_CHECK_NE(plan.specDigest, flat.specDigest);
  BOOST_CHECK_NE(TrainingCheckpointContract::fromPlan(plan).digest(),
                 TrainingCheckpointContract::fromPlan(flat).digest());
  BOOST_REQUIRE_EQUAL(plan.edges.size(), flat.edges.size());
  std::map<std::string, std::string> expected{
    {"DELTA/trainer-1", "trainer-0"}, {"DELTA/trainer-3", "trainer-2"},
    {"DELTA_GROUP/trainer-2", "trainer-0"}};
  for (std::size_t i = 0; i < plan.edges.size(); ++i) {
    const auto& edge = plan.edges[i];
    const auto& original = flat.edges[i];
    if (original.operationKind != "DELTA") {
      BOOST_CHECK_EQUAL(edge.operationKind, original.operationKind);
      BOOST_CHECK(edge.writers == original.writers);
      BOOST_CHECK(edge.readers == original.readers);
      continue;
    }
    const auto key = edge.operationKind + "/" + edge.writers.front();
    BOOST_REQUIRE_EQUAL(expected.count(key), 1U);
    BOOST_REQUIRE_EQUAL(edge.readers.size(), 1U);
    BOOST_CHECK_EQUAL(edge.readers.front(), expected.at(key));
    expected.erase(key);
  }
  BOOST_CHECK(expected.empty());
  for (const auto& kind : {"DELTA", "DELTA_GROUP", "CANDIDATE"}) {
    auto wrong = plan;
    auto position = std::find_if(wrong.edges.begin(), wrong.edges.end(), [&](const auto& edge) {
      return edge.operationKind == kind && edge.writers.front() != "trainer-1";
    });
    BOOST_REQUIRE(position != wrong.edges.end());
    position->readers = {position->operationKind == "DELTA" ? "trainer-0" : "trainer-1"};
    BOOST_CHECK_THROW(wrong.validate(), std::invalid_argument);
    wrong.edges.erase(position);
    BOOST_CHECK_THROW(wrong.validate(), std::invalid_argument);
  }
  auto mixed = flat;
  mixed.edges = plan.edges;
  BOOST_CHECK_THROW(mixed.validate(), std::invalid_argument);
  mixed = plan;
  mixed.edges = flat.edges;
  BOOST_CHECK_THROW(mixed.validate(), std::invalid_argument);
}

void
checkHierarchicalDiscovery(NativeTrainingRequestBinding binding,
                           const std::vector<std::vector<std::uint64_t>>& readers)
{
  const auto flat = nativeTrainingDiscoveryFor(binding);
  BOOST_CHECK(!nativeParseJson(flat.canonicalJson()).contains("hierarchical"));
  binding.spec.hierarchical = true;
  const auto plan = buildPlan(binding.spec, binding.geometry, binding.parameterByteSizes);
  const auto discovery = NativeTrainingDiscoveryV1::fromCanonicalJson(
    nativeTrainingDiscoveryFor(binding).canonicalJson());
  BOOST_CHECK(discovery.hierarchical);
  BOOST_CHECK_EQUAL(discovery.specDigest, plan.specDigest);
  BOOST_CHECK_GT(discovery.trainingHostBytes, flat.trainingHostBytes);
  BOOST_CHECK_EQUAL(discovery.trainingStagingBytes,
                    flat.trainingStagingBytes + binding.geometry.parameterCount * 4);
  for (std::size_t index = 0; index < readers.size(); ++index) {
    BOOST_CHECK(nativeTrainingReaderRoleIndexes(discovery, index) == readers[index]);
    auto role = NativeTrainingRoleBindingV1::fromCanonicalJson(
      nativeTrainingRoleBindingFor(plan, index).canonicalJson());
    BOOST_CHECK(role.hierarchical);
    BOOST_CHECK_EQUAL(role.trainingHostBytes, discovery.trainingHostBytes);
    BOOST_CHECK_EQUAL(role.trainingStagingBytes, discovery.trainingStagingBytes);
    auto shortCharge = role;
    shortCharge.trainingStagingBytes = flat.trainingStagingBytes;
    BOOST_CHECK_THROW(shortCharge.validate(), std::invalid_argument);
    role.hierarchical = false;
    BOOST_CHECK_THROW(validateNativeTrainingRoleBinding(plan, role, plan.roles().at(index)),
                      std::invalid_argument);
  }
}

BOOST_AUTO_TEST_CASE(HierarchicalDiscoveryAndBindingsAgreeOnReadersAndResourceCharges)
{
  // Includes the control objects from and to the single coordinator.
  checkHierarchicalDiscovery(makeSyncDpBinding(4), {{1, 2, 3}, {0}, {0, 3}, {0, 2}});
  const auto fed = makeBinding(makeFedAvgSpec(4, 2),
                               makeTrainingGeometry(PARAMETER_COUNT, SAMPLE_CAPACITY),
                               makeParameterByteSizes(PARAMETER_COUNT));
  checkHierarchicalDiscovery(fed, {{1, 2, 3}, {0}, {0}, {0, 2}});
}

BOOST_AUTO_TEST_CASE(BinaryOptimizerDigestIsSealedOnlyForHierarchicalAdamW)
{
  auto binding = makeSyncDpBinding(4);
  auto& spec = binding.spec;
  spec.hierarchical = true;
  spec.optimizer.kind = TrainingOptimizerKind::AdamW;
  const auto original = buildPlan(spec, binding.geometry, binding.parameterByteSizes);
  BOOST_CHECK(!nativeParseJson(spec.canonicalJson()).contains("binary_optimizer_digest"));

  spec.binaryOptimizerDigest = true;
  auto wire = nativeParseJson(spec.canonicalJson());
  BOOST_CHECK(wire.at("binary_optimizer_digest") == true);
  wire.erase("binary_optimizer_digest");
  BOOST_CHECK_EQUAL(nativeCanonicalJson(wire), original.spec.canonicalJson());
  const auto request = NativeTrainingRequestBinding::fromCanonicalJson(binding.canonicalJson());
  BOOST_CHECK(request.spec.binaryOptimizerDigest);
  const auto plan = buildPlan(request.spec, request.geometry, request.parameterByteSizes);
  const auto decoded = nativeTrainingPlanFromJson(nativeTrainingPlanJson(plan));
  BOOST_CHECK(decoded.spec.binaryOptimizerDigest);
  BOOST_CHECK_NE(decoded.specDigest, original.specDigest);
  BOOST_CHECK_EQUAL(nativeTrainingDiscoveryFor(request).specDigest, decoded.specDigest);
  BOOST_CHECK_NE(planDigestOf(decoded), planDigestOf(original));
  BOOST_CHECK_THROW(validateNativeTrainingRoleBinding(decoded,
    nativeTrainingRoleBindingFor(original, 0), decoded.roles().front()), std::invalid_argument);
  BOOST_CHECK_EQUAL(TrainingCheckpointContract::fromPlan(original).digest(),
                    TrainingCheckpointContract::fromPlan(decoded).digest());

  for (const auto& invalid : {NativeJson(false), NativeJson(1), NativeJson("true")}) {
    wire["binary_optimizer_digest"] = invalid;
    BOOST_CHECK_THROW(TrainingSpec::fromCanonicalJson(nativeCanonicalJson(wire)),
                      std::invalid_argument);
  }
  spec.hierarchical = false;
  BOOST_CHECK_THROW(spec.validate(), std::invalid_argument);
  spec.hierarchical = true;
  spec.optimizer.kind = TrainingOptimizerKind::Sgd;
  BOOST_CHECK_THROW(spec.validate(), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(PlanBucketTableCoversParameterBytes)
{
  const auto plan = buildSyncDpPlan(2);
  BOOST_REQUIRE(!plan.bucketBytes.empty());
  BOOST_CHECK_EQUAL(bucketTotal(plan), PARAMETER_COUNT * 4);
  for (const auto bytes : plan.bucketBytes) {
    BOOST_CHECK(bytes > 0);
    BOOST_CHECK(bytes <= 65536);
  }
  // Eight FP32 parameters of four bytes each share one bounded bucket.
  BOOST_CHECK_EQUAL(plan.bucketBytes.size(), 1U);
  BOOST_CHECK_EQUAL(plan.bucketBytes.front(), PARAMETER_COUNT * 4);

  // A table whose bytes disagree with the geometry cannot be sealed.
  auto sizes = makeParameterByteSizes(PARAMETER_COUNT);
  sizes.back() = 8;
  BOOST_CHECK_THROW(buildPlan(makeSyncDpSpec(2, 1, 1),
    makeTrainingGeometry(PARAMETER_COUNT, SAMPLE_CAPACITY), sizes), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(PlanJsonRoundTripsAndRejectsTamperedTemplate)
{
  const auto plan = buildSyncDpPlan(4);
  const auto value = nativeTrainingPlanJson(plan);
  const auto decoded = nativeTrainingPlanFromJson(value);
  BOOST_CHECK_EQUAL(nativeCanonicalJson(decoded.canonicalJson()),
                    nativeCanonicalJson(plan.canonicalJson()));
  BOOST_CHECK_EQUAL(planDigestOf(decoded), planDigestOf(plan));
  BOOST_CHECK_EQUAL(decoded.edges.size(), plan.edges.size());
  BOOST_CHECK(decoded.bucketBytes == plan.bucketBytes);

  // A tampered reader endpoint cannot be decoded back into a sealed template.
  auto tampered = value;
  tampered["edges"][0]["readers"][0] = "trainer-0";
  BOOST_CHECK_THROW(nativeTrainingPlanFromJson(tampered), std::invalid_argument);

  // A spec digest that no longer covers its computation table is rejected.
  auto forged = value;
  forged["spec_digest"] = digestOf("spec294-forged-spec");
  BOOST_CHECK_EXCEPTION(nativeTrainingPlanFromJson(forged), std::invalid_argument,
    [] (const std::invalid_argument& error) {
      return std::string(error.what()) ==
        "training plan spec digest differs from its computation table";
    });

  // An unknown template field breaks the exact field cover.
  auto extended = value;
  extended["extra"] = 1;
  BOOST_CHECK_EXCEPTION(nativeTrainingPlanFromJson(extended), std::invalid_argument,
    [] (const std::invalid_argument& error) {
      return std::string(error.what()) == "training plan template field cover is invalid";
    });
}

BOOST_AUTO_TEST_CASE(RoleBindingsRecheckTheCompletePlanOnEachPass)
{
  auto plan = buildSyncDpPlan(2);
  const auto original = nativeTrainingRoleBindingFor(plan, 1);
  auto legacy = plan.canonicalJson();
  legacy["spec"] = nativeParseJson(plan.spec.canonicalJson());
  BOOST_CHECK_EQUAL(original.planDigest, nativePlanningDigest(nativeCanonicalJson(legacy)));
  BOOST_CHECK_THROW(validateNativeTrainingRoleBinding(plan, original, "trainer-0"),
                    std::invalid_argument);

  // A valid new plan with the same role positions must invalidate all old bindings.
  plan.spec.optimizer.learningRate *= 0.5;
  BOOST_CHECK_THROW(nativeTrainingRoleBindingFor(plan, 1), std::invalid_argument);
  plan.specDigest = plan.spec.digest();
  BOOST_CHECK_THROW(validateNativeTrainingRoleBinding(plan, original, "trainer-1"),
                    std::invalid_argument);
  const auto updated = nativeTrainingRoleBindingFor(plan, 1);
  BOOST_CHECK_NE(original.planDigest, updated.planDigest);
  BOOST_CHECK_NO_THROW(validateNativeTrainingRoleBinding(plan, updated, "trainer-1"));

  // The step and its own role agree. The other role uses this id for different bytes.
  auto& shard = plan.spec.roles[1].shard;
  shard.id = plan.spec.roles[0].shard.id;
  shard.digest = digestOf("conflicting-shard");
  for (auto& step : plan.spec.steps) {
    step.ranges[1].range.id = shard.id;
    step.ranges[1].range.digest = shard.digest;
  }
  plan.specDigest = plan.spec.digest();
  BOOST_REQUIRE_NO_THROW(plan.validate());
  for (const auto index : {0U, 1U}) {
    BOOST_CHECK_EXCEPTION(nativeTrainingRoleBindingFor(plan, index), std::invalid_argument,
      [] (const auto& e) {
        return std::string(e.what()) == "training shard id carries inconsistent version or digest";
      });
  }
}

BOOST_AUTO_TEST_CASE(TrainingDependenciesFollowSealedEdgeOrder)
{
  const auto plan = buildSyncDpPlan(2);
  const auto dependencies = nativeTrainingDependenciesFor(plan);
  BOOST_REQUIRE_EQUAL(dependencies.size(), plan.edges.size());
  for (std::size_t index = 0; index < plan.edges.size(); ++index) {
    const auto& edge = plan.edges[index];
    const auto& dependency = dependencies[index];
    BOOST_CHECK_EQUAL(dependency.operationKind, edge.operationKind);
    BOOST_CHECK(dependency.producers == edge.writers);
    BOOST_CHECK(dependency.consumers == edge.readers);
    BOOST_CHECK_EQUAL(dependency.keyScope,
                      "training/" + edge.operationKind + "/" + edge.writers.front());
    BOOST_CHECK_EQUAL(dependency.topicPrefix, "/tensor");
    BOOST_CHECK_EQUAL(dependency.objectNameTemplate, "NDNSF-DI/training/" + edge.operationKind);
    BOOST_REQUIRE_EQUAL(dependency.tensors.size(), 1U);
    BOOST_CHECK_EQUAL(dependency.tensors.front(), "training/" + edge.operationKind);
    BOOST_CHECK(dependency.useNdnsfDataV1);
    BOOST_CHECK(dependency.dependencyId.empty());
    BOOST_CHECK(dependency.producerStepId.empty());
    BOOST_CHECK(dependency.producerSlotId.empty());
    BOOST_CHECK(dependency.consumerStepId.empty());
    BOOST_CHECK(dependency.consumerSlotId.empty());
    BOOST_CHECK(dependency.redistributions.empty());
    BOOST_CHECK_EQUAL(dependency.expectedSegments, 0U);
    BOOST_CHECK_EQUAL(dependency.expectedBytes, 0U);
    BOOST_CHECK_EQUAL(dependency.collectiveOperationIndex, 0U);
    BOOST_CHECK(dependency.collectiveProducerRank.empty());
    BOOST_CHECK(dependency.collectiveSourceLayoutDigest.empty());
    BOOST_CHECK(dependency.collectiveTargetLayoutDigest.empty());
    BOOST_CHECK(dependency.collectiveTensorDigest.empty());
  }
  // Every (kind, writer) scope is unique inside one sealed plan.
  std::set<std::string> scopes;
  for (const auto& dependency : dependencies)
    BOOST_CHECK(scopes.insert(dependency.keyScope).second);

  // Reordering the sealed edges reorders the projected dependencies and changes
  // the sealed plan identity.
  auto reordered = plan;
  std::swap(reordered.edges[0], reordered.edges[1]);
  reordered.validate();
  const auto reorderedDependencies = nativeTrainingDependenciesFor(reordered);
  BOOST_CHECK_EQUAL(reorderedDependencies.front().operationKind, reordered.edges.front().operationKind);
  BOOST_CHECK(reorderedDependencies.front().operationKind != dependencies.front().operationKind);
  BOOST_CHECK(planDigestOf(reordered) != planDigestOf(plan));
}

BOOST_AUTO_TEST_CASE(PlanRejectsResultBoundBelowEncodedResult)
{
  const auto geometry = makeTrainingGeometry(PARAMETER_COUNT, SAMPLE_CAPACITY);
  const auto lowerBound = nativeTrainingResultBytes(geometry);
  BOOST_CHECK_EQUAL(lowerBound, PARAMETER_COUNT * 4 + 4096);

  auto spec = makeSyncDpSpec(2, 1, 1);
  spec.maxResultBytes = lowerBound - 1;
  BOOST_CHECK_EXCEPTION(buildPlan(spec, geometry, makeParameterByteSizes(PARAMETER_COUNT)),
    std::invalid_argument, [] (const std::invalid_argument& error) {
      return std::string(error.what()) ==
        "training result bound is below the encoded result lower bound";
    });

  spec.maxResultBytes = lowerBound;
  BOOST_CHECK_NO_THROW(buildPlan(spec, geometry, makeParameterByteSizes(PARAMETER_COUNT)));
}

BOOST_AUTO_TEST_CASE(CheckpointReservationIncludesAllRangesAndDecisionHistory)
{
  const auto geometry = makeTrainingGeometry(PARAMETER_COUNT, SAMPLE_CAPACITY);
  auto shortSpec = makeSyncDpSpec(2, 2, 1);
  auto fullSpec = makeSyncDpSpec(2, 4, 1);
  shortSpec.checkpointEvery = fullSpec.checkpointEvery = 2;
  const auto shortCharge = trainingResourceIncrement(shortSpec, geometry);
  const auto full = buildPlan(fullSpec, geometry, makeParameterByteSizes(PARAMETER_COUNT));
  const auto sealed = nativeTrainingRoleBindingFor(full, 0);
  BOOST_CHECK_GT(sealed.trainingStagingBytes, shortCharge.trainingStagingBytes);
  auto tampered = sealed;
  tampered.trainingStagingBytes = shortCharge.trainingStagingBytes;
  tampered.trainingHostBytes = shortCharge.trainingHostBytes;
  BOOST_CHECK_THROW(validateNativeTrainingRoleBinding(full, tampered, full.roles().front()),
                    std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(SingleCheckpointIsSealedAndRequiresAnInterval)
{
  auto spec = makeSyncDpSpec(2, 4, 1);
  spec.checkpointEvery = 2;
  const auto periodic = spec.digest();
  BOOST_CHECK(!nativeParseJson(spec.canonicalJson()).contains("checkpoint_once"));
  spec.checkpointOnce = true;
  BOOST_CHECK_NE(spec.digest(), periodic);
  const auto parsed = TrainingSpec::fromCanonicalJson(spec.canonicalJson());
  BOOST_CHECK(parsed.checkpointOnce);
  BOOST_CHECK_EQUAL(parsed.checkpointEvery, 2U);
  spec.checkpointEvery = 0;
  BOOST_CHECK_EXCEPTION(spec.validate(), std::invalid_argument,
    [] (const auto& error) {
      return std::string(error.what()) == "training single checkpoint requires a save interval";
    });
}

BOOST_AUTO_TEST_CASE(SpecRejectsZeroMembersDuplicateWorkAndOversizedBatch)
{
  // Zero members.
  auto empty = makeSyncDpSpec(2, 1, 1);
  empty.roles.clear();
  empty.steps.clear();
  empty.replicas = 1;
  BOOST_CHECK_EXCEPTION(empty.validate(), std::invalid_argument,
    [] (const std::invalid_argument& error) {
      return std::string(error.what()) == "training role table does not match the replica count";
    });

  // Duplicate role work: two DP roles owning the same immutable shard range.
  auto duplicate = makeSyncDpSpec(2, 1, 1);
  duplicate.roles[1].shard = duplicate.roles[0].shard;
  for (auto& step : duplicate.steps)
    step.ranges[1].range = duplicate.roles[0].shard;
  BOOST_CHECK_EXCEPTION(duplicate.validate(), std::invalid_argument,
    [] (const std::invalid_argument& error) {
      return std::string(error.what()) == "training step assigns an overlapping sample range";
    });

  // Federated roles may not share one local shard either.
  auto federated = makeFedAvgSpec(2, 2);
  federated.roles[1].shard = federated.roles[0].shard;
  BOOST_CHECK_EXCEPTION(federated.validate(), std::invalid_argument,
    [] (const std::invalid_argument& error) {
      return std::string(error.what()) == "federated training roles must own distinct local shards";
    });

  // An over-large batch: more microbatches than the accumulation bound allows.
  auto oversized = makeSyncDpSpec(2, 1, 1);
  for (auto& step : oversized.steps)
    step.ranges[0].range.batchRows = 1;
  BOOST_CHECK_EXCEPTION(oversized.validate(), std::invalid_argument,
    [] (const std::invalid_argument& error) {
      return std::string(error.what()) == "training step batch count exceeds accumulation";
    });
}

BOOST_AUTO_TEST_CASE(ShardOwnershipCoversEachAssignedSampleExactlyOnce)
{
  auto gap = makeSyncDpSpec(1, 2, 1);
  --gap.steps[0].ranges[0].range.count;
  BOOST_CHECK_EXCEPTION(gap.validate(), std::invalid_argument, [] (const auto& error) {
    return std::string(error.what()) == "training step ranges leave a gap within a role";
  });

  // Each step is disjoint, but the two roles exchange halves on the next step.
  auto dp = makeSyncDpSpec(2, 2, 1);
  dp.roles[1].shard = dp.roles[0].shard;
  dp.steps[0].ranges[1].range = dp.steps[1].ranges[0].range;
  dp.steps[1].ranges[1].range = dp.steps[0].ranges[0].range;
  BOOST_CHECK_EXCEPTION(dp.validate(), std::invalid_argument, [] (const auto& error) {
    return std::string(error.what()) == "training step assigns an overlapping sample range";
  });

  // Adjacent ownership on the same shard is valid, including reverse step order.
  dp.roles[1].shard.begin += dp.roles[0].shard.count;
  for (auto& step : dp.steps)
    step.ranges[1].range.begin += dp.roles[0].shard.count;
  BOOST_CHECK_NO_THROW(dp.validate());

  // FedAvg always reads the whole shard, even if the declared ranges are disjoint.
  auto fed = makeFedAvgSpec(2, 1);
  fed.roles[1].shard = fed.roles[0].shard;
  fed.roles[1].shard.begin += fed.roles[0].shard.count;
  BOOST_CHECK_EXCEPTION(fed.validate(), std::invalid_argument, [] (const auto& error) {
    return std::string(error.what()) == "federated training roles must own distinct local shards";
  });
}

TrainingSpec
makeSegmentedFedAvgSpec(std::uint64_t k)
{
  auto spec = makeFedAvgSpec(4, 32 / k);
  for (auto& role : spec.roles) {
    role.shard.begin = 0;
    role.shard.batchRows = 2;
  }
  for (std::uint64_t round = 0; round < spec.rounds; ++round) {
    TrainingStepAssignment step{round, {}};
    for (const auto& role : spec.roles) {
      auto range = role.shard;
      range.begin = round * 2 * k;
      range.count = 2 * k;
      step.ranges.push_back({role.roleIndex, range});
    }
    spec.steps.push_back(std::move(step));
  }
  return spec;
}

BOOST_AUTO_TEST_CASE(FedAvgExplicitRoundsSealOneOrderedPass)
{
  for (const auto k : {1U, 2U, 4U, 8U, 16U, 32U}) {
    const auto spec = makeSegmentedFedAvgSpec(k);
    auto fullEpochs = spec;
    fullEpochs.steps.clear();
    const auto plan = buildPlan(spec, makeTrainingGeometry(PARAMETER_COUNT, 4),
                                makeParameterByteSizes(PARAMETER_COUNT));
    BOOST_CHECK_NE(plan.specDigest, fullEpochs.digest());
    BOOST_CHECK_EQUAL(nativeTrainingPlanFromJson(plan.canonicalJson()).spec.digest(),
                      plan.specDigest);
    BOOST_CHECK_EQUAL(plan.totalSteps(), 32 / k);
    BOOST_CHECK(trainingNextRanges(plan, spec.rounds).empty());
    if (k != 4) continue;

    const auto rejects = [&] (const auto& change) {
      auto invalid = spec;
      change(invalid);
      BOOST_CHECK_THROW(invalid.validate(), std::invalid_argument);
    };
    rejects([] (auto& s) { --s.rounds; });
    rejects([] (auto& s) { ++s.steps[1].stepIndex; });
    rejects([] (auto& s) { s.steps[1].ranges.pop_back(); });
    rejects([] (auto& s) { s.steps[1].ranges[0].range.id = "another"; });
    rejects([] (auto& s) { ++s.steps[1].ranges[0].range.batchRows; });
    rejects([] (auto& s) { --s.steps[1].ranges[0].range.begin; });
    rejects([] (auto& s) { ++s.steps[1].ranges[0].range.begin; });
    rejects([] (auto& s) { --s.steps.back().ranges[0].range.count; });
    rejects([] (auto& s) { ++s.steps.back().ranges[0].range.count; });
    rejects([] (auto& s) { std::swap(s.steps[0].ranges, s.steps[1].ranges); });
  }
}

BOOST_AUTO_TEST_CASE(FedAvgLookaheadSealsEachMembersBaseVersion)
{
  auto spec = makeSegmentedFedAvgSpec(8);
  const auto geometry = makeTrainingGeometry(PARAMETER_COUNT, 4);
  const auto sizes = makeParameterByteSizes(PARAMETER_COUNT);
  const auto synchronous = buildPlan(spec, geometry, sizes);
  BOOST_CHECK(!nativeParseJson(spec.canonicalJson()).contains("lookahead_roles"));
  BOOST_CHECK_EQUAL(spec.fedAvgBaseVersion(1, 3), 3U);
  spec.lookaheadRoles = {1, 3};
  const auto plan = buildPlan(spec, geometry, sizes);
  BOOST_CHECK_NE(synchronous.specDigest, plan.specDigest);
  const auto wire = nativeTrainingPlanJson(plan);
  const auto decoded = nativeTrainingPlanFromJson(wire);
  BOOST_CHECK(decoded.spec.lookaheadRoles == spec.lookaheadRoles);
  BOOST_CHECK_EQUAL(planDigestOf(decoded), planDigestOf(plan));
  for (std::uint64_t role = 0; role < spec.replicas; ++role) {
    BOOST_CHECK_EQUAL(decoded.spec.fedAvgBaseVersion(role, 0), 0U);
    BOOST_CHECK_EQUAL(decoded.spec.fedAvgBaseVersion(role, 1), role % 2 == 1 ? 0U : 1U);
    BOOST_CHECK_EQUAL(decoded.spec.fedAvgBaseVersion(role, 3), role % 2 == 1 ? 2U : 3U);
  }
  BOOST_CHECK_THROW(spec.fedAvgBaseVersion(4, 0), std::invalid_argument);
  BOOST_CHECK_THROW(spec.fedAvgBaseVersion(1, 4), std::invalid_argument);
  const auto binding = nativeTrainingRoleBindingFor(synchronous, 1);
  BOOST_CHECK_THROW(validateNativeTrainingRoleBinding(plan, binding, "trainer-1"),
                    std::invalid_argument);
  auto altered = wire;
  altered["spec"]["lookahead_roles"] = {1, 2};
  std::istringstream input(selectionWireWithTemplate(altered, false));
  BOOST_CHECK_EXCEPTION(nativeSelectionProjectionV3FromJson(input, "trainer-0"),
    std::invalid_argument, [] (const auto& error) {
      return std::string(error.what()) ==
        "training plan spec digest differs from its computation table";
    });
}

BOOST_AUTO_TEST_CASE(FedAvgLookaheadRejectsInvalidSchedulesAndMembers)
{
  for (auto invalid : {makeSyncDpSpec(4, 2, 1), makeFedAvgSpec(4, 4),
                       makeSegmentedFedAvgSpec(32)}) {
    invalid.lookaheadRoles = {1};
    BOOST_CHECK_THROW(invalid.validate(), std::invalid_argument);
  }
  auto spec = makeSegmentedFedAvgSpec(16);
  spec.lookaheadRoles = {1};
  BOOST_CHECK_NO_THROW(spec.validate());
  const auto rejects = [&](const auto& change) {
    auto invalid = spec;
    change(invalid);
    BOOST_CHECK_THROW(invalid.validate(), std::invalid_argument);
  };
  rejects([] (auto& s) { s.hierarchical = true; });
  rejects([] (auto& s) { s.checkpointEvery = 1; });
  rejects([] (auto& s) { s.restoreReference = digestOf("snapshot"); });
  rejects([] (auto& s) { s.optimizer.kind = TrainingOptimizerKind::AdamW; });
  for (const auto& invalid : {"[]", "[0]", "[4]", "[2,2]", "[3,1]", "1",
                              "[true]", "[-1]", "[1.0]", "[\"1\"]"}) {
    auto wire = nativeParseJson(spec.canonicalJson());
    wire["lookahead_roles"] = nativeParseJson(invalid);
    BOOST_CHECK_THROW(TrainingSpec::fromCanonicalJson(nativeCanonicalJson(wire)),
                      std::invalid_argument);
  }
}

BOOST_AUTO_TEST_CASE(PlanRejectsAlteredEdgeKindReaderAndWriter)
{
  // Sealed edge order: START, GRADIENT x4, READY x3, DECISION, APPLIED x3,
  // ADVANCE, COMPLETE x3.
  const auto plan = buildSyncDpPlan(4);
  BOOST_REQUIRE_EQUAL(plan.edges.size(), 16U);
  BOOST_CHECK_EQUAL(plan.edges[0].operationKind, "START");
  BOOST_CHECK_EQUAL(plan.edges[5].operationKind, "READY");
  BOOST_CHECK_EQUAL(plan.edges[5].writers.front(), "trainer-1");
  {
    auto altered = plan;
    altered.edges[0].operationKind = "BOGUS";
    BOOST_CHECK_EXCEPTION(altered.validate(), std::invalid_argument,
      [] (const std::invalid_argument& error) {
        return std::string(error.what()) == "training plan edge kind is unsupported: BOGUS";
      });
  }
  {
    // A reader that names its own writer is not a dependency.
    auto altered = plan;
    altered.edges[0].readers[0] = altered.edges[0].writers.front();
    BOOST_CHECK_EXCEPTION(altered.validate(), std::invalid_argument,
      [] (const std::invalid_argument& error) {
        return std::string(error.what()) == "training plan edge reader is invalid";
      });
  }
  {
    // Dropping one broadcast reader breaks the sealed START endpoints.
    auto altered = plan;
    altered.edges[0].readers.erase(altered.edges[0].readers.begin());
    BOOST_CHECK_EXCEPTION(altered.validate(), std::invalid_argument,
      [] (const std::invalid_argument& error) {
        return std::string(error.what()) == "training plan START edge has the wrong endpoints";
      });
  }
  {
    // Rewriting one writer duplicates an existing sealed dependency triple.
    auto altered = plan;
    altered.edges[5].writers[0] = "trainer-2";
    BOOST_CHECK_EXCEPTION(altered.validate(), std::invalid_argument,
      [] (const std::invalid_argument& error) {
        return std::string(error.what()) == "training plan repeats a dependency triple";
      });
  }
  {
    // An edge that drops its manifest protection profile cannot be sealed.
    auto altered = plan;
    altered.edges[1].protection = "group-mac";
    BOOST_CHECK_EXCEPTION(altered.validate(), std::invalid_argument,
      [] (const std::invalid_argument& error) {
        return std::string(error.what()) == "training plan edge binding is invalid";
      });
  }
  // The unmodified plan still validates.
  BOOST_CHECK_NO_THROW(plan.validate());
}

BOOST_AUTO_TEST_CASE(ExecutionPlanRejectsDependenciesThatDifferFromSealedEdges)
{
  const auto world = makeWorld();
  const auto binding = makeSyncDpBinding(2);
  const auto candidate = enumerateTraining(world, binding, world.fullTemplate).front();
  BOOST_CHECK_NO_THROW(candidate.executionPlan.validateSteps());
  BOOST_REQUIRE_EQUAL(candidate.executionPlan.dependencies.size(), 8U);

  const auto rejects = [] (const NativeExecutionPlan& plan) {
    try {
      plan.validateSteps();
    }
    catch (const std::invalid_argument& error) {
      return std::string(error.what()) ==
        "training execution plan dependency differs from its sealed edge class";
    }
    return false;
  };

  auto sharedScope = candidate.executionPlan;
  sharedScope.dependencies[1].keyScope = sharedScope.dependencies[0].keyScope;
  BOOST_CHECK(rejects(sharedScope));

  // A rewritten producer is not the sealed writer.
  auto writer = candidate.executionPlan;
  writer.dependencies[0].producers[0] = "trainer-1";
  BOOST_CHECK(rejects(writer));

  // A rewritten consumer is not a sealed reader.
  auto reader = candidate.executionPlan;
  reader.dependencies[0].consumers[0] = "trainer-0";
  BOOST_CHECK(rejects(reader));

  // Reordering the projected dependencies breaks the sealed edge order.
  auto reordered = candidate.executionPlan;
  std::swap(reordered.dependencies[0], reordered.dependencies[1]);
  BOOST_CHECK(rejects(reordered));

  // A dependency that drops the NDNSF_DATA_V1 transport is not a training edge.
  auto transport = candidate.executionPlan;
  transport.dependencies[0].useNdnsfDataV1 = false;
  BOOST_CHECK(rejects(transport));

  // A training plan cannot also carry a step template.
  auto stepped = candidate.executionPlan;
  stepped.stepPlanVersion = NATIVE_STEP_PLAN_VERSION_V2;
  BOOST_CHECK_EXCEPTION(stepped.validateSteps(), std::invalid_argument,
    [] (const std::invalid_argument& error) {
      return std::string(error.what()) ==
        "execution plan cannot combine a step template with a training template";
    });
}

BOOST_AUTO_TEST_CASE(FedAvgRejectsUnsupportedOptimizer)
{
  auto spec = makeFedAvgSpec(2, 2);
  spec.optimizer.kind = TrainingOptimizerKind::AdamW;
  BOOST_CHECK_EXCEPTION(spec.validate(), std::invalid_argument,
    [] (const std::invalid_argument& error) {
      return std::string(error.what()) ==
        "federated training requires no-momentum local SGD without decay";
    });
  BOOST_CHECK_THROW(buildPlan(spec, makeTrainingGeometry(PARAMETER_COUNT, SAMPLE_CAPACITY),
    makeParameterByteSizes(PARAMETER_COUNT)), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(LocalAdamWSealsTheAlgorithmAndChargesBothPairsOfMoments)
{
  constexpr std::uint64_t PARAMETER_BYTES = 4096;
  const auto geometry = makeTrainingGeometry(PARAMETER_BYTES / 4, 4);
  auto spec = makeSegmentedFedAvgSpec(8);
  spec.optimizer.learningRate = 0.003;
  spec.optimizer.epsilon = 1e-4;
  const auto sgdDigest = spec.digest();
  const auto sgd = trainingResourceIncrement(spec, geometry);
  spec.optimizer.kind = TrainingOptimizerKind::LocalAdamW;
  const auto request = makeBinding(spec, geometry, {PARAMETER_BYTES});
  const auto decoded = NativeTrainingRequestBinding::fromCanonicalJson(request.canonicalJson());
  BOOST_CHECK(decoded.spec.optimizer.kind == TrainingOptimizerKind::LocalAdamW);
  BOOST_CHECK_NE(decoded.spec.digest(), sgdDigest);
  const auto discovery = nativeTrainingDiscoveryFor(decoded);
  BOOST_CHECK_EQUAL(discovery.trainingHostBytes, sgd.trainingHostBytes + 4 * PARAMETER_BYTES);
  BOOST_CHECK_EQUAL(discovery.trainingStagingBytes, sgd.trainingStagingBytes);

  const auto world = makeWorld();
  const auto candidates = enumerateTraining(world, decoded, world.fullTemplate);
  BOOST_REQUIRE_EQUAL(candidates.size(), 1U);
  const auto& candidate = candidates.front();
  BOOST_REQUIRE(candidate.executionPlan.training);
  const auto& plan = *candidate.executionPlan.training;
  auto wire = nativeTrainingPlanJson(plan);
  BOOST_CHECK_EQUAL(wire.at("spec").at("optimizer").at("kind").get<std::string>(),
                    "LocalAdamW");
  BOOST_CHECK_EQUAL(nativeTrainingPlanFromJson(wire).specDigest, discovery.specDigest);
  wire["spec"]["optimizer"]["epsilon"] = 1e-5;
  BOOST_CHECK_THROW(nativeTrainingPlanFromJson(wire), std::invalid_argument);
  wire["spec"]["optimizer"]["kind"] = "local-adamw";
  BOOST_CHECK_THROW(TrainingSpec::fromCanonicalJson(nativeCanonicalJson(wire.at("spec"))),
                    std::invalid_argument);
  BOOST_CHECK_THROW(TrainingCheckpointContract::fromPlan(plan), std::invalid_argument);

  const auto roles = prepareTrainingRoles(world.inspected, candidate);
  BOOST_REQUIRE_EQUAL(roles.size(), 4U);
  for (const auto& role : roles) {
    auto received = nativeSelectionRoleV3FromJson(nativeSelectionRoleV3ToJson(role), role.role);
    BOOST_REQUIRE(received.trainingBinding);
    auto& binding = *received.trainingBinding;
    BOOST_CHECK_EQUAL(binding.optimizer, "LocalAdamW");
    BOOST_CHECK_EQUAL(binding.trainingHostBytes, discovery.trainingHostBytes);
    BOOST_CHECK_NO_THROW(validateNativeTrainingRoleBinding(plan, binding, role.role));
    const auto total = nativeTrainingRoleTotalCharge(received, received.backend);
    BOOST_REQUIRE(total);
    BOOST_CHECK_EQUAL(nativeLeaseResourceCharge(received, 1).hostBytes, total->hostBytes);
    binding.trainingHostBytes = sgd.trainingHostBytes;
    BOOST_CHECK_THROW(nativeLeaseResourceCharge(received, 1), std::invalid_argument);
    binding.optimizer = "SGD";
    BOOST_CHECK_NO_THROW(binding.validate());
    BOOST_CHECK_THROW(validateNativeTrainingRoleBinding(plan, binding, role.role),
                      std::invalid_argument);
  }
}

BOOST_AUTO_TEST_CASE(LocalAdamWRequiresFlatSegmentedFedAvgWithoutPersistentState)
{
  for (auto invalid : {makeSyncDpSpec(4, 1, 1), makeFedAvgSpec(4, 4)}) {
    invalid.optimizer.kind = TrainingOptimizerKind::LocalAdamW;
    BOOST_CHECK_THROW(invalid.validate(), std::invalid_argument);
  }
  auto spec = makeSegmentedFedAvgSpec(8);
  spec.optimizer.kind = TrainingOptimizerKind::LocalAdamW;
  const auto rejects = [&](const auto& change) {
    auto invalid = spec;
    change(invalid);
    BOOST_CHECK_THROW(invalid.validate(), std::invalid_argument);
  };
  rejects([] (auto& s) {
    s.replicas = 1;
    s.roles.resize(1);
    for (auto& step : s.steps)
      step.ranges.resize(1);
  });
  rejects([] (auto& s) { s.optimizer.weightDecay = 0.01; });
  rejects([] (auto& s) { s.hierarchical = true; });
  rejects([] (auto& s) { s.lookaheadRoles = {1}; });
  rejects([] (auto& s) { s.checkpointEvery = 1; });
  rejects([] (auto& s) { s.restoreReference = digestOf("snapshot"); });

  const auto plan = buildPlan(spec, makeTrainingGeometry(PARAMETER_COUNT, 4),
                              makeParameterByteSizes(PARAMETER_COUNT));
  const auto binding = nativeTrainingRoleBindingFor(plan, 0);
  const auto rejectBinding = [&](const auto& change) {
    auto invalid = binding;
    change(invalid);
    BOOST_CHECK_THROW(trainingResourceIncrementForRole(invalid), std::invalid_argument);
  };
  rejectBinding([] (auto& b) { b.replicas = 1; });
  rejectBinding([] (auto& b) { b.mode = "sync-dp"; });
  rejectBinding([] (auto& b) { b.hierarchical = true; });
  rejectBinding([] (auto& b) { b.restoreBytes = 1; });
  rejectBinding([] (auto& b) { b.checkpointEvery = 1; });
  rejectBinding([] (auto& b) { b.optimizer = "AdamW"; });
}

BOOST_AUTO_TEST_CASE(ReplicaStrategyEmitsOneValidatedFullReplicaCandidate)
{
  const auto world = makeWorld();
  const auto binding = makeSyncDpBinding(2);
  const auto candidates = enumerateTraining(world, binding, world.fullTemplate);
  BOOST_REQUIRE_EQUAL(candidates.size(), 1U);
  const auto& candidate = candidates.front();
  BOOST_CHECK_NO_THROW(candidate.validate(world.graph));
  BOOST_CHECK_NO_THROW(candidate.executionPlan.validateSteps());
  BOOST_CHECK_EQUAL(candidate.source, "GENERATED");
  BOOST_CHECK_EQUAL(candidate.splitter.name, "training-replica");
  BOOST_CHECK_EQUAL(candidate.splitter.version, "1");
  BOOST_CHECK_EQUAL(candidate.splitter.configurationDigest,
                    digestOf(binding.canonicalJson()));
  const std::vector<std::string> expectedRoles{"trainer-0", "trainer-1"};
  BOOST_CHECK(candidate.executionPlan.roles == expectedRoles);
  BOOST_CHECK(candidate.executionPlan.steps.empty());
  BOOST_CHECK(candidate.executionPlan.stepPlanVersion.empty());
  BOOST_CHECK(candidate.executionPlan.stageLayout.empty());
  BOOST_CHECK(candidate.executionPlan.stateInitialValues.empty());
  BOOST_CHECK_EQUAL(candidate.executionPlan.tensorDegree, 1U);
  BOOST_CHECK(candidate.executionPlan.training.has_value());
  BOOST_CHECK_EQUAL(candidate.resultEgressRole, "trainer-0");
  BOOST_CHECK(candidate.inputIngressRole.empty());
  BOOST_CHECK_EQUAL(candidate.roleNodeIdsByRole.size(), 2U);
  for (const auto& role : expectedRoles) {
    const auto found = candidate.roleNodeIdsByRole.find(role);
    BOOST_REQUIRE(found != candidate.roleNodeIdsByRole.end());
    BOOST_CHECK(found->second == world.graph.topologicalOrder);
    BOOST_CHECK_EQUAL(candidate.tensorDegreesByRole.at(role), 1U);
  }
  BOOST_CHECK_EQUAL(candidate.candidateDigest, candidate.computedDigest());
  // The training plan itself is the sealed template of the candidate.
  const auto expected = buildPlan(binding.spec, binding.geometry, binding.parameterByteSizes,
    PlanIdentity{binding.programDigest, binding.layoutDigest, binding.initializerDigest,
                 binding.frozenBaseDigest, binding.trainingSourceDigest,
                 binding.trainingGraphDigest});
  BOOST_CHECK_EQUAL(planDigestOf(*candidate.executionPlan.training), planDigestOf(expected));
}

BOOST_AUTO_TEST_CASE(ReplicaStrategyBindsEveryBindingFieldIntoTheDigest)
{
  const auto world = makeWorld();
  const auto base = makeSyncDpBinding(2);
  const auto baseDigest = enumerateTraining(world, base, world.fullTemplate).front().candidateDigest;
  std::set<std::string> digests{baseDigest};

  const auto collect = [&] (const NativeTrainingRequestBinding& binding) {
    const auto candidates = enumerateTraining(world, binding, world.fullTemplate);
    BOOST_REQUIRE_EQUAL(candidates.size(), 1U);
    digests.insert(candidates.front().candidateDigest);
  };

  auto requester = base;
  requester.requesterIdentity = "/other-requester";
  requester.validate();
  collect(requester);

  for (const auto field : {"programDigest", "layoutDigest", "initializerDigest",
                           "frozenBaseDigest", "trainingSourceDigest", "trainingGraphDigest"}) {
    auto changed = base;
    if (field == std::string("programDigest")) changed.programDigest = digestOf("other-program");
    else if (field == std::string("layoutDigest")) changed.layoutDigest = digestOf("other-layout");
    else if (field == std::string("initializerDigest"))
      changed.initializerDigest = digestOf("other-initializer");
    else if (field == std::string("frozenBaseDigest"))
      changed.frozenBaseDigest = digestOf("other-frozen-base");
    else if (field == std::string("trainingSourceDigest"))
      changed.trainingSourceDigest = digestOf("other-source");
    else changed.trainingGraphDigest = digestOf("other-graph");
    changed.validate();
    collect(changed);
  }

  // A different accumulation bound is a different sealed computation table.
  collect(makeBinding(makeSyncDpSpec(2, 1, 2),
                      makeTrainingGeometry(PARAMETER_COUNT, SAMPLE_CAPACITY),
                      makeParameterByteSizes(PARAMETER_COUNT)));
  // A different step count is a different sealed computation table.
  collect(makeBinding(makeSyncDpSpec(2, 2, 1),
                      makeTrainingGeometry(PARAMETER_COUNT, SAMPLE_CAPACITY),
                      makeParameterByteSizes(PARAMETER_COUNT)));
  // A different parameter geometry is a different sealed material bound.
  collect(makeBinding(makeSyncDpSpec(2, 1, 1), makeTrainingGeometry(16, SAMPLE_CAPACITY),
                      makeParameterByteSizes(16)));
  // A different collaboration mode is a different sealed edge class set.
  collect(makeBinding(makeFedAvgSpec(2, 1),
                      makeTrainingGeometry(PARAMETER_COUNT, SAMPLE_CAPACITY),
                      makeParameterByteSizes(PARAMETER_COUNT)));

  BOOST_CHECK_EQUAL(digests.size(), 12U);
}

BOOST_AUTO_TEST_CASE(ReplicaStrategyReusesOneTemplateForSuccessiveBindings)
{
  const auto world = makeWorld();
  const auto templateDigest = world.fullTemplate.candidateDigest;
  const auto templateRoles = world.fullTemplate.executionPlan.roles;

  const std::vector<std::uint64_t> replicaCounts{1, 4, 2};
  std::vector<std::size_t> roleCounts;
  for (const auto replicas : replicaCounts) {
    const auto binding = makeSyncDpBinding(replicas);
    const auto candidates = enumerateTraining(world, binding, world.fullTemplate);
    BOOST_REQUIRE_EQUAL(candidates.size(), 1U);
    const auto& candidate = candidates.front();
    roleCounts.push_back(candidate.executionPlan.roles.size());
    BOOST_CHECK_EQUAL(candidate.executionPlan.roles.size(),
                      static_cast<std::size_t>(replicas));
    BOOST_CHECK_EQUAL(candidate.resultEgressRole, "trainer-0");
    BOOST_CHECK_EQUAL(candidate.roleNodeIdsByRole.size(),
                      static_cast<std::size_t>(replicas));
  }
  BOOST_CHECK(roleCounts == std::vector<std::size_t>({1U, 4U, 2U}));

  // The reused FULL template is never mutated by any of the three bindings.
  BOOST_CHECK_EQUAL(world.fullTemplate.candidateDigest, templateDigest);
  BOOST_CHECK(world.fullTemplate.executionPlan.roles == templateRoles);
  BOOST_CHECK_EQUAL(world.fullTemplate.executionPlan.roles.size(), 1U);
  BOOST_CHECK_EQUAL(world.fullTemplate.executionPlan.plannerKind, "native-source-full");
  BOOST_CHECK(!world.fullTemplate.executionPlan.training.has_value());
}

BOOST_AUTO_TEST_CASE(TrainingCapabilitiesAndDistinctProviderPairs)
{
  const auto world = makeWorld();
  const auto binding = makeSyncDpBinding(4);
  const auto candidate = enumerateTraining(world, binding, world.fullTemplate).front();

  const std::vector<std::string> expected{NATIVE_TRAINING_CAPABILITY_V1,
                                          "tensor-ecdsa-manifest-v1"};
  BOOST_CHECK(nativePlanRequiredCapabilities(candidate) == expected);
  BOOST_CHECK(nativePlanRequiredCapabilities(candidate.executionPlan) == expected);

  const auto pairs = nativeDistinctProviderPairs(candidate);
  const std::vector<std::pair<std::string, std::string>> expectedPairs{
    {"trainer-0", "trainer-1"}, {"trainer-0", "trainer-2"}, {"trainer-0", "trainer-3"},
    {"trainer-1", "trainer-2"}, {"trainer-1", "trainer-3"}, {"trainer-2", "trainer-3"}};
  BOOST_CHECK(pairs == expectedPairs);

  // An ordinary inference candidate keeps its own, unchanged requirement set.
  BOOST_CHECK(nativePlanRequiredCapabilities(world.fullTemplate).empty());
  BOOST_CHECK(nativeDistinctProviderPairs(world.fullTemplate).empty());
  BOOST_CHECK(!world.fullTemplate.executionPlan.training.has_value());
}

BOOST_AUTO_TEST_CASE(SameShapeGraphReplacementChangesEverySealedDigest)
{
  const auto first = makeWorld("replacement-a");
  const auto second = makeWorld("replacement-b");
  // Same shape, different planning graph identity.
  BOOST_CHECK_EQUAL(first.graph.nodes.size(), second.graph.nodes.size());
  BOOST_CHECK_EQUAL(first.graph.edges.size(), second.graph.edges.size());
  BOOST_CHECK(first.graph.graphDigest != second.graph.graphDigest);

  auto bindingA = makeSyncDpBinding(2);
  bindingA.trainingGraphDigest = digestOf("spec294-training-graph-a");
  bindingA.validate();
  auto bindingB = makeSyncDpBinding(2);
  bindingB.trainingGraphDigest = digestOf("spec294-training-graph-b");
  bindingB.validate();

  const auto candidateA = enumerateTraining(first, bindingA, first.fullTemplate).front();
  const auto candidateB = enumerateTraining(second, bindingB, second.fullTemplate).front();
  BOOST_CHECK(candidateA.candidateDigest != candidateB.candidateDigest);
  BOOST_CHECK(candidateA.graphDigest != candidateB.graphDigest);
  BOOST_CHECK(candidateA.roleNodeIdsByRole.at("trainer-0") !=
              candidateB.roleNodeIdsByRole.at("trainer-0"));

  const auto& planA = *candidateA.executionPlan.training;
  const auto& planB = *candidateB.executionPlan.training;
  BOOST_CHECK(planDigestOf(planA) != planDigestOf(planB));
  const auto roleA = nativeTrainingRoleBindingFor(planA, 0);
  const auto roleB = nativeTrainingRoleBindingFor(planB, 0);
  BOOST_CHECK(bindingDigestOf(roleA) != bindingDigestOf(roleB));

  // The replacement cannot be admitted as the original sealed plan.
  BOOST_CHECK_THROW(validateNativeTrainingRoleBinding(planA, roleB, "trainer-0"),
                    std::invalid_argument);
  // The original candidate still validates against its own graph only.
  BOOST_CHECK_NO_THROW(candidateA.validate(first.graph));
  BOOST_CHECK_NO_THROW(candidateB.validate(second.graph));
}

BOOST_AUTO_TEST_CASE(SameShapeGraphReplacementRejectsForeignTemplate)
{
  const auto first = makeWorld("foreign-a");
  const auto second = makeWorld("foreign-b");
  const auto binding = makeSyncDpBinding(2);
  TrainingReplicaStrategy strategy(binding, first.fullTemplate);
  BOOST_CHECK_EXCEPTION(strategy.enumerate(second.model, second.graph, second.budget,
                                           second.control),
    std::invalid_argument, [] (const std::invalid_argument& error) {
      return std::string(error.what()) ==
        "training replica template is not bound to this graph";
    });
}

BOOST_AUTO_TEST_CASE(RolePreparationBindsEveryReplica)
{
  const auto world = makeWorld();
  const auto binding = makeSyncDpBinding(2);
  const auto candidate = enumerateTraining(world, binding, world.fullTemplate).front();
  const auto roles = prepareTrainingRoles(world.inspected, candidate);
  BOOST_REQUIRE_EQUAL(roles.size(), 2U);
  const auto& plan = *candidate.executionPlan.training;
  for (std::size_t index = 0; index < roles.size(); ++index) {
    const auto& role = roles[index];
    BOOST_CHECK_EQUAL(role.role, "trainer-" + std::to_string(index));
    BOOST_CHECK_EQUAL(role.selectedRole, role.role);
    BOOST_CHECK_EQUAL(role.rank, 0U);
    BOOST_CHECK_EQUAL(role.roleKind, "COMPONENT_SET");
    BOOST_CHECK_EQUAL(role.layerBegin, 0U);
    BOOST_CHECK_EQUAL(role.layerEnd, 0U);
    BOOST_REQUIRE(role.trainingBinding.has_value());
    BOOST_CHECK_NO_THROW(validateNativeTrainingRoleBinding(plan, *role.trainingBinding, role.role));
    BOOST_CHECK_EQUAL(role.trainingBinding->roleIndex, index);
    BOOST_CHECK_EQUAL(role.trainingBinding->replicas, 2U);
    BOOST_CHECK_EQUAL(role.trainingBinding->mode, "sync-dp");
    // Full node cover of the planning graph.
    BOOST_CHECK_EQUAL(role.nodeIndices.size(), world.graph.nodes.size());
    for (std::size_t node = 0; node < role.nodeIndices.size(); ++node)
      BOOST_CHECK_EQUAL(role.nodeIndices[node], node);
    // No inference-only projection may reach a training replica.
    BOOST_CHECK(role.mergeKind.empty());
    BOOST_CHECK(role.postprocessIdentity.empty());
    BOOST_CHECK(role.postprocessOutputName.empty());
    BOOST_CHECK_EQUAL(role.postprocessConfidenceThreshold, 0.0);
    BOOST_CHECK(role.automaticContractDigest.empty());
    BOOST_CHECK(role.tensorShardV1.empty());
    BOOST_CHECK_EQUAL(role.tensorParallelDegree, 0U);
    BOOST_CHECK_EQUAL(role.tensorParallelRank, 0U);
    BOOST_CHECK(role.sourceTransformV1.empty());
    BOOST_CHECK(role.ggufMaterialIndexDigest.empty());
    BOOST_CHECK(role.deviceSet.empty());
  }
  // Every replica declares the same source graph and the same expected ports.
  BOOST_CHECK(roles[0].nodeIndices == roles[1].nodeIndices);
  BOOST_REQUIRE_EQUAL(roles[0].expectedInputs.size(), roles[1].expectedInputs.size());
  BOOST_REQUIRE_EQUAL(roles[0].expectedOutputs.size(), roles[1].expectedOutputs.size());
  for (std::size_t index = 0; index < roles[0].expectedInputs.size(); ++index) {
    BOOST_CHECK_EQUAL(roles[0].expectedInputs[index].name, roles[1].expectedInputs[index].name);
    BOOST_CHECK_EQUAL(roles[0].expectedInputs[index].dtype, roles[1].expectedInputs[index].dtype);
  }
  BOOST_CHECK_EQUAL(roles[0].graphDigest, world.inspected.canonicalGraphDigest);
  BOOST_CHECK_EQUAL(roles[1].graphDigest, world.inspected.canonicalGraphDigest);
}

BOOST_AUTO_TEST_CASE(RolePreparationRejectsDuplicateMissingAndTamperedRoles)
{
  const auto world = makeWorld();
  const auto binding = makeSyncDpBinding(2);
  const auto candidate = enumerateTraining(world, binding, world.fullTemplate).front();

  const auto rejects = [&world, &candidate] (const std::vector<NativeSelectionRoleV3>& roles) {
    try {
      NativeRequestPreparation::validateRoles(world.inspected, candidate, roles);
    }
    catch (const std::runtime_error& error) {
      return std::string(error.what()) == "DI_NATIVE_ROLE_BINDING_MISMATCH";
    }
    return false;
  };

  // Swapping bindings or duplicating a role must fail even with a valid plan.
  const auto valid = buildTrainingRoles(world.inspected, candidate);
  BOOST_REQUIRE_EQUAL(valid.size(), 2U);
  auto swapped = valid;
  std::swap(swapped[0].trainingBinding, swapped[1].trainingBinding);
  BOOST_CHECK(rejects(swapped));
  auto duplicate = valid;
  duplicate[1] = duplicate[0];
  BOOST_CHECK(rejects(duplicate));

  // A missing replica.
  auto missing = valid;
  missing.pop_back();
  BOOST_CHECK(rejects(missing));

  // A tampered sealed role binding.
  auto tampered = valid;
  tampered[1].trainingBinding->planDigest = digestOf("spec294-forged-plan");
  BOOST_CHECK(rejects(tampered));

  // A role that carries no training binding at all.
  auto unbound = valid;
  unbound[0].trainingBinding.reset();
  BOOST_CHECK(rejects(unbound));

  // An inference-only field on a training replica.
  auto inference = valid;
  inference[0].mergeKind = "ONNX_MERGE_GRAPH";
  BOOST_CHECK(rejects(inference));

  // The unmodified replica set is admitted.
  BOOST_CHECK_NO_THROW(NativeRequestPreparation::validateRoles(world.inspected, candidate, valid));
}

BOOST_AUTO_TEST_CASE(PlacementSeparatesReplicasAndIgnoresOfferOrder)
{
  const auto placement = makePlacementWorld(2);
  const auto roles = placement.candidate.executionPlan.training->roles();
  const auto admission = trainingAdmissionFor({PROVIDER_JIA, PROVIDER_YI});
  const std::vector<std::string> receivers{PROVIDER_JIA, PROVIDER_YI};
  const auto block = trainingBlock(placement.binding, {0, 1}, receivers);
  const auto jia = admitTrainingOffer(admission, PROVIDER_JIA, placement.context, block, roles);
  const auto yi = admitTrainingOffer(admission, PROVIDER_YI, placement.context, block, roles);

  const auto forward = placeTraining(placement.context, placement.roles, {jia, yi});
  const auto reversed = placeTraining(placement.context, placement.roles, {yi, jia});
  BOOST_CHECK_EQUAL(forward.providerByRole.size(), 2U);
  BOOST_CHECK(forward.providerByRole == reversed.providerByRole);
  BOOST_CHECK(forward.offerDigestByProvider == reversed.offerDigestByProvider);
  const std::set<std::string> providers{forward.providerByRole.at("trainer-0"),
                                        forward.providerByRole.at("trainer-1")};
  BOOST_CHECK_EQUAL(providers.size(), 2U);
  BOOST_CHECK(providers.count(PROVIDER_JIA) == 1U);
  BOOST_CHECK(providers.count(PROVIDER_YI) == 1U);
  BOOST_CHECK_EQUAL(forward.roles.size(), 2U);
  BOOST_CHECK_NO_THROW(validateNativeRolePlacement(forward, placement.roles, {jia, yi}, NOW_MS));
}

BOOST_AUTO_TEST_CASE(PlacementRespectsUniqueShardAuthorization)
{
  const auto placement = makePlacementWorld(2);
  const auto roles = placement.candidate.executionPlan.training->roles();
  const auto admission = trainingAdmissionFor({PROVIDER_JIA, PROVIDER_YI});
  const std::vector<std::string> receivers{PROVIDER_JIA, PROVIDER_YI};
  // Both Providers authorize shard 0; only the first Provider authorizes shard 1.
  const auto jiaBlock = trainingBlock(placement.binding, {0, 1}, receivers);
  const auto yiBlock = trainingBlock(placement.binding, {0}, receivers);
  const auto jia = admitTrainingOffer(admission, PROVIDER_JIA, placement.context, jiaBlock, roles);
  const auto yi = admitTrainingOffer(admission, PROVIDER_YI, placement.context, yiBlock, roles);

  const auto proposal = placeTraining(placement.context, placement.roles, {jia, yi});
  BOOST_CHECK_EQUAL(proposal.providerByRole.at("trainer-1"), PROVIDER_JIA);
  BOOST_CHECK_EQUAL(proposal.providerByRole.at("trainer-0"), PROVIDER_YI);
  BOOST_CHECK_NO_THROW(validateNativeRolePlacement(proposal, placement.roles, {jia, yi}, NOW_MS));
}

BOOST_AUTO_TEST_CASE(PlacementRejectsUnauthorizedShardAssignment)
{
  const auto placement = makePlacementWorld(2);
  const auto roles = placement.candidate.executionPlan.training->roles();
  const auto admission = trainingAdmissionFor({PROVIDER_JIA, PROVIDER_YI});
  const std::vector<std::string> receivers{PROVIDER_JIA, PROVIDER_YI};
  const auto jiaBlock = trainingBlock(placement.binding, {0, 1}, receivers);
  const auto yiBlock = trainingBlock(placement.binding, {0}, receivers);
  const auto jia = admitTrainingOffer(admission, PROVIDER_JIA, placement.context, jiaBlock, roles);
  const auto yi = admitTrainingOffer(admission, PROVIDER_YI, placement.context, yiBlock, roles);

  // The fixed strategy validates and never reassigns: the role that must read
  // shard 1 cannot be forced onto a Provider that does not authorize it.
  const std::map<std::string, std::string> fixedAssignment{
    {"trainer-0", PROVIDER_JIA}, {"trainer-1", PROVIDER_YI}};
  NativeFixedProviderPlacement fixed(fixedAssignment);
  ExtensionControl control;
  BOOST_CHECK_EXCEPTION(fixed.proposeRoles(placement.context, digestOf("spec294-ack-closed"),
                                           placement.roles, {jia, yi}, NOW_MS, control),
    NativeNoFeasiblePlacement, [] (const NativeNoFeasiblePlacement& error) {
      return std::string(error.what()) ==
        "fixed placement Provider /provider-yi does not authorize every training shard of role "
        "trainer-1";
    });

  // The same assignment is refused by the policy-neutral proposal validator.
  const auto proposal = placeTraining(placement.context, placement.roles, {jia, yi});
  auto forged = proposal;
  forged.providerByRole["trainer-0"] = PROVIDER_JIA;
  forged.providerByRole["trainer-1"] = PROVIDER_YI;
  BOOST_CHECK_EXCEPTION(validateNativeRolePlacement(forged, placement.roles, {jia, yi}, NOW_MS),
    std::invalid_argument, [] (const std::invalid_argument& error) {
      return std::string(error.what()) ==
        "training role trainer-1 is assigned to Provider /provider-yi, which does not authorize "
        "every training shard the role must read";
    });
}

BOOST_AUTO_TEST_CASE(PlacementRejectsUnlistedUpdateReceiver)
{
  const auto placement = makePlacementWorld(2);
  const auto roles = placement.candidate.executionPlan.training->roles();
  const auto admission = trainingAdmissionFor({PROVIDER_JIA, PROVIDER_YI});
  // Each Provider authorizes only itself as an update receiver.
  const auto jiaBlock = trainingBlock(placement.binding, {0, 1}, {PROVIDER_JIA});
  const auto yiBlock = trainingBlock(placement.binding, {0, 1}, {PROVIDER_YI});
  const auto jia = admitTrainingOffer(admission, PROVIDER_JIA, placement.context, jiaBlock, roles);
  const auto yi = admitTrainingOffer(admission, PROVIDER_YI, placement.context, yiBlock, roles);

  const std::map<std::string, std::string> fixedAssignment{
    {"trainer-0", PROVIDER_JIA}, {"trainer-1", PROVIDER_YI}};
  NativeFixedProviderPlacement fixed(fixedAssignment);
  ExtensionControl control;
  BOOST_CHECK_EXCEPTION(fixed.proposeRoles(placement.context, digestOf("spec294-ack-closed"),
                                           placement.roles, {jia, yi}, NOW_MS, control),
    NativeNoFeasiblePlacement, [] (const NativeNoFeasiblePlacement& error) {
      const std::string message = error.what();
      return message.find("fixed placement violates the sealed training update receivers") == 0 &&
        message.find("does not authorize reader role trainer-1 on Provider /provider-yi") !=
          std::string::npos;
    });

  // The unconstrained search finds no authorized assignment either.
  BOOST_CHECK_EXCEPTION(placeTraining(placement.context, placement.roles, {jia, yi}),
    NativeNoFeasiblePlacement, [] (const NativeNoFeasiblePlacement& error) {
      return std::string(error.what()).find(
        "no distinct training Provider assignment authorizes every training shard and update "
        "receiver for 2 training replicas") == 0;
    });
}

BOOST_AUTO_TEST_CASE(PlacementFailsWhenNoDistinctAssignmentExists)
{
  const auto placement = makePlacementWorld(2);
  const auto roles = placement.candidate.executionPlan.training->roles();
  const auto admission = trainingAdmissionFor({PROVIDER_JIA, PROVIDER_YI});
  const std::vector<std::string> receivers{PROVIDER_JIA, PROVIDER_YI};
  // Neither Provider authorizes the shard the second replica must read.
  const auto block = trainingBlock(placement.binding, {0}, receivers);
  const auto jia = admitTrainingOffer(admission, PROVIDER_JIA, placement.context, block, roles);
  const auto yi = admitTrainingOffer(admission, PROVIDER_YI, placement.context, block, roles);

  BOOST_CHECK_EXCEPTION(placeTraining(placement.context, placement.roles, {jia, yi}),
    NativeNoFeasiblePlacement, [] (const NativeNoFeasiblePlacement& error) {
      return std::string(error.what()) ==
        "no distinct training Provider assignment authorizes every training shard and update "
        "receiver for 2 training replicas";
    });
}

BOOST_AUTO_TEST_CASE(PlacementAppliesFixedRoleToProviderMap)
{
  const auto placement = makePlacementWorld(2);
  const auto roles = placement.candidate.executionPlan.training->roles();
  const auto admission = trainingAdmissionFor({PROVIDER_JIA, PROVIDER_YI});
  const std::vector<std::string> receivers{PROVIDER_JIA, PROVIDER_YI};
  const auto block = trainingBlock(placement.binding, {0, 1}, receivers);
  const auto jia = admitTrainingOffer(admission, PROVIDER_JIA, placement.context, block, roles);
  const auto yi = admitTrainingOffer(admission, PROVIDER_YI, placement.context, block, roles);

  // The fixed map is authoritative: the reverse of the dynamic order is kept
  // instead of being re-optimised, and the identity binds the exact map.
  const std::map<std::string, std::string> fixedAssignment{
    {"trainer-0", PROVIDER_YI}, {"trainer-1", PROVIDER_JIA}};
  NativeFixedProviderPlacement fixed(fixedAssignment);
  BOOST_CHECK_EQUAL(fixed.identity().name, "native-fixed-provider-map");
  BOOST_CHECK_EQUAL(fixed.identity().version, "1");
  BOOST_CHECK(fixed.identity().configurationDigest.rfind("sha256:", 0) == 0);
  ExtensionControl control;
  const auto proposal = fixed.proposeRoles(placement.context, digestOf("spec294-ack-closed"),
                                           placement.roles, {jia, yi}, NOW_MS, control);
  BOOST_CHECK(proposal.providerByRole == fixedAssignment);
  BOOST_CHECK_EQUAL(proposal.strategy.name, "native-fixed-provider-map");
  BOOST_CHECK_EQUAL(proposal.roles.size(), 2U);
  BOOST_CHECK_NO_THROW(validateNativeRolePlacement(proposal, placement.roles, {jia, yi}, NOW_MS));

  // The same map is rejected when a Provider does not authorize the role's shard.
  // Only the second Provider authorizes shard 1, so the role that must read it
  // cannot be pinned to the first Provider.
  const auto partial = trainingBlock(placement.binding, {0}, receivers);
  const auto yiPartial = admitTrainingOffer(admission, PROVIDER_YI, placement.context,
                                            partial, roles);
  const std::map<std::string, std::string> deniedAssignment{
    {"trainer-0", PROVIDER_JIA}, {"trainer-1", PROVIDER_YI}};
  NativeFixedProviderPlacement denied(deniedAssignment);
  BOOST_CHECK_EXCEPTION(denied.proposeRoles(placement.context, digestOf("spec294-ack-closed"),
                                            placement.roles, {jia, yiPartial}, NOW_MS, control),
    NativeNoFeasiblePlacement, [] (const NativeNoFeasiblePlacement& error) {
      return std::string(error.what()) ==
        "fixed placement Provider /provider-yi does not authorize every training shard of role "
        "trainer-1";
    });

  // A missing role key fails explicitly instead of falling back to a search.
  const std::map<std::string, std::string> partialAssignment{{"trainer-0", PROVIDER_JIA}};
  NativeFixedProviderPlacement incomplete(partialAssignment);
  BOOST_CHECK_EXCEPTION(incomplete.proposeRoles(placement.context,
                                                digestOf("spec294-ack-closed"),
                                                placement.roles, {jia, yi}, NOW_MS, control),
    NativeNoFeasiblePlacement, [] (const NativeNoFeasiblePlacement& error) {
      return std::string(error.what()) == "fixed placement has no Provider for role trainer-1";
    });
}

BOOST_AUTO_TEST_CASE(TrainingChargeAgreesAcrossPlacementLeaseAndIncrement)
{
  const auto placement = makePlacementWorld(2);
  const auto& role = placement.roles.front();
  BOOST_REQUIRE(role.trainingBinding.has_value());

  const auto total = nativeTrainingRoleTotalCharge(role, role.backend);
  BOOST_REQUIRE(total.has_value());
  const auto lease = nativeLeaseResourceCharge(role, 1);
  const auto increment = trainingResourceIncrementForRole(*role.trainingBinding);
  const auto sealed = nativeTrainingRoleCharge(role);
  const auto baseline = detail::roleHostMemoryBytes(role.maxSourceBytes, role.maxAssembledBytes,
                                                    role.backend, role.requiredDeviceMemoryMb);
  BOOST_REQUIRE(baseline.has_value());

  // The sealed total is exactly the baseline material charge plus the sealed
  // training increment, with the host >= staging floor applied.
  const auto expectedStaging = role.maxAssembledBytes + increment.trainingStagingBytes;
  const auto expectedHost = std::max(*baseline + increment.trainingHostBytes, expectedStaging);
  BOOST_CHECK_EQUAL(total->stagingBytes, expectedStaging);
  BOOST_CHECK_EQUAL(total->hostBytes, expectedHost);
  BOOST_CHECK(total->hostBytes >= total->stagingBytes);

  // Placement, the lease proof and the sealed role view charge the same bytes.
  BOOST_CHECK_EQUAL(lease.hostBytes, total->hostBytes);
  BOOST_CHECK_EQUAL(lease.stagingBytes, total->stagingBytes);
  BOOST_CHECK_EQUAL(sealed.hostBytes, increment.trainingHostBytes);
  BOOST_CHECK_EQUAL(sealed.stagingBytes, increment.trainingStagingBytes);
  BOOST_CHECK_EQUAL(lease.cpuMillicores, 1000U);
  BOOST_CHECK(lease.deviceMemoryMiB.empty());

  // The role binding's sealed increment is the spec/geometry recomputation.
  const auto& plan = *placement.candidate.executionPlan.training;
  const auto recomputed = trainingResourceIncrement(plan.spec, plan.geometry);
  BOOST_CHECK_EQUAL(increment.trainingHostBytes, recomputed.trainingHostBytes);
  BOOST_CHECK_EQUAL(increment.trainingStagingBytes, recomputed.trainingStagingBytes);
  BOOST_CHECK_EQUAL(role.trainingBinding->trainingHostBytes, recomputed.trainingHostBytes);
  BOOST_CHECK_EQUAL(role.trainingBinding->trainingStagingBytes, recomputed.trainingStagingBytes);
}

BOOST_AUTO_TEST_CASE(ProviderCapacityExactlyAtTheChargeIsAdmitted)
{
  const auto placement = makePlacementWorld(1);
  const auto& role = placement.roles.front();
  const auto charge = nativeTrainingRoleTotalCharge(role, role.backend);
  BOOST_REQUIRE(charge.has_value());

  const auto admission = trainingAdmissionFor({PROVIDER_JIA});
  const auto block = trainingBlock(placement.binding, {0}, {PROVIDER_JIA});
  const auto offer = admitTrainingOffer(admission, PROVIDER_JIA, placement.context, block,
                                        {"trainer-0"});

  auto exact = placement.context;
  attachCapacitySnapshot(exact, {offer}, charge->hostBytes, charge->stagingBytes);
  const auto proposal = placeTraining(exact, placement.roles, {offer});
  BOOST_CHECK_EQUAL(proposal.providerByRole.at("trainer-0"), PROVIDER_JIA);

  auto short_ = placement.context;
  attachCapacitySnapshot(short_, {offer}, charge->hostBytes - 1, charge->stagingBytes);
  BOOST_CHECK_EXCEPTION(placeTraining(short_, placement.roles, {offer}),
    NativeNoFeasiblePlacement, [] (const NativeNoFeasiblePlacement& error) {
      return std::string(error.what()).find("firstShortfall=host_bytes") != std::string::npos;
    });
}

BOOST_AUTO_TEST_CASE(ChargeRejectsMissingBindingAndZeroIncrement)
{
  const auto placement = makePlacementWorld(2);
  auto role = placement.roles.front();
  BOOST_REQUIRE(role.trainingBinding.has_value());

  // A role without a sealed training binding cannot be charged as a training role.
  auto unbound = role;
  unbound.trainingBinding.reset();
  BOOST_CHECK_EXCEPTION(nativeTrainingRoleCharge(unbound), std::invalid_argument,
    [] (const std::invalid_argument& error) {
      return std::string(error.what()) == "role has no training binding";
    });

  // A zeroed sealed increment contradicts the recomputed lower bound.
  auto zeroed = role;
  zeroed.trainingBinding->trainingHostBytes = 0;
  zeroed.trainingBinding->trainingStagingBytes = 0;
  BOOST_CHECK_EXCEPTION(nativeTrainingRoleCharge(zeroed), std::invalid_argument,
    [] (const std::invalid_argument& error) {
      return std::string(error.what()) ==
        "training role resource increment differs from its computation table";
    });
  BOOST_CHECK_THROW(nativeTrainingRoleTotalCharge(zeroed, zeroed.backend), std::invalid_argument);
  BOOST_CHECK_THROW(nativeLeaseResourceCharge(zeroed, 1), std::invalid_argument);

  // The unmodified role still charges.
  BOOST_CHECK_NO_THROW(nativeTrainingRoleCharge(role));
}

BOOST_AUTO_TEST_CASE(SelectionWireCarriesTrainingTemplateAndRoleBinding)
{
  const auto placement = makePlacementWorld(2);
  const auto& plan = *placement.candidate.executionPlan.training;

  // The sealed template round-trips through the Selection template wire.
  const auto templateWire = nativeTrainingPlanJson(plan);
  const auto decodedPlan = nativeTrainingPlanFromJson(templateWire);
  BOOST_CHECK_EQUAL(planDigestOf(decodedPlan), planDigestOf(plan));

  for (const auto& role : placement.roles) {
    BOOST_REQUIRE(role.trainingBinding.has_value());
    const auto wire = nativeSelectionRoleV3ToJson(role);
    const auto decoded = nativeSelectionRoleV3FromJson(wire, role.role);
    BOOST_REQUIRE(decoded.trainingBinding.has_value());
    BOOST_CHECK_EQUAL(decoded.trainingBinding->canonicalJson(),
                      role.trainingBinding->canonicalJson());
    BOOST_CHECK_EQUAL(decoded.role, role.role);
    BOOST_CHECK_EQUAL(decoded.rank, 0U);
    BOOST_CHECK_EQUAL(decoded.backend, role.backend);
    BOOST_CHECK_EQUAL(decoded.artifactDigest, role.artifactDigest);
    BOOST_CHECK_EQUAL(decoded.recipeDigest, role.recipeDigest);
    BOOST_CHECK(decoded.nodeIndices == role.nodeIndices);
    BOOST_CHECK_EQUAL(decoded.expectedInputs.size(), role.expectedInputs.size());
    BOOST_CHECK_EQUAL(decoded.expectedOutputs.size(), role.expectedOutputs.size());

    // The legacy Selection decoder must retain the two reserved restore buffers.
    auto restoring = role;
    auto& binding = *restoring.trainingBinding;
    binding.restoreBytes = 4096;
    binding.trainingHostBytes += 2 * binding.restoreBytes;
    binding.trainingStagingBytes += 2 * binding.restoreBytes;
    const auto restoreWire = nativeSelectionRoleV3ToJson(restoring);
    const auto restored = nativeSelectionRoleV3FromJson(restoreWire, role.role);
    BOOST_REQUIRE(restored.trainingBinding);
    BOOST_CHECK_EQUAL(restored.trainingBinding->canonicalJson(), binding.canonicalJson());
    auto invalid = nativeParseJson(restoreWire);
    invalid["training_binding"]["restore_bytes"] = 0;
    BOOST_CHECK_THROW(nativeSelectionRoleV3FromJson(nativeCanonicalJson(invalid), role.role),
                      std::invalid_argument);

    // A role wire without the sealed binding decodes to an ordinary role.
    auto stripped = nativeParseJson(wire);
    stripped.erase("training_binding");
    const auto unbound = nativeSelectionRoleV3FromJson(nativeCanonicalJson(stripped), role.role);
    BOOST_CHECK(!unbound.trainingBinding.has_value());

    // An unknown field inside the sealed binding is rejected.
    auto extended = nativeParseJson(wire);
    extended["training_binding"]["extra"] = 1;
    BOOST_CHECK_EXCEPTION(
      nativeSelectionRoleV3FromJson(nativeCanonicalJson(extended), role.role),
      std::invalid_argument, [] (const std::invalid_argument& error) {
        return std::string(error.what()) == "training role binding field cover is invalid";
      });
  }

  // The coordinator is the only terminal response owner of the sealed candidate.
  BOOST_CHECK_EQUAL(placement.candidate.resultEgressRole, "trainer-0");
  auto rerouted = placement.candidate;
  rerouted.resultEgressRole = "trainer-1";
  BOOST_CHECK_EXCEPTION(rerouted.validate(placement.world.graph), std::invalid_argument,
    [] (const std::invalid_argument& error) {
      return std::string(error.what()) == "split candidate ingress/egress role is undeclared";
    });
}

BOOST_AUTO_TEST_CASE(SelectionDecoderRejectsTamperedTrainingTemplate)
{
  const auto templateWire = nativeTrainingPlanJson(buildSyncDpPlan(4));

  // The production decoder never rejects the sealed template itself; it fails
  // only on the Selection role material this minimal root does not carry.
  {
    std::istringstream input(selectionWireWithTemplate(templateWire, false));
    std::string message;
    try {
      nativeSelectionProjectionV3FromJson(input, "trainer-0");
    }
    catch (const std::exception& error) {
      message = error.what();
    }
    BOOST_CHECK(message.find("training plan") == std::string::npos);
    BOOST_CHECK(message.find("training template") == std::string::npos);
  }

  // A tampered reader endpoint inside the Selection template is rejected.
  auto tamperedReader = templateWire;
  tamperedReader["edges"][0]["readers"][0] = "trainer-0";
  {
    std::istringstream input(selectionWireWithTemplate(tamperedReader, false));
    BOOST_CHECK_EXCEPTION(nativeSelectionProjectionV3FromJson(input, "trainer-0"),
      std::invalid_argument, [] (const std::invalid_argument& error) {
        return std::string(error.what()) == "training plan edge reader is invalid";
      });
  }

  // A tampered writer endpoint inside the Selection template is rejected.
  auto tamperedWriter = templateWire;
  tamperedWriter["edges"][5]["writers"][0] = "trainer-2";
  {
    std::istringstream input(selectionWireWithTemplate(tamperedWriter, false));
    BOOST_CHECK_EXCEPTION(nativeSelectionProjectionV3FromJson(input, "trainer-0"),
      std::invalid_argument, [] (const std::invalid_argument& error) {
        return std::string(error.what()) == "training plan repeats a dependency triple";
      });
  }

  // A reordered sealed edge list changes the Selection template identity.
  auto reordered = templateWire;
  std::swap(reordered["edges"][0], reordered["edges"][1]);
  const auto sealed = nativeTrainingPlanFromJson(templateWire);
  const auto swapped = nativeTrainingPlanFromJson(reordered);
  BOOST_CHECK(planDigestOf(sealed) != planDigestOf(swapped));
}

BOOST_AUTO_TEST_CASE(SelectionRejectsStepTemplateCombinedWithTraining)
{
  const auto templateWire = nativeTrainingPlanJson(buildSyncDpPlan(2));
  std::istringstream input(selectionWireWithTemplate(templateWire, true));
  BOOST_CHECK_EXCEPTION(nativeSelectionProjectionV3FromJson(input, "trainer-0"),
    std::invalid_argument, [] (const std::invalid_argument& error) {
      return std::string(error.what()) ==
        "training Selection cannot combine a training template with a step template";
    });
}

BOOST_AUTO_TEST_SUITE_END()
