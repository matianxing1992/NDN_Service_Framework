// Spec 294 T003: the training branch of NativeProviderHandler.
//
// The suite drives the production Provider collaboration handler in-process
// (`makeNativeProviderCollaborationRuntime(...).handler(context, request)`) with
// a sealed single-replica training Selection, an admitted training request
// envelope and fixture-owned doubles for the training-graph runner, the
// Provider-local shard source and the Provider-local session factory. It never
// edits production code and never writes into the checkout.
//
// Boundaries that production rejects before the training branch is reached are
// asserted at their first failing boundary and reported as such; they are not
// claimed as coverage of the handler's own training guards.

#include "tests/boost-test.hpp"

#include "tests/fixtures/service-provider-test-access.hpp"
#include "tests/fixtures/spec294/training-plan-fixture.hpp"
#include "tests/unit-tests/generic-dynamic-api-fixture.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeModelRunner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderHandler.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestEnvelope.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-training-session.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/request-work-statistics.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-decision-log.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-plan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-program-material.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-provider-session.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-shard-reader.hpp"

#include <boost/test/unit_test.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace ndnsf::di::test {

namespace {

using namespace ndnsf::di;
using namespace ndnsf::di::training_fixture;

constexpr char PROVIDER[] = "/handler-test/provider";
constexpr char REQUESTER[] = "/handler-test/requester";
constexpr char REQUEST_ID[] = "/handler-test/request";
constexpr char SERVICE[] = "/Inference";
constexpr char ROLE[] = "trainer-0";
constexpr char ADAPTER_ID[] = "spec294-training-adapter";
constexpr char BOOT_ID[] = "handler-test-boot";
constexpr std::uint64_t PARAMETER_COUNT = 8;
constexpr std::uint64_t SAMPLE_CAPACITY = 64;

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

bool
contains(const std::string& text, const std::string& needle)
{
  return text.find(needle) != std::string::npos;
}

/** Raw FP32 bundle; the local training executor reads it through its plain
 *  per-name scope path, so no tensor-bundle framing is involved. */
TensorBundle
floatBundle(const std::string& name, const std::vector<float>& values)
{
  TensorBundle bundle;
  bundle.name = name;
  bundle.payload.resize(values.size() * sizeof(float));
  if (!values.empty()) {
    std::memcpy(bundle.payload.data(), values.data(), bundle.payload.size());
  }
  return bundle;
}

/** One sealed role contract for a single-replica training role. */
NativeSelectionRoleV3
makeTrainingRoleContract(const NativeTrainingRoleBindingV1& binding)
{
  NativeSelectionRoleV3 role;
  role.role = ROLE;
  role.selectedRole = ROLE;
  role.rank = 0;
  role.roleKind = "COMPONENT_SET";
  role.layerBegin = 0;
  role.layerEnd = 0;
  role.backend = "onnxruntime-cpu";
  role.artifactDigest = digestOf("handler-artifact");
  role.recipeDigest = digestOf("handler-recipe");
  role.adapterId = ADAPTER_ID;
  role.adapterVersion = "1";
  role.modelManifestDigest = digestOf("handler-manifest");
  role.artifactProfileDigest = digestOf("handler-artifact-profile");
  role.graphDigest = digestOf("handler-graph");
  role.canonicalInitializerDigest = digestOf("handler-initializer");
  role.adapterDescriptorDigest = digestOf("handler-adapter-descriptor");
  role.assemblerDescriptorDigest = digestOf("handler-assembler-descriptor");
  role.backendAbi = "spec294-training-abi-v1";
  role.nodeIndices = {0, 1};
  role.expectedInputs = {{"X", "float32", {std::int64_t{1}}}};
  role.expectedOutputs = {{"Y", "float32", {std::int64_t{1}}}};
  role.precision = "fp32";
  role.quantization = "none";
  role.layout = "row-major";
  role.padding = "none";
  // Plaintext protection keeps the case on the Provider side of the boundary:
  // no protected runtime or grant transport is involved.
  role.protectionEpoch = "plaintext-v1";
  role.maxSourceBytes = 1ULL << 20;
  role.maxAssembledBytes = 1ULL << 20;
  role.maxNodes = 8;
  role.trainingBinding = binding;
  return role;
}

/** Training-graph runner double. It answers the local training executor with a
 *  finite scalar loss and one finite gradient per sealed parameter port. */
class StubTrainingGraphRunner final : public NativeModelRunner
{
public:
  StubTrainingGraphRunner(TrainingLayout layout, ExecutionEvidence evidence)
    : m_layout(std::move(layout))
    , m_evidence(std::move(evidence))
  {
  }

  std::map<std::string, TensorBundle>
  run(const RoleExecutionContext&) override
  {
    std::map<std::string, TensorBundle> outputs;
    outputs.emplace(m_layout.lossOutput, floatBundle(m_layout.lossOutput, {0.5f}));
    for (const auto& port : m_layout.parameters) {
      const auto elements = port.shape.empty() ? std::size_t{0}
        : static_cast<std::size_t>(port.shape.front());
      outputs.emplace(port.gradientOutput,
                      floatBundle(port.gradientOutput, std::vector<float>(elements, 0.25f)));
    }
    return outputs;
  }

  std::optional<ExecutionEvidence>
  executionEvidenceSnapshot() const override
  {
    return m_evidence;
  }

private:
  TrainingLayout m_layout;
  ExecutionEvidence m_evidence;
};

class StubRunnerFactory final : public NativeModelRunnerFactory
{
public:
  StubRunnerFactory(TrainingLayout layout, ExecutionEvidence evidence,
                    std::shared_ptr<std::atomic<unsigned>> creations)
    : m_layout(std::move(layout))
    , m_evidence(std::move(evidence))
    , m_creations(std::move(creations))
  {
  }

  std::shared_ptr<NativeModelRunner>
  create(const NativeModelRunnerSpec&) const override
  {
    m_creations->fetch_add(1);
    return std::make_shared<StubTrainingGraphRunner>(m_layout, m_evidence);
  }

private:
  TrainingLayout m_layout;
  ExecutionEvidence m_evidence;
  std::shared_ptr<std::atomic<unsigned>> m_creations;
};

/** Provider-local shard source double. It never touches the filesystem. */
class StubShardSource final : public NativeTrainingShardSource
{
public:
  enum class Mode
  {
    /** A reader bound to the sealed identity with enough samples. */
    Valid,
    /** A reader whose version and digest differ from the sealed identity. */
    Mismatched,
    /** No reader and a load that never settles. */
    Parking,
  };

  StubShardSource(Mode mode, NativeTrainingGeometryV1 geometry, std::uint64_t samples)
    : m_mode(mode)
    , m_geometry(geometry)
    , m_samples(samples)
  {
  }

  NativeTrainingShardLoad
  load(const NativeTrainingShardIdentityV1& shard) const override
  {
    m_loads->fetch_add(1);
    if (m_mode == Mode::Parking) {
      auto promise = std::make_shared<std::promise<void>>();
      std::lock_guard<std::mutex> lock(m_mutex);
      m_promises.push_back(promise);
      return NativeTrainingShardLoad{std::nullopt, promise->get_future().share()};
    }
    // Both reading modes return an otherwise valid shard reader, so the only
    // difference is the identity it carries: the session must reject a foreign
    // version/digest before it reads a single sample. An empty reader would be
    // refused by the reader constructor itself, which is a different boundary.
    std::vector<TrainingSample> samples;
    samples.reserve(static_cast<std::size_t>(m_samples));
    for (std::uint64_t index = 0; index < m_samples; ++index) {
      TrainingSample sample;
      sample.features.assign(static_cast<std::size_t>(m_geometry.featureWidth), 0.5f);
      sample.labels.assign(static_cast<std::size_t>(m_geometry.labelWidth), 1.0f);
      samples.push_back(std::move(sample));
    }
    const bool foreign = m_mode == Mode::Mismatched;
    TrainingShardReader reader(std::move(samples),
                               static_cast<std::size_t>(m_geometry.featureWidth),
                               static_cast<std::size_t>(m_geometry.labelWidth),
                               static_cast<std::size_t>(m_geometry.sampleCapacity),
                               foreign ? std::string("v-other") : shard.version,
                               foreign ? digestOf("handler-foreign-shard") : shard.digest);
    return NativeTrainingShardLoad{std::move(reader), {}};
  }

  unsigned
  loads() const noexcept
  {
    return m_loads->load();
  }

private:
  Mode m_mode;
  NativeTrainingGeometryV1 m_geometry;
  std::uint64_t m_samples;
  std::shared_ptr<std::atomic<unsigned>> m_loads = std::make_shared<std::atomic<unsigned>>(0);
  mutable std::mutex m_mutex;
  mutable std::vector<std::shared_ptr<std::promise<void>>> m_promises;
};

/** What one handler invocation did and reported. */
struct Outcome
{
  bool statisticsObserved = false;
  NativeWorkStatisticsSnapshot work;
  std::string failureReason;
  unsigned preparationCalls = 0;
  unsigned runnerCreations = 0;
  unsigned sessionFactoryCalls = 0;
  unsigned shardLoads = 0;
  unsigned reusePublications = 0;
  bool durableDecision = false;
  std::vector<ndn_service_framework::CollaborationMemberStatus> trainingStatuses;
  /** Newest training report the Provider retained for this key after the
   *  invocation. A member status is keyed by (role, operation id) and only the
   *  newest status per key is retained, so this is the authoritative report. */
  std::optional<ndn_service_framework::CollaborationMemberStatus> retained;
  /** Every phase the training progress sink reported, in order. */
  std::vector<std::string> phases;
  /** `failure_boundary` of every `failed` progress report, in order. */
  std::vector<std::string> failureBoundaries;
  std::chrono::milliseconds elapsed{0};
};

/** Diagnostic only: it makes the first failing boundary visible in the log. */
std::string
describe(const Outcome& outcome)
{
  std::ostringstream text;
  text << "handler outcome: statistics=" << (outcome.statisticsObserved ? "yes" : "no")
       << " failureReason='" << outcome.failureReason << "'"
       << " preparation=" << outcome.preparationCalls
       << " runnerCreations=" << outcome.runnerCreations
       << " sessionFactory=" << outcome.sessionFactoryCalls
       << " shardLoads=" << outcome.shardLoads
       << " reusePublications=" << outcome.reusePublications
       << " elapsedMs=" << outcome.elapsed.count()
       << " phases=[";
  for (const auto& phase : outcome.phases) {
    text << phase << ',';
  }
  text << "] failureBoundaries=[";
  for (const auto& boundary : outcome.failureBoundaries) {
    text << '\'' << boundary << '\'' << ',';
  }
  text << "] retained=";
  if (outcome.retained) {
    text << "sequence " << outcome.retained->sequence << " state " << outcome.retained->state;
  }
  else {
    text << "none";
  }
  return text.str();
}

struct Options
{
  std::uint64_t replicas = 1;
  bool deliverMaterial = true;
  bool withTrainingConfig = true;
  std::string grantRequester = REQUESTER;
  bool withSessionFactory = true;
  bool withStepTemplate = false;
  bool foreignPlanBinding = false;
  bool expiredAuthority = false;
  bool expiredDeadline = false;
  std::chrono::milliseconds workHorizon{2000};
  std::uint64_t maxProgramMaterialBytes = 64ULL << 20;
  enum class Session
  {
    Production,
    Null,
    PlainRunner,
    WrongRole,
    WrongPlan,
    WrongRequest,
    WrongAttempt,
    WrongAdapter,
  };
  Session session = Session::Production;
  StubShardSource::Mode shards = StubShardSource::Mode::Valid;
};

/** One fixture-owned handler invocation. */
class HandlerHarness
{
public:
  HandlerHarness()
  {
    namespace fs = std::filesystem;
    static std::atomic<unsigned> sequence{0};
    m_root = fs::temp_directory_path() /
      ("ndnsf-di-training-handler-" + std::to_string(++sequence) + "-" +
       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(m_root);
  }

  ~HandlerHarness()
  {
    std::error_code ignored;
    std::filesystem::remove_all(m_root, ignored);
  }

  Outcome
  run(const Options& options)
  {
    using namespace ndn_service_framework;
    Outcome outcome;

    // ---- sealed training identity -------------------------------------
    const auto spec = makeSyncDpSpec(options.replicas, 1, 1);
    const auto geometry = makeTrainingGeometry(PARAMETER_COUNT, SAMPLE_CAPACITY);
    const auto sizes = makeParameterByteSizes(PARAMETER_COUNT);
    const auto requestBinding = makeTrainingBinding(REQUESTER, spec, geometry, sizes);
    const auto plan = buildNativeTrainingPlanV1(spec, geometry,
      requestBinding.programDigest, requestBinding.layoutDigest,
      requestBinding.initializerDigest, requestBinding.frozenBaseDigest,
      requestBinding.trainingSourceDigest, requestBinding.trainingGraphDigest, sizes);
    const auto roleBinding = nativeTrainingRoleBindingFor(plan, 0);
    const auto planDigest = planDigestOf(plan);
    const auto material = makeTrainingProgramMaterial(geometry, sizes);
    const auto program = makeFixtureTrainingProgram(geometry, sizes);

    // ---- sealed Selection ---------------------------------------------
    const auto role = makeTrainingRoleContract(roleBinding);
    NativeSelectionProjectionV3 projection;
    projection.provider = PROVIDER;
    projection.requestId = REQUEST_ID;
    projection.attempt = 1;
    projection.planCoreDigest = digestOf("handler-plan-core");
    projection.planDigest = digestOf("handler-selection-plan");
    projection.ackClosedDigest = digestOf("handler-ack-closed");
    projection.offerDigest = digestOf("handler-offer");
    projection.securityPolicySnapshotDigest = digestOf("handler-policy");
    // deadlineMs is an absolute epoch deadline; a role whose Selection deadline
    // already passed must fail fast, so give the fixture a live one.
    projection.deadlineMs = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count()) + 120000;
    projection.selectedRole = role;
    projection.assembly = role;
    projection.executionRole.roleId = ROLE;
    projection.executionRole.stageId = ROLE;
    projection.executionRole.rank = 0;
    projection.executionRole.layerBegin = 0;
    projection.executionRole.layerEnd = 0;
    projection.executionRole.backend = role.backend;
    projection.executionRole.adapterId = role.adapterId;
    projection.executionRole.adapterVersion = role.adapterVersion;
    projection.dataflow.role = ROLE;
    projection.dataflow.requestId = REQUEST_ID;
    projection.dataflow.attempt = 1;
    projection.dataflow.planDigest = projection.planDigest;
    projection.dataflow.dataflowDigest = digestOf("handler-dataflow");
    projection.dataflow.terminalResponseOwner = true;
    projection.deviceBinding.mode = "CPU";
    projection.deviceBinding.provider = PROVIDER;
    projection.deviceBinding.role = ROLE;
    projection.deviceBinding.offerDigest = projection.offerDigest;
    projection.deviceBinding.topologyProfileDigest = digestOf("handler-topology");
    projection.deviceBinding.resourceSnapshotDigest = digestOf("handler-resources");
    projection.deviceBinding.resourceSequence = 1;
    projection.deviceBinding.sharingPolicy = "EXCLUSIVE_ROLE";
    projection.plan.version = 3;
    projection.plan.executionPolicy = "DATA_DRIVEN_V2";
    projection.plan.roles = plan.roles();
    projection.plan.dependencies = nativeTrainingDependenciesFor(plan);
    projection.plan.training = plan;

    auto selectionWire = nativeSelectionProjectionV3ToJson(projection);
    if (options.withStepTemplate) {
      auto root = nativeParseJson(selectionWire);
      root["step_template_v2"] = NativeJson{{"step_plan_version", NATIVE_STEP_PLAN_VERSION_V2},
        {"tensor_degree", 1}, {"stage_layout", NativeJson::array()},
        {"steps", NativeJson::array()}};
      selectionWire = nativeCanonicalJson(root);
    }
    else if (options.foreignPlanBinding) {
      // The sealed role contract names a plan this Selection does not carry.
      // Both role copies are rewritten so the decoder reaches its training
      // binding check instead of an assembly comparison.
      auto root = nativeParseJson(selectionWire);
      const auto foreign = digestOf("handler-foreign-plan");
      root["roles"][0]["training_binding"]["plan_digest"] = foreign;
      if (root.contains("assembly")) {
        root["assembly"]["training_binding"]["plan_digest"] = foreign;
      }
      selectionWire = nativeCanonicalJson(root);
    }
    else {
      // The production decoder must admit the sealed training Selection.
      std::istringstream input(selectionWire);
      const auto decoded = nativeSelectionProjectionV3FromJson(input, ROLE);
      const auto roleSpec = roleSpecFromSelectionProjectionV3(decoded, PROVIDER, 0);
      BOOST_REQUIRE(roleSpec.training != nullptr);
      BOOST_REQUIRE_EQUAL(planDigestOf(*roleSpec.training), planDigest);
      BOOST_REQUIRE_EQUAL(roleSpec.role, ROLE);
      BOOST_REQUIRE(roleSpec.steps == nullptr);
      BOOST_REQUIRE(roleSpec.inputs.empty());
      BOOST_REQUIRE(roleSpec.outputs.empty());
    }

    // ---- admitted training request ------------------------------------
    // `ndnsf-di-request-envelope-v3` is the automatic-onnx envelope: it must
    // carry `schema_version == 3`, `task.adapter == "automatic-onnx"` and an
    // `automatic_shape_seed` (NativeRequestEnvelope.cpp:206-221), and a training
    // request may carry no automatic shape seed
    // (NativeRequestEnvelope.cpp:274-283). A training request is therefore a v2
    // envelope with the V3 placement profile, exactly as the production
    // requester builds it (NativeRequestEnvelope.cpp:857-873, 1023-1044).
    NativeJson envelope{
      {"schema", "ndnsf-di-request-envelope-v2"}, {"schema_version", 2},
      {"request_id", REQUEST_ID}, {"attempt", 1},
      {"task", NativeJson{{"adapter", ADAPTER_ID}, {"placement_profile", "DI_PLACEMENT_V3"}}}};
    if (options.deliverMaterial) {
      envelope["training"] = nativeParseJson(requestBinding.canonicalJson());
      envelope["training_program"] = material;
    }
    const auto requestWire = nativeCanonicalJson(envelope);

    // ---- handler configuration ----------------------------------------
    ExecutionEvidence evidence;
    evidence.providerName = PROVIDER;
    evidence.providerBootId = BOOT_ID;
    evidence.runtimeVersion = "handler-test-runtime";
    evidence.modelDigest = digestOf("handler-model");
    evidence.planDigest = projection.planDigest;
    evidence.runnerKind = RunnerKind::OnnxRuntimeCpu;
    evidence.realCompute = true;
    evidence.deviceKind = "cpu";
    evidence.deviceId = "0";
    evidence.roles = {ROLE};
    evidence.artifactDigests = {{ROLE, role.artifactDigest}};
    evidence.loadCompleted = true;
    evidence.warmupCompleted = true;
    evidence.createdAtMs = 1;

    auto creations = std::make_shared<std::atomic<unsigned>>(0);
    auto preparationCalls = std::make_shared<std::atomic<unsigned>>(0);
    auto sessionCalls = std::make_shared<std::atomic<unsigned>>(0);
    auto reusePublications = std::make_shared<std::atomic<unsigned>>(0);
    auto shardSource = std::make_shared<StubShardSource>(
      options.shards, geometry, spec.roles.front().shard.count);

    NativeProviderHandlerConfig config;
    config.executionPolicy = "DATA_DRIVEN_V2";
    config.plan.version = 3;
    config.plan.executionPolicy = "DATA_DRIVEN_V2";
    config.plan.roles = {ROLE};
    config.planDigest = projection.planDigest;
    config.localProviderName = PROVIDER;
    config.providerBootId = BOOT_ID;
    config.finalResponseScope = "final-response";
    config.assignment.providerByRole = {{ROLE, PROVIDER}};
    config.runnerFactory = std::make_shared<StubRunnerFactory>(
      program.layout(), evidence, creations);
    const auto modelPath = (m_root / "model.onnx").string();
    {
      std::ofstream(modelPath).flush();
    }
    config.runnerPreparationFactory =
      [preparationCalls, modelPath] (auto&, const NativeSelectionProjectionV3& selected,
                                     const std::shared_ptr<ProtectedRuntime>&)
        -> NativeModelRunnerSpec {
        preparationCalls->fetch_add(1);
        const auto& assembly = selected.assemblyContract();
        NativeModelRunnerSpec runnerSpec;
        runnerSpec.role = assembly.selectedRole;
        runnerSpec.kind = "onnx-model";
        runnerSpec.backend = assembly.backend;
        runnerSpec.path = modelPath;
        runnerSpec.metadata = {
          {"fragmentDigest", assembly.artifactDigest},
          {"recipeDigest", assembly.recipeDigest},
          {"modelManifestDigest", assembly.modelManifestDigest},
          {"artifactProfileDigest", assembly.artifactProfileDigest},
          {"graphDigest", assembly.graphDigest},
          {"canonicalInitializerDigest", assembly.canonicalInitializerDigest},
          {"adapterDescriptorDigest", assembly.adapterDescriptorDigest},
          {"assemblerDescriptorDigest", assembly.assemblerDescriptorDigest},
          {"backendAbi", assembly.backendAbi},
          {"precision", assembly.precision},
          {"quantization", assembly.quantization},
          {"layout", assembly.layout},
          {"padding", assembly.padding},
          {"maxSourceBytes", std::to_string(assembly.maxSourceBytes)},
          {"maxAssembledBytes", std::to_string(assembly.maxAssembledBytes)},
          {"maxNodes", std::to_string(assembly.maxNodes)}};
        return runnerSpec;
      };
    config.runnerReusePublisher =
      [reusePublications] (const NativeSelectionProjectionV3&,
                           const std::shared_ptr<ProtectedRuntime>&,
                           const std::shared_ptr<NativeModelRunner>&) {
        reusePublications->fetch_add(1);
      };
    if (options.withTrainingConfig) {
      NativeTrainingProviderConfig training;
      training.shardPermissions.push_back({options.grantRequester, roleBinding.programDigest,
        roleBinding.trainingSourceDigest, roleBinding.trainingGraphDigest, roleBinding.shards, {}});
      training.shardPermissions.front().validate();
      training.maxProgramMaterialBytes = options.maxProgramMaterialBytes;
      training.decisionLogDirectory = m_root / "decisions";
      training.decisionRequestValidityMs = 120000;
      training.decisionReplayWindowMs = 1000;
      training.decisionMaxRecords = spec.steps.size();
      config.training = training;
    }
    if (options.withSessionFactory) {
      const auto otherPlan = buildNativeTrainingPlanV1(makeSyncDpSpec(2, 1, 1), geometry,
        requestBinding.programDigest, requestBinding.layoutDigest,
        requestBinding.initializerDigest, requestBinding.frozenBaseDigest,
        requestBinding.trainingSourceDigest, requestBinding.trainingGraphDigest, sizes);
      const auto foreignPlan = buildNativeTrainingPlanV1(spec, geometry,
        requestBinding.programDigest, requestBinding.layoutDigest,
        requestBinding.initializerDigest, requestBinding.frozenBaseDigest,
        requestBinding.trainingSourceDigest, digestOf("handler-foreign-graph"), sizes);
      config.trainingSessionPreparationFactory =
        [sessionCalls, shardSource, material, otherPlan, foreignPlan, options,
         training = config.training]
        (NativeTrainingRoleAdmission admission) -> std::shared_ptr<NativeModelRunner> {
          sessionCalls->fetch_add(1);
          if (options.session == Options::Session::Null) {
            return nullptr;
          }
          if (options.session == Options::Session::PlainRunner) {
            return admission.trainingRunner;
          }
          if (options.session == Options::Session::Production) {
            admission.shards = shardSource;
            return makeNativeTrainingSessionRunner(std::move(admission), training.value());
          }
          // Every mismatch case builds its own session so that exactly one
          // sealed binding field differs from the handler's expectation.
          NativeTrainingSession::Admission sessionAdmission;
          sessionAdmission.program = decodeTrainingProgramMaterial(material);
          sessionAdmission.trainingRunner = admission.trainingRunner;
          sessionAdmission.shards = shardSource;
          sessionAdmission.requestId = admission.requestId;
          sessionAdmission.attemptEpoch = admission.attemptEpoch;
          sessionAdmission.adapterId = admission.adapterId;
          sessionAdmission.role = admission.role;
          sessionAdmission.plan = admission.plan;
          sessionAdmission.binding = admission.binding;
          switch (options.session) {
            case Options::Session::WrongRole: {
              // A second sealed plan whose role 1 is a distinct logical role.
              // Its plan digest necessarily differs too, because the sealed
              // role names are part of the plan.
              sessionAdmission.plan = std::make_shared<const NativeTrainingPlanV1>(otherPlan);
              sessionAdmission.binding = nativeTrainingRoleBindingFor(otherPlan, 1);
              sessionAdmission.role = "trainer-1";
              break;
            }
            case Options::Session::WrongPlan: {
              sessionAdmission.plan = std::make_shared<const NativeTrainingPlanV1>(foreignPlan);
              sessionAdmission.binding = nativeTrainingRoleBindingFor(foreignPlan, 0);
              break;
            }
            case Options::Session::WrongRequest:
              sessionAdmission.requestId = "/handler-test/other-request";
              break;
            case Options::Session::WrongAttempt:
              sessionAdmission.attemptEpoch = admission.attemptEpoch + 1;
              break;
            case Options::Session::WrongAdapter:
              sessionAdmission.adapterId = "spec294-other-adapter";
              break;
            default:
              break;
          }
          auto session = std::make_shared<NativeTrainingSession>(std::move(sessionAdmission));
          return std::make_shared<NativeTrainingSessionRunner>(std::move(session));
        };
    }
    config.requestStatisticsObserver =
      std::make_shared<std::function<void(const NativeRequestStatistics&)>>(
        [&outcome] (const NativeRequestStatistics& statistics) {
          outcome.statisticsObserved = true;
          if (statistics.workStatistics)
            outcome.work = statistics.workStatistics->snapshot();
          outcome.failureReason = statistics.failureReason;
        });

    // ---- Provider, assignment and invocation ---------------------------
    auto runtime = makeNativeProviderCollaborationRuntime(std::move(config));

    const auto providerCert = ndn_service_framework::test::makeRsaIdentity(
      m_keyChain, ndn::Name(PROVIDER));
    const auto authorityCert = ndn_service_framework::test::makeRsaIdentity(
      m_keyChain, ndn::Name("/handler-test/authority"));
    ndn_service_framework::test::IsolatedTestTrust trust{providerCert, authorityCert};
    ndn_service_framework::test::LocalServiceProvider provider(
      m_face, ndn::Name("/handler-test"), providerCert, authorityCert, trust.schemaPath());

    RequestMessage request;
    ndn::Buffer requestPayload(requestWire.begin(), requestWire.end());
    request.setPayload(requestPayload, requestPayload.size());
    request.setUserToken("0123456789abcdef0123456789abcdef");

    ndn::Buffer assignmentPayload(selectionWire.begin(), selectionWire.end());
    ServiceProvider::CollaborationAssignment assignment;
    assignment.role = ROLE;
    assignment.service = ndn::Name(SERVICE);
    assignment.assignmentPayload = assignmentPayload;
    assignment.assignedArtifact = ndn::Name("/handler-test/artifact");
    assignment.selectionDigest = nativePlanningDigest(selectionWire);
    if (options.expiredDeadline) {
      assignment.workDeadline = std::chrono::steady_clock::now() - std::chrono::seconds(1);
    }
    else {
      assignment.workDeadline = std::chrono::steady_clock::now() + options.workHorizon;
    }
    assignment.workCurrent = [expired = options.expiredAuthority] { return !expired; };

    ndn_service_framework::ServiceProviderTestAccess::recordSelectionReceived(
      provider, assignment.selectionDigest, ndn::Name(SERVICE), ndn::Name(REQUEST_ID));

    ServiceProvider::CollaborationContext context(provider, ndn::Name(REQUESTER),
                                                  ndn::Name(REQUEST_ID), request, assignment);

    const auto started = std::chrono::steady_clock::now();
    auto done = std::async(std::launch::async, [&] { runtime.handler(context, request); });
    // A member status is keyed by (role, operation id) and only the newest
    // status per key is retained, so the intermediate phases are observable
    // only while the invocation is still running. Sample the Provider's own
    // status store concurrently and keep every distinct training report; the
    // newest retained report is read once more after the invocation.
    std::set<std::uint64_t> observedSequences;
    const auto sample = [&] {
      const auto status = provider.getSelectionExecutionStatus(assignment.selectionDigest);
      if (!status) return;
      for (const auto& member : status->memberStatuses) {
        if (member.operation != "training") continue;
        if (!observedSequences.insert(member.sequence).second) continue;
        outcome.trainingStatuses.push_back(member);
      }
    };
    const auto hardLimit = started + std::chrono::seconds(60);
    while (done.wait_for(std::chrono::milliseconds(1)) != std::future_status::ready) {
      sample();
      if (std::chrono::steady_clock::now() >= hardLimit) {
        // A parked training role must still be bounded by the admitted work
        // horizon; revoking authority is the last resort for an unbounded wait.
        context.revokeCurrentWorkAuthority();
        BOOST_REQUIRE(done.wait_for(std::chrono::seconds(60)) == std::future_status::ready);
        break;
      }
    }
    sample();
    done.get();
    outcome.elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - started);

    outcome.preparationCalls = preparationCalls->load();
    outcome.runnerCreations = creations->load();
    outcome.sessionFactoryCalls = sessionCalls->load();
    outcome.shardLoads = shardSource->loads();
    outcome.reusePublications = reusePublications->load();
    if (std::filesystem::exists(m_root / "decisions")) {
      TrainingDecisionLog::Options log;
      log.directory = m_root / "decisions";
      log.maxRecords = plan.totalSteps();
      const TrainingDecisionLog reopened(std::move(log));
      outcome.durableDecision = reopened.lookup({roleBinding.planDigest, REQUEST_ID, 1, 1}) ==
                                TrainingDecisionLookup::Decided;
    }
    if (const auto status = provider.getSelectionExecutionStatus(assignment.selectionDigest)) {
      for (const auto& member : status->memberStatuses) {
        if (member.operation != "training") continue;
        outcome.retained = member;
        if (observedSequences.insert(member.sequence).second) {
          outcome.trainingStatuses.push_back(member);
        }
      }
    }
    for (const auto& member : outcome.trainingStatuses) {
      const auto details = nativeParseJson(
        std::string(member.detailsPayload.begin(), member.detailsPayload.end()));
      outcome.phases.push_back(details.at("phase").get<std::string>());
      if (outcome.phases.back() == "failed") {
        outcome.failureBoundaries.push_back(details.value("failure_boundary", std::string{}));
      }
    }
    // Diagnostic only; it never participates in an assertion.
    BOOST_TEST_MESSAGE(describe(outcome));
    return outcome;
  }

private:
  ndn::security::KeyChain m_keyChain{"pib-memory:", "tpm-memory:"};
  ndn::DummyClientFace m_face{m_keyChain};
  std::filesystem::path m_root;
};

std::vector<std::string>
trainingPhases(const Outcome& outcome)
{
  return outcome.phases;
}

std::size_t
countPhase(const Outcome& outcome, const std::string& phase)
{
  std::size_t count = 0;
  for (const auto& observed : trainingPhases(outcome)) {
    if (observed == phase) {
      ++count;
    }
  }
  return count;
}

/** The progress sink's sequence must never repeat or move backwards. */
bool
sequencesStrictlyIncrease(const Outcome& outcome)
{
  for (std::size_t index = 1; index < outcome.trainingStatuses.size(); ++index) {
    if (outcome.trainingStatuses[index].sequence <=
        outcome.trainingStatuses[index - 1].sequence) {
      return false;
    }
  }
  return true;
}

/** Every observed report must be a training progress report of this role and
 *  request, whatever phase it carries. */
bool
everyObservedReportIsTrainingProgress(const Outcome& outcome)
{
  for (const auto& member : outcome.trainingStatuses) {
    if (member.detailsSchema != "ndnsf-di-training-progress-v1" ||
        member.operation != "training" || member.role != ROLE || member.attempt != 1 ||
        member.epoch != 1 || member.sequence == 0) {
      return false;
    }
    const auto details = nativeParseJson(
      std::string(member.detailsPayload.begin(), member.detailsPayload.end()));
    if (details.at("schema").get<std::string>() != "ndnsf-di-training-progress-v1" ||
        details.at("role").get<std::string>() != ROLE ||
        details.at("request_id").get<std::string>() != REQUEST_ID) {
      return false;
    }
  }
  return true;
}

/** The retained report's canonical details. */
NativeJson
retainedDetails(const Outcome& outcome)
{
  BOOST_REQUIRE(outcome.retained.has_value());
  return nativeParseJson(std::string(outcome.retained->detailsPayload.begin(),
                                     outcome.retained->detailsPayload.end()));
}

} // namespace

BOOST_AUTO_TEST_SUITE(DiTrainingHandler)

// ---------------------------------------------------------------------------
// 1. Pre-run admission
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(RevokedWorkAuthorityIsRejectedBeforeAnyRunnerOrShard)
{
  HandlerHarness harness;
  Options options;
  options.expiredAuthority = true;
  const auto outcome = harness.run(options);
  BOOST_REQUIRE(outcome.statisticsObserved);
  BOOST_CHECK_EQUAL(outcome.failureReason, "DI_TRAINING_ATTEMPT_EXPIRED");
  BOOST_CHECK_EQUAL(outcome.preparationCalls, 0U);
  BOOST_CHECK_EQUAL(outcome.runnerCreations, 0U);
  BOOST_CHECK_EQUAL(outcome.sessionFactoryCalls, 0U);
  BOOST_CHECK_EQUAL(outcome.shardLoads, 0U);
  BOOST_CHECK(outcome.trainingStatuses.empty());
}

BOOST_AUTO_TEST_CASE(ExpiredWorkDeadlineIsRejectedBeforeAnyRunnerOrShard)
{
  HandlerHarness harness;
  Options options;
  options.expiredDeadline = true;
  const auto outcome = harness.run(options);
  BOOST_REQUIRE(outcome.statisticsObserved);
  BOOST_CHECK_EQUAL(outcome.failureReason, "DI_TRAINING_ATTEMPT_EXPIRED");
  BOOST_CHECK_EQUAL(outcome.preparationCalls, 0U);
  BOOST_CHECK_EQUAL(outcome.runnerCreations, 0U);
  BOOST_CHECK_EQUAL(outcome.sessionFactoryCalls, 0U);
  BOOST_CHECK_EQUAL(outcome.shardLoads, 0U);
  BOOST_CHECK(outcome.trainingStatuses.empty());
}

BOOST_AUTO_TEST_CASE(TrainingSelectionWithAStepTemplateIsRejectedByTheDecoder)
{
  // The handler's own DI_TRAINING_ROLE_CONTRACT_CONFLICT guard is not reached:
  // the production Selection decoder rejects the combination first.
  HandlerHarness harness;
  Options options;
  options.withStepTemplate = true;
  const auto outcome = harness.run(options);
  BOOST_REQUIRE(outcome.statisticsObserved);
  BOOST_CHECK_EQUAL(outcome.failureReason,
    "training Selection cannot combine a training template with a step template");
  BOOST_CHECK_EQUAL(outcome.preparationCalls, 0U);
  BOOST_CHECK_EQUAL(outcome.sessionFactoryCalls, 0U);
  BOOST_CHECK_EQUAL(outcome.shardLoads, 0U);
}

BOOST_AUTO_TEST_CASE(ForeignPlanBindingIsRejectedByTheDecoder)
{
  // The handler's own DI_TRAINING_FOREIGN_PLAN guard is not reached: the
  // production Selection decoder rejects the role binding first.
  HandlerHarness harness;
  Options options;
  options.foreignPlanBinding = true;
  const auto outcome = harness.run(options);
  BOOST_REQUIRE(outcome.statisticsObserved);
  BOOST_CHECK_EQUAL(outcome.failureReason,
    "training role binding differs from its sealed plan contract");
  BOOST_CHECK_EQUAL(outcome.preparationCalls, 0U);
  BOOST_CHECK_EQUAL(outcome.sessionFactoryCalls, 0U);
  BOOST_CHECK_EQUAL(outcome.shardLoads, 0U);
}

BOOST_AUTO_TEST_CASE(MissingTrainingConfigurationIsRejectedBeforeAnyRunner)
{
  HandlerHarness harness;
  Options options;
  options.withTrainingConfig = false;
  const auto outcome = harness.run(options);
  BOOST_REQUIRE(outcome.statisticsObserved);
  BOOST_CHECK_EQUAL(outcome.failureReason, "DI_TRAINING_ADAPTER_MISSING");
  BOOST_CHECK_EQUAL(outcome.preparationCalls, 0U);
  BOOST_CHECK_EQUAL(outcome.sessionFactoryCalls, 0U);
  BOOST_CHECK_EQUAL(outcome.shardLoads, 0U);
}

BOOST_AUTO_TEST_CASE(MissingSessionFactoryIsRejectedBeforeAnyRunner)
{
  HandlerHarness harness;
  Options options;
  options.withSessionFactory = false;
  const auto outcome = harness.run(options);
  BOOST_REQUIRE(outcome.statisticsObserved);
  BOOST_CHECK_EQUAL(outcome.failureReason, "DI_TRAINING_ADAPTER_MISSING");
  BOOST_CHECK_EQUAL(outcome.preparationCalls, 0U);
  BOOST_CHECK_EQUAL(outcome.sessionFactoryCalls, 0U);
  BOOST_CHECK_EQUAL(outcome.shardLoads, 0U);
}

BOOST_AUTO_TEST_CASE(ForeignTrainingGrantIsRejectedBeforeAnyRunnerOrShard)
{
  HandlerHarness harness;
  Options options;
  options.grantRequester = "/handler-test/other-requester";
  const auto outcome = harness.run(options);
  BOOST_REQUIRE(outcome.statisticsObserved);
  BOOST_CHECK_EQUAL(outcome.failureReason, "DI_TRAINING_ROLE_NOT_AUTHORIZED");
  BOOST_CHECK_EQUAL(outcome.preparationCalls, 0U);
  BOOST_CHECK_EQUAL(outcome.runnerCreations, 0U);
  BOOST_CHECK_EQUAL(outcome.sessionFactoryCalls, 0U);
  BOOST_CHECK_EQUAL(outcome.shardLoads, 0U);
  BOOST_CHECK(!outcome.durableDecision);
}

BOOST_AUTO_TEST_CASE(MissingProgramMaterialIsRejectedBeforeAnyRunner)
{
  HandlerHarness harness;
  Options options;
  options.deliverMaterial = false;
  const auto outcome = harness.run(options);
  BOOST_REQUIRE(outcome.statisticsObserved);
  BOOST_CHECK_EQUAL(outcome.failureReason, "DI_TRAINING_PROGRAM_MATERIAL_MISSING");
  BOOST_CHECK_EQUAL(outcome.preparationCalls, 0U);
  BOOST_CHECK_EQUAL(outcome.sessionFactoryCalls, 0U);
  BOOST_CHECK_EQUAL(outcome.shardLoads, 0U);
}

BOOST_AUTO_TEST_CASE(OversizedProgramMaterialIsRejectedBeforeAnyRunner)
{
  HandlerHarness harness;
  Options options;
  options.maxProgramMaterialBytes = 16;
  const auto outcome = harness.run(options);
  BOOST_REQUIRE(outcome.statisticsObserved);
  BOOST_CHECK_EQUAL(outcome.failureReason, "DI_TRAINING_PROGRAM_MATERIAL_TOO_LARGE");
  BOOST_CHECK_EQUAL(outcome.preparationCalls, 0U);
  BOOST_CHECK_EQUAL(outcome.sessionFactoryCalls, 0U);
  BOOST_CHECK_EQUAL(outcome.shardLoads, 0U);
}

// ---------------------------------------------------------------------------
// 2. The prepareRunner wrapper
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(PreparedRunnerThatIsNotATrainingSessionIsRejected)
{
  HandlerHarness harness;
  Options options;
  options.session = Options::Session::PlainRunner;
  const auto outcome = harness.run(options);
  BOOST_REQUIRE(outcome.statisticsObserved);
  BOOST_CHECK(contains(outcome.failureReason, "DI_TRAINING_ADAPTER_MISMATCH"));
  BOOST_CHECK_EQUAL(outcome.preparationCalls, 1U);
  BOOST_CHECK_EQUAL(outcome.sessionFactoryCalls, 1U);
  BOOST_CHECK_EQUAL(outcome.shardLoads, 0U);
  BOOST_CHECK(outcome.trainingStatuses.empty());
}

BOOST_AUTO_TEST_CASE(AbsentSessionRunnerIsRejected)
{
  HandlerHarness harness;
  Options options;
  options.session = Options::Session::Null;
  const auto outcome = harness.run(options);
  BOOST_REQUIRE(outcome.statisticsObserved);
  BOOST_CHECK(contains(outcome.failureReason, "DI_TRAINING_ADAPTER_MISMATCH"));
  BOOST_CHECK_EQUAL(outcome.sessionFactoryCalls, 1U);
  BOOST_CHECK_EQUAL(outcome.shardLoads, 0U);
}

BOOST_AUTO_TEST_CASE(SessionBoundToAnotherRoleIsRejected)
{
  HandlerHarness harness;
  Options options;
  options.session = Options::Session::WrongRole;
  const auto outcome = harness.run(options);
  BOOST_REQUIRE(outcome.statisticsObserved);
  BOOST_CHECK(contains(outcome.failureReason, "DI_TRAINING_SESSION_BINDING_MISMATCH"));
  BOOST_CHECK_EQUAL(outcome.sessionFactoryCalls, 1U);
  BOOST_CHECK_EQUAL(outcome.shardLoads, 0U);
  BOOST_CHECK(outcome.trainingStatuses.empty());
}

BOOST_AUTO_TEST_CASE(SessionBoundToAnotherPlanIsRejected)
{
  HandlerHarness harness;
  Options options;
  options.session = Options::Session::WrongPlan;
  const auto outcome = harness.run(options);
  BOOST_REQUIRE(outcome.statisticsObserved);
  BOOST_CHECK(contains(outcome.failureReason, "DI_TRAINING_SESSION_BINDING_MISMATCH"));
  BOOST_CHECK_EQUAL(outcome.sessionFactoryCalls, 1U);
  BOOST_CHECK_EQUAL(outcome.shardLoads, 0U);
  BOOST_CHECK(outcome.trainingStatuses.empty());
}

BOOST_AUTO_TEST_CASE(SessionBoundToAnotherRequestIsRejected)
{
  HandlerHarness harness;
  Options options;
  options.session = Options::Session::WrongRequest;
  const auto outcome = harness.run(options);
  BOOST_REQUIRE(outcome.statisticsObserved);
  BOOST_CHECK(contains(outcome.failureReason, "DI_TRAINING_SESSION_BINDING_MISMATCH"));
  BOOST_CHECK_EQUAL(outcome.sessionFactoryCalls, 1U);
  BOOST_CHECK_EQUAL(outcome.shardLoads, 0U);
}

BOOST_AUTO_TEST_CASE(SessionBoundToAnotherAttemptIsRejected)
{
  HandlerHarness harness;
  Options options;
  options.session = Options::Session::WrongAttempt;
  const auto outcome = harness.run(options);
  BOOST_REQUIRE(outcome.statisticsObserved);
  BOOST_CHECK(contains(outcome.failureReason, "DI_TRAINING_SESSION_BINDING_MISMATCH"));
  BOOST_CHECK_EQUAL(outcome.sessionFactoryCalls, 1U);
  BOOST_CHECK_EQUAL(outcome.shardLoads, 0U);
}

BOOST_AUTO_TEST_CASE(SessionBoundToAnotherAdapterIsRejected)
{
  HandlerHarness harness;
  Options options;
  options.session = Options::Session::WrongAdapter;
  const auto outcome = harness.run(options);
  BOOST_REQUIRE(outcome.statisticsObserved);
  BOOST_CHECK(contains(outcome.failureReason, "DI_TRAINING_SESSION_BINDING_MISMATCH"));
  BOOST_CHECK_EQUAL(outcome.sessionFactoryCalls, 1U);
  BOOST_CHECK_EQUAL(outcome.shardLoads, 0U);
}

BOOST_AUTO_TEST_CASE(CorrectlyBoundSessionGetsTheTrainingProgressSink)
{
  HandlerHarness harness;
  Options options;
  // The shard source answers with a foreign shard identity, so the session
  // starts (and reports once) and then fails at shard admission.
  options.shards = StubShardSource::Mode::Mismatched;
  const auto outcome = harness.run(options);
  BOOST_REQUIRE(outcome.statisticsObserved);
  BOOST_CHECK_EQUAL(outcome.sessionFactoryCalls, 1U);
  BOOST_CHECK_EQUAL(outcome.shardLoads, 1U);

  // A member status is keyed by (role, operation id) and only the newest
  // status per key is retained, so the authoritative observation is the
  // retained report; the concurrently sampled reports are additional evidence.
  BOOST_REQUIRE(outcome.retained.has_value());
  const auto& retained = *outcome.retained;
  BOOST_CHECK_EQUAL(retained.detailsSchema, "ndnsf-di-training-progress-v1");
  BOOST_CHECK_EQUAL(retained.operation, "training");
  BOOST_CHECK_EQUAL(retained.role, ROLE);
  BOOST_CHECK_EQUAL(retained.state, "FAILED");
  BOOST_CHECK_EQUAL(retained.attempt, 1U);
  BOOST_CHECK_EQUAL(retained.epoch, 1U);
  BOOST_CHECK_GE(retained.sequence, 1U);
  const auto details = retainedDetails(outcome);
  BOOST_CHECK_EQUAL(details.at("schema").get<std::string>(), "ndnsf-di-training-progress-v1");
  BOOST_CHECK_EQUAL(details.at("phase").get<std::string>(), "failed");
  BOOST_CHECK_EQUAL(details.at("role").get<std::string>(), ROLE);
  BOOST_CHECK_EQUAL(details.at("request_id").get<std::string>(), REQUEST_ID);
  // The session reports its own failure boundary through this same sink.
  BOOST_CHECK_EQUAL(details.at("failure_boundary").get<std::string>(),
                    "training shard differs from its admitted identity");

  // Every report this sink published is a training progress report of this
  // role and request, and its sequence never repeats or moves backwards.
  BOOST_CHECK(everyObservedReportIsTrainingProgress(outcome));
  BOOST_CHECK(sequencesStrictlyIncrease(outcome));
  BOOST_CHECK_EQUAL(countPhase(outcome, "failed"), 1U);
  BOOST_REQUIRE_EQUAL(outcome.failureBoundaries.size(), 1U);
  BOOST_CHECK_EQUAL(outcome.failureBoundaries.front(),
                    "training shard differs from its admitted identity");

  // The session was admitted: only the shard identity stopped it.
  BOOST_CHECK(contains(outcome.failureReason, "training shard differs from its admitted identity"));
  BOOST_CHECK(!contains(outcome.failureReason, "DI_TRAINING_ADAPTER_MISMATCH"));
  BOOST_CHECK(!contains(outcome.failureReason, "DI_TRAINING_SESSION_BINDING_MISMATCH"));
}

// ---------------------------------------------------------------------------
// 3. Terminal response of a training role
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(TerminalResponseComesOnlyFromTheSessionTerminalScope)
{
  const auto spec = makeSyncDpSpec(1, 1, 1);
  const auto geometry = makeTrainingGeometry(PARAMETER_COUNT, SAMPLE_CAPACITY);
  const auto sizes = makeParameterByteSizes(PARAMETER_COUNT);
  const auto requestBinding = makeTrainingBinding(REQUESTER, spec, geometry, sizes);
  const auto plan = buildNativeTrainingPlanV1(spec, geometry,
    requestBinding.programDigest, requestBinding.layoutDigest, requestBinding.initializerDigest,
    requestBinding.frozenBaseDigest, requestBinding.trainingSourceDigest,
    requestBinding.trainingGraphDigest, sizes);

  RoleSpec roleSpec;
  roleSpec.role = ROLE;
  roleSpec.training = std::make_shared<const NativeTrainingPlanV1>(plan);

  // An ordinary role output must never answer for a training role.
  ProviderRoleResult ordinary;
  TensorBundle ordinaryBundle;
  ordinaryBundle.name = "final-response";
  ordinaryBundle.payload = {0x01, 0x02, 0x03};
  ordinary.outputsByScope.emplace("final-response", ordinaryBundle);
  BOOST_CHECK(!nativeProviderFinalResponsePayload(roleSpec, ordinary, "final-response"));

  // Only the session's terminal scope answers, with its exact bytes.
  ProviderRoleResult terminal;
  TensorBundle terminalBundle;
  terminalBundle.name = NATIVE_TRAINING_RESULT_SCOPE;
  terminalBundle.payload = {0x0a, 0x0b, 0x0c, 0x0d};
  terminal.outputsByScope.emplace(NATIVE_TRAINING_RESULT_SCOPE, terminalBundle);
  const auto payload = nativeProviderFinalResponsePayload(roleSpec, terminal, "final-response");
  BOOST_REQUIRE(payload.has_value());
  BOOST_CHECK_EQUAL(payload->size(), 4U);
  BOOST_CHECK_EQUAL((*payload)[0], 0x0a);
  BOOST_CHECK_EQUAL((*payload)[3], 0x0d);
}

BOOST_AUTO_TEST_CASE(TerminalResponseLargerThanTheSealedBoundIsRefused)
{
  const auto geometry = makeTrainingGeometry(PARAMETER_COUNT, SAMPLE_CAPACITY);
  const auto sizes = makeParameterByteSizes(PARAMETER_COUNT);
  auto spec = makeSyncDpSpec(1, 1, 1);
  spec.maxResultBytes = nativeTrainingResultBytes(geometry);
  const auto requestBinding = makeTrainingBinding(REQUESTER, spec, geometry, sizes);
  const auto plan = buildNativeTrainingPlanV1(spec, geometry,
    requestBinding.programDigest, requestBinding.layoutDigest, requestBinding.initializerDigest,
    requestBinding.frozenBaseDigest, requestBinding.trainingSourceDigest,
    requestBinding.trainingGraphDigest, sizes);

  RoleSpec roleSpec;
  roleSpec.role = ROLE;
  roleSpec.training = std::make_shared<const NativeTrainingPlanV1>(plan);

  ProviderRoleResult result;
  TensorBundle bundle;
  bundle.name = NATIVE_TRAINING_RESULT_SCOPE;
  bundle.payload.assign(static_cast<std::size_t>(spec.maxResultBytes) + 1, 0x7a);
  result.outputsByScope.emplace(NATIVE_TRAINING_RESULT_SCOPE, bundle);
  BOOST_CHECK_EXCEPTION(nativeProviderFinalResponsePayload(roleSpec, result, "final-response"),
    std::runtime_error, [] (const std::runtime_error& error) {
      return std::string(error.what()) == "training result exceeds the sealed result bound";
    });
}

// ---------------------------------------------------------------------------
// 4. The training role's local role spec
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(TrainingRoleRunnerIsNeverPublishedToTheReuseCache)
{
  HandlerHarness harness;
  Options options;
  const auto outcome = harness.run(options);
  BOOST_REQUIRE(outcome.statisticsObserved);
  BOOST_CHECK_EQUAL(outcome.sessionFactoryCalls, 1U);
  BOOST_CHECK_EQUAL(outcome.shardLoads, 1U);
  BOOST_CHECK(outcome.durableDecision);
  for (const auto* phase : {"training-shard", "training-compute", "training-update",
                            "training-commit", "training-release"}) {
    BOOST_REQUIRE_MESSAGE(outcome.work.phases.count(phase), "missing phase " << phase);
    BOOST_CHECK_GT(outcome.work.phases.at(phase).calls, 0U);
  }
  const auto& commit = outcome.work.phases.at("training-commit");
  BOOST_CHECK_EQUAL(outcome.work.counts.at("training-decision-record-calls"), commit.calls);
  const auto elapsed = outcome.work.counts.at("training-decision-record-ns");
  BOOST_CHECK_GT(elapsed, 0U);
  BOOST_CHECK_LE(elapsed, commit.exclusiveWallNs);

  // A member status is keyed by (role, operation id) and only the newest
  // status per key is retained. The retained report is therefore the
  // authoritative proof that the role reached the session's terminal state
  // through the prepared runner, so a reusable runner existed.
  BOOST_REQUIRE(outcome.retained.has_value());
  const auto& retained = *outcome.retained;
  BOOST_CHECK_EQUAL(retained.detailsSchema, "ndnsf-di-training-progress-v1");
  BOOST_CHECK_EQUAL(retained.operation, "training");
  BOOST_CHECK_EQUAL(retained.role, ROLE);
  BOOST_CHECK_EQUAL(retained.state, "DONE");
  BOOST_CHECK_EQUAL(retained.attempt, 1U);
  BOOST_CHECK_EQUAL(retained.epoch, 1U);
  BOOST_CHECK_GE(retained.sequence, 1U);
  const auto details = retainedDetails(outcome);
  BOOST_CHECK_EQUAL(details.at("schema").get<std::string>(), "ndnsf-di-training-progress-v1");
  BOOST_CHECK_EQUAL(details.at("phase").get<std::string>(), "complete");
  BOOST_CHECK_EQUAL(details.at("role").get<std::string>(), ROLE);
  BOOST_CHECK_EQUAL(details.at("request_id").get<std::string>(), REQUEST_ID);
  // The terminal report carries no failure boundary.
  BOOST_CHECK_EQUAL(details.value("failure_boundary", std::string{}), std::string{});
  BOOST_CHECK(outcome.failureBoundaries.empty());

  // Every report this sink published is a training progress report of this
  // role and request, and its sequence never repeats or moves backwards.
  BOOST_CHECK(everyObservedReportIsTrainingProgress(outcome));
  BOOST_CHECK(sequencesStrictlyIncrease(outcome));
  // The retained terminal report proves the session never reported a failure:
  // a failed report releases the session and can never be followed by complete.
  BOOST_CHECK_EQUAL(countPhase(outcome, "failed"), 0U);
  for (const auto& phase : trainingPhases(outcome)) {
    BOOST_CHECK(phase == "start" || phase == "computing" || phase == "ready" ||
                phase == "applied" || phase == "advance" || phase == "complete");
  }

  // A training session runner is request-scoped and must never be published.
  BOOST_CHECK_EQUAL(outcome.reusePublications, 0U);
}

BOOST_AUTO_TEST_CASE(TrainingRoleWaitIsBoundedByTheWorkDeadline)
{
  HandlerHarness harness;
  Options options;
  options.shards = StubShardSource::Mode::Parking;
  options.workHorizon = std::chrono::milliseconds(300);
  const auto outcome = harness.run(options);
  BOOST_REQUIRE(outcome.statisticsObserved);
  BOOST_CHECK_EQUAL(outcome.sessionFactoryCalls, 1U);
  BOOST_CHECK_EQUAL(outcome.shardLoads, 1U);
  // Only the newest status per (role, operation id) is retained. Every wait is
  // bounded by the earliest admitted deadline, so the parked wait ends at the
  // work deadline and the retained report is that failure: the role started and
  // never reached a later phase.
  BOOST_REQUIRE(outcome.retained.has_value());
  BOOST_CHECK_EQUAL(outcome.retained->detailsSchema, "ndnsf-di-training-progress-v1");
  BOOST_CHECK_EQUAL(outcome.retained->operation, "training");
  BOOST_CHECK_EQUAL(outcome.retained->role, ROLE);
  BOOST_CHECK_EQUAL(outcome.retained->state, "FAILED");
  BOOST_CHECK_EQUAL(retainedDetails(outcome).at("phase").get<std::string>(), "failed");
  BOOST_CHECK(contains(retainedDetails(outcome).value("failure_boundary", std::string{}),
                       "wait deadline"));
  BOOST_CHECK_EQUAL(countPhase(outcome, "computing"), 0U);
  BOOST_CHECK_EQUAL(countPhase(outcome, "applied"), 0U);
  BOOST_CHECK_EQUAL(countPhase(outcome, "complete"), 0U);
  BOOST_CHECK_EQUAL(outcome.reusePublications, 0U);
  // The invocation terminated instead of waiting on the unsettled load.
  BOOST_CHECK(!outcome.failureReason.empty());
  BOOST_CHECK(!contains(outcome.failureReason, "DI_TRAINING_ADAPTER_MISMATCH"));
  BOOST_CHECK(!contains(outcome.failureReason, "DI_TRAINING_SESSION_BINDING_MISMATCH"));
  BOOST_CHECK_LT(outcome.elapsed.count(), 60000);
}

BOOST_AUTO_TEST_SUITE_END()

} // namespace ndnsf::di::test
