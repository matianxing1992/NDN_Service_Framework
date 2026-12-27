// Spec 294 T003: one training operation through the real Provider training path.
//
// Scope and its boundary.  This environment cannot run Core collaboration: a
// ServiceUser V3 invocation is rejected with "v3 invocation requires Controller
// authority and tokens" when no Controller version is adopted.  This suite
// therefore drives everything above that hop and nothing below it:
//
//   * the real Provider-local training owner (makeNativeTrainingShardSource and
//     makeNativeTrainingSessionRunner), the real directory shard source, the
//     real encoded program material and its reconstruction, and a real ONNX
//     Runtime training graph;
//   * the real Provider role worker through NativeProviderRuntime::submitRole,
//     which is the same call the NativeProviderHandler training path makes, so
//     the training dispatch, the execution fence, the wait/ready queues, the
//     terminal result bundle and the release are production code;
//   * the real requester-side result validation (Result::training).
//
// The prepareRunner callback below mirrors the handler's training wrapper: it
// builds the role admission, calls the configured session factory, re-reads the
// bound session and installs the progress sink.  The NativeProviderHandler
// invocation wrapper itself (Selection decode, execution lease, attempt
// authority, response publication) and the Core transport hop are NOT exercised
// here; the cases that would need them are listed at the end of this file.

#include "tests/boost-test.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderHandler.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderRuntime.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/PreparedModel.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/api.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-training-session.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/request-work-statistics.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-local.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-plan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-program-material.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-program.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-provider-session.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-shard-reader.hpp"
#include "tests/fixtures/spec294/training-plan-fixture.hpp"
#include "tests/fixtures/spec294/training-runtime-fixture.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace ndnsf::di::test {
namespace {

using namespace ndnsf::di::training_fixture;

/** Fixed graph row capacity of this suite's training graph. */
constexpr std::uint64_t SAMPLE_CAPACITY = 64;
/** Rows one synchronous-DP global step reads from the sealed step table. */
constexpr std::uint64_t SAMPLES_PER_STEP = 64;
/** Current attempt every admitted role and session is bound to. */
constexpr std::uint64_t ATTEMPT_EPOCH = 1;
/** Adapter identity the prepared training graph was prepared for. */
constexpr char ADAPTER_ID[] = "onnxruntime-cpu";
/** Logical role name of the single sealed replica. */
constexpr char ROLE_NAME[] = "trainer-0";
/** Provider-local shard identity; both components must be safe path components. */
constexpr char SHARD_ID[] = "shard-0";
constexpr char SHARD_VERSION[] = "v1";
/** Bounded wait of one role future. No case ever waits without a bound. */
constexpr std::chrono::seconds ROLE_TIMEOUT{30};

// ---------------------------------------------------------------------------
// Layout, training graph and shard document owned by this suite
// ---------------------------------------------------------------------------

std::vector<std::string>
parameterNames(std::size_t count)
{
  std::vector<std::string> names;
  names.reserve(count);
  for (std::size_t index = 0; index < count; ++index)
    names.push_back("w" + std::to_string(index));
  return names;
}

std::vector<std::string>
gradientNames(std::size_t count)
{
  std::vector<std::string> names;
  names.reserve(count);
  for (const auto& parameter : parameterNames(count))
    names.push_back("grad_" + parameter);
  return names;
}

/** One trainable scalar per parameter, so the layout and the graph agree. */
TrainingLayout
operationLayout(std::size_t parameterCount)
{
  TrainingLayout layout;
  layout.inputs = {{"X", "float32", {64, 1}}, {"Y", "float32", {64, 1}},
                   {"mask", "float32", {64, 1}}};
  layout.lossOutput = "lossSum";
  layout.outputNames.push_back("lossSum");
  const auto parameters = parameterNames(parameterCount);
  const auto gradients = gradientNames(parameterCount);
  for (std::size_t index = 0; index < parameterCount; ++index) {
    TrainingParameterPort port;
    port.name = parameters[index];
    port.gradientOutput = gradients[index];
    port.dtype = "float32";
    port.shape = {1};
    port.offset = index;
    layout.parameters.push_back(port);
    layout.outputNames.push_back(port.gradientOutput);
  }
  layout.predictionInputs = {{"X", "float32", {64, 1}}};
  layout.predictionOutputNames = {"pred"};
  layout.sampleCapacity = SAMPLE_CAPACITY;
  layout.validate();
  return layout;
}

std::vector<std::string>
graphInputNames(std::size_t parameterCount)
{
  std::vector<std::string> names{"X", "Y", "mask"};
  for (const auto& parameter : parameterNames(parameterCount))
    names.push_back(parameter);
  return names;
}

std::vector<std::string>
graphOutputNames(std::size_t parameterCount)
{
  std::vector<std::string> names{"lossSum"};
  for (const auto& gradient : gradientNames(parameterCount))
    names.push_back(gradient);
  return names;
}

/**
 * Training graph of this suite: every parameter `w_i` predicts `X`, the masked
 * squared error of that prediction is summed into `lossSum` and each `grad_w_i`
 * is that parameter's exact summed gradient.
 */
onnx::ModelProto
operationTrainingModel(std::size_t parameterCount)
{
  auto model = emptyModel("spec294-operation-training");
  auto* graph = model.mutable_graph();
  const auto parameters = parameterNames(parameterCount);
  const auto gradients = gradientNames(parameterCount);
  addValueInfo(graph, "X", {64, 1});
  addValueInfo(graph, "Y", {64, 1});
  addValueInfo(graph, "mask", {64, 1});
  for (const auto& parameter : parameters)
    addValueInfo(graph, parameter, {1});
  addValueInfo(graph, "lossSum", {1}, true);
  for (const auto& gradient : gradients)
    addValueInfo(graph, gradient, {1}, true);
  addFloatInitializer(graph, "half", {1}, {0.5f});

  std::string accumulated;
  for (std::size_t index = 0; index < parameterCount; ++index) {
    const auto stem = "p" + std::to_string(index);
    addNode(graph, "Mul", stem + "/pred", {"X", parameters[index]}, {stem + "/t"});
    addNode(graph, "Sub", stem + "/diff", {stem + "/t", "Y"}, {stem + "/d"});
    addNode(graph, "Mul", stem + "/square", {stem + "/d", stem + "/d"}, {stem + "/s"});
    addNode(graph, "Mul", stem + "/masked", {stem + "/s", "mask"}, {stem + "/m"});
    addNode(graph, "Mul", stem + "/halved", {stem + "/m", "half"}, {stem + "/h"});
    addScalarReduction(graph, stem + "/part", stem + "/h", {0, 1}, stem + "_axes",
                       stem + "_shape", stem + "/part_out");
    addNode(graph, "Mul", stem + "/gmask", {stem + "/d", "mask"}, {stem + "/gm"});
    addNode(graph, "Mul", stem + "/gvec", {stem + "/gm", "X"}, {stem + "/gv"});
    addScalarReduction(graph, stem + "/grad", stem + "/gv", {0, 1}, stem + "_gaxes",
                       stem + "_gshape", gradients[index]);
    if (accumulated.empty()) {
      accumulated = stem + "/part_out";
    }
    else {
      const auto next = "loss/sum" + std::to_string(index);
      addNode(graph, "Add", "loss/add" + std::to_string(index),
              {accumulated, stem + "/part_out"}, {next});
      accumulated = next;
    }
  }
  addNode(graph, "Identity", "loss/output", {accumulated}, {"lossSum"});
  return model;
}

void
writeModel(const std::filesystem::path& path, const onnx::ModelProto& model)
{
  std::string wire;
  if (!model.SerializeToString(&wire))
    throw std::runtime_error("failed to serialize the operation training graph");
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  output.write(wire.data(), static_cast<std::streamsize>(wire.size()));
  if (!output)
    throw std::runtime_error("failed to write the operation training graph");
}

std::vector<TrainingSample>
operationSamples(std::size_t count)
{
  std::vector<TrainingSample> samples;
  samples.reserve(count);
  for (std::size_t index = 0; index < count; ++index) {
    const auto feature = 1.0f + 0.01f * static_cast<float>(index % 7);
    samples.push_back(TrainingSample{{feature}, {2.0f * feature}});
  }
  return samples;
}

/**
 * The Provider-local shard document exactly as NativeTrainingDirectoryShardSource
 * requires it: six keys, the sealed widths and one row object per sample.
 * Widths are unsigned so the source's own `is_number_unsigned` check passes.
 */
NativeJson
shardDocument(const std::vector<TrainingSample>& samples)
{
  NativeJson rows = NativeJson::array();
  for (const auto& sample : samples) {
    NativeJson features = NativeJson::array();
    for (const auto value : sample.features)
      features.push_back(value);
    NativeJson labels = NativeJson::array();
    for (const auto value : sample.labels)
      labels.push_back(value);
    NativeJson row = NativeJson::object();
    row["features"] = features;
    row["labels"] = labels;
    rows.push_back(row);
  }
  NativeJson document = NativeJson::object();
  document["schema"] = TRAINING_PROVIDER_SHARD_SCHEMA_V1;
  document["id"] = SHARD_ID;
  document["version"] = SHARD_VERSION;
  document["feature_width"] = std::uint64_t{1};
  document["label_width"] = std::uint64_t{1};
  document["samples"] = rows;
  return document;
}

/** Write the shard and return the digest the source itself will recompute. */
std::string
writeShardDocument(const std::filesystem::path& path,
                   const std::vector<TrainingSample>& samples)
{
  std::filesystem::create_directories(path.parent_path());
  const auto wire = nativeCanonicalJson(shardDocument(samples));
  {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(wire.data(), static_cast<std::streamsize>(wire.size()));
    if (!output)
      throw std::runtime_error("failed to write the Provider-local training shard");
  }
  // Digest the document the source will parse, so the admitted identity is
  // exactly the identity the source verifies.
  std::ifstream input(path, std::ios::binary);
  const std::string bytes((std::istreambuf_iterator<char>(input)),
                          std::istreambuf_iterator<char>());
  if (bytes.empty())
    throw std::runtime_error("Provider-local training shard is empty");
  return nativePlanningDigest(nativeCanonicalJson(nativeParseJson(bytes, 32)));
}

// ---------------------------------------------------------------------------
// Sealed plan, program and Provider-local configuration
// ---------------------------------------------------------------------------

/** One synchronous-DP spec whose single role owns exactly `steps` step ranges. */
TrainingSpec
operationSpec(std::uint64_t steps, const std::string& shardDigest)
{
  auto spec = makeSyncDpSpec(1, steps, 1);
  for (auto& role : spec.roles)
    role.shard.digest = shardDigest;
  for (auto& step : spec.steps)
    for (auto& range : step.ranges)
      range.range.digest = shardDigest;
  return spec;
}

/** Counting wrapper around the production directory shard source. */
class CountingShardSource final : public NativeTrainingShardSource
{
public:
  explicit CountingShardSource(std::shared_ptr<NativeTrainingShardSource> inner)
    : m_inner(std::move(inner))
  {
  }

  NativeTrainingShardLoad
  load(const NativeTrainingShardIdentityV1& shard) const override
  {
    ++m_loads;
    return m_inner->load(shard);
  }

  unsigned
  loads() const noexcept
  {
    return m_loads.load();
  }

private:
  std::shared_ptr<NativeTrainingShardSource> m_inner;
  mutable std::atomic<unsigned> m_loads{0};
};

/** DependencyIo double: a training role must never fetch or publish an edge. */
class RecordingDependencyIo final : public DependencyIo
{
public:
  std::future<TensorBundle>
  prefetchInput(const std::string&, const DependencyEdge&) override
  {
    ++m_prefetches;
    std::promise<TensorBundle> promise;
    promise.set_exception(std::make_exception_ptr(
      std::runtime_error("a training role must not prefetch an input edge")));
    return promise.get_future();
  }

  void
  publishOutput(const std::string&, const DependencyEdge&, const TensorBundle&) override
  {
    ++m_publishes;
  }

  unsigned
  prefetches() const noexcept { return m_prefetches.load(); }

  unsigned
  publishes() const noexcept { return m_publishes.load(); }

private:
  std::atomic<unsigned> m_prefetches{0};
  std::atomic<unsigned> m_publishes{0};
};

/** Thread-safe collector of the canonical progress reports. */
class ProgressLog
{
public:
  std::function<void(const NativeTrainingProgressReport&)>
  sink()
  {
    return [this] (const NativeTrainingProgressReport& report) {
      std::lock_guard<std::mutex> lock(m_mutex);
      m_reports.push_back(report);
      if (m_observer) m_observer(report);
    };
  }

  void
  observe(std::function<void(const NativeTrainingProgressReport&)> observer)
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_observer = std::move(observer);
  }

  std::vector<NativeTrainingProgressReport>
  reports() const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_reports;
  }

  std::size_t
  countOfPhase(const std::string& phase) const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::size_t count = 0;
    for (const auto& report : m_reports) {
      if (report.phase == phase)
        ++count;
    }
    return count;
  }

private:
  mutable std::mutex m_mutex;
  std::vector<NativeTrainingProgressReport> m_reports;
  std::function<void(const NativeTrainingProgressReport&)> m_observer;
};

/** Everything one admitted training role needs, all fixture-owned. */
struct Operation
{
  std::filesystem::path directory;
  std::filesystem::path modelPath;
  TrainingLayout layout;
  NativeTrainingGeometryV1 geometry;
  TrainingProgram program;
  std::string programMaterial;
  std::shared_ptr<const NativeTrainingPlanV1> plan;
  NativeTrainingRoleBindingV1 binding;
  NativeTrainingProviderConfig providerConfig;
  std::shared_ptr<NativeTrainingDirectoryShardSource> directoryShards;
  std::shared_ptr<CountingShardSource> shards;
  std::shared_ptr<NativeModelRunner> graphRunner;
  std::string shardDigest;
  std::string requestId;
  std::string sessionId;
  std::uint64_t steps = 0;
};

/**
 * Write the graph and the shard, seal the plan that matches them and build the
 * Provider-local configuration.  `modelPath` may name an existing graph so two
 * requests can share one model and one graph.
 */
Operation
makeOperation(const FixtureDirectory& fixture, const std::string& stem,
              std::size_t parameterCount, float initialValue, std::uint64_t steps,
              const std::filesystem::path& sharedModelPath = {})
{
  Operation operation;
  operation.steps = steps;
  operation.directory = fixture.root() / stem;
  std::filesystem::create_directories(operation.directory);
  operation.layout = operationLayout(parameterCount);
  operation.modelPath = sharedModelPath.empty()
    ? operation.directory / "train.onnx" : sharedModelPath;
  if (sharedModelPath.empty())
    writeModel(operation.modelPath, operationTrainingModel(parameterCount));

  operation.shardDigest = writeShardDocument(
    operation.directory / SHARD_ID / (std::string(SHARD_VERSION) + ".shard"),
    operationSamples(static_cast<std::size_t>(steps * SAMPLES_PER_STEP)));

  operation.program = TrainingProgram("train", "predict", operation.layout,
    std::vector<std::vector<float>>(parameterCount, std::vector<float>{initialValue}),
    nativePlanningDigest(stem + "-frozen-base"));
  operation.geometry = nativeTrainingGeometryFromLayout(operation.layout);
  const auto plan = buildNativeTrainingPlanV1(
    operationSpec(steps, operation.shardDigest), operation.geometry,
    operation.program.digest(), operation.program.layoutDigest(),
    operation.program.initializerDigest(), operation.program.frozenBaseDigest(),
    nativePlanningDigest(stem + "-source"), nativePlanningDigest(stem + "-graph"),
    makeParameterByteSizes(operation.geometry.parameterCount));
  operation.plan = std::make_shared<const NativeTrainingPlanV1>(plan);
  operation.binding = nativeTrainingRoleBindingFor(*operation.plan, 0);
  operation.programMaterial = encodeTrainingProgramMaterial(operation.program);

  NativeTrainingOfferGrantV1 grant;
  grant.requesterIdentity = "/user";
  grant.programDigest = operation.binding.programDigest;
  grant.trainingSourceDigest = operation.binding.trainingSourceDigest;
  grant.trainingGraphDigest = operation.binding.trainingGraphDigest;
  grant.shards = operation.binding.shards;
  grant.updateReceivers = {"/provider"};

  operation.providerConfig.shardRoot = operation.directory;
  operation.providerConfig.shardPermissions = {grant};
  operation.providerConfig.maxShardSamples = steps * SAMPLES_PER_STEP;
  operation.providerConfig.maxShardBytes = 1U << 20;
  operation.providerConfig.maxProgramMaterialBytes = 1U << 20;

  operation.directoryShards =
    makeNativeTrainingShardSource(operation.providerConfig, operation.binding);
  operation.shards = std::make_shared<CountingShardSource>(operation.directoryShards);
  operation.graphRunner = createOnnxRunner(operation.modelPath,
                                           graphInputNames(parameterCount),
                                           graphOutputNames(parameterCount),
                                           "training-output");
  operation.requestId = "/operation/" + stem;
  operation.sessionId = "/session/" + stem;
  return operation;
}

/** Role spec of one admitted training role: no edges, no step template. */
RoleSpec
trainingRole(const Operation& operation)
{
  RoleSpec role(ROLE_NAME, {}, {}, operation.requestId, ATTEMPT_EPOCH);
  role.training = operation.plan;
  role.captureBackendTensors = false;
  role.collectWorkerDiagnostics = false;
  return role;
}

/** Session handle the prepared runner carries, so a case can observe it. */
struct SessionHandle
{
  std::mutex mutex;
  std::shared_ptr<NativeTrainingSession> session;
  /** Set when the handler-equivalent binding recheck rejected the session. */
  std::string bindingError;
};

std::shared_ptr<SessionHandle>
makeSessionHandle()
{
  return std::make_shared<SessionHandle>();
}

/**
 * The Provider training preparation, shaped like the NativeProviderHandler
 * training wrapper: build the role admission, call the Provider-local session
 * factory, re-read the bound session and install the progress sink.
 */
ProviderRoleWorker::NativeRunnerPreparation
trainingPreparation(const Operation& operation, const std::shared_ptr<SessionHandle>& handle,
                    const std::function<void(const NativeTrainingProgressReport&)>& status,
                    std::function<void()> beforeReturn = {},
                    std::shared_ptr<const NativeTrainingPlanV1> planOverride = {},
                    const NativeTrainingRoleBindingV1* bindingOverride = nullptr,
                    std::string adapterId = ADAPTER_ID)
{
  return [operation, handle, status, beforeReturn, planOverride, bindingOverride,
          adapterId] () -> NativePreparedRunner {
    NativePreparedRunner prepared(operation.graphRunner);
    NativeTrainingRoleAdmission admission;
    admission.plan = planOverride ? planOverride : operation.plan;
    admission.binding = bindingOverride ? *bindingOverride : operation.binding;
    admission.role = ROLE_NAME;
    admission.requestId = operation.requestId;
    admission.attemptEpoch = ATTEMPT_EPOCH;
    admission.adapterId = adapterId;
    admission.programMaterial = operation.programMaterial;
    admission.trainingRunner = prepared.runner;
    admission.shards = operation.shards;
    admission.answers = true;
    auto sessionRunner = makeNativeTrainingSessionRunner(std::move(admission));
    if (!sessionRunner)
      throw std::runtime_error("DI_TRAINING_ADAPTER_MISMATCH");
    const auto session = nativeTrainingSessionOf(sessionRunner);
    if (!session)
      throw std::runtime_error("DI_TRAINING_ADAPTER_MISMATCH");
    // The handler's own binding recheck, kept here so a case can see which
    // boundary rejected the session.
    if (session->role() != ROLE_NAME ||
        session->planDigest() != operation.binding.planDigest ||
        session->requestId() != operation.requestId ||
        session->attemptEpoch() != ATTEMPT_EPOCH ||
        session->adapterId() != adapterId) {
      std::lock_guard<std::mutex> lock(handle->mutex);
      handle->bindingError = "DI_TRAINING_SESSION_BINDING_MISMATCH";
      throw std::runtime_error("DI_TRAINING_SESSION_BINDING_MISMATCH");
    }
    session->setProgressSink(status);
    prepared.runner = std::move(sessionRunner);
    {
      std::lock_guard<std::mutex> lock(handle->mutex);
      handle->session = session;
    }
    if (beforeReturn) beforeReturn();
    return prepared;
  };
}

std::shared_ptr<NativeTrainingSession>
sessionOf(const std::shared_ptr<SessionHandle>& handle)
{
  std::lock_guard<std::mutex> lock(handle->mutex);
  return handle->session;
}

/** Bounded settle of one role future; never an unbounded wait. */
ProviderRoleResult
settle(std::future<ProviderRoleResult>& future)
{
  BOOST_REQUIRE(future.valid());
  BOOST_REQUIRE(future.wait_for(ROLE_TIMEOUT) == std::future_status::ready);
  return future.get();
}

/** Message of the rejection `call` produced, or an empty string when it passed. */
std::string
rejectionOf(const std::function<void()>& call)
{
  try {
    call();
  }
  catch (const std::exception& error) {
    return error.what();
  }
  return {};
}

bool
contains(const std::string& text, const std::string& part)
{
  return text.find(part) != std::string::npos;
}

std::vector<float>
tableValues(const NativeJson& table)
{
  std::vector<float> values;
  for (const auto& entry : table)
    for (const auto& value : entry.at("values"))
      values.push_back(value.get<float>());
  return values;
}

/** Independent expected parameters of one program over the same shard. */
std::vector<float>
expectedParameters(const Operation& operation)
{
  TrainingLocalExecutor executor(operation.program, operation.graphRunner,
                                 operation.plan->spec.optimizer);
  const auto load = operation.directoryShards->load(operation.binding.shards.front());
  BOOST_REQUIRE(load.reader.has_value());
  auto state = executor.initialState();
  for (std::uint64_t step = 0; step < operation.plan->totalSteps(); ++step) {
    state = executor.runDpStep(state, *load.reader,
                               static_cast<std::size_t>(step * SAMPLES_PER_STEP),
                               static_cast<std::size_t>(SAMPLES_PER_STEP),
                               static_cast<std::size_t>(SAMPLES_PER_STEP));
  }
  return state.parameters;
}

/** Requester-owned expectation of one sealed training request. */
std::shared_ptr<const TrainingResultExpectation>
requesterExpectation(const Operation& operation)
{
  auto expectation = std::make_shared<TrainingResultExpectation>();
  expectation->programDigest = operation.program.digest();
  expectation->layoutDigest = operation.program.layoutDigest();
  expectation->initializerDigest = operation.program.initializerDigest();
  expectation->frozenBaseDigest = operation.program.frozenBaseDigest();
  expectation->trainingPlanDigest = operation.binding.planDigest;
  expectation->totalSteps = operation.plan->totalSteps();
  expectation->memberCount = operation.plan->spec.replicas;
  expectation->maxResultBytes = operation.plan->spec.maxResultBytes;
  for (const auto& parameter : operation.layout.parameters)
    expectation->parameters.push_back({parameter.name, parameter.shape});
  return expectation;
}

} // namespace

BOOST_AUTO_TEST_SUITE(DiTrainingOperation)

// ---------------------------------------------------------------------------
// 1. One request, four global steps, one validated terminal result
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(OneRequestRunsFourGlobalStepsAndSettlesOneValidatedResult)
{
  FixtureDirectory fixture;
  const auto operation = makeOperation(fixture, "operation", 1, 0.5f, 4);
  const auto& plan = *operation.plan;
  BOOST_REQUIRE_EQUAL(plan.totalSteps(), 4U);
  BOOST_REQUIRE_EQUAL(plan.spec.replicas, 1U);
  BOOST_REQUIRE(plan.edges.empty());

  NativeProviderRuntime runtime(2, 8);
  auto io = std::make_shared<RecordingDependencyIo>();
  auto progress = std::make_shared<ProgressLog>();
  auto handle = makeSessionHandle();
  auto future = runtime.submitRole(operation.sessionId, trainingRole(operation), io,
                                   trainingPreparation(operation, handle, progress->sink()));

  const auto result = settle(future);

  // Exactly one terminal result, under the training result scope only.
  BOOST_REQUIRE_EQUAL(result.outputsByScope.size(), 1U);
  const auto found = result.outputsByScope.find(NATIVE_TRAINING_RESULT_SCOPE);
  BOOST_REQUIRE(found != result.outputsByScope.end());
  const auto& terminal = found->second;
  BOOST_CHECK_EQUAL(terminal.name, std::string(NATIVE_TRAINING_RESULT_SCOPE));
  BOOST_CHECK_EQUAL(terminal.payload.size(), terminal.expectedBytes);
  BOOST_CHECK(!terminal.payload.empty());

  // The session committed four global steps in order and released everything.
  const auto session = sessionOf(handle);
  BOOST_REQUIRE(session != nullptr);
  BOOST_CHECK(session->terminal());
  BOOST_CHECK_EQUAL(session->committedVersion(), 4U);
  BOOST_CHECK(session->started());
  BOOST_CHECK_THROW(session->terminalResult(), std::logic_error);

  // One request id and one sealed plan across every progress report.
  const auto reports = progress->reports();
  BOOST_REQUIRE(!reports.empty());
  std::uint64_t previousSequence = 0;
  std::uint64_t previousCompleted = 0;
  std::vector<std::uint64_t> appliedVersions;
  for (const auto& report : reports) {
    const auto details = nativeParseJson(report.details);
    BOOST_CHECK_EQUAL(details.at("schema").get<std::string>(),
                      std::string(NATIVE_TRAINING_PROGRESS_SCHEMA_V1));
    BOOST_CHECK_EQUAL(details.at("request_id").get<std::string>(), operation.requestId);
    BOOST_CHECK_EQUAL(details.at("plan_digest").get<std::string>(),
                      operation.binding.planDigest);
    BOOST_CHECK_EQUAL(details.at("role").get<std::string>(), std::string(ROLE_NAME));
    BOOST_CHECK_EQUAL(details.at("total").get<std::uint64_t>(), 4U);
    const auto completed = details.at("completed").get<std::uint64_t>();
    const auto sequence = details.at("sequence").get<std::uint64_t>();
    BOOST_CHECK_GE(completed, previousCompleted);
    BOOST_CHECK_GT(sequence, previousSequence);
    previousCompleted = completed;
    previousSequence = sequence;
    if (report.phase == "applied")
      appliedVersions.push_back(completed);
  }
  BOOST_REQUIRE_EQUAL(appliedVersions.size(), 4U);
  BOOST_CHECK_EQUAL(appliedVersions[0], 1U);
  BOOST_CHECK_EQUAL(appliedVersions[1], 2U);
  BOOST_CHECK_EQUAL(appliedVersions[2], 3U);
  BOOST_CHECK_EQUAL(appliedVersions[3], 4U);
  BOOST_CHECK_EQUAL(progress->countOfPhase("complete"), 1U);
  BOOST_CHECK_EQUAL(progress->countOfPhase("failed"), 0U);
  BOOST_CHECK_EQUAL(reports.back().phase, std::string("complete"));
  BOOST_CHECK_EQUAL(reports.back().completed, 4U);

  // The terminal payload is the canonical ndnsf-di-training-result-v1.
  const std::string wire(terminal.payload.begin(), terminal.payload.end());
  const auto encoded = nativeParseJson(wire);
  BOOST_CHECK_EQUAL(nativeCanonicalJson(encoded), wire);
  BOOST_CHECK_EQUAL(encoded.at("schema").get<std::string>(),
                    std::string(NATIVE_TRAINING_RESULT_SCHEMA_V1));
  BOOST_CHECK_EQUAL(encoded.at("schema").get<std::string>(),
                    std::string(TrainingResult::SCHEMA));
  BOOST_CHECK_EQUAL(encoded.at("request_id").get<std::string>(), operation.requestId);
  BOOST_CHECK_EQUAL(encoded.at("plan_digest").get<std::string>(),
                    operation.binding.planDigest);
  BOOST_CHECK_EQUAL(encoded.at("final_version").get<std::uint64_t>(), 4U);
  BOOST_CHECK_EQUAL(encoded.at("member_count").get<std::uint64_t>(), 1U);

  // The requester-side validation accepts exactly this result.
  Result requesterResult;
  requesterResult.payload = terminal.payload;
  requesterResult.requestId = operation.requestId;
  requesterResult.trainingExpectation = requesterExpectation(operation);
  const auto validated = requesterResult.training();
  BOOST_CHECK_EQUAL(validated.requestId, operation.requestId);
  BOOST_CHECK_EQUAL(validated.planDigest, operation.binding.planDigest);
  BOOST_CHECK_EQUAL(validated.programDigest, plan.programDigest);
  BOOST_CHECK_EQUAL(validated.layoutDigest, plan.layoutDigest);
  BOOST_CHECK_EQUAL(validated.initializerDigest, plan.initializerDigest);
  BOOST_CHECK_EQUAL(validated.frozenBaseDigest, plan.frozenBaseDigest);
  BOOST_CHECK_EQUAL(validated.finalVersion, 4U);
  BOOST_CHECK_EQUAL(validated.memberCount, 1U);
  BOOST_REQUIRE_EQUAL(validated.parameters.size(), operation.layout.parameters.size());
  std::uint64_t parameterBytes = 0;
  for (std::size_t index = 0; index < operation.layout.parameters.size(); ++index) {
    const auto& expected = operation.layout.parameters[index];
    const auto& actual = validated.parameters[index];
    BOOST_CHECK_EQUAL(actual.name, expected.name);
    BOOST_CHECK_EQUAL(actual.dtype, std::string("float32"));
    BOOST_CHECK(actual.shape == expected.shape);
    parameterBytes += actual.values.size() * sizeof(float);
  }
  BOOST_CHECK_EQUAL(parameterBytes,
                    operation.layout.parameterCount() * sizeof(float));
  const auto values = tableValues(encoded.at("parameters"));
  BOOST_CHECK_EQUAL(encoded.at("parameter_digest").get<std::string>(),
                    nativeTrainingParameterDigest(operation.layout, values));
  BOOST_CHECK(values == expectedParameters(operation));
  BOOST_CHECK_LE(terminal.payload.size(), plan.spec.maxResultBytes);

  auto tampered = encoded;
  tampered["parameter_digest"] = nativePlanningDigest("another parameter table");
  const auto changed = nativeCanonicalJson(tampered);
  requesterResult.payload.assign(changed.begin(), changed.end());
  BOOST_CHECK_EXCEPTION(requesterResult.training(), DiError, [] (const DiError& error) {
    return error.code() == "TRAINING_RESULT_PARAMETER_MISMATCH";
  });
  tampered = encoded;
  tampered["restored_version"] = 2;
  const auto forged = nativeCanonicalJson(tampered);
  requesterResult.payload.assign(forged.begin(), forged.end());
  BOOST_CHECK_EXCEPTION(requesterResult.training(), DiError, [] (const DiError& error) {
    return error.code() == "TRAINING_RESULT_STATE_MISMATCH";
  });

  // A training role reads no dependency edge and publishes none.
  BOOST_CHECK_EQUAL(io->prefetches(), 0U);
  BOOST_CHECK_EQUAL(io->publishes(), 0U);
  BOOST_CHECK_EQUAL(operation.shards->loads(), 4U);
}

// ---------------------------------------------------------------------------
// 2. The first step never waits on this round's Decision/Advance objects
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(FirstStepCommitsWithoutAnyDependencyWait)
{
  FixtureDirectory fixture;
  const auto operation = makeOperation(fixture, "first-step", 1, 0.5f, 4);

  NativeProviderRuntime runtime(1, 8);
  auto io = std::make_shared<RecordingDependencyIo>();
  auto progress = std::make_shared<ProgressLog>();
  auto handle = makeSessionHandle();
  // Record the state right after the first committed step, before the role
  // future settles, so "step 1 committed with no wait" is observed directly.
  auto firstStep = std::make_shared<std::atomic<bool>>(false);
  auto waitsAtFirstStep = std::make_shared<std::atomic<std::size_t>>(0);
  progress->observe([firstStep, waitsAtFirstStep, &runtime]
                    (const NativeTrainingProgressReport& report) {
    if (report.phase != "applied" || report.completed != 1)
      return;
    if (firstStep->exchange(true))
      return;
    const auto snapshot = runtime.snapshot();
    waitsAtFirstStep->store(snapshot.dependencyWaitQueuedCount +
                            snapshot.dependencyWaitActiveCount +
                            snapshot.dependencyWaitCompleted);
  });

  auto future = runtime.submitRole(operation.sessionId, trainingRole(operation), io,
                                   trainingPreparation(operation, handle, progress->sink()));
  const auto result = settle(future);
  BOOST_REQUIRE_EQUAL(result.outputsByScope.size(), 1U);

  BOOST_CHECK(firstStep->load());
  // No dependency wait was registered when step 1 committed, and none was ever
  // registered for the whole single-replica request.
  BOOST_CHECK_EQUAL(waitsAtFirstStep->load(), 0U);
  const auto snapshot = runtime.snapshot();
  BOOST_CHECK_EQUAL(snapshot.dependencyWaitCompleted, 0U);
  BOOST_CHECK_EQUAL(snapshot.dependencyWaitQueuedCount, 0U);
  BOOST_CHECK_EQUAL(snapshot.dependencyWaitActiveCount, 0U);
  BOOST_CHECK_EQUAL(snapshot.dependencyWaitDeadlineExpired, 0U);
  BOOST_CHECK_EQUAL(io->prefetches(), 0U);

  // The first report is the session start, not a wait, and step 1 committed
  // before any later object of this round existed.
  const auto reports = progress->reports();
  BOOST_REQUIRE(!reports.empty());
  BOOST_CHECK_EQUAL(reports.front().phase, std::string("start"));
  BOOST_CHECK_EQUAL(reports.front().completed, 0U);
  const auto session = sessionOf(handle);
  BOOST_REQUIRE(session != nullptr);
  BOOST_CHECK(session->started());
  BOOST_CHECK_EQUAL(session->committedVersion(), 4U);
}

// ---------------------------------------------------------------------------
// 3. Cancellation
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(CancelledRequestReleasesEverythingAndSettlesNoResult)
{
  FixtureDirectory fixture;
  const auto operation = makeOperation(fixture, "cancel", 1, 0.5f, 4);

  NativeProviderRuntime runtime(1, 8);
  auto io = std::make_shared<RecordingDependencyIo>();
  auto progress = std::make_shared<ProgressLog>();
  auto handle = makeSessionHandle();
  auto cancelled = std::make_shared<std::atomic<bool>>(false);
  // The requester cancels after the first committed global step.
  progress->observe([cancelled] (const NativeTrainingProgressReport& report) {
    if (report.phase == "applied" && report.completed == 1)
      cancelled->store(true);
  });
  const std::function<void()> guard = [cancelled] {
    if (cancelled->load())
      throw std::runtime_error("DI_TRAINING_CANCELLED");
  };

  auto future = runtime.submitRole(operation.sessionId, trainingRole(operation), io,
                                   trainingPreparation(operation, handle, progress->sink()),
                                   {}, {}, guard);
  BOOST_REQUIRE(future.valid());
  BOOST_REQUIRE(future.wait_for(ROLE_TIMEOUT) == std::future_status::ready);
  const auto rejection = rejectionOf([&future] { future.get(); });
  BOOST_CHECK(contains(rejection, "DI_TRAINING_CANCELLED"));

  // The Provider released the retained objects and settled no terminal result.
  const auto session = sessionOf(handle);
  BOOST_REQUIRE(session != nullptr);
  BOOST_CHECK(!session->terminal());
  BOOST_CHECK_EQUAL(session->committedVersion(), 1U);
  BOOST_CHECK_THROW(session->terminalResult(), std::logic_error);
  BOOST_CHECK_EQUAL(progress->countOfPhase("complete"), 0U);
  BOOST_REQUIRE_EQUAL(progress->countOfPhase("failed"), 1U);
  const auto reports = progress->reports();
  BOOST_CHECK_EQUAL(reports.back().phase, std::string("failed"));
  const auto failed = nativeParseJson(reports.back().details);
  BOOST_CHECK(contains(failed.at("failure_boundary").get<std::string>(),
                       "DI_TRAINING_CANCELLED"));
  // The cancelled attempt read exactly the one step it had already started.
  BOOST_CHECK_EQUAL(operation.shards->loads(), 1U);

  // Requester side: no result was settled, so no progress query can be left
  // holding a terminal result, and the requester rejects an empty payload.
  Result requesterResult;
  requesterResult.requestId = operation.requestId;
  requesterResult.trainingExpectation = requesterExpectation(operation);
  BOOST_CHECK(requesterResult.payload.empty());
  const auto emptyRejection = rejectionOf([&requesterResult] { requesterResult.training(); });
  BOOST_CHECK(!emptyRejection.empty());
}

// ---------------------------------------------------------------------------
// 4. Expired attempt and out-of-order state
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(ExpiredAttemptIsRejectedBeforeAnySampleIsRead)
{
  FixtureDirectory fixture;
  const auto operation = makeOperation(fixture, "expired", 1, 0.5f, 4);

  NativeProviderRuntime runtime(1, 8);
  auto io = std::make_shared<RecordingDependencyIo>();
  auto progress = std::make_shared<ProgressLog>();
  auto handle = makeSessionHandle();
  auto expired = std::make_shared<std::atomic<bool>>(false);
  // The attempt expires between admission and the first local step.
  const auto preparation = trainingPreparation(operation, handle, progress->sink(),
                                               [expired] { expired->store(true); });
  const std::function<void()> guard = [expired] {
    if (expired->load())
      throw std::runtime_error("DI_TRAINING_ATTEMPT_EXPIRED");
  };

  auto future = runtime.submitRole(operation.sessionId, trainingRole(operation), io,
                                   preparation, {}, {}, guard);
  BOOST_REQUIRE(future.valid());
  BOOST_REQUIRE(future.wait_for(ROLE_TIMEOUT) == std::future_status::ready);
  const auto rejection = rejectionOf([&future] { future.get(); });
  BOOST_CHECK(contains(rejection, "DI_TRAINING_ATTEMPT_EXPIRED"));

  // No sample was read and the session never started.
  BOOST_CHECK_EQUAL(operation.shards->loads(), 0U);
  const auto session = sessionOf(handle);
  BOOST_REQUIRE(session != nullptr);
  BOOST_CHECK(!session->started());
  BOOST_CHECK(!session->terminal());
  BOOST_CHECK_EQUAL(session->committedVersion(), 0U);
  BOOST_CHECK_THROW(session->terminalResult(), std::logic_error);
  BOOST_CHECK_EQUAL(progress->countOfPhase("complete"), 0U);
  BOOST_REQUIRE_EQUAL(progress->countOfPhase("failed"), 1U);

  // The Provider-local owner rejects a non-current attempt on its own, before
  // any sample is read and before a session exists.
  NativeTrainingRoleAdmission stale;
  stale.plan = operation.plan;
  stale.binding = operation.binding;
  stale.role = ROLE_NAME;
  stale.requestId = operation.requestId;
  stale.attemptEpoch = 0;
  stale.adapterId = ADAPTER_ID;
  stale.programMaterial = operation.programMaterial;
  stale.trainingRunner = operation.graphRunner;
  stale.shards = operation.shards;
  const auto staleRejection = rejectionOf([&stale] {
    makeNativeTrainingSessionRunner(stale);
  });
  BOOST_CHECK(contains(staleRejection, "role identity"));
  BOOST_CHECK_EQUAL(operation.shards->loads(), 0U);
}

BOOST_AUTO_TEST_CASE(StaleOrDuplicatedProgressStatusNeverMovesTheStateBackwards)
{
  FixtureDirectory fixture;
  const auto operation = makeOperation(fixture, "status", 1, 0.5f, 4);

  NativeProviderRuntime runtime(1, 8);
  auto io = std::make_shared<RecordingDependencyIo>();
  auto progress = std::make_shared<ProgressLog>();
  auto handle = makeSessionHandle();
  auto future = runtime.submitRole(operation.sessionId, trainingRole(operation), io,
                                   trainingPreparation(operation, handle, progress->sink()));
  settle(future);

  const auto reports = progress->reports();
  BOOST_REQUIRE(reports.size() >= 4U);

  // The reported completed count never moves backwards.
  std::uint64_t previousCompleted = 0;
  for (const auto& report : reports) {
    BOOST_CHECK_GE(report.completed, previousCompleted);
    previousCompleted = report.completed;
  }
  BOOST_CHECK_EQUAL(previousCompleted, 4U);

  // The production request-local monotonicity gate accepts every reported
  // sequence exactly once and refuses a replay or a reordering.
  NativeProviderControlSequenceGuard gate;
  std::vector<std::uint64_t> sequences;
  for (const auto& report : reports) {
    const auto details = nativeParseJson(report.details);
    const auto sequence = details.at("sequence").get<std::uint64_t>();
    sequences.push_back(sequence);
    BOOST_CHECK(gate.observeBound(sequence, true) ==
                NativeProviderControlSequenceGuard::Decision::Accepted);
  }
  BOOST_REQUIRE_EQUAL(sequences.size(), reports.size());
  // Replaying the newest reported status is a duplicate, not a new state.
  BOOST_CHECK(gate.observeBound(sequences.back(), true) ==
              NativeProviderControlSequenceGuard::Decision::Duplicate);
  // A stale status that was never seen but is older than the newest accepted
  // one is reordered; an already seen sequence is a duplicate instead.
  BOOST_REQUIRE_GE(sequences.front(), 1U);
  BOOST_CHECK(gate.observeBound(sequences.front() - 1, true) ==
              NativeProviderControlSequenceGuard::Decision::Reordered);
  // A status whose binding does not match this request is unbound.
  BOOST_CHECK(gate.observeBound(sequences.back() + 1, false) ==
              NativeProviderControlSequenceGuard::Decision::Unbound);
  BOOST_CHECK_EQUAL(gate.duplicateCount(), 1U);
  BOOST_CHECK_EQUAL(gate.reorderedCount(), 1U);

  // The highest accepted sequence is still the terminal one, so a stale status
  // never replaced it.
  std::uint64_t highest = 0;
  for (const auto sequence : sequences)
    highest = std::max(highest, sequence);
  BOOST_CHECK_EQUAL(sequences.back(), highest);
  BOOST_CHECK_EQUAL(reports.back().phase, std::string("complete"));
}

// ---------------------------------------------------------------------------
// 5. Work deadline
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(WorkDeadlineFailureHasAClearBoundaryAndReleasesEverything)
{
  FixtureDirectory fixture;
  const auto operation = makeOperation(fixture, "deadline", 1, 0.5f, 4);

  NativeProviderRuntime runtime(1, 8);
  auto io = std::make_shared<RecordingDependencyIo>();
  auto progress = std::make_shared<ProgressLog>();
  auto handle = makeSessionHandle();
  // The shard is still being admitted, so the role parks on the bounded
  // dependency wait; the work deadline has already passed.
  const auto admission = operation.directoryShards->openAdmission(SHARD_ID);
  BOOST_REQUIRE(admission != nullptr);
  BOOST_CHECK(!admission->settled());

  auto role = trainingRole(operation);
  role.executionDeadline = std::chrono::steady_clock::now() - std::chrono::seconds(1);
  auto future = runtime.submitRole(operation.sessionId, role, io,
                                   trainingPreparation(operation, handle, progress->sink()));
  BOOST_REQUIRE(future.valid());
  BOOST_REQUIRE(future.wait_for(ROLE_TIMEOUT) == std::future_status::ready);
  const auto rejection = rejectionOf([&future] { future.get(); });
  BOOST_CHECK(contains(rejection, "training wait failed"));
  BOOST_CHECK(contains(rejection, "DEADLINE_EXPIRED"));

  // The deadline boundary is observable on the Provider and no result settled.
  const auto snapshot = runtime.snapshot();
  BOOST_CHECK_EQUAL(snapshot.dependencyWaitDeadlineExpired, 1U);
  BOOST_CHECK_EQUAL(progress->countOfPhase("complete"), 0U);
  const auto session = sessionOf(handle);
  BOOST_REQUIRE(session != nullptr);
  BOOST_CHECK(!session->terminal());
  BOOST_CHECK_EQUAL(session->committedVersion(), 0U);
  BOOST_CHECK_THROW(session->terminalResult(), std::logic_error);
  // No sample was read: the role parked before the first shard load produced a
  // reader.
  BOOST_CHECK_EQUAL(operation.shards->loads(), 1U);

  // Releasing the admission afterwards leaves no waiter behind.
  operation.directoryShards->settleAdmission(SHARD_ID);
  BOOST_CHECK(admission->settled());
}

// ---------------------------------------------------------------------------
// 6. Isolation between two requests and the warm round
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(TwoRequestsOnOneModelAreIsolatedAndAWarmRoundRestartsFromTheSealedValues)
{
  FixtureDirectory fixture;
  const auto first = makeOperation(fixture, "isolated-a", 1, 0.5f, 4);
  // Same model file and same graph, different sealed initial values.
  const auto second = makeOperation(fixture, "isolated-b", 1, 0.25f, 4, first.modelPath);
  BOOST_REQUIRE_EQUAL(first.modelPath, second.modelPath);
  BOOST_REQUIRE(first.program.digest() != second.program.digest());
  BOOST_REQUIRE(first.binding.planDigest != second.binding.planDigest);

  NativeProviderRuntime runtime(2, 8);
  auto progressA = std::make_shared<ProgressLog>();
  auto progressB = std::make_shared<ProgressLog>();
  auto handleA = makeSessionHandle();
  auto handleB = makeSessionHandle();
  auto futureA = runtime.submitRole(first.sessionId, trainingRole(first),
                                    std::make_shared<RecordingDependencyIo>(),
                                    trainingPreparation(first, handleA, progressA->sink()));
  auto futureB = runtime.submitRole(second.sessionId, trainingRole(second),
                                    std::make_shared<RecordingDependencyIo>(),
                                    trainingPreparation(second, handleB, progressB->sink()));
  const auto resultA = settle(futureA);
  const auto resultB = settle(futureB);
  BOOST_REQUIRE_EQUAL(resultA.outputsByScope.size(), 1U);
  BOOST_REQUIRE_EQUAL(resultB.outputsByScope.size(), 1U);

  const std::string wireA(resultA.outputsByScope.at(NATIVE_TRAINING_RESULT_SCOPE).payload.begin(),
                          resultA.outputsByScope.at(NATIVE_TRAINING_RESULT_SCOPE).payload.end());
  const std::string wireB(resultB.outputsByScope.at(NATIVE_TRAINING_RESULT_SCOPE).payload.begin(),
                          resultB.outputsByScope.at(NATIVE_TRAINING_RESULT_SCOPE).payload.end());
  const auto encodedA = nativeParseJson(wireA);
  const auto encodedB = nativeParseJson(wireB);
  const auto valuesA = tableValues(encodedA.at("parameters"));
  const auto valuesB = tableValues(encodedB.at("parameters"));

  // Each request kept its own request id, plan and progress stream.
  BOOST_CHECK_EQUAL(encodedA.at("request_id").get<std::string>(), first.requestId);
  BOOST_CHECK_EQUAL(encodedB.at("request_id").get<std::string>(), second.requestId);
  BOOST_CHECK_EQUAL(encodedA.at("plan_digest").get<std::string>(), first.binding.planDigest);
  BOOST_CHECK_EQUAL(encodedB.at("plan_digest").get<std::string>(), second.binding.planDigest);
  BOOST_CHECK_EQUAL(encodedA.at("final_version").get<std::uint64_t>(), 4U);
  BOOST_CHECK_EQUAL(encodedB.at("final_version").get<std::uint64_t>(), 4U);
  BOOST_CHECK(progressA->countOfPhase("complete") == 1U);
  BOOST_CHECK(progressB->countOfPhase("complete") == 1U);
  for (const auto& report : progressA->reports()) {
    const auto details = nativeParseJson(report.details);
    BOOST_CHECK_EQUAL(details.at("request_id").get<std::string>(), first.requestId);
  }
  for (const auto& report : progressB->reports()) {
    const auto details = nativeParseJson(report.details);
    BOOST_CHECK_EQUAL(details.at("request_id").get<std::string>(), second.requestId);
  }

  // The two trajectories differ exactly as the sealed initial values predict.
  BOOST_CHECK(valuesA == expectedParameters(first));
  BOOST_CHECK(valuesB == expectedParameters(second));
  BOOST_CHECK(valuesA != valuesB);
  BOOST_CHECK_EQUAL(encodedA.at("initializer_digest").get<std::string>(),
                    first.program.initializerDigest());
  BOOST_CHECK_EQUAL(encodedB.at("initializer_digest").get<std::string>(),
                    second.program.initializerDigest());

  // A warm round of the same request on the same model and graph starts again
  // from the sealed initial values and reproduces the first trajectory exactly.
  const auto third = makeOperation(fixture, "isolated-a", 1, 0.5f, 4, first.modelPath);
  BOOST_REQUIRE_EQUAL(third.program.digest(), first.program.digest());
  BOOST_REQUIRE_EQUAL(third.binding.planDigest, first.binding.planDigest);
  auto progressC = std::make_shared<ProgressLog>();
  auto handleC = makeSessionHandle();
  auto futureC = runtime.submitRole(third.sessionId, trainingRole(third),
                                    std::make_shared<RecordingDependencyIo>(),
                                    trainingPreparation(third, handleC, progressC->sink()));
  const auto resultC = settle(futureC);
  BOOST_REQUIRE_EQUAL(resultC.outputsByScope.size(), 1U);
  const std::string wireC(resultC.outputsByScope.at(NATIVE_TRAINING_RESULT_SCOPE).payload.begin(),
                          resultC.outputsByScope.at(NATIVE_TRAINING_RESULT_SCOPE).payload.end());
  BOOST_CHECK_EQUAL(wireC, wireA);
  const auto sessionC = sessionOf(handleC);
  BOOST_REQUIRE(sessionC != nullptr);
  BOOST_CHECK_EQUAL(sessionC->committedVersion(), 4U);
}

// ---------------------------------------------------------------------------
// 7. Wrong adapter and foreign plan
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(WrongAdapterAndForeignPlanAreRejectedBeforeAnySampleIsRead)
{
  FixtureDirectory fixture;
  const auto operation = makeOperation(fixture, "reject", 1, 0.5f, 4);
  const auto foreign = makeOperation(fixture, "reject-foreign", 1, 0.5f, 2);

  NativeProviderRuntime runtime(1, 8);
  auto io = std::make_shared<RecordingDependencyIo>();

  // A wrong adapter: the prepared runner is an ordinary role runner, so the
  // worker's own training admission rejects it before any session exists.
  auto progress = std::make_shared<ProgressLog>();
  auto handle = makeSessionHandle();
  const ProviderRoleWorker::NativeRunnerPreparation wrongAdapter =
    [operation] () -> NativePreparedRunner {
      return NativePreparedRunner(operation.graphRunner);
    };
  auto adapterFuture = runtime.submitRole(operation.sessionId, trainingRole(operation), io,
                                          wrongAdapter);
  BOOST_REQUIRE(adapterFuture.valid());
  BOOST_REQUIRE(adapterFuture.wait_for(ROLE_TIMEOUT) == std::future_status::ready);
  const auto adapterRejection = rejectionOf([&adapterFuture] { adapterFuture.get(); });
  BOOST_CHECK(contains(adapterRejection, "DI_TRAINING_ADAPTER_MISMATCH"));
  BOOST_CHECK(sessionOf(handle) == nullptr);
  BOOST_CHECK_EQUAL(operation.shards->loads(), 0U);
  BOOST_CHECK_EQUAL(progress->countOfPhase("complete"), 0U);
  BOOST_CHECK_EQUAL(progress->reports().size(), 0U);

  // A foreign plan: the role binding belongs to another sealed plan.
  auto foreignProgress = std::make_shared<ProgressLog>();
  auto foreignHandle = makeSessionHandle();
  auto foreignFuture = runtime.submitRole(
    operation.sessionId, trainingRole(operation), io,
    trainingPreparation(operation, foreignHandle, foreignProgress->sink(), {},
                        operation.plan, &foreign.binding));
  BOOST_REQUIRE(foreignFuture.valid());
  BOOST_REQUIRE(foreignFuture.wait_for(ROLE_TIMEOUT) == std::future_status::ready);
  const auto foreignRejection = rejectionOf([&foreignFuture] { foreignFuture.get(); });
  BOOST_CHECK(contains(foreignRejection, "sealed plan contract"));
  BOOST_CHECK(sessionOf(foreignHandle) == nullptr);
  BOOST_CHECK_EQUAL(operation.shards->loads(), 0U);
  BOOST_CHECK_EQUAL(foreignProgress->reports().size(), 0U);

  // A plan that is not the plan this role spec carries is rejected the same way.
  auto planProgress = std::make_shared<ProgressLog>();
  auto planHandle = makeSessionHandle();
  auto planFuture = runtime.submitRole(
    operation.sessionId, trainingRole(operation), io,
    trainingPreparation(operation, planHandle, planProgress->sink(), {},
                        foreign.plan, &foreign.binding));
  BOOST_REQUIRE(planFuture.valid());
  BOOST_REQUIRE(planFuture.wait_for(ROLE_TIMEOUT) == std::future_status::ready);
  const auto planRejection = rejectionOf([&planFuture] { planFuture.get(); });
  BOOST_CHECK(!planRejection.empty());
  BOOST_CHECK(sessionOf(planHandle) == nullptr);
  BOOST_CHECK_EQUAL(operation.shards->loads(), 0U);

  // Program material that does not match the sealed binding is rejected too.
  NativeTrainingRoleAdmission tampered;
  tampered.plan = operation.plan;
  tampered.binding = operation.binding;
  tampered.role = ROLE_NAME;
  tampered.requestId = operation.requestId;
  tampered.attemptEpoch = ATTEMPT_EPOCH;
  tampered.adapterId = ADAPTER_ID;
  tampered.programMaterial = foreign.programMaterial;
  tampered.trainingRunner = operation.graphRunner;
  tampered.shards = operation.shards;
  const auto materialRejection = rejectionOf([&tampered] {
    makeNativeTrainingSessionRunner(tampered);
  });
  BOOST_CHECK(!materialRejection.empty());
  BOOST_CHECK_EQUAL(operation.shards->loads(), 0U);
}

// ---------------------------------------------------------------------------
// 8. One worker, two requests, no deadlock
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(TwoRequestsThroughOneWorkerBothTerminate)
{
  FixtureDirectory fixture;
  const auto parked = makeOperation(fixture, "single-worker-a", 1, 0.5f, 4);
  const auto free = makeOperation(fixture, "single-worker-b", 1, 0.25f, 4);

  // Exactly one role worker, so a role that parked without returning its
  // thread would deadlock the second request.
  NativeProviderRuntime runtime(1, 8);
  auto ioA = std::make_shared<RecordingDependencyIo>();
  auto ioB = std::make_shared<RecordingDependencyIo>();
  auto progressA = std::make_shared<ProgressLog>();
  auto progressB = std::make_shared<ProgressLog>();
  auto handleA = makeSessionHandle();
  auto handleB = makeSessionHandle();

  const auto admission = parked.directoryShards->openAdmission(SHARD_ID);
  BOOST_REQUIRE(admission != nullptr);

  auto role = trainingRole(parked);
  role.workStatistics = std::make_shared<NativeWorkStatistics>();
  auto futureA = runtime.submitRole(parked.sessionId, role, ioA,
                                    trainingPreparation(parked, handleA, progressA->sink()));
  // Bounded pump until the first request is parked on its shard admission.
  bool parkedObserved = false;
  for (int attempt = 0; attempt < 600 && !parkedObserved; ++attempt) {
    const auto snapshot = runtime.snapshot();
    parkedObserved = snapshot.dependencyWaitQueuedCount + snapshot.dependencyWaitActiveCount > 0;
    if (!parkedObserved)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  BOOST_REQUIRE(parkedObserved);

  // The single worker is free, so the second request runs to its terminal state
  // while the first one is still parked.
  auto futureB = runtime.submitRole(free.sessionId, trainingRole(free), ioB,
                                    trainingPreparation(free, handleB, progressB->sink()));
  const auto resultB = settle(futureB);
  BOOST_REQUIRE_EQUAL(resultB.outputsByScope.size(), 1U);
  BOOST_CHECK_EQUAL(progressB->countOfPhase("complete"), 1U);
  BOOST_CHECK_EQUAL(progressA->countOfPhase("complete"), 0U);

  // Settling the admission resumes the parked request on the same worker.
  parked.directoryShards->settleAdmission(SHARD_ID);
  const auto resultA = settle(futureA);
  BOOST_REQUIRE_EQUAL(resultA.outputsByScope.size(), 1U);
  BOOST_CHECK_EQUAL(progressA->countOfPhase("complete"), 1U);

  // One admission parks the role only once. All subsequent steps use the reader.
  const auto work = role.workStatistics->snapshot();
  const auto& wait = work.phases.at("role-training-wait");
  BOOST_CHECK_EQUAL(wait.calls, 1U);
  BOOST_CHECK_EQUAL(work.counts.at("training-wait-SHARD-calls"), wait.calls);
  const auto elapsed = work.counts.at("training-wait-SHARD-ns");
  BOOST_CHECK_GT(elapsed, 0U);
  BOOST_CHECK_LE(elapsed, wait.exclusiveWallNs);

  const auto sessionA = sessionOf(handleA);
  const auto sessionB = sessionOf(handleB);
  BOOST_REQUIRE(sessionA != nullptr);
  BOOST_REQUIRE(sessionB != nullptr);
  BOOST_CHECK_EQUAL(sessionA->committedVersion(), 4U);
  BOOST_CHECK_EQUAL(sessionB->committedVersion(), 4U);
  BOOST_CHECK_THROW(sessionA->terminalResult(), std::logic_error);
  BOOST_CHECK_THROW(sessionB->terminalResult(), std::logic_error);
  BOOST_CHECK_EQUAL(ioA->prefetches(), 0U);
  BOOST_CHECK_EQUAL(ioB->prefetches(), 0U);
}

BOOST_AUTO_TEST_SUITE_END()

} // namespace ndnsf::di::test

// Not reachable in this environment, and therefore not asserted here:
//
//   * The NativeProviderHandler invocation wrapper: Selection decode, the
//     DI_TRAINING_* pre-run admission codes, the execution lease and attempt
//     authority, and the terminal Response publication.  Reaching them needs a
//     CollaborationContext whose Selection this environment cannot produce.
//   * The Core transport hop: a ServiceUser V3 invocation is rejected with
//     "v3 invocation requires Controller authority and tokens" when no
//     Controller version is adopted.
//   * A requester-side progress query object: no User operation exists here, so
//     the cancellation case asserts the Provider settled no result and that the
//     requester rejects an empty payload instead.
