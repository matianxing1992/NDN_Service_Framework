#include "tests/boost-test.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ProviderRoleWorker.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeSelectionJsonValues.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-training-session.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-local.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-object-delivery.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-optimizer.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-plan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-program.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-shard-reader.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-state-store.hpp"
#include "ndn-service-framework/ProducerDataNaming.hpp"
#include "tests/fixtures/spec294/training-plan-fixture.hpp"
#include "tests/fixtures/spec294/training-runtime-fixture.hpp"

#include <ndn-cxx/name.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iomanip>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace ndnsf::di::test {
namespace {

using namespace ndnsf::di::training_fixture;

/** Fixed graph row capacity of this suite's training graph. */
constexpr std::uint64_t SAMPLE_CAPACITY = 64;
/** Rows one synchronous-DP global step reads from the sealed step table. */
constexpr std::uint64_t SAMPLES_PER_STEP = 64;
/** Current attempt every admitted role, edge and object is bound to. */
constexpr std::uint64_t ATTEMPT_EPOCH = 1;
/** Canonical request identity of every session and sealed edge of this suite. */
constexpr char REQUEST_ID[] = "/request/spec294-transport";
/** Session identity the delivery port is opened under. */
constexpr char SESSION_ID[] = "/session/spec294-transport";
/** Public naming label of the sealed object names. */
constexpr char PUBLIC_REQUEST_LABEL[] = "spec294-transport";
/** Adapter identity the prepared training graph was prepared for. */
constexpr char ADAPTER_ID[] = "onnxruntime-cpu";
/** Header of the fixture-owned shard file. */
constexpr char SHARD_FILE_MAGIC[] = "ndnsf-di-training-shard-file-v1";
/** Initial value of every trainable element; a power of two keeps the whole
 *  local computation exactly representable in float32. */
constexpr float INITIAL_VALUE = 0.25f;
/** Sealed learning rate; a power of two keeps the update exactly representable. */
constexpr double LEARNING_RATE = 0.25;
/** Bounded wait of one parked session; no case ever waits without a bound. */
constexpr std::chrono::seconds WAIT_BOUND{5};

// ---------------------------------------------------------------------------
// Layout, training graph and shard document owned by this suite
// ---------------------------------------------------------------------------

/** One trainable vector parameter of the suite's graph. */
struct ParameterShape
{
  std::string name;
  std::size_t elements = 0;
};

/** Three parameters whose byte extents force three sealed buckets: each of the
 *  first two exceeds the sealed bucket bound on its own and the third does not
 *  fit into the bucket before it. */
std::vector<ParameterShape>
suiteParameters()
{
  return {{"W0", 16400}, {"W1", 16400}, {"W2", 100}};
}

std::vector<std::string>
graphInputNames(const std::vector<ParameterShape>& parameters)
{
  std::vector<std::string> names{"X", "Y", "mask"};
  for (const auto& parameter : parameters)
    names.push_back(parameter.name);
  return names;
}

std::vector<std::string>
graphOutputNames(const std::vector<ParameterShape>& parameters)
{
  std::vector<std::string> names{"lossSum"};
  for (const auto& parameter : parameters)
    names.push_back("grad_" + parameter.name);
  return names;
}

/** One trainable vector per parameter, so the layout and the graph agree. */
TrainingLayout
suiteLayout(const std::vector<ParameterShape>& parameters)
{
  TrainingLayout layout;
  layout.inputs = {{"X", "float32", {64, 1}}, {"Y", "float32", {64, 1}},
                   {"mask", "float32", {64, 1}}};
  layout.lossOutput = "lossSum";
  layout.outputNames.push_back("lossSum");
  std::uint64_t offset = 0;
  for (const auto& parameter : parameters) {
    TrainingParameterPort port;
    port.name = parameter.name;
    port.gradientOutput = "grad_" + parameter.name;
    port.dtype = "float32";
    port.shape = {static_cast<std::int64_t>(parameter.elements)};
    port.offset = offset;
    offset += parameter.elements;
    layout.parameters.push_back(port);
    layout.outputNames.push_back(port.gradientOutput);
  }
  layout.predictionInputs = {{"X", "float32", {64, 1}}};
  layout.predictionOutputNames = {"pred"};
  layout.sampleCapacity = SAMPLE_CAPACITY;
  layout.validate();
  return layout;
}

/** ReduceSum over the given axes (opset 13 axes input), keeping the reduced
 *  rank so a per-element gradient keeps its parameter shape. */
void
addAxisReduction(onnx::GraphProto* graph, const std::string& stem, const std::string& input,
                 std::initializer_list<std::int64_t> axes, const std::string& axesName,
                 const std::string& output)
{
  addInt64Initializer(graph, axesName, {static_cast<std::int64_t>(axes.size())}, axes);
  auto* reduce = addNode(graph, "ReduceSum", stem + "/reduce", {input, axesName}, {output});
  auto* keep = reduce->add_attribute();
  keep->set_name("keepdims");
  keep->set_type(onnx::AttributeProto::INT);
  keep->set_i(0);
}

/**
 * Training graph of this suite: every parameter vector predicts `X` for every
 * element, the masked squared error is summed into `lossSum` and each
 * `grad_<W>` is that parameter's exact summed gradient over the batch rows.
 */
onnx::ModelProto
suiteTrainingModel(const std::vector<ParameterShape>& parameters)
{
  auto model = emptyModel("spec294-transport-training");
  auto* graph = model.mutable_graph();
  addValueInfo(graph, "X", {64, 1});
  addValueInfo(graph, "Y", {64, 1});
  addValueInfo(graph, "mask", {64, 1});
  for (const auto& parameter : parameters)
    addValueInfo(graph, parameter.name, {static_cast<std::int64_t>(parameter.elements)});
  addValueInfo(graph, "lossSum", {1}, true);
  for (const auto& parameter : parameters)
    addValueInfo(graph, "grad_" + parameter.name,
                 {static_cast<std::int64_t>(parameter.elements)}, true);
  addFloatInitializer(graph, "half", {1}, {0.5f});

  std::string accumulated;
  for (const auto& parameter : parameters) {
    const auto stem = "p_" + parameter.name;
    addNode(graph, "Mul", stem + "/pred", {"X", parameter.name}, {stem + "/t"});
    addNode(graph, "Sub", stem + "/diff", {stem + "/t", "Y"}, {stem + "/d"});
    addNode(graph, "Mul", stem + "/square", {stem + "/d", stem + "/d"}, {stem + "/s"});
    addNode(graph, "Mul", stem + "/masked", {stem + "/s", "mask"}, {stem + "/m"});
    addNode(graph, "Mul", stem + "/halved", {stem + "/m", "half"}, {stem + "/h"});
    addScalarReduction(graph, stem + "/part", stem + "/h", {0, 1}, stem + "_axes",
                       stem + "_shape", stem + "/part_out");
    addNode(graph, "Mul", stem + "/gmask", {stem + "/d", "mask"}, {stem + "/gm"});
    addNode(graph, "Mul", stem + "/gvec", {stem + "/gm", "X"}, {stem + "/gv"});
    addAxisReduction(graph, stem + "/grad", stem + "/gv", {0}, stem + "_gaxes",
                     "grad_" + parameter.name);
    if (accumulated.empty()) {
      accumulated = stem + "/part_out";
    }
    else {
      const auto next = "loss/sum_" + parameter.name;
      addNode(graph, "Add", "loss/add_" + parameter.name, {accumulated, stem + "/part_out"},
              {next});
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
    throw std::runtime_error("failed to serialize the transport training graph");
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  output.write(wire.data(), static_cast<std::streamsize>(wire.size()));
  if (!output)
    throw std::runtime_error("failed to write the transport training graph");
}

/** Deterministic samples whose features and labels keep every intermediate of
 *  the suite's graph exactly representable in float32. */
std::vector<TrainingSample>
suiteSamples(std::size_t count)
{
  static const float features[] = {1.0f, 2.0f, 4.0f};
  std::vector<TrainingSample> samples;
  samples.reserve(count);
  for (std::size_t index = 0; index < count; ++index) {
    const auto feature = features[index % 3];
    samples.push_back(TrainingSample{{feature}, {2.0f * feature}});
  }
  return samples;
}

/** One local shard as it is stored in the fixture-owned directory. */
struct ShardFile
{
  std::string version;
  std::size_t featureWidth = 1;
  std::size_t labelWidth = 1;
  std::vector<TrainingSample> samples;
};

void
writeShardFile(const std::filesystem::path& path, const ShardFile& shard)
{
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  output << SHARD_FILE_MAGIC << "\n" << shard.version << "\n"
         << shard.featureWidth << ' ' << shard.labelWidth << ' '
         << shard.samples.size() << "\n" << std::setprecision(9);
  for (const auto& sample : shard.samples) {
    for (const auto value : sample.features)
      output << value << ' ';
    for (const auto value : sample.labels)
      output << value << ' ';
    output << "\n";
  }
  if (!output)
    throw std::runtime_error("failed to write the training shard file");
}

ShardFile
readShardFile(const std::filesystem::path& path)
{
  std::ifstream input(path, std::ios::binary);
  std::string magic;
  std::string version;
  std::size_t featureWidth = 0;
  std::size_t labelWidth = 0;
  std::size_t count = 0;
  input >> magic >> version >> featureWidth >> labelWidth >> count;
  if (!input || magic != SHARD_FILE_MAGIC)
    throw std::invalid_argument("training shard file header is invalid");
  ShardFile shard;
  shard.version = version;
  shard.featureWidth = featureWidth;
  shard.labelWidth = labelWidth;
  shard.samples.reserve(count);
  for (std::size_t index = 0; index < count; ++index) {
    TrainingSample sample;
    sample.features.resize(featureWidth);
    sample.labels.resize(labelWidth);
    for (auto& value : sample.features)
      input >> value;
    for (auto& value : sample.labels)
      input >> value;
    if (!input)
      throw std::invalid_argument("training shard file sample is truncated");
    shard.samples.push_back(std::move(sample));
  }
  return shard;
}

std::string
shardFileDigest(const std::filesystem::path& path)
{
  std::ifstream input(path, std::ios::binary);
  const std::string bytes((std::istreambuf_iterator<char>(input)),
                          std::istreambuf_iterator<char>());
  if (bytes.empty())
    throw std::runtime_error("training shard file is empty");
  return nativePlanningDigest(bytes);
}

/** Filesystem-backed shard source that verifies the stored version and digest
 *  before it builds a reader. */
class FileShardSource final : public NativeTrainingShardSource
{
public:
  FileShardSource(std::filesystem::path root, std::size_t sampleCapacity)
    : m_root(std::move(root))
    , m_sampleCapacity(sampleCapacity)
  {
  }

  NativeTrainingShardLoad
  load(const NativeTrainingShardIdentityV1& shard) const override
  {
    const auto path = m_root / (shard.id + ".shard");
    if (!std::filesystem::exists(path))
      throw std::invalid_argument("training shard source has no file for the admitted id");
    auto file = readShardFile(path);
    if (file.version != shard.version)
      throw std::invalid_argument("training shard file version differs from the admitted one");
    const auto digest = shardFileDigest(path);
    if (digest != shard.digest)
      throw std::invalid_argument("training shard file digest differs from the admitted one");
    NativeTrainingShardLoad result;
    result.reader = TrainingShardReader(std::move(file.samples), file.featureWidth,
                                        file.labelWidth, m_sampleCapacity, file.version,
                                        digest);
    return result;
  }

private:
  std::filesystem::path m_root;
  std::size_t m_sampleCapacity;
};

// ---------------------------------------------------------------------------
// Sealed plan, program and role bindings
// ---------------------------------------------------------------------------

/** Everything one admitted multi-replica training request owns. */
struct World
{
  std::filesystem::path directory;
  std::filesystem::path modelPath;
  TrainingLayout layout;
  std::vector<ParameterShape> parameters;
  TrainingProgram program;
  std::shared_ptr<const NativeTrainingPlanV1> plan;
  std::vector<NativeTrainingRoleBindingV1> bindings;
  std::shared_ptr<FileShardSource> shards;
  std::shared_ptr<NativeModelRunner> runner;
  std::vector<std::vector<TrainingSample>> samplesByRole;
  std::vector<std::string> shardDigests;
  std::uint64_t replicas = 0;
  std::uint64_t steps = 0;
  TrainingBucketLayout buckets;
  /** Ordered logical role names of the sealed plan, owned here. */
  std::vector<std::string> roles;

  /** One sealed role name. `plan.roles()` returns by value, so the names are
   *  cached in this world instead of borrowed from a temporary. */
  const std::string&
  role(std::uint64_t index) const
  {
    return roles.at(static_cast<std::size_t>(index));
  }
};

/** Sealed synchronous-DP spec whose shard digests name the fixture files. */
TrainingSpec
suiteSpec(std::uint64_t replicas, std::uint64_t steps,
          const std::vector<std::string>& shardDigests)
{
  auto spec = makeSyncDpSpec(replicas, steps, 1);
  spec.optimizer.learningRate = LEARNING_RATE;
  for (std::size_t role = 0; role < spec.roles.size(); ++role)
    spec.roles[role].shard.digest = shardDigests[role];
  for (auto& step : spec.steps) {
    for (auto& range : step.ranges)
      range.range.digest = shardDigests[static_cast<std::size_t>(range.roleIndex)];
  }
  return spec;
}

/** Write the graph and one shard per role, then seal the plan that matches. */
World
makeWorld(const FixtureDirectory& fixture, const std::string& stem, std::uint64_t replicas,
          std::uint64_t steps)
{
  World world;
  world.replicas = replicas;
  world.steps = steps;
  world.parameters = suiteParameters();
  world.directory = fixture.root() / stem;
  std::filesystem::create_directories(world.directory);
  world.layout = suiteLayout(world.parameters);
  world.modelPath = world.directory / "train.onnx";
  writeModel(world.modelPath, suiteTrainingModel(world.parameters));

  // Role r's sealed step ranges are absolute, so its shard file covers every
  // range the sealed step table assigns to it.
  for (std::uint64_t role = 0; role < replicas; ++role) {
    ShardFile shard;
    shard.version = "v1";
    shard.samples = suiteSamples(static_cast<std::size_t>((role + 1) * steps * SAMPLES_PER_STEP));
    const auto path = world.directory / ("shard-" + std::to_string(role) + ".shard");
    writeShardFile(path, shard);
    world.shardDigests.push_back(shardFileDigest(path));
    world.samplesByRole.push_back(shard.samples);
  }

  std::vector<std::vector<float>> initialValues;
  std::vector<std::uint64_t> parameterByteSizes;
  for (const auto& parameter : world.parameters) {
    initialValues.emplace_back(parameter.elements, INITIAL_VALUE);
    parameterByteSizes.push_back(parameter.elements * sizeof(float));
  }
  world.program = TrainingProgram("train", "predict", world.layout, initialValues,
                                  nativePlanningDigest(stem + "-frozen-base"));
  const auto geometry = nativeTrainingGeometryFromLayout(world.layout);
  const auto plan = buildNativeTrainingPlanV1(
    suiteSpec(replicas, steps, world.shardDigests), geometry, world.program.digest(),
    world.program.layoutDigest(), world.program.initializerDigest(),
    world.program.frozenBaseDigest(), nativePlanningDigest(stem + "-source"),
    nativePlanningDigest(stem + "-graph"), parameterByteSizes);
  world.plan = std::make_shared<const NativeTrainingPlanV1>(plan);
  world.roles = world.plan->roles();
  for (std::uint64_t role = 0; role < replicas; ++role)
    world.bindings.push_back(nativeTrainingRoleBindingFor(*world.plan, role));
  world.buckets = makeTrainingBucketLayout(world.plan->bucketBytes, geometry.parameterCount);
  world.shards = std::make_shared<FileShardSource>(world.directory, SAMPLE_CAPACITY);
  world.runner = createOnnxRunner(world.modelPath, graphInputNames(world.parameters),
                                  graphOutputNames(world.parameters), "training-output");
  return world;
}

/** The sealed step range of one role in one global step. */
TrainingShardRange
stepRangeOf(const World& world, std::uint64_t round, std::uint64_t role)
{
  const auto& ranges = world.plan->spec.steps[static_cast<std::size_t>(round)].ranges;
  const auto found = std::find_if(ranges.begin(), ranges.end(),
    [role] (const TrainingStepRoleRange& entry) { return entry.roleIndex == role; });
  if (found == ranges.end())
    throw std::invalid_argument("sealed step table has no range for this role");
  return found->range;
}

// ---------------------------------------------------------------------------
// Sealed projected training edges
// ---------------------------------------------------------------------------

/** One projected NDNSF_DATA_V1 endpoint per sealed training edge class.
 *
 * The endpoint is built like the production role projection: the writer's own
 * Producer prefix, the sealed readers, the sealed protection profile and one
 * `training/<kind>` tensor, projected through the maintained
 * `projectTensorEndpoint` so the sealed object name is the production name. */
DependencyEdge
sealedTrainingEdge(const World& world, const NativeTrainingPlanEdgeV1& sealed,
                   const std::string& consumerRole)
{
  const auto writer = sealed.writers.front();
  const auto roles = world.plan->roles();
  const auto writerIndex = static_cast<std::uint64_t>(
    std::find(roles.begin(), roles.end(), writer) - roles.begin());
  NativeTensorEndpointV3 endpoint;
  endpoint.producerNamespace = "/provider/" + writer;
  endpoint.requester = "/user";
  endpoint.requestId = REQUEST_ID;
  endpoint.publicRequestId = PUBLIC_REQUEST_LABEL;
  endpoint.attempt = ATTEMPT_EPOCH;
  endpoint.planDigest = world.bindings.front().planDigest;
  endpoint.groupId = "training/" + sealed.operationKind + "/" + writer;
  endpoint.groupEpoch = "epoch-1";
  endpoint.dependencyId = endpoint.groupId;
  endpoint.operation = sealed.operationKind;
  endpoint.round = 0;
  endpoint.sourceKind = "ROLE";
  endpoint.producerRole = writer;
  endpoint.producerRank = writerIndex;
  endpoint.consumerRole = consumerRole;
  endpoint.consumerRoles = sealed.readers;
  endpoint.tensorId = "training/" + sealed.operationKind;
  endpoint.tensorDigest = nativePlanningDigest("tensor/" + sealed.operationKind + "/" + writer);
  endpoint.layoutDigest = nativePlanningDigest("layout/" + sealed.operationKind);
  endpoint.targetLayoutDigest = endpoint.layoutDigest;
  endpoint.segmentCount = 1;
  endpoint.manifestDigest = nativePlanningDigest("manifest/" + sealed.operationKind + "/" +
                                                 writer);
  endpoint.securityProfile = "NDNSF_DATA_V1";
  endpoint.noProgressDeadlineMs = 1000;
  endpoint.hardDeadlineMs = 2000;
  endpoint.namingStepId = "role-execution";
  endpoint.namingPortId = "object";
  endpoint.namingCapabilityDigest = nativePlanningDigest("capability/" + sealed.operationKind);
  endpoint.endpointDigest = detail::tensorEndpointDigest(endpoint);
  return projectTensorEndpoint(endpoint, endpoint.groupId, "/provider/" + writer);
}

/** The sealed edges one role reads and writes, in sealed edge order. */
struct RoleEdges
{
  std::vector<DependencyEdge> inputs;
  std::vector<DependencyEdge> outputs;
};

RoleEdges
sealedEdgesFor(const World& world, std::uint64_t roleIndex)
{
  RoleEdges edges;
  const auto role = world.role(roleIndex);
  for (const auto& sealed : world.plan->edges) {
    const auto writer = sealed.writers.front();
    if (writer == role) {
      edges.outputs.push_back(sealedTrainingEdge(world, sealed, sealed.readers.front()));
    }
    else if (std::find(sealed.readers.begin(), sealed.readers.end(), role) !=
             sealed.readers.end()) {
      edges.inputs.push_back(sealedTrainingEdge(world, sealed, role));
    }
  }
  return edges;
}

const DependencyEdge&
inputEdgeOf(const RoleEdges& edges, const std::string& kind, const std::string& writer)
{
  for (const auto& edge : edges.inputs) {
    if (edge.operationKind == kind && edge.producerRole == writer)
      return edge;
  }
  throw std::invalid_argument("this role has no sealed input edge for " + kind);
}

const DependencyEdge&
outputEdgeOf(const RoleEdges& edges, const std::string& kind)
{
  for (const auto& edge : edges.outputs) {
    if (edge.operationKind == kind)
      return edge;
  }
  throw std::invalid_argument("this role has no sealed output edge for " + kind);
}

/** Step coordinate a derived training object scope carries. */
std::uint64_t
stepOfScope(const std::string& scope)
{
  const auto marker = scope.rfind("/step/");
  if (marker == std::string::npos)
    throw std::invalid_argument("derived training scope carries no step");
  std::uint64_t value = 0;
  for (std::size_t index = marker + 6; index < scope.size() && scope[index] != '/'; ++index) {
    if (scope[index] < '0' || scope[index] > '9')
      throw std::invalid_argument("derived training scope step is not decimal");
    value = value * 10 + static_cast<std::uint64_t>(scope[index] - '0');
  }
  return value;
}

// ---------------------------------------------------------------------------
// Protected dependency delivery double
// ---------------------------------------------------------------------------

/** One outstanding or settled object read of the delivery double. */
struct HubRead
{
  std::promise<TensorBundle> promise;
  std::vector<std::function<void()>> observers;
  bool settled = false;
};

/** One published object of the delivery double. */
struct HubPublication
{
  std::string name;
  std::string kind;
  std::string producerRole;
  std::uint64_t bucket = 0;
  std::uint64_t round = 0;
  TensorBundle bundle;
};

/**
 * In-memory stand-in for the protected dependency transport of one training
 * invocation.  It keys every object by its complete sealed Data name, delivers
 * a published object to every outstanding read of that name and can lose an
 * object by failing its read.  It owns no thread: a read settles on the thread
 * that publishes, which is the only event source this suite drives.
 */
class TransportHub
{
public:
  /** Names whose first read fails, modelling one lost object. */
  std::set<std::string> failFirstRead;
  /** Names whose every read fails, modelling a permanently lost object. */
  std::set<std::string> failEveryRead;

  /**
   * Open one read of a sealed object name.
   *
   * A lost object fails its read at once.  Every other read parks, even when
   * the object is already published: a read must never settle before the
   * caller has armed its own wake token, otherwise a caller that starts a read
   * and then arms could arm a token that nothing will ever fire.
   */
  std::shared_ptr<HubRead>
  open(const std::string& name)
  {
    auto read = std::make_shared<HubRead>();
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto attempt = ++m_readCount[name];
    m_readOrder.push_back(name);
    const bool failed = m_cancelled || failEveryRead.count(name) != 0 ||
                        (failFirstRead.count(name) != 0 && attempt == 1);
    if (failed) {
      read->settled = true;
      read->promise.set_exception(std::make_exception_ptr(
        std::runtime_error("training object read failed: " + name)));
      return read;
    }
    m_pending.emplace_back(name, read);
    return read;
  }

  /**
   * Register one completion observer.
   *
   * Registration always notifies once, and a parked read notifies again when
   * it settles.  The session arms its wake token after it starts a read and
   * arms it a second time when it refetches one, so a read that never notified
   * at registration would leave the second arm on an unfired token.  The
   * observer only fulfills a promise, so an extra notification is a spurious
   * wake and never a second delivery of the result.
   */
  void
  observe(const std::shared_ptr<HubRead>& read, std::function<void()> observer)
  {
    if (!observer)
      return;
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      if (!read->settled)
        read->observers.push_back(observer);
    }
    observer();
  }

  /** Settle every parked read whose object is already published. */
  void
  pump()
  {
    std::vector<std::pair<std::shared_ptr<HubRead>, TensorBundle>> ready;
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      for (auto entry = m_pending.begin(); entry != m_pending.end();) {
        const auto found = m_objects.find(entry->first);
        if (found == m_objects.end()) {
          ++entry;
          continue;
        }
        ready.emplace_back(entry->second, found->second);
        entry = m_pending.erase(entry);
      }
    }
    for (const auto& entry : ready)
      settle(*entry.first, entry.second, nullptr);
  }

  /** Publish one object under its complete sealed name. */
  void
  publish(const std::string& name, TensorBundle bundle, HubPublication record)
  {
    std::vector<std::shared_ptr<HubRead>> waiters;
    TensorBundle stored;
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      if (bundle.expectedSegments == 0)
        bundle.expectedSegments = 1;
      stored = bundle;
      record.name = name;
      record.bundle = bundle;
      m_objects[name] = std::move(bundle);
      ++m_publishCount[name];
      m_publications.push_back(std::move(record));
      for (auto entry = m_pending.begin(); entry != m_pending.end();) {
        if (entry->first == name) {
          waiters.push_back(entry->second);
          entry = m_pending.erase(entry);
        }
        else {
          ++entry;
        }
      }
    }
    for (const auto& waiter : waiters)
      settle(*waiter, stored, nullptr);
  }

  void
  cancel()
  {
    std::vector<std::shared_ptr<HubRead>> waiters;
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      ++m_cancels;
      m_cancelled = true;
      for (const auto& entry : m_pending)
        waiters.push_back(entry.second);
      m_pending.clear();
    }
    for (const auto& waiter : waiters) {
      settle(*waiter, TensorBundle{}, std::make_exception_ptr(
        std::runtime_error("training object read cancelled")));
    }
  }

  void
  drain()
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    ++m_drains;
    m_drainedPending = m_pending.size();
  }

  unsigned
  readCount(const std::string& name) const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto found = m_readCount.find(name);
    return found == m_readCount.end() ? 0U : found->second;
  }

  unsigned
  publishCount(const std::string& name) const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto found = m_publishCount.find(name);
    return found == m_publishCount.end() ? 0U : found->second;
  }

  std::vector<std::string>
  readOrder() const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_readOrder;
  }

  std::size_t
  pendingCount() const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_pending.size();
  }

  std::vector<HubPublication>
  publications() const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_publications;
  }

  std::vector<HubPublication>
  publicationsOf(const std::string& kind, const std::string& producer) const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<HubPublication> selected;
    for (const auto& publication : m_publications) {
      if (publication.kind == kind && publication.producerRole == producer)
        selected.push_back(publication);
    }
    return selected;
  }

  unsigned
  cancels() const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_cancels;
  }

  unsigned
  drains() const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_drains;
  }

  std::size_t
  drainedPending() const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_drainedPending;
  }

private:
  void
  settle(HubRead& read, const TensorBundle& bundle, std::exception_ptr error)
  {
    std::vector<std::function<void()>> observers;
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      read.settled = true;
      observers.swap(read.observers);
    }
    if (error)
      read.promise.set_exception(error);
    else
      read.promise.set_value(bundle);
    for (auto& observer : observers)
      observer();
  }

  mutable std::mutex m_mutex;
  std::map<std::string, TensorBundle> m_objects;
  std::map<std::string, unsigned> m_readCount;
  std::map<std::string, unsigned> m_publishCount;
  std::vector<std::string> m_readOrder;
  std::vector<std::pair<std::string, std::shared_ptr<HubRead>>> m_pending;
  std::vector<HubPublication> m_publications;
  bool m_cancelled = false;
  unsigned m_cancels = 0;
  unsigned m_drains = 0;
  std::size_t m_drainedPending = 0;
};

/** Delivery port of one training role over the shared in-memory hub. */
class HubDependencyIo final : public DependencyIo, public PromptCancellableDependencyIo
{
public:
  HubDependencyIo(std::shared_ptr<TransportHub> hub, std::string role)
    : m_hub(std::move(hub))
    , m_role(std::move(role))
  {
  }

  std::future<TensorBundle>
  prefetchInput(const std::string&, const DependencyEdge& edge) override
  {
    return m_hub->open(edge.plannedDataName)->promise.get_future();
  }

  void
  publishOutput(const std::string&, const DependencyEdge& edge,
                const TensorBundle& bundle) override
  {
    HubPublication record;
    record.kind = edge.operationKind;
    record.producerRole = edge.producerRole;
    record.bucket = edge.microbatch;
    record.round = stepOfScope(edge.scope);
    m_hub->publish(edge.plannedDataName, bundle, std::move(record));
  }

  bool
  supportsPromptPrefetchCancellation(const DependencyEdge&) const noexcept override
  {
    return true;
  }

  PrefetchOperation
  prefetchInputWithFirstReadBarrier(const std::string&, const DependencyEdge& edge) override
  {
    auto read = m_hub->open(edge.plannedDataName);
    PrefetchOperation operation;
    operation.result = read->promise.get_future();
    std::promise<void> started;
    started.set_value();
    operation.firstReadStarted = started.get_future().share();
    auto hub = m_hub;
    operation.notifyWhenReady = [hub, read] (std::function<void()> observer) {
      hub->observe(read, std::move(observer));
    };
    return operation;
  }

  void
  cancelPendingPrefetches() noexcept override
  {
    m_hub->cancel();
  }

  void
  drainPendingPrefetches() noexcept override
  {
    m_hub->drain();
  }

private:
  std::shared_ptr<TransportHub> m_hub;
  std::string m_role;
};

// ---------------------------------------------------------------------------
// Independent expectation of one multi-replica round
// ---------------------------------------------------------------------------

/** One role's raw contribution of one round. */
struct Contribution
{
  std::vector<float> gradient;
  std::uint64_t samples = 0;
  double loss = 0.0;
};

/** Everything one round must produce, computed without the session. */
struct RoundExpectation
{
  std::vector<float> state;
  Contribution self;
  Contribution peer;
  std::vector<float> normalized;
  std::vector<float> candidate;
  std::string candidateDigest;
  std::uint64_t totalSamples = 0;
};

/**
 * Independent expectation of every round of one role's session.
 *
 * The local gradient is computed analytically from the shard samples and the
 * round's parameters, never through the training graph; the peer's
 * contribution is the one this suite injects.  The expectation is summed in
 * sealed role order, divided once by the total valid sample count and updated
 * with the sealed SGD rule, exactly as the contract requires.
 */
class RoundOracle
{
public:
  RoundOracle(const World& world, std::uint64_t selfRole,
              std::vector<Contribution> peerByRound)
    : m_world(world)
    , m_selfRole(selfRole)
  {
    const auto parameterCount = static_cast<std::size_t>(world.layout.parameterCount());
    std::vector<float> state;
    for (const auto& values : world.program.initialValues())
      state.insert(state.end(), values.begin(), values.end());
    for (std::uint64_t round = 0; round < world.steps; ++round) {
      RoundExpectation expectation;
      expectation.state = state;
      expectation.self = analyticContribution(state, round, selfRole);
      expectation.peer = peerByRound.at(static_cast<std::size_t>(round));
      expectation.totalSamples = expectation.self.samples + expectation.peer.samples;
      std::vector<float> total(parameterCount, 0.0f);
      for (std::uint64_t role = 0; role < world.replicas; ++role) {
        const auto& contribution = role == selfRole ? expectation.self : expectation.peer;
        for (std::size_t index = 0; index < parameterCount; ++index)
          total[index] += contribution.gradient[index];
      }
      expectation.normalized.resize(parameterCount);
      for (std::size_t index = 0; index < parameterCount; ++index) {
        expectation.normalized[index] = static_cast<float>(
          static_cast<double>(total[index]) /
          static_cast<double>(expectation.totalSamples));
      }
      expectation.candidate.resize(parameterCount);
      for (std::size_t index = 0; index < parameterCount; ++index) {
        expectation.candidate[index] = static_cast<float>(
          static_cast<double>(state[index]) -
          LEARNING_RATE * static_cast<double>(expectation.normalized[index]));
      }
      expectation.candidateDigest = nativeTrainingParameterDigest(world.layout,
                                                                  expectation.candidate);
      state = expectation.candidate;
      m_rounds.push_back(std::move(expectation));
    }
  }

  const RoundExpectation&
  round(std::uint64_t index) const
  {
    return m_rounds.at(static_cast<std::size_t>(index));
  }

private:
  /** Exact summed gradient and loss of one role over its sealed step range. */
  Contribution
  analyticContribution(const std::vector<float>& state, std::uint64_t round,
                       std::uint64_t role) const
  {
    const auto range = stepRangeOf(m_world, round, role);
    const auto& samples = m_world.samplesByRole[static_cast<std::size_t>(role)];
    Contribution contribution;
    contribution.gradient.assign(state.size(), 0.0f);
    contribution.samples = range.count;
    double loss = 0.0;
    for (std::uint64_t offset = 0; offset < range.count; ++offset) {
      const auto& sample = samples.at(static_cast<std::size_t>(range.begin + offset));
      const auto feature = static_cast<double>(sample.features.front());
      const auto label = static_cast<double>(sample.labels.front());
      for (std::size_t index = 0; index < state.size(); ++index) {
        const auto difference = feature * static_cast<double>(state[index]) - label;
        contribution.gradient[index] = static_cast<float>(
          static_cast<double>(contribution.gradient[index]) + difference * feature);
        loss += 0.5 * difference * difference;
      }
    }
    contribution.loss = loss;
    return contribution;
  }

  const World& m_world;
  std::uint64_t m_selfRole;
  std::vector<RoundExpectation> m_rounds;
};

/** Deterministic peer contribution whose values stay exactly representable. */
Contribution
makePeerContribution(std::uint64_t round, std::size_t parameterCount, std::uint64_t samples)
{
  Contribution contribution;
  contribution.gradient.resize(parameterCount);
  for (std::size_t index = 0; index < parameterCount; ++index) {
    const auto bucket = static_cast<int>((index + round) % 5) - 2;
    contribution.gradient[index] = 0.25f * static_cast<float>(bucket);
  }
  contribution.samples = samples;
  contribution.loss = 12.5 + static_cast<double>(round);
  return contribution;
}

// ---------------------------------------------------------------------------
// Peer objects of one round
// ---------------------------------------------------------------------------

/** One object the peer role still owes the running session. */
struct OwedObject
{
  std::string kind;
  std::uint64_t round = 0;
  std::uint64_t bucket = 0;
  DependencyEdge edge;
  std::string name;
};

/** Facts and values of one peer object, before it is encoded. */
struct ObjectDraft
{
  TrainingObjectFacts facts;
  std::vector<float> values;
};

/**
 * Builds and publishes the objects the peer role owes one running session.
 *
 * Every object travels through the production encoder on the sealed derived
 * edge of the running role, so a peer object is admitted exactly like an
 * object of a real peer.  A case can mutate a draft to model a fault, withhold
 * a name to model a lost object, or fix the arrival order of the buckets.
 */
class PeerResponder
{
public:
  PeerResponder(const World& world, std::uint64_t selfRole, std::uint64_t peerRole,
                const RoundOracle& oracle)
    : m_world(world)
    , m_selfRole(selfRole)
    , m_peerRole(peerRole)
    , m_oracle(oracle)
    , m_edges(sealedEdgesFor(world, selfRole))
  {
    const auto peer = world.role(peerRole);
    for (std::uint64_t round = 0; round < world.steps; ++round) {
      if (selfRole != 0)
        add(round, "START", 0, peer);
      for (std::uint64_t bucket = 0; bucket < world.buckets.bucketCount(); ++bucket)
        add(round, "GRADIENT", bucket, peer);
      if (selfRole == 0) {
        add(round, "READY", 0, peer);
        add(round, "APPLIED", 0, peer);
        if (round + 1 == world.steps)
          add(round, "COMPLETE", 0, peer);
      }
      else {
        add(round, "DECISION", 0, peer);
        add(round, "ADVANCE", 0, peer);
      }
    }
  }

  /** Objects of one kind and round, in bucket order. */
  std::vector<OwedObject>
  owed(const std::string& kind, std::uint64_t round) const
  {
    std::vector<OwedObject> selected;
    for (const auto& object : m_owed) {
      if (object.kind == kind && object.round == round)
        selected.push_back(object);
    }
    return selected;
  }

  /** Optional mutation of one draft, used by the fault cases. */
  std::function<void(const OwedObject&, ObjectDraft&)> mutate;

  /** Names this responder must never publish. */
  std::set<std::string> withheld;

  /** Names that must be published one at a time, in this order. */
  std::vector<std::string> arrivalOrder;

  /** Publish every owed object whose prerequisites exist. */
  bool
  supply(TransportHub& hub)
  {
    if (!arrivalOrder.empty()) {
      for (const auto& name : arrivalOrder) {
        if (publishOne(hub, name))
          return true;
      }
    }
    bool published = false;
    for (const auto& object : m_owed) {
      if (publishOne(hub, object.name))
        published = true;
    }
    return published;
  }

  /** Digest of the canonical control facts of one published object. */
  static std::string
  controlDigest(const TensorBundle& bundle, const std::string& kind)
  {
    const auto admission = admitTrainingObject(bundle, kind);
    return nativePlanningDigest(nativeCanonicalJson(encodeTrainingObjectFacts(admission.facts)));
  }

private:
  bool
  publishOne(TransportHub& hub, const std::string& name)
  {
    if (m_published.count(name) != 0 || withheld.count(name) != 0)
      return false;
    if (hub.publishCount(name) != 0)
      return false;
    const auto found = std::find_if(m_owed.begin(), m_owed.end(),
      [&name] (const OwedObject& object) { return object.name == name; });
    if (found == m_owed.end())
      return false;
    const auto draft = draftOf(*found, hub);
    if (!draft)
      return false;
    auto bundle = encodeTrainingObject(found->edge.tensors.front(), draft->facts,
                                       draft->values);
    HubPublication record;
    record.kind = found->kind;
    record.producerRole = m_world.role(m_peerRole);
    record.bucket = found->bucket;
    record.round = found->round;
    hub.publish(name, std::move(bundle), std::move(record));
    m_published.insert(name);
    return true;
  }

  void
  add(std::uint64_t round, const std::string& kind, std::uint64_t bucket,
      const std::string& writer)
  {
    OwedObject object;
    object.kind = kind;
    object.round = round;
    object.bucket = bucket;
    object.edge = deriveTrainingObjectEdge(inputEdgeOf(m_edges, kind, writer), round, bucket);
    object.name = object.edge.plannedDataName;
    m_owed.push_back(std::move(object));
  }

  std::optional<ObjectDraft>
  draftOf(const OwedObject& object, const TransportHub& hub) const
  {
    const auto& expectation = m_oracle.round(object.round);
    ObjectDraft draft;
    draft.facts = baseFacts(object);
    if (object.kind == "GRADIENT") {
      const auto index = static_cast<std::size_t>(object.bucket);
      const auto offset = static_cast<std::size_t>(m_world.buckets.offsets[index]);
      const auto count = static_cast<std::size_t>(m_world.buckets.counts[index]);
      draft.values.assign(expectation.peer.gradient.begin() + static_cast<std::ptrdiff_t>(offset),
                          expectation.peer.gradient.begin() +
                            static_cast<std::ptrdiff_t>(offset + count));
      draft.facts.elementOffset = m_world.buckets.offsets[index];
      draft.facts.elementCount = m_world.buckets.counts[index];
      draft.facts.contributionDigest = peerContributionDigest(object.round);
      draft.facts.bucketDigest = trainingValueDigest(draft.values);
      draft.facts.validSamples = expectation.peer.samples;
      draft.facts.lossSum = expectation.peer.loss;
    }
    else if (object.kind == "START") {
      draft.facts.stateDigest = nativeTrainingParameterDigest(m_world.layout,
                                                              expectation.state);
      draft.facts.parameterCount = m_world.layout.parameterCount();
      draft.facts.members = m_world.plan->roles();
    }
    else if (object.kind == "READY") {
      draft.facts.candidateDigest = expectation.candidateDigest;
      draft.facts.contributionDigest = peerContributionDigest(object.round);
      draft.facts.validSamples = expectation.peer.samples;
      draft.facts.lossSum = expectation.peer.loss;
      draft.facts.previousAdvanceDigest = previousAdvanceDigest(object.round, hub);
      if (object.round > 0 && draft.facts.previousAdvanceDigest.empty())
        return std::nullopt;
    }
    else if (object.kind == "DECISION") {
      draft.facts.version = object.round + 1;
      draft.facts.decision = "commit";
      draft.facts.candidateDigest = expectation.candidateDigest;
      draft.facts.members = m_world.plan->roles();
      draft.facts.totalValidSamples = expectation.totalSamples;
    }
    else if (object.kind == "APPLIED") {
      draft.facts.version = object.round + 1;
      draft.facts.candidateDigest = expectation.candidateDigest;
    }
    else if (object.kind == "ADVANCE") {
      draft.facts.version = object.round + 1;
      draft.facts.candidateDigest = expectation.candidateDigest;
      draft.facts.final = object.round + 1 == m_world.steps;
    }
    else if (object.kind == "COMPLETE") {
      draft.facts.version = object.round + 1;
      draft.facts.advanceDigest = publishedAdvanceDigest(object.round, hub);
      if (draft.facts.advanceDigest.empty())
        return std::nullopt;
    }
    if (mutate)
      mutate(object, draft);
    return draft;
  }

  TrainingObjectFacts
  baseFacts(const OwedObject& object) const
  {
    TrainingObjectFacts facts;
    facts.kind = object.kind;
    facts.planDigest = m_world.bindings.front().planDigest;
    facts.requestId = REQUEST_ID;
    facts.attemptEpoch = ATTEMPT_EPOCH;
    facts.parentVersion = object.round;
    facts.writer = m_world.role(m_peerRole);
    facts.bucket = object.bucket;
    facts.bucketCount = m_world.buckets.bucketCount();
    return facts;
  }

  /** Identity of one peer contribution; identical in every bucket. */
  std::string
  peerContributionDigest(std::uint64_t round) const
  {
    return nativePlanningDigest("spec294-transport-contribution/" + m_world.role(m_peerRole) +
                                "/" + std::to_string(round));
  }

  /** Digest of the Advance object the running session published for a round. */
  std::string
  publishedAdvanceDigest(std::uint64_t round, const TransportHub& hub) const
  {
    for (const auto& publication : hub.publications()) {
      if (publication.kind == "ADVANCE" && publication.round == round)
        return controlDigest(publication.bundle, "ADVANCE");
    }
    return {};
  }

  std::string
  previousAdvanceDigest(std::uint64_t round, const TransportHub& hub) const
  {
    if (round == 0)
      return {};
    return publishedAdvanceDigest(round - 1, hub);
  }

  const World& m_world;
  std::uint64_t m_selfRole;
  std::uint64_t m_peerRole;
  const RoundOracle& m_oracle;
  RoleEdges m_edges;
  std::vector<OwedObject> m_owed;
  std::set<std::string> m_published;
};

// ---------------------------------------------------------------------------
// Session harness
// ---------------------------------------------------------------------------

/** Canonical progress reports of one session. */
class ProgressLog
{
public:
  std::function<void(const NativeTrainingProgressReport&)>
  sink()
  {
    return [this] (const NativeTrainingProgressReport& report) {
      std::lock_guard<std::mutex> lock(m_mutex);
      m_reports.push_back(report);
    };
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
};

/** One admitted role: its session, its delivery port and its progress log. */
struct RoleSession
{
  std::shared_ptr<NativeTrainingSession> session;
  std::shared_ptr<HubDependencyIo> io;
  std::shared_ptr<ProgressLog> progress;
  RoleEdges edges;
};

RoleSession
makeRoleSession(const World& world, std::uint64_t roleIndex,
                const std::shared_ptr<TransportHub>& hub,
                const std::function<void(RoleEdges&)>& mutateEdges = {})
{
  RoleSession role;
  role.edges = sealedEdgesFor(world, roleIndex);
  if (mutateEdges)
    mutateEdges(role.edges);
  role.io = std::make_shared<HubDependencyIo>(hub, world.role(roleIndex));
  role.progress = std::make_shared<ProgressLog>();
  NativeTrainingSession::Admission admission;
  admission.plan = world.plan;
  admission.binding = world.bindings.at(static_cast<std::size_t>(roleIndex));
  admission.program = world.program;
  admission.role = world.role(roleIndex);
  admission.requestId = REQUEST_ID;
  admission.attemptEpoch = ATTEMPT_EPOCH;
  admission.adapterId = ADAPTER_ID;
  admission.trainingRunner = world.runner;
  admission.shards = world.shards;
  admission.progressSink = role.progress->sink();
  role.session = std::make_shared<NativeTrainingSession>(std::move(admission));
  NativeTrainingTransport transport;
  transport.io = role.io;
  transport.sessionId = SESSION_ID;
  transport.inputs = role.edges.inputs;
  transport.outputs = role.edges.outputs;
  role.session->attachTransport(std::move(transport));
  return role;
}

/** Outcome of driving one session until it settles or stalls. */
struct Drive
{
  bool terminal = false;
  std::string error;
  unsigned advances = 0;
  unsigned waits = 0;
};

/**
 * Park on one session wait: supply the peer's objects, settle every read whose
 * object exists and then wait for the session's own resume token.
 *
 * The session arms a wake token per wait and arms it again when it refetches a
 * read, so advancing again before that token fired would arm the same token
 * twice.  The caller therefore only advances once the token is ready.
 */
bool
parkedWaitSettled(const NativeTrainingAdvanceResult& result, TransportHub& hub,
                  PeerResponder& responder)
{
  responder.supply(hub);
  hub.pump();
  if (!result.resume.valid())
    return true;
  return result.resume.wait_for(WAIT_BOUND) == std::future_status::ready;
}

/** Advance one session, parking on its wait tokens and supplying the peer. */
Drive
driveSession(const RoleSession& role, TransportHub& hub, PeerResponder& responder,
             unsigned maxAdvances = 256)
{
  Drive drive;
  for (unsigned index = 0; index < maxAdvances; ++index) {
    try {
      const auto result = role.session->advance();
      ++drive.advances;
      if (result.state == NativeTrainingAdvance::Terminal) {
        drive.terminal = true;
        break;
      }
      if (result.state == NativeTrainingAdvance::LocalExecution)
        continue;
      ++drive.waits;
      if (!parkedWaitSettled(result, hub, responder)) {
        drive.error = "training session wait never settled";
        break;
      }
    }
    catch (const std::exception& error) {
      drive.error = error.what();
      break;
    }
  }
  return drive;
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

/** Component values of one canonical Name URI. */
std::vector<std::string>
nameComponents(const std::string& uri)
{
  std::vector<std::string> components;
  const ndn::Name name(uri);
  for (const auto& component : name) {
    components.emplace_back(reinterpret_cast<const char*>(component.value()),
                            component.value_size());
  }
  return components;
}

/** Sealed Producer prefix every training object name of this suite keeps. */
std::string
producerPrefix(const std::string& producer)
{
  return ndn_service_framework::makeProducerDataPrefix(ndn::Name(producer), "NDNSF-DI",
                                                       "tensor")
    .toUri(ndn::name::UriFormat::CANONICAL);
}

/** Values of one admitted value tensor. */
std::vector<float>
admittedValues(const TrainingObjectAdmission& admission, const std::string& bundleName)
{
  const auto valueName = trainingObjectValueTensorName(bundleName);
  for (const auto& tensor : admission.tensors) {
    if (tensor.name != valueName)
      continue;
    std::vector<float> values(tensor.payload.size() / sizeof(float));
    if (!values.empty())
      std::memcpy(values.data(), tensor.payload.data(), values.size() * sizeof(float));
    return values;
  }
  throw std::invalid_argument("admitted object carries no value tensor");
}

/** Flat parameter values of an encoded training result table. */
std::vector<float>
tableValues(const NativeJson& table)
{
  std::vector<float> values;
  for (const auto& entry : table) {
    for (const auto& value : entry.at("values"))
      values.push_back(value.get<float>());
  }
  return values;
}

/** One world of two replicas with the peer contributions every case injects. */
struct Fixture
{
  Fixture(const std::string& stem, std::uint64_t steps)
    : world(makeWorld(directory, stem, 2, steps))
  {
  }

  FixtureDirectory directory;
  World world;
};

} // namespace

BOOST_AUTO_TEST_SUITE(DiTrainingTransport)

// ---------------------------------------------------------------------------
// 1. Bucket objects
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(OneObjectPerBucketPerStepTilesTheParameterVector)
{
  Fixture fixture("buckets", 2);
  const auto& world = fixture.world;
  const auto& buckets = world.buckets;
  BOOST_REQUIRE_EQUAL(buckets.bucketCount(), 3U);
  BOOST_REQUIRE_EQUAL(world.plan->edges.size(), 8U);

  // The sealed bucket table tiles the parameter vector and never splits a
  // parameter.
  std::uint64_t expectedOffset = 0;
  for (std::size_t bucket = 0; bucket < buckets.bucketCount(); ++bucket) {
    BOOST_CHECK_EQUAL(buckets.offsets[bucket], expectedOffset);
    expectedOffset += buckets.counts[bucket];
  }
  BOOST_CHECK_EQUAL(expectedOffset, world.layout.parameterCount());
  std::uint64_t parameterStart = 0;
  for (const auto& parameter : world.parameters) {
    const auto parameterEnd = parameterStart + parameter.elements;
    for (std::size_t bucket = 0; bucket < buckets.bucketCount(); ++bucket) {
      BOOST_CHECK(!(buckets.offsets[bucket] > parameterStart &&
                    buckets.offsets[bucket] < parameterEnd));
    }
    parameterStart = parameterEnd;
  }

  const auto parameterCount = static_cast<std::size_t>(world.layout.parameterCount());
  const auto hub = std::make_shared<TransportHub>();
  const auto role = makeRoleSession(world, 0, hub);
  const RoundOracle oracle(world, 0, {makePeerContribution(0, parameterCount, SAMPLES_PER_STEP),
                                      makePeerContribution(1, parameterCount, SAMPLES_PER_STEP)});
  PeerResponder responder(world, 0, 1, oracle);
  const auto drive = driveSession(role, *hub, responder);
  BOOST_REQUIRE_MESSAGE(drive.terminal, "coordinator did not settle: " + drive.error);

  // Exactly one object per bucket per global step, each carrying its sealed
  // slice.
  const auto gradients = hub->publicationsOf("GRADIENT", world.role(0));
  BOOST_REQUIRE_EQUAL(gradients.size(), buckets.bucketCount() * world.steps);
  for (std::uint64_t round = 0; round < world.steps; ++round) {
    std::map<std::uint64_t, unsigned> perBucket;
    std::set<std::string> identities;
    std::set<std::string> objects;
    for (const auto& publication : gradients) {
      if (publication.round != round)
        continue;
      ++perBucket[publication.bucket];
      const auto admission = admitTrainingObject(publication.bundle, "GRADIENT");
      const auto index = static_cast<std::size_t>(publication.bucket);
      BOOST_CHECK_EQUAL(admission.facts.bucket, publication.bucket);
      BOOST_CHECK_EQUAL(admission.facts.bucketCount, buckets.bucketCount());
      BOOST_CHECK_EQUAL(admission.facts.elementOffset, buckets.offsets[index]);
      BOOST_CHECK_EQUAL(admission.facts.elementCount, buckets.counts[index]);
      BOOST_CHECK_EQUAL(admission.facts.parentVersion, round);
      BOOST_CHECK_EQUAL(admission.facts.writer, world.role(0));
      const auto values = admittedValues(admission, publication.bundle.name);
      BOOST_REQUIRE_EQUAL(values.size(), static_cast<std::size_t>(buckets.counts[index]));
      BOOST_CHECK_EQUAL(admission.facts.bucketDigest, trainingValueDigest(values));
      identities.insert(admission.facts.contributionDigest);
      // The complete sealed object name is the object identity: it already
      // carries the step, the bucket and the writer.  A payload digest is not
      // an identity, because two buckets of one writer may legitimately carry
      // byte-identical slices.
      objects.insert(publication.name);
    }
    BOOST_REQUIRE_EQUAL(perBucket.size(), buckets.bucketCount());
    for (const auto& entry : perBucket)
      BOOST_CHECK_EQUAL(entry.second, 1U);
    // One contribution identity across the buckets of one writer, and one
    // distinct sealed object per bucket.
    BOOST_CHECK_EQUAL(identities.size(), 1U);
    BOOST_CHECK_EQUAL(objects.size(), buckets.bucketCount());
  }

  // The aggregated candidate of every round is the independently computed one.
  const auto decisions = hub->publicationsOf("DECISION", world.role(0));
  BOOST_REQUIRE_EQUAL(decisions.size(), world.steps);
  for (std::uint64_t round = 0; round < world.steps; ++round) {
    const auto admission = admitTrainingObject(decisions[static_cast<std::size_t>(round)].bundle,
                                               "DECISION");
    BOOST_CHECK_EQUAL(admission.facts.candidateDigest, oracle.round(round).candidateDigest);
    BOOST_CHECK_EQUAL(admission.facts.totalValidSamples, oracle.round(round).totalSamples);
  }
}

// ---------------------------------------------------------------------------
// 2. Sealed naming
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(ObjectNamesAreRebuiltFromTheSealedEdgeFacts)
{
  Fixture fixture("naming", 1);
  const auto& world = fixture.world;
  const auto edges = sealedEdgesFor(world, 1);
  const auto& gradient = inputEdgeOf(edges, "GRADIENT", world.role(0));
  const auto prefix = producerPrefix("/provider/" + world.role(0));

  std::set<std::string> names;
  for (std::uint64_t step = 0; step < 3; ++step) {
    for (std::uint64_t bucket = 0; bucket < world.buckets.bucketCount(); ++bucket) {
      const auto derived = deriveTrainingObjectEdge(gradient, step, bucket);
      // The sealed Producer prefix, readers, protection profile and capability
      // operation survive the instantiation.
      BOOST_CHECK(derived.plannedDataName.rfind(prefix + "/", 0) == 0);
      BOOST_CHECK_EQUAL(derived.securityProfile, "NDNSF_DATA_V1");
      BOOST_CHECK(derived.useNdnsfDataV1);
      BOOST_CHECK_EQUAL(derived.operationKind, "GRADIENT");
      BOOST_CHECK_EQUAL(derived.producerRole, world.role(0));
      BOOST_CHECK(derived.consumerRoles == gradient.consumerRoles);
      // The manifest name is the planned name plus one MANIFEST name component,
      // not a raw string suffix.
      const auto manifestComponents = nameComponents(derived.manifestDataName);
      const auto plannedComponents = nameComponents(derived.plannedDataName);
      BOOST_REQUIRE_EQUAL(manifestComponents.size(), plannedComponents.size() + 1);
      BOOST_CHECK_EQUAL(manifestComponents.back(), std::string("MANIFEST"));
      BOOST_CHECK(std::equal(plannedComponents.begin(), plannedComponents.end(),
                             manifestComponents.begin()));
      // Only the bucket and the naming port coordinates change.
      const auto components = nameComponents(derived.plannedDataName);
      const auto sealedComponents = nameComponents(gradient.plannedDataName);
      BOOST_REQUIRE_EQUAL(components.size(), sealedComponents.size());
      BOOST_CHECK_EQUAL(components[components.size() - 5], std::to_string(bucket));
      BOOST_CHECK_EQUAL(components[components.size() - 3],
                        "object/step/" + std::to_string(step));
      for (std::size_t index = 0; index + 11 < components.size(); ++index)
        BOOST_CHECK_EQUAL(components[index], sealedComponents[index]);
      // Rebuilding the same instance from the same facts is stable.
      const auto again = deriveTrainingObjectEdge(gradient, step, bucket);
      BOOST_CHECK_EQUAL(again.plannedDataName, derived.plannedDataName);
      names.insert(derived.plannedDataName);
    }
  }
  BOOST_CHECK_EQUAL(names.size(), 3U * world.buckets.bucketCount());

  // A sealed edge whose name does not match its own facts is refused before
  // anything is published or fetched.
  auto tampered = gradient;
  tampered.tensorDigest = nativePlanningDigest("tampered-tensor-digest");
  const auto rejection = rejectionOf([&tampered] {
    deriveTrainingObjectEdge(tampered, 0, 0);
  });
  BOOST_CHECK_MESSAGE(contains(rejection, "differs from its sealed edge facts"),
                      "unexpected rejection: " + rejection);

  const auto hub = std::make_shared<TransportHub>();
  const auto role = makeRoleSession(world, 0, hub,
    [] (RoleEdges& roleEdges) {
      for (auto& edge : roleEdges.outputs) {
        if (edge.operationKind == "START")
          edge.tensorDigest = nativePlanningDigest("tampered-start-digest");
      }
    });
  const auto advanceRejection = rejectionOf([&role] { role.session->advance(); });
  BOOST_CHECK_MESSAGE(contains(advanceRejection, "differs from its sealed edge facts"),
                      "unexpected outcome: " + advanceRejection);
  BOOST_CHECK_EQUAL(hub->publications().size(), 0U);
  BOOST_CHECK_EQUAL(hub->readOrder().size(), 0U);
  BOOST_CHECK_EQUAL(role.session->committedVersion(), 0U);
}

// ---------------------------------------------------------------------------
// 3. Strict admission
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(MalformedObjectsAreRefusedBeforeAnyValueIsUsed)
{
  Fixture fixture("admission", 1);
  const auto& world = fixture.world;
  const auto edges = sealedEdgesFor(world, 0);
  const auto edge = deriveTrainingObjectEdge(outputEdgeOf(edges, "GRADIENT"), 0, 0);
  const auto bundleName = edge.tensors.front();
  const auto count = static_cast<std::size_t>(world.buckets.counts.front());
  const std::vector<float> values(count, 0.5f);

  TrainingObjectFacts facts;
  facts.kind = "GRADIENT";
  facts.planDigest = world.bindings.front().planDigest;
  facts.requestId = REQUEST_ID;
  facts.attemptEpoch = ATTEMPT_EPOCH;
  facts.parentVersion = 0;
  facts.writer = world.role(0);
  facts.bucket = 0;
  facts.bucketCount = world.buckets.bucketCount();
  facts.elementOffset = world.buckets.offsets.front();
  facts.elementCount = world.buckets.counts.front();
  facts.contributionDigest = nativePlanningDigest("contribution");
  facts.bucketDigest = trainingValueDigest(values);
  facts.validSamples = SAMPLES_PER_STEP;
  facts.lossSum = 1.0;

  const auto bundle = encodeTrainingObject(bundleName, facts, values);
  BOOST_REQUIRE_NO_THROW(admitTrainingObject(bundle, "GRADIENT"));

  // Wrong kind.
  BOOST_CHECK(contains(rejectionOf([&bundle] { admitTrainingObject(bundle, "READY"); }),
                       "tensor count differs from its kind"));
  // Missing value tensor.
  BOOST_CHECK(contains(rejectionOf([&bundleName, &facts] {
    encodeTrainingObject(bundleName, facts, {});
  }), "requires its values"));
  // Extra tensor.
  std::vector<NamedTensor> extraTensors = decodeTensorBundle(bundle.payload);
  {
    NamedTensor extra;
    extra.name = bundleName + "/extra";
    extra.elementType = TensorElementType::Float32;
    extra.shape = {1};
    extra.payload.assign(sizeof(float), 0);
    extraTensors.push_back(extra);
  }
  TensorBundle extraBundle;
  extraBundle.name = bundleName;
  extraBundle.payload = encodeTensorBundle(extraTensors);
  extraBundle.expectedBytes = extraBundle.payload.size();
  BOOST_CHECK(contains(rejectionOf([&extraBundle] {
    admitTrainingObject(extraBundle, "GRADIENT");
  }), "tensor count differs from its kind"));

  // Wrong element count: the control claims one element more than the payload.
  auto wrongCount = facts;
  wrongCount.elementCount = facts.elementCount + 1;
  std::vector<NamedTensor> wrongCountTensors = decodeTensorBundle(bundle.payload);
  for (auto& tensor : wrongCountTensors) {
    if (tensor.name != trainingObjectControlTensorName(bundleName))
      continue;
    const auto wire = nativeCanonicalJson(encodeTrainingObjectFacts(wrongCount));
    tensor.payload.assign(wire.begin(), wire.end());
    tensor.shape = {static_cast<std::int64_t>(wire.size())};
  }
  TensorBundle wrongCountBundle;
  wrongCountBundle.name = bundleName;
  wrongCountBundle.payload = encodeTensorBundle(wrongCountTensors);
  wrongCountBundle.expectedBytes = wrongCountBundle.payload.size();
  BOOST_CHECK(contains(rejectionOf([&wrongCountBundle] {
    admitTrainingObject(wrongCountBundle, "GRADIENT");
  }), "values differ from its control"));

  // A non-finite value never reaches the summation.
  auto nonFinite = values;
  nonFinite[0] = std::numeric_limits<float>::quiet_NaN();
  auto nonFiniteFacts = facts;
  nonFiniteFacts.bucketDigest = trainingValueDigest(nonFinite);
  const auto nonFiniteBundle = encodeTrainingObject(bundleName, nonFiniteFacts, nonFinite);
  const auto nonFiniteAdmission = admitTrainingObject(nonFiniteBundle, "GRADIENT");
  BOOST_CHECK(contains(rejectionOf([&nonFiniteAdmission, &bundleName] {
    trainingValueContributions({nonFiniteAdmission},
                               trainingObjectValueTensorName(bundleName));
  }), "non-finite value"));

  // A control payload above the sealed bound is refused on encode and on
  // admission.
  auto oversized = facts;
  oversized.contributionDigest = std::string(TRAINING_OBJECT_CONTROL_MAX_BYTES, 'a');
  BOOST_CHECK(contains(rejectionOf([&bundleName, &oversized, &values] {
    encodeTrainingObject(bundleName, oversized, values);
  }), "exceeds its bound"));
  std::vector<NamedTensor> oversizedTensors = decodeTensorBundle(bundle.payload);
  for (auto& tensor : oversizedTensors) {
    if (tensor.name != trainingObjectControlTensorName(bundleName))
      continue;
    tensor.payload.assign(TRAINING_OBJECT_CONTROL_MAX_BYTES + 1, 'x');
    tensor.shape = {static_cast<std::int64_t>(tensor.payload.size())};
  }
  TensorBundle oversizedBundle;
  oversizedBundle.name = bundleName;
  oversizedBundle.payload = encodeTensorBundle(oversizedTensors);
  oversizedBundle.expectedBytes = oversizedBundle.payload.size();
  BOOST_CHECK(contains(rejectionOf([&oversizedBundle] {
    admitTrainingObject(oversizedBundle, "GRADIENT");
  }), "control tensor is not admitted"));
}

BOOST_AUTO_TEST_CASE(AConsumerVerifiesTheSliceAndTheBucketDigestBeforeUsingTheValues)
{
  Fixture fixture("verify", 1);
  const auto& world = fixture.world;
  const auto parameterCount = static_cast<std::size_t>(world.layout.parameterCount());
  const RoundOracle oracle(world, 0, {makePeerContribution(0, parameterCount,
                                                           SAMPLES_PER_STEP)});

  // A contribution whose slice does not match the sealed bucket table.
  {
    const auto hub = std::make_shared<TransportHub>();
    const auto role = makeRoleSession(world, 0, hub);
    PeerResponder responder(world, 0, 1, oracle);
    responder.mutate = [] (const OwedObject& object, ObjectDraft& draft) {
      if (object.kind == "GRADIENT" && object.bucket == 1)
        draft.facts.elementOffset += 1;
    };
    const auto drive = driveSession(role, *hub, responder);
    BOOST_CHECK_MESSAGE(contains(drive.error, "wrong sealed slice"),
                        "unexpected outcome: " + drive.error);
    BOOST_CHECK_EQUAL(role.session->committedVersion(), 0U);
    BOOST_CHECK(!role.session->terminal());
    BOOST_CHECK(!rejectionOf([&role] { role.session->terminalResult(); }).empty());
    BOOST_CHECK_EQUAL(hub->publicationsOf("DECISION", world.role(0)).size(), 0U);
  }

  // A contribution whose payload does not match its own bucket digest.
  {
    const auto hub = std::make_shared<TransportHub>();
    const auto role = makeRoleSession(world, 0, hub);
    PeerResponder responder(world, 0, 1, oracle);
    responder.mutate = [] (const OwedObject& object, ObjectDraft& draft) {
      if (object.kind == "GRADIENT" && object.bucket == 2)
        draft.values[0] += 1.0f;
    };
    const auto drive = driveSession(role, *hub, responder);
    BOOST_CHECK_MESSAGE(contains(drive.error, "payload differs from its digest"),
                        "unexpected outcome: " + drive.error);
    BOOST_CHECK_EQUAL(role.session->committedVersion(), 0U);
    BOOST_CHECK(!role.session->terminal());
    BOOST_CHECK_EQUAL(hub->publicationsOf("DECISION", world.role(0)).size(), 0U);
  }

  // A contribution that carries a non-finite value never enters the sum.
  {
    const auto hub = std::make_shared<TransportHub>();
    const auto role = makeRoleSession(world, 0, hub);
    PeerResponder responder(world, 0, 1, oracle);
    responder.mutate = [] (const OwedObject& object, ObjectDraft& draft) {
      if (object.kind == "GRADIENT" && object.bucket == 0) {
        draft.values[0] = std::numeric_limits<float>::infinity();
        draft.facts.bucketDigest = trainingValueDigest(draft.values);
      }
    };
    const auto drive = driveSession(role, *hub, responder);
    BOOST_CHECK_MESSAGE(contains(drive.error, "non-finite value"),
                        "unexpected outcome: " + drive.error);
    BOOST_CHECK_EQUAL(role.session->committedVersion(), 0U);
    BOOST_CHECK(!role.session->terminal());
    BOOST_CHECK_EQUAL(hub->publicationsOf("DECISION", world.role(0)).size(), 0U);
  }
}

// ---------------------------------------------------------------------------
// 4. Out-of-order delivery
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(OutOfOrderBucketsProduceTheSameResultAsInOrderDelivery)
{
  Fixture fixture("order", 1);
  const auto& world = fixture.world;
  const auto parameterCount = static_cast<std::size_t>(world.layout.parameterCount());
  const RoundOracle oracle(world, 0, {makePeerContribution(0, parameterCount,
                                                           SAMPLES_PER_STEP)});

  std::vector<std::string> digests;
  std::vector<std::vector<float>> results;
  for (const bool reversed : {false, true}) {
    const auto hub = std::make_shared<TransportHub>();
    const auto role = makeRoleSession(world, 0, hub);
    PeerResponder responder(world, 0, 1, oracle);
    if (reversed) {
      // The peer's buckets arrive one at a time, last bucket first.
      auto buckets = responder.owed("GRADIENT", 0);
      std::reverse(buckets.begin(), buckets.end());
      for (const auto& object : buckets)
        responder.arrivalOrder.push_back(object.name);
    }
    const auto drive = driveSession(role, *hub, responder);
    BOOST_REQUIRE_MESSAGE(drive.terminal, "coordinator did not settle: " + drive.error);
    const auto decisions = hub->publicationsOf("DECISION", world.role(0));
    BOOST_REQUIRE_EQUAL(decisions.size(), 1U);
    digests.push_back(admitTrainingObject(decisions.front().bundle, "DECISION")
                      .facts.candidateDigest);
    const auto terminal = nativeParseJson(
      std::string(role.session->terminalResult().begin(), role.session->terminalResult().end()));
    results.push_back(tableValues(terminal.at("parameters")));
    // Every remote contribution is consumed exactly once.
    for (const auto& object : responder.owed("GRADIENT", 0))
      BOOST_CHECK_EQUAL(hub->readCount(object.name), 1U);
  }
  BOOST_CHECK_EQUAL(digests[0], digests[1]);
  BOOST_CHECK_EQUAL(digests[0], oracle.round(0).candidateDigest);
  BOOST_REQUIRE_EQUAL(results[0].size(), results[1].size());
  BOOST_CHECK(results[0] == results[1]);
  // The committed parameters are the independently computed ones, which is only
  // possible when every contribution was counted exactly once.
  const auto& expected = oracle.round(0).candidate;
  for (std::size_t index = 0; index < expected.size(); ++index)
    BOOST_CHECK_CLOSE(results[0][index], expected[index], 1e-5);
}

// ---------------------------------------------------------------------------
// 5. Same-name refetch
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(ALostAdvanceIsRefetchedUnderTheSameObjectName)
{
  Fixture fixture("advance", 1);
  const auto& world = fixture.world;
  const auto parameterCount = static_cast<std::size_t>(world.layout.parameterCount());
  const RoundOracle oracle(world, 1, {makePeerContribution(0, parameterCount,
                                                           SAMPLES_PER_STEP)});
  const auto hub = std::make_shared<TransportHub>();
  const auto role = makeRoleSession(world, 1, hub);
  PeerResponder responder(world, 1, 0, oracle);
  const auto advance = responder.owed("ADVANCE", 0).front();
  hub->failFirstRead.insert(advance.name);

  // Drive until the member refetches the lost Advance object.
  for (unsigned index = 0; index < 64 && hub->readCount(advance.name) < 2; ++index) {
    const auto step = role.session->advance();
    if (step.state == NativeTrainingAdvance::Wait &&
        !parkedWaitSettled(step, *hub, responder)) {
      break;
    }
  }
  BOOST_REQUIRE_EQUAL(hub->readCount(advance.name), 2U);
  const auto reads = hub->readOrder();
  BOOST_CHECK_EQUAL(std::count(reads.begin(), reads.end(), advance.name), 2);
  // The session is neither destroyed nor successful before the refetched object
  // is admitted.
  BOOST_CHECK(!role.session->terminal());
  BOOST_CHECK(!rejectionOf([&role] { role.session->terminalResult(); }).empty());
  BOOST_CHECK_EQUAL(role.progress->countOfPhase("complete"), 0U);
  BOOST_CHECK_EQUAL(hub->publicationsOf("COMPLETE", world.role(1)).size(), 0U);
  // The round still completes once the refetched object arrives.
  responder.supply(*hub);
  hub->pump();
  const auto result = role.session->advance();
  BOOST_CHECK(result.state == NativeTrainingAdvance::Terminal);
  BOOST_CHECK(role.session->terminal());
  BOOST_CHECK_EQUAL(role.session->committedVersion(), 1U);
  BOOST_CHECK_EQUAL(hub->publicationsOf("COMPLETE", world.role(1)).size(), 1U);
}

BOOST_AUTO_TEST_CASE(ALostFinalAcknowledgementIsRefetchedUnderTheSameObjectName)
{
  Fixture fixture("complete", 1);
  const auto& world = fixture.world;
  const auto parameterCount = static_cast<std::size_t>(world.layout.parameterCount());
  const RoundOracle oracle(world, 0, {makePeerContribution(0, parameterCount,
                                                           SAMPLES_PER_STEP)});
  const auto hub = std::make_shared<TransportHub>();
  const auto role = makeRoleSession(world, 0, hub);
  PeerResponder responder(world, 0, 1, oracle);
  const auto complete = responder.owed("COMPLETE", 0).front();
  hub->failFirstRead.insert(complete.name);

  for (unsigned index = 0; index < 64 && hub->readCount(complete.name) < 2; ++index) {
    const auto step = role.session->advance();
    if (step.state == NativeTrainingAdvance::Wait &&
        !parkedWaitSettled(step, *hub, responder)) {
      break;
    }
  }
  BOOST_REQUIRE_EQUAL(hub->readCount(complete.name), 2U);
  BOOST_CHECK(!role.session->terminal());
  BOOST_CHECK_EQUAL(role.progress->countOfPhase("complete"), 0U);
  responder.supply(*hub);
  hub->pump();
  const auto result = role.session->advance();
  BOOST_CHECK(result.state == NativeTrainingAdvance::Terminal);
  BOOST_CHECK(role.session->terminal());
  BOOST_CHECK_EQUAL(role.session->committedVersion(), 1U);
}

BOOST_AUTO_TEST_CASE(LosingAnyOtherObjectFailsTheRound)
{
  Fixture fixture("lost", 1);
  const auto& world = fixture.world;
  const auto parameterCount = static_cast<std::size_t>(world.layout.parameterCount());
  const RoundOracle oracle(world, 0, {makePeerContribution(0, parameterCount,
                                                           SAMPLES_PER_STEP)});

  // A lost object before the decision must not commit at all; a lost Applied
  // fails the round after the decision was already recorded and published.
  for (const auto& kind : {std::string("GRADIENT"), std::string("READY"),
                           std::string("APPLIED")}) {
    const auto hub = std::make_shared<TransportHub>();
    const auto role = makeRoleSession(world, 0, hub);
    PeerResponder responder(world, 0, 1, oracle);
    const auto objects = responder.owed(kind, 0);
    BOOST_REQUIRE(!objects.empty());
    for (const auto& object : objects)
      hub->failEveryRead.insert(object.name);
    const auto drive = driveSession(role, *hub, responder);
    BOOST_CHECK_MESSAGE(!drive.terminal, "a lost " + kind + " must not complete the round");
    BOOST_CHECK(!drive.error.empty());
    BOOST_CHECK(!role.session->terminal());
    BOOST_CHECK(!rejectionOf([&role] { role.session->terminalResult(); }).empty());
    BOOST_CHECK_EQUAL(hub->publicationsOf("ADVANCE", world.role(0)).size(), 0U);
    if (kind == "APPLIED") {
      BOOST_CHECK_EQUAL(hub->readCount(objects.front().name), 2U);
      BOOST_CHECK_EQUAL(role.session->committedVersion(), 1U);
      BOOST_CHECK_EQUAL(hub->publicationsOf("DECISION", world.role(0)).size(), 1U);
    }
    else {
      BOOST_CHECK_EQUAL(role.session->committedVersion(), 0U);
      BOOST_CHECK_EQUAL(hub->publicationsOf("DECISION", world.role(0)).size(), 0U);
    }
  }
}

// ---------------------------------------------------------------------------
// 6. Faults that must not commit
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(AWrongParentVersionDoesNotCommit)
{
  Fixture fixture("parent", 1);
  const auto& world = fixture.world;
  const auto parameterCount = static_cast<std::size_t>(world.layout.parameterCount());
  const RoundOracle oracle(world, 0, {makePeerContribution(0, parameterCount,
                                                           SAMPLES_PER_STEP)});
  const auto hub = std::make_shared<TransportHub>();
  const auto role = makeRoleSession(world, 0, hub);
  PeerResponder responder(world, 0, 1, oracle);
  responder.mutate = [] (const OwedObject& object, ObjectDraft& draft) {
    if (object.kind == "GRADIENT")
      draft.facts.parentVersion = 7;
  };
  const auto drive = driveSession(role, *hub, responder);
  BOOST_CHECK_MESSAGE(contains(drive.error, "parent version differs from this round"),
                      "unexpected outcome: " + drive.error);
  BOOST_CHECK_EQUAL(role.session->committedVersion(), 0U);
  BOOST_CHECK(!role.session->terminal());
  BOOST_CHECK(!rejectionOf([&role] { role.session->terminalResult(); }).empty());
  BOOST_CHECK_EQUAL(hub->publicationsOf("DECISION", world.role(0)).size(), 0U);
}

BOOST_AUTO_TEST_CASE(AForgedSourceDoesNotCommit)
{
  Fixture fixture("forged", 1);
  const auto& world = fixture.world;
  const auto parameterCount = static_cast<std::size_t>(world.layout.parameterCount());
  const RoundOracle oracle(world, 0, {makePeerContribution(0, parameterCount,
                                                           SAMPLES_PER_STEP)});
  const auto hub = std::make_shared<TransportHub>();
  const auto role = makeRoleSession(world, 0, hub);
  PeerResponder responder(world, 0, 1, oracle);
  // The object is published under the sealed edge of trainer-1 but claims to
  // be produced by the coordinator itself.
  responder.mutate = [&world] (const OwedObject& object, ObjectDraft& draft) {
    if (object.kind == "GRADIENT")
      draft.facts.writer = world.role(0);
  };
  const auto drive = driveSession(role, *hub, responder);
  BOOST_CHECK_MESSAGE(contains(drive.error, "source differs from its sealed edge"),
                      "unexpected outcome: " + drive.error);
  BOOST_CHECK_EQUAL(role.session->committedVersion(), 0U);
  BOOST_CHECK(!role.session->terminal());
  BOOST_CHECK(!rejectionOf([&role] { role.session->terminalResult(); }).empty());
  BOOST_CHECK_EQUAL(hub->publicationsOf("DECISION", world.role(0)).size(), 0U);
}

BOOST_AUTO_TEST_CASE(AnObjectOfAnotherRequestOrAttemptDoesNotCommit)
{
  Fixture fixture("attempt", 1);
  const auto& world = fixture.world;
  const auto parameterCount = static_cast<std::size_t>(world.layout.parameterCount());
  const RoundOracle oracle(world, 0, {makePeerContribution(0, parameterCount,
                                                           SAMPLES_PER_STEP)});

  {
    const auto hub = std::make_shared<TransportHub>();
    const auto role = makeRoleSession(world, 0, hub);
    PeerResponder responder(world, 0, 1, oracle);
    responder.mutate = [] (const OwedObject& object, ObjectDraft& draft) {
      if (object.kind == "GRADIENT")
        draft.facts.requestId = "/request/another";
    };
    const auto drive = driveSession(role, *hub, responder);
    BOOST_CHECK_MESSAGE(contains(drive.error, "belongs to another request"),
                        "unexpected outcome: " + drive.error);
    BOOST_CHECK_EQUAL(role.session->committedVersion(), 0U);
    BOOST_CHECK(!role.session->terminal());
    BOOST_CHECK_EQUAL(hub->publicationsOf("DECISION", world.role(0)).size(), 0U);
  }
  {
    const auto hub = std::make_shared<TransportHub>();
    const auto role = makeRoleSession(world, 0, hub);
    PeerResponder responder(world, 0, 1, oracle);
    responder.mutate = [] (const OwedObject& object, ObjectDraft& draft) {
      if (object.kind == "GRADIENT")
        draft.facts.attemptEpoch = ATTEMPT_EPOCH + 1;
    };
    const auto drive = driveSession(role, *hub, responder);
    BOOST_CHECK_MESSAGE(contains(drive.error, "attempt that is not current"),
                        "unexpected outcome: " + drive.error);
    BOOST_CHECK_EQUAL(role.session->committedVersion(), 0U);
    BOOST_CHECK(!role.session->terminal());
    BOOST_CHECK_EQUAL(hub->publicationsOf("DECISION", world.role(0)).size(), 0U);
  }
}

BOOST_AUTO_TEST_CASE(ConsistentButFalseDpSampleCountCannotChangeTheDivisor)
{
  Fixture fixture("false-count", 1);
  const auto& world = fixture.world;
  const auto parameterCount = static_cast<std::size_t>(world.layout.parameterCount());
  const RoundOracle oracle(world, 0, {makePeerContribution(0, parameterCount,
                                                           SAMPLES_PER_STEP)});
  const auto hub = std::make_shared<TransportHub>();
  const auto role = makeRoleSession(world, 0, hub);
  PeerResponder responder(world, 0, 1, oracle);
  responder.mutate = [] (const OwedObject& object, ObjectDraft& draft) {
    if (object.kind == "GRADIENT")
      ++draft.facts.validSamples;
  };
  const auto drive = driveSession(role, *hub, responder);
  BOOST_CHECK_MESSAGE(contains(drive.error, "count differs from the sealed shard"), drive.error);
  BOOST_CHECK_EQUAL(role.session->committedVersion(), 0U);
  BOOST_CHECK(!role.session->terminal());
  BOOST_CHECK(hub->publicationsOf("DECISION", world.role(0)).empty());
}

BOOST_AUTO_TEST_CASE(AConflictingDuplicateContributionDoesNotCommit)
{
  Fixture fixture("conflict", 1);
  const auto& world = fixture.world;
  const auto parameterCount = static_cast<std::size_t>(world.layout.parameterCount());
  const RoundOracle oracle(world, 0, {makePeerContribution(0, parameterCount,
                                                           SAMPLES_PER_STEP)});
  const auto hub = std::make_shared<TransportHub>();
  const auto role = makeRoleSession(world, 0, hub);
  PeerResponder responder(world, 0, 1, oracle);
  // The second bucket of the same writer claims another contribution identity.
  responder.mutate = [] (const OwedObject& object, ObjectDraft& draft) {
    if (object.kind == "GRADIENT" && object.bucket == 1) {
      draft.facts.contributionDigest = nativePlanningDigest("conflicting-contribution");
      draft.facts.validSamples += 1;
    }
  };
  const auto drive = driveSession(role, *hub, responder);
  BOOST_CHECK_MESSAGE(contains(drive.error, "conflicts with an admitted bucket"),
                      "unexpected outcome: " + drive.error);
  BOOST_CHECK_EQUAL(role.session->committedVersion(), 0U);
  BOOST_CHECK(!role.session->terminal());
  BOOST_CHECK(!rejectionOf([&role] { role.session->terminalResult(); }).empty());
  BOOST_CHECK_EQUAL(hub->publicationsOf("DECISION", world.role(0)).size(), 0U);
}

// ---------------------------------------------------------------------------
// 7. Cancellation and release
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(CancellingASessionCancelsDrainsAndReleasesTheRound)
{
  Fixture fixture("cancel", 1);
  const auto& world = fixture.world;
  const auto parameterCount = static_cast<std::size_t>(world.layout.parameterCount());
  const RoundOracle oracle(world, 0, {makePeerContribution(0, parameterCount,
                                                           SAMPLES_PER_STEP)});
  const auto hub = std::make_shared<TransportHub>();
  const auto role = makeRoleSession(world, 0, hub);
  PeerResponder responder(world, 0, 1, oracle);
  for (const auto& object : responder.owed("GRADIENT", 0))
    responder.withheld.insert(object.name);

  // The coordinator waits for the peer's buckets.
  const auto wait = role.session->advance();
  BOOST_REQUIRE(wait.state == NativeTrainingAdvance::Wait);
  BOOST_REQUIRE(hub->pendingCount() > 0U);
  const auto readsBefore = hub->readOrder().size();

  // release() itself cancels and then drains the outstanding reads.
  role.session->release();
  BOOST_CHECK_EQUAL(hub->cancels(), 1U);
  BOOST_CHECK_EQUAL(hub->drains(), 1U);
  BOOST_CHECK_EQUAL(hub->drainedPending(), 0U);
  BOOST_CHECK_EQUAL(hub->pendingCount(), 0U);

  // A late object must not revive the round.
  responder.withheld.clear();
  responder.supply(*hub);
  const auto afterRelease = role.session->advance();
  BOOST_CHECK(afterRelease.state == NativeTrainingAdvance::Terminal);
  BOOST_CHECK(!role.session->terminal());
  BOOST_CHECK_EQUAL(role.session->committedVersion(), 0U);
  BOOST_CHECK(!rejectionOf([&role] { role.session->terminalResult(); }).empty());
  BOOST_CHECK_EQUAL(hub->publicationsOf("DECISION", world.role(0)).size(), 0U);
  BOOST_CHECK_EQUAL(hub->readOrder().size(), readsBefore);
}

BOOST_AUTO_TEST_SUITE_END()

} // namespace ndnsf::di::test
