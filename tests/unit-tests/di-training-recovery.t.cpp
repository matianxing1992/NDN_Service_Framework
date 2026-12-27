// Spec 294 T006: fault boundaries and on-demand checkpoint/restore.
//
// The cases drive the restart-surviving decision log, the restricted snapshot
// store and real NativeTrainingSession instances of every sealed role of one
// sealed DP or federated plan over a real ONNX Runtime training graph,
// filesystem-backed shards and an in-memory DependencyIo double that carries
// the sealed object names.  Expected values come from an independent FP64
// AdamW loop over the same global sample set
// (tests/fixtures/spec294/training-oracle.hpp), from a continuous execution of
// the same plan, or from the contract's own specific rejections.
//
// Scope boundary: the double replaces the NDNSF_DATA_V1 transport hop only.  It
// enforces the sealed name and the sealed readers and models a lost, held,
// late or already-published object. It does not sign or verify packets. The
// fault matrix re-executes the C++ test binary and reopens each child's logs
// from the parent. The other cases use fresh instances in the same process.
//
// Every directory is owned by FixtureDirectory and removed with it; nothing is
// written into the checkout.

#include "tests/boost-test.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/PreparedModel.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/Runtime.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/api.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeSelectionJsonValues.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-training-session.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-checkpoint.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-decision-log.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-local.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-object-delivery.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-plan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-program.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-provider-session.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-shard-reader.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-state-store.hpp"
#include "tests/fixtures/spec294/training-constants.hpp"
#include "tests/fixtures/spec294/training-layouts.hpp"
#include "tests/fixtures/spec294/training-models.hpp"
#include "tests/fixtures/spec294/training-oracle.hpp"
#include "tests/fixtures/spec294/training-runtime-fixture.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iomanip>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace ndnsf::di::test {
namespace {

using namespace ndnsf::di::training_fixture;

/** Attempt every original-attempt session, edge and object is bound to. */
constexpr std::uint64_t ATTEMPT_EPOCH = 1;
/** Attempt a restore branch is admitted under. */
constexpr std::uint64_t RESTORE_ATTEMPT_EPOCH = 2;
/** Header of the fixture-owned shard file. */
constexpr char SHARD_FILE_MAGIC[] = "ndnsf-di-training-shard-file-v1";
/** Protected dependency profile every sealed training edge carries. */
constexpr char TRAINING_SECURITY_PROFILE[] = "NDNSF_DATA_V1";
/** Segment count sealed into every projected training endpoint. */
constexpr std::size_t TRAINING_SEGMENT_COUNT = 8;
/** Producer identity of the coordinator that saves and publishes snapshots. */
constexpr char SAVER_IDENTITY[] = "/provider-trainer-0";
/** Producer-owned prefix of the saver's immutable snapshot objects. */
constexpr char SAVER_PREFIX[] = "/provider-trainer-0";
/** Validity every case gives one saved snapshot. */
constexpr std::uint64_t SNAPSHOT_VALIDITY_MS = 60000;

/** Injectable wall clock in milliseconds. */
struct TestClock
{
  std::atomic<std::uint64_t> now{1000000};

  std::uint64_t
  operator()() const
  {
    return now.load();
  }
};

std::vector<std::string>
directoryEntries(const std::filesystem::path& directory)
{
  std::vector<std::string> names;
  for (const auto& entry : std::filesystem::directory_iterator(directory))
    names.push_back(entry.path().filename().string());
  std::sort(names.begin(), names.end());
  return names;
}

std::vector<std::string>
decisionEntries(const std::filesystem::path& directory)
{
  auto names = directoryEntries(directory);
  const auto lock = std::find(names.begin(), names.end(), ".decision-log.lock");
  if (lock != names.end()) {
    BOOST_CHECK_EQUAL(std::filesystem::file_size(directory / *lock), 0U);
    names.erase(lock);
  }
  return names;
}

std::string
fileBytes(const std::filesystem::path& path)
{
  std::ifstream input(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(input)),
                     std::istreambuf_iterator<char>());
}

void
writeBytes(const std::filesystem::path& path, const std::string& bytes)
{
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  if (!output)
    throw std::runtime_error("failed to write a fixture-owned file");
}

bool
contains(const std::string& text, const std::string& part)
{
  return text.find(part) != std::string::npos;
}

// ---------------------------------------------------------------------------
// Shard files owned by this suite
// ---------------------------------------------------------------------------

/** One local shard as it is stored in the fixture-owned directory. */
struct ShardFile
{
  std::string version;
  std::size_t featureWidth = 0;
  std::size_t labelWidth = 0;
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

/** Content digest over the complete shard file. */
std::string
shardFileDigest(const std::filesystem::path& path)
{
  const auto bytes = fileBytes(path);
  if (bytes.empty())
    throw std::runtime_error("training shard file is empty");
  return nativePlanningDigest(bytes);
}

/**
 * Filesystem-backed shard source.  It verifies the stored shard version and the
 * digest over the complete shard file against the admitted identity before it
 * builds a reader, and it counts every load so a case can prove that no sample
 * was read.
 */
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
    ++m_loads;
    const auto path = m_root / (shard.id + ".shard");
    if (!std::filesystem::exists(path))
      throw std::invalid_argument("training shard source has no file for the admitted shard id");
    auto file = readShardFile(path);
    if (file.version != shard.version)
      throw std::invalid_argument("training shard file version differs from the admitted version");
    const auto digest = shardFileDigest(path);
    if (digest != shard.digest)
      throw std::invalid_argument("training shard file digest differs from the admitted digest");
    NativeTrainingShardLoad result;
    result.reader = TrainingShardReader(std::move(file.samples), file.featureWidth,
                                        file.labelWidth, m_sampleCapacity, file.version,
                                        digest);
    return result;
  }

  unsigned
  loads() const noexcept
  {
    return m_loads;
  }

private:
  std::filesystem::path m_root;
  std::size_t m_sampleCapacity;
  mutable std::atomic<unsigned> m_loads{0};
};

// ---------------------------------------------------------------------------
// Deterministic sample set and shape of one synchronous-DP configuration
// ---------------------------------------------------------------------------

/** Global sample set of the MLP cases: 4 features and 3 labels per row. */
std::vector<TrainingSample>
mlpGlobalSamples(std::size_t count)
{
  std::vector<TrainingSample> samples;
  samples.reserve(count);
  for (std::size_t index = 0; index < count; ++index) {
    TrainingSample sample;
    sample.features = {
      static_cast<float>(0.10 + 0.05 * static_cast<double>(index % 9)),
      static_cast<float>(-0.20 + 0.03 * static_cast<double>(index % 5)),
      static_cast<float>(0.25 - 0.04 * static_cast<double>(index % 7)),
      static_cast<float>(0.10 * static_cast<double>((index % 3) + 1))};
    sample.labels = {
      static_cast<float>(0.20 + 0.02 * static_cast<double>(index % 6)),
      static_cast<float>(-0.10 + 0.05 * static_cast<double>(index % 4)),
      static_cast<float>(0.15 * static_cast<double>((index % 5) + 1))};
    samples.push_back(std::move(sample));
  }
  return samples;
}

/** One sealed synchronous-DP configuration over a fixed global sample set. */
struct DpShape
{
  std::uint64_t replicas = 1;
  std::uint64_t steps = 1;
  /** Samples one role reads in every global step; the sum is the global batch. */
  std::vector<std::uint64_t> roleStepCounts;
  /** Local microbatch row cap. */
  std::uint64_t batchRows = 1;
  /** Microbatch cap K of the sealed plan. */
  std::uint64_t accumulation = 1;
  double learningRate = 0.05;
};

std::uint64_t
globalBatch(const DpShape& shape)
{
  std::uint64_t total = 0;
  for (const auto count : shape.roleStepCounts)
    total += count;
  return total;
}

/** Split one global sample set into per-role owned shards, in global order. */
std::vector<std::vector<TrainingSample>>
splitGlobalSamples(const std::vector<TrainingSample>& global, const DpShape& shape)
{
  const auto batch = globalBatch(shape);
  std::vector<std::vector<TrainingSample>> result(static_cast<std::size_t>(shape.replicas));
  for (std::uint64_t step = 0; step < shape.steps; ++step) {
    std::uint64_t offset = step * batch;
    for (std::uint64_t role = 0; role < shape.replicas; ++role) {
      const auto count = shape.roleStepCounts[static_cast<std::size_t>(role)];
      for (std::uint64_t index = 0; index < count; ++index)
        result[static_cast<std::size_t>(role)].push_back(global[offset + index]);
      offset += count;
    }
  }
  return result;
}

std::size_t
portWidth(const TrainingInputPort& port)
{
  return port.shape.size() == 2 ? static_cast<std::size_t>(port.shape[1]) : std::size_t{1};
}

std::vector<std::uint64_t>
parameterByteSizes(const TrainingLayout& layout)
{
  std::vector<std::uint64_t> sizes;
  for (const auto& parameter : layout.parameters) {
    std::uint64_t elements = 1;
    for (const auto dimension : parameter.shape)
      elements *= static_cast<std::uint64_t>(dimension);
    sizes.push_back(elements * sizeof(float));
  }
  return sizes;
}

// ---------------------------------------------------------------------------
// Sealed plan, program and projected sealed edges
// ---------------------------------------------------------------------------

/** Identity and save/restore options one sealed fixture is built with. */
struct RecoveryOptions
{
  /** Appended to the request id, so a restore branch is a new request. */
  std::string requestSuffix;
  std::uint64_t attemptEpoch = ATTEMPT_EPOCH;
  /** AdamW optimizer instead of plain SGD. */
  bool adamw = true;
  /** Sealed save interval; zero saves nothing. */
  std::uint64_t checkpointEvery = 0;
  /** Sealed restore reference; empty starts from the sealed initial values. */
  std::string restoreReference;
  std::optional<TrainingRestoreReferenceV1> protectedRestore;
  bool fedAvg = false;
  bool singlePass = false;
  bool checkpointOnce = false;
  bool hierarchical = false;
};

/** Everything one case needs to admit and drive every sealed role. */
struct RecoveryFixture
{
  std::filesystem::path directory;
  std::string stem;
  std::string requestId;
  std::uint64_t attemptEpoch = ATTEMPT_EPOCH;
  DpShape shape;
  TrainingLayout layout;
  TrainingProgram program;
  /** Initial values of this fixture's own program, in layout order. */
  std::vector<std::vector<float>> initialValues;
  std::shared_ptr<const NativeTrainingPlanV1> plan;
  std::vector<NativeTrainingRoleBindingV1> bindings;
  std::shared_ptr<FileShardSource> shards;
  std::shared_ptr<NativeModelRunner> trainingRunner;
  std::shared_ptr<NativeModelRunner> predictionRunner;
  std::vector<std::string> trainingInputs;
  std::vector<std::string> trainingOutputs;
  std::vector<std::string> predictionInputs;
  std::vector<std::string> predictionOutputs;
  std::uint64_t parameterCount = 0;
  std::size_t featureWidth = 0;
  std::size_t labelWidth = 0;
};

std::vector<std::string>
graphInputNames(const TrainingLayout& layout)
{
  std::vector<std::string> names;
  for (const auto& input : layout.inputs)
    names.push_back(input.name);
  for (const auto& parameter : layout.parameters)
    names.push_back(parameter.name);
  return names;
}

std::vector<std::string>
graphOutputNames(const TrainingLayout& layout)
{
  std::vector<std::string> names{layout.lossOutput};
  for (const auto& parameter : layout.parameters)
    names.push_back(parameter.gradientOutput);
  return names;
}

std::vector<std::string>
predictionInputNames(const TrainingLayout& layout)
{
  std::vector<std::string> names;
  for (const auto& input : layout.predictionInputs)
    names.push_back(input.name);
  for (const auto& parameter : layout.parameters)
    names.push_back(parameter.name);
  return names;
}

void
writeModel(const std::filesystem::path& path, const onnx::ModelProto& model)
{
  std::string wire;
  if (!model.SerializeToString(&wire))
    throw std::runtime_error("failed to serialize the DP training graph");
  writeBytes(path, wire);
}

/**
 * Write the fixture graphs and shards, then seal the plan that matches them.
 *
 * The shard identities, the program and every plan digest derive from `stem`
 * alone, so two fixtures of one stem seal the same computation contract while
 * carrying different request ids, attempts and save/restore options.
 */
RecoveryFixture
makeRecoveryFixture(const FixtureDirectory& fixture, const std::string& stem,
                    const TrainingLayout& layout,
                    const std::vector<std::vector<float>>& initialValues,
                    const onnx::ModelProto& trainingModel, const onnx::ModelProto& predictionModel,
                    const DpShape& shape, const std::vector<std::uint64_t>& bucketBytes,
                    const std::vector<std::vector<TrainingSample>>& roleSamples,
                    const RecoveryOptions& options)
{
  RecoveryFixture result;
  result.stem = stem;
  result.requestId = "/recovery-" + stem + options.requestSuffix;
  result.attemptEpoch = options.attemptEpoch;
  result.shape = shape;
  result.layout = layout;
  result.initialValues = initialValues;
  result.directory = fixture.root() / (stem + options.requestSuffix);
  std::filesystem::create_directories(result.directory);
  writeModel(result.directory / "train.onnx", trainingModel);
  writeModel(result.directory / "predict.onnx", predictionModel);

  result.featureWidth = portWidth(layout.input(TRAINING_FEATURES_INPUT));
  result.labelWidth = portWidth(layout.input(TRAINING_LABELS_INPUT));
  result.program = TrainingProgram("train", "predict", layout, initialValues,
                                   nativePlanningDigest(stem + "-frozen-base"));
  result.parameterCount = layout.parameterCount();

  TrainingSpec spec;
  spec.mode = options.fedAvg ? TrainingReplicaMode::FedAvg : TrainingReplicaMode::SyncDp;
  spec.replicas = shape.replicas;
  spec.hierarchical = options.hierarchical;
  spec.rounds = options.fedAvg ? shape.steps : 0;
  spec.accumulation = shape.accumulation;
  spec.maxResultBytes = 64ULL << 20;
  spec.checkpointEvery = options.checkpointEvery;
  spec.checkpointOnce = options.checkpointOnce;
  spec.restoreReference = options.restoreReference;
  spec.restore = options.protectedRestore;
  spec.optimizer.kind = options.adamw ? TrainingOptimizerKind::AdamW
                                      : TrainingOptimizerKind::Sgd;
  spec.optimizer.learningRate = shape.learningRate;
  spec.optimizer.weightDecay = options.adamw ? 0.01 : 0.0;
  for (std::uint64_t role = 0; role < shape.replicas; ++role) {
    const auto index = static_cast<std::size_t>(role);
    TrainingRoleAssignment assignment;
    assignment.roleIndex = role;
    assignment.shard.id = stem + "-role" + std::to_string(role);
    assignment.shard.version = "v1";
    assignment.shard.digest = nativePlanningDigest("placeholder");
    assignment.shard.begin = 0;
    assignment.shard.count = shape.steps * shape.roleStepCounts[index];
    assignment.shard.batchRows = shape.batchRows;
    spec.roles.push_back(std::move(assignment));
  }
  const auto explicitSteps = !options.fedAvg || options.singlePass;
  for (std::uint64_t step = 0; explicitSteps && step < shape.steps; ++step) {
    TrainingStepAssignment assignment;
    assignment.stepIndex = step;
    for (std::uint64_t role = 0; role < shape.replicas; ++role) {
      const auto index = static_cast<std::size_t>(role);
      TrainingStepRoleRange range;
      range.roleIndex = role;
      range.range = spec.roles[index].shard;
      range.range.begin = step * shape.roleStepCounts[index];
      range.range.count = shape.roleStepCounts[index];
      range.range.batchRows = shape.batchRows;
      assignment.ranges.push_back(std::move(range));
    }
    spec.steps.push_back(std::move(assignment));
  }

  for (std::uint64_t role = 0; role < shape.replicas; ++role) {
    const auto index = static_cast<std::size_t>(role);
    ShardFile shard;
    shard.version = "v1";
    shard.featureWidth = result.featureWidth;
    shard.labelWidth = result.labelWidth;
    shard.samples = roleSamples.at(index);
    const auto path = result.directory / (spec.roles[index].shard.id + ".shard");
    writeShardFile(path, shard);
    const auto digest = shardFileDigest(path);
    spec.roles[index].shard.digest = digest;
    for (auto& step : spec.steps)
      step.ranges[index].range.digest = digest;
  }
  spec.validate();

  const auto geometry = nativeTrainingGeometryFromLayout(layout);
  auto plan = buildNativeTrainingPlanV1(spec, geometry, result.program.digest(),
    result.program.layoutDigest(), result.program.initializerDigest(),
    result.program.frozenBaseDigest(), nativePlanningDigest(stem + "-source"),
    nativePlanningDigest(stem + "-graph"), parameterByteSizes(layout));
  plan.bucketBytes = bucketBytes;
  plan.validate();
  result.plan = std::make_shared<const NativeTrainingPlanV1>(plan);
  for (std::uint64_t role = 0; role < shape.replicas; ++role)
    result.bindings.push_back(nativeTrainingRoleBindingFor(*result.plan, role));

  result.shards = std::make_shared<FileShardSource>(result.directory, layout.sampleCapacity);
  result.trainingInputs = graphInputNames(layout);
  result.trainingOutputs = graphOutputNames(layout);
  result.predictionInputs = predictionInputNames(layout);
  result.predictionOutputs = layout.predictionOutputNames;
  result.trainingRunner = createOnnxRunner(result.directory / "train.onnx",
                                           result.trainingInputs, result.trainingOutputs,
                                           "training-output");
  result.predictionRunner = createOnnxRunner(result.directory / "predict.onnx",
                                             result.predictionInputs, result.predictionOutputs,
                                             "prediction-output");
  return result;
}

/** Full-parameter MLP program of one case. */
RecoveryFixture
makeFullMlpFixture(const FixtureDirectory& fixture, const std::string& stem,
                   const DpShape& shape, const std::vector<TrainingSample>& global,
                   const RecoveryOptions& options)
{
  return makeRecoveryFixture(fixture, stem, mlpLayout(false), mlpInitialValues(false),
                             mlpTrainingModel(false), mlpPredictionModel(false), shape,
                             {96, 24, 72, 12}, splitGlobalSamples(global, shape), options);
}

/** LoRA MLP program of one case; its computation contract differs from the full one. */
RecoveryFixture
makeLoraMlpFixture(const FixtureDirectory& fixture, const std::string& stem,
                   const DpShape& shape, const std::vector<TrainingSample>& global,
                   const RecoveryOptions& options)
{
  return makeRecoveryFixture(fixture, stem, mlpLayout(true), mlpInitialValues(true),
                             mlpTrainingModel(true), mlpPredictionModel(true), shape,
                             {16, 24, 24, 12}, splitGlobalSamples(global, shape), options);
}

/** Two-role, four-step AdamW configuration shared by the session cases. */
DpShape
twoRoleFourStepShape()
{
  DpShape shape;
  shape.replicas = 2;
  shape.steps = 4;
  shape.roleStepCounts = {3, 6};
  shape.batchRows = 2;
  shape.accumulation = 4;
  shape.learningRate = 0.01;
  return shape;
}

std::uint64_t
roleIndexOf(const NativeTrainingPlanV1& plan, const std::string& role)
{
  const auto roles = plan.roles();
  const auto found = std::find(roles.begin(), roles.end(), role);
  if (found == roles.end())
    throw std::invalid_argument("training plan has no such role: " + role);
  return static_cast<std::uint64_t>(found - roles.begin());
}

/**
 * Project one sealed training edge of the plan for one reader.
 *
 * Every fact the object name commits to comes from the sealed plan edge and the
 * writer's own role, so the writer's output projection and every reader's input
 * projection instantiate the identical sealed object name.
 */
DependencyEdge
makeSealedTrainingEdge(const RecoveryFixture& fixture, const NativeTrainingPlanEdgeV1& sealed,
                       const std::string& reader)
{
  const auto writer = sealed.writers.front();
  NativeTensorEndpointV3 endpoint;
  endpoint.producerNamespace = "/provider-" + writer;
  endpoint.requester = "/requester";
  endpoint.requestId = fixture.requestId;
  endpoint.attempt = fixture.attemptEpoch;
  endpoint.planDigest = fixture.bindings.front().planDigest;
  endpoint.groupId = "training-group";
  endpoint.groupEpoch = "epoch-1";
  endpoint.dependencyId = "training/" + sealed.operationKind + "/" + writer;
  endpoint.operation = sealed.operationKind;
  endpoint.round = 0;
  endpoint.sourceKind = "ROLE";
  endpoint.producerRole = writer;
  endpoint.producerRank = roleIndexOf(*fixture.plan, writer);
  endpoint.consumerRole = reader;
  endpoint.consumerRoles = sealed.readers;
  endpoint.tensorId = "training/" + sealed.operationKind;
  endpoint.bundleTensorNames = {"training/" + sealed.operationKind};
  endpoint.tensorDigest = nativePlanningDigest("tensor-" + sealed.operationKind + "-" + writer);
  endpoint.layoutDigest = fixture.program.layoutDigest();
  endpoint.targetLayoutDigest = fixture.program.layoutDigest();
  endpoint.microbatch = 0;
  endpoint.segmentCount = TRAINING_SEGMENT_COUNT;
  endpoint.manifestDigest = nativePlanningDigest("manifest-" + sealed.operationKind + "-" +
                                                 writer);
  endpoint.securityProfile = TRAINING_SECURITY_PROFILE;
  endpoint.noProgressDeadlineMs = 30000;
  endpoint.hardDeadlineMs = 60000;
  endpoint.namingStepId = "training";
  endpoint.namingPortId = "training/" + sealed.operationKind;
  endpoint.endpointDigest = detail::tensorEndpointDigest(endpoint);
  return projectTensorEndpoint(endpoint,
    "training/" + sealed.operationKind + "/" + writer + "/" + reader,
    endpoint.producerNamespace);
}

const NativeTrainingPlanEdgeV1&
sealedPlanEdge(const RecoveryFixture& fixture, const std::string& kind,
               const std::string& writer)
{
  for (const auto& edge : fixture.plan->edges)
    if (edge.operationKind == kind && edge.writers.front() == writer)
      return edge;
  throw std::invalid_argument("training plan has no sealed edge for " + kind + "/" + writer);
}

/** The sealed projected edge one role writes for one kind. */
DependencyEdge
sealedOutputEdge(const RecoveryFixture& fixture, const std::string& role,
                 const std::string& kind)
{
  const auto& sealed = sealedPlanEdge(fixture, kind, role);
  return makeSealedTrainingEdge(fixture, sealed, sealed.readers.front());
}

/** The sealed object name one reader instantiates for one step and bucket. */
std::string
derivedObjectName(const DependencyEdge& sealed, std::uint64_t step, std::uint64_t bucket)
{
  return deriveTrainingObjectEdge(sealed, step, bucket).plannedDataName;
}

NativeTrainingTransport
makeTransport(const RecoveryFixture& fixture, std::uint64_t roleIndex,
              const std::shared_ptr<DependencyIo>& io)
{
  const auto role = fixture.plan->roles()[static_cast<std::size_t>(roleIndex)];
  NativeTrainingTransport transport;
  transport.io = io;
  transport.sessionId = "recovery-session-" + fixture.stem + fixture.requestId;
  for (const auto& sealed : fixture.plan->edges) {
    const auto writer = sealed.writers.front();
    if (writer == role) {
      transport.outputs.push_back(makeSealedTrainingEdge(fixture, sealed, sealed.readers.front()));
    }
    else if (std::find(sealed.readers.begin(), sealed.readers.end(), role) !=
             sealed.readers.end()) {
      transport.inputs.push_back(makeSealedTrainingEdge(fixture, sealed, role));
    }
  }
  return transport;
}

// ---------------------------------------------------------------------------
// In-memory dependency transport double
// ---------------------------------------------------------------------------

/** One published protected object of the double. */
struct PublishedObject
{
  std::string name;
  std::string kind;
  std::string writer;
  std::uint64_t bucket = 0;
  TensorBundle bundle;
};

/**
 * In-memory DependencyIo that carries the sealed training object names.
 *
 * It honours the sealed name (an object is only reachable under the exact name
 * its writer published) and the sealed readers (a reader outside
 * `consumerRoles` is refused).  A case can hold an object to deliver it later,
 * drop it, fail its first read once, make one publish store the object and then
 * report an unknown outcome, and observe the teardown calls of the session.
 */
class MemoryDependencyIo final : public DependencyIo, public PromptCancellableDependencyIo
{
public:
  /** Inject a fault before or just after delivery to the waiting reader. */
  std::function<void(const std::string&, TensorBundle&, bool)> publicationFault;

  void
  failFirstRead(const std::string& name)
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_failOnce.insert(name);
  }

  std::future<TensorBundle>
  prefetchInput(const std::string&, const DependencyEdge& edge) override
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto name = edge.plannedDataName;
    ++m_fetches[name];
    if (std::find(edge.consumerRoles.begin(), edge.consumerRoles.end(), edge.consumerRole) ==
        edge.consumerRoles.end())
      return failed("training object reader is outside the sealed readers: " + name);
    if (m_failOnce.erase(name) != 0)
      return failed("training object was lost in transit: " + name);
    if (m_drop.count(name) != 0)
      return failed("training object is not available: " + name);
    if (m_objects.count(name) != 0 && m_hold.count(name) == 0)
      return ready(served(name, edge.consumerRole));
    // Every fetch of the same sealed name gets its own promise and therefore
    // its own future; a re-armed or repeated read never observes a future that
    // was already handed out.
    auto pending = std::make_shared<Pending>();
    pending->consumer = edge.consumerRole;
    m_pending[name].push_back(pending);
    return pending->take();
  }

  void
  publishOutput(const std::string&, const DependencyEdge& edge, const TensorBundle& bundle) override
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto name = edge.plannedDataName;
    auto staged = bundle;
    if (publicationFault)
      publicationFault(edge.operationKind, staged, false);
    ++m_publishes[name];
    m_objects[name] = std::move(staged);
    m_published.push_back(PublishedObject{name, edge.operationKind, edge.producerRole,
                                          edge.microbatch, bundle});
    if (m_hold.count(name) == 0)
      fulfill(name);
    if (publicationFault)
      publicationFault(edge.operationKind, m_objects.at(name), true);
  }

  bool
  supportsPromptPrefetchCancellation(const DependencyEdge&) const noexcept override
  {
    return false;
  }

  PrefetchOperation
  prefetchInputWithFirstReadBarrier(const std::string&, const DependencyEdge&) override
  {
    throw std::logic_error("the training session does not use the barrier prefetch");
  }

  void
  cancelPendingPrefetches() noexcept override
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_teardown.push_back("cancel");
  }

  void
  drainPendingPrefetches() noexcept override
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_teardown.push_back("drain");
    for (auto& [name, entries] : m_pending) {
      for (const auto& entry : entries) {
        if (entry->settled) continue;
        entry->settled = true;
        entry->promise.set_exception(std::make_exception_ptr(
          std::runtime_error("training object read was drained: " + name)));
      }
    }
    m_pending.clear();
    m_hold.clear();
  }

  /** Withhold one sealed object name from every reader until release(). */
  void
  hold(const std::string& name)
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_hold.insert(name);
  }

  /** Deliver one held object name to its outstanding readers. */
  void
  release(const std::string& name)
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_hold.erase(name);
    if (m_objects.count(name) != 0)
      fulfill(name);
  }

  /** Refuse one sealed object name for the rest of the case. */
  void
  drop(const std::string& name)
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_drop.insert(name);
  }

  /** Settle every outstanding read with an error; no reader may stay parked. */
  void
  settleAll()
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto& [name, entries] : m_pending) {
      for (const auto& entry : entries) {
        if (entry->settled) continue;
        entry->settled = true;
        entry->promise.set_exception(std::make_exception_ptr(
          std::runtime_error("training object read was abandoned: " + name)));
      }
    }
    m_pending.clear();
    m_hold.clear();
  }

  unsigned
  publishes(const std::string& name) const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto found = m_publishes.find(name);
    return found == m_publishes.end() ? 0U : found->second;
  }

  /** Total number of objects published under one sealed kind. */
  unsigned
  publishesOfKind(const std::string& kind) const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    unsigned count = 0;
    for (const auto& entry : m_published)
      if (entry.kind == kind)
        ++count;
    return count;
  }

  unsigned
  fetches(const std::string& name) const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto found = m_fetches.find(name);
    return found == m_fetches.end() ? 0U : found->second;
  }

  /** Total number of reads issued over every sealed name. */
  unsigned
  fetchCount() const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    unsigned count = 0;
    for (const auto& [name, value] : m_fetches)
      count += value;
    return count;
  }

  bool
  publishedAny(const std::string& kind) const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    return std::any_of(m_published.begin(), m_published.end(),
                       [&kind] (const PublishedObject& entry) { return entry.kind == kind; });
  }

  /** Number of reads that are still outstanding. */
  std::size_t
  pendingCount() const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::size_t count = 0;
    for (const auto& [name, entries] : m_pending)
      count += entries.size();
    return count;
  }

  /** Teardown calls of the session, in call order. */
  std::vector<std::string>
  teardownCalls() const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_teardown;
  }

private:
  /** One outstanding read. It hands out its future exactly once. */
  struct Pending
  {
    std::promise<TensorBundle> promise;
    std::string consumer;
    bool handed = false;
    bool settled = false;

    std::future<TensorBundle>
    take()
    {
      if (handed)
        throw std::logic_error("training object read was handed out twice");
      handed = true;
      return promise.get_future();
    }
  };

  static std::future<TensorBundle>
  failed(const std::string& message)
  {
    std::promise<TensorBundle> promise;
    promise.set_exception(std::make_exception_ptr(std::runtime_error(message)));
    return promise.get_future();
  }

  static std::future<TensorBundle>
  ready(TensorBundle bundle)
  {
    std::promise<TensorBundle> promise;
    promise.set_value(std::move(bundle));
    return promise.get_future();
  }

  // The caller holds m_mutex.
  TensorBundle
  served(const std::string& name, const std::string& consumer) const
  {
    auto bundle = m_objects.at(name);
    // The protected dependency path reconstructs one segment whose bytes are
    // the encoded payload; the sealed edge declares no exact member geometry.
    bundle.expectedSegments = 1;
    bundle.expectedBytes = bundle.payload.size();
    (void)consumer;
    return bundle;
  }

  // The caller holds m_mutex.  Every entry is settled exactly once, so a
  // repeated delivery or a late settle can never satisfy a promise twice.
  void
  fulfill(const std::string& name)
  {
    const auto found = m_pending.find(name);
    if (found == m_pending.end()) return;
    auto entries = std::move(found->second);
    m_pending.erase(found);
    if (entries.empty()) return;
    for (const auto& entry : entries) {
      if (entry->settled) continue;
      entry->settled = true;
      entry->promise.set_value(served(name, entry->consumer));
    }
  }

  mutable std::mutex m_mutex;
  std::map<std::string, TensorBundle> m_objects;
  std::map<std::string, std::vector<std::shared_ptr<Pending>>> m_pending;
  std::map<std::string, unsigned> m_publishes;
  std::map<std::string, unsigned> m_fetches;
  std::set<std::string> m_hold;
  std::set<std::string> m_drop;
  std::set<std::string> m_failOnce;
  std::vector<std::string> m_teardown;
  std::vector<PublishedObject> m_published;
};

// ---------------------------------------------------------------------------
// Sessions and the round-robin driver
// ---------------------------------------------------------------------------

/** Ports one admitted role contributes besides its sealed plan and program. */
struct SessionPorts
{
  NativeTrainingCheckpointing checkpointing;
  std::function<std::chrono::steady_clock::time_point()> waitDeadline;
};

/** Every admitted role of one case, its progress log and the shared transport. */
struct RecoverySessions
{
  using ProgressLogs = std::vector<std::vector<NativeTrainingProgressReport>>;

  std::shared_ptr<MemoryDependencyIo> io = std::make_shared<MemoryDependencyIo>();
  std::vector<std::shared_ptr<NativeTrainingSession>> sessions;
  // Shared and never copied: the progress sink of a session owns a reference to
  // this log, so the log must not move with the owner.
  std::shared_ptr<ProgressLogs> reports = std::make_shared<ProgressLogs>();

  RecoverySessions() = default;
  RecoverySessions(const RecoverySessions&) = delete;
  RecoverySessions& operator=(const RecoverySessions&) = delete;
  RecoverySessions(RecoverySessions&&) = delete;
  RecoverySessions& operator=(RecoverySessions&&) = delete;

  ~RecoverySessions()
  {
    // No reader may stay parked on an unsettled read when a session is destroyed.
    io->settleAll();
  }
};

/** Build one session of one sealed role, or throw the admission rejection. */
std::shared_ptr<NativeTrainingSession>
makeSession(const RecoveryFixture& fixture, std::uint64_t roleIndex, RecoverySessions& owner,
            const SessionPorts& ports = {})
{
  const auto index = static_cast<std::size_t>(roleIndex);
  if (owner.reports->size() <= index)
    throw std::logic_error("training progress log was not reserved for this role");
  NativeTrainingSession::Admission admission;
  admission.plan = fixture.plan;
  admission.binding = fixture.bindings.at(index);
  admission.program = fixture.program;
  admission.role = fixture.plan->roles()[index];
  admission.requestId = fixture.requestId;
  admission.attemptEpoch = fixture.attemptEpoch;
  admission.adapterId = "onnxruntime-cpu";
  admission.trainingRunner = fixture.trainingRunner;
  admission.shards = fixture.shards;
  admission.waitDeadline = ports.waitDeadline;
  admission.checkpointing = ports.checkpointing;
  auto session = std::make_shared<NativeTrainingSession>(std::move(admission));
  // The sink owns a reference to the shared log, so the log address is stable
  // for the whole life of the session.
  const auto logs = owner.reports;
  session->setProgressSink([logs, index] (const NativeTrainingProgressReport& report) {
    (*logs)[index].push_back(report);
  });
  if (fixture.plan->spec.replicas > 1)
    session->attachTransport(makeTransport(fixture, roleIndex, owner.io));
  return session;
}

/** Build one session per sealed role of the fixture into `owner`. */
void
makeSessions(const RecoveryFixture& fixture, RecoverySessions& owner,
             const std::function<SessionPorts(std::uint64_t)>& ports = {})
{
  owner.reports->resize(static_cast<std::size_t>(fixture.shape.replicas));
  for (std::uint64_t role = 0; role < fixture.shape.replicas; ++role) {
    const auto rolePorts = ports ? ports(role) : SessionPorts{};
    owner.sessions.push_back(makeSession(fixture, role, owner, rolePorts));
  }
}

/** Outcome of one round-robin drive of every sealed role. */
struct Drive
{
  bool completed = false;
  bool failed = false;
  std::string failure;
  std::string failedRole;
  unsigned advances = 0;
  bool stopped = false;
};

/**
 * Advance every role until all of them are terminal, one of them fails, or
 * `stop` holds. As in the Provider worker, an exception ends the attempt.
 */
Drive
driveSessions(std::vector<std::shared_ptr<NativeTrainingSession>>& sessions,
              const std::function<bool()>& stop = {},
              std::chrono::milliseconds pause = std::chrono::milliseconds(0),
              unsigned bound = 4096)
{
  Drive drive;
  std::vector<bool> done(sessions.size(), false);
  for (unsigned round = 0; round < bound; ++round) {
    bool pending = false;
    for (std::size_t index = 0; index < sessions.size(); ++index) {
      if (done[index]) continue;
      try {
        const auto result = sessions[index]->advance();
        ++drive.advances;
        if (result.state == NativeTrainingAdvance::Terminal) {
          done[index] = true;
          continue;
        }
        pending = true;
      }
      catch (const std::exception& error) {
        drive.failed = true;
        drive.failure = error.what();
        drive.failedRole = sessions[index]->role();
        return drive;
      }
    }
    if (stop && stop()) {
      drive.stopped = true;
      return drive;
    }
    if (!pending) {
      drive.completed = true;
      return drive;
    }
    if (pause.count() > 0)
      std::this_thread::sleep_for(pause);
  }
  return drive;
}

// ---------------------------------------------------------------------------
// Result and observation helpers
// ---------------------------------------------------------------------------

NativeJson
resultJson(const NativeTrainingSession& session)
{
  const auto& wire = session.terminalResult();
  return nativeParseJson(std::string(wire.begin(), wire.end()));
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

std::vector<float>
resultParameters(const NativeTrainingSession& session)
{
  return tableValues(resultJson(session).at("parameters"));
}

double
maxViolation(const std::vector<float>& actual, const std::vector<double>& reference,
             double atol, double rtol)
{
  if (actual.size() != reference.size())
    return std::numeric_limits<double>::infinity();
  double worst = 0.0;
  for (std::size_t index = 0; index < actual.size(); ++index) {
    const double allowed = atol + rtol * std::abs(reference[index]);
    const double error = std::abs(static_cast<double>(actual[index]) - reference[index]);
    if (error > allowed)
      worst = std::max(worst, error / allowed);
  }
  return worst;
}

double
maxDifference(const std::vector<float>& left, const std::vector<float>& right)
{
  if (left.size() != right.size())
    return std::numeric_limits<double>::infinity();
  double worst = 0.0;
  for (std::size_t index = 0; index < left.size(); ++index)
    worst = std::max(worst, std::abs(static_cast<double>(left[index]) -
                                    static_cast<double>(right[index])));
  return worst;
}

std::vector<double>
flattenInitial(const std::vector<std::vector<float>>& values)
{
  std::vector<double> result;
  for (const auto& row : values)
    result.insert(result.end(), row.begin(), row.end());
  return result;
}

/** Predictions of one committed parameter vector through the real graph. */
std::vector<float>
productPredictions(const RecoveryFixture& fixture, const std::vector<float>& parameters,
                   const std::vector<float>& features, std::size_t rows)
{
  TrainingLocalExecutor executor(fixture.program, fixture.trainingRunner,
                                 fixture.plan->spec.optimizer, fixture.predictionRunner);
  TrainingLocalState state;
  state.parameters = parameters;
  return executor.predict(state, features, rows);
}

// ---------------------------------------------------------------------------
// Independent FP64 centralized AdamW reference
// ---------------------------------------------------------------------------

/** Rows of one global step as the FP64 oracle consumes them. */
struct OracleBatch
{
  std::vector<double> features;
  std::vector<double> labels;
  std::vector<double> mask;
  std::size_t rows = 0;
};

OracleBatch
oracleBatch(const std::vector<TrainingSample>& global, std::uint64_t begin, std::uint64_t count)
{
  OracleBatch batch;
  batch.rows = static_cast<std::size_t>(count);
  for (std::uint64_t index = 0; index < count; ++index) {
    const auto& sample = global[static_cast<std::size_t>(begin + index)];
    for (const auto value : sample.features)
      batch.features.push_back(static_cast<double>(value));
    for (const auto value : sample.labels)
      batch.labels.push_back(static_cast<double>(value));
    batch.mask.push_back(1.0);
  }
  return batch;
}

MlpReference
fullMlpReference(const std::vector<double>& theta)
{
  MlpReference reference;
  reference.w1.assign(theta.begin(), theta.begin() + 24);
  reference.b1.assign(theta.begin() + 24, theta.begin() + 30);
  reference.w2.assign(theta.begin() + 30, theta.begin() + 48);
  reference.b2.assign(theta.begin() + 48, theta.begin() + 51);
  return reference;
}

std::vector<double>
flattenMlpGradient(const MlpGradient& gradient)
{
  std::vector<double> result;
  result.insert(result.end(), gradient.w1.begin(), gradient.w1.end());
  result.insert(result.end(), gradient.b1.begin(), gradient.b1.end());
  result.insert(result.end(), gradient.w2.begin(), gradient.w2.end());
  result.insert(result.end(), gradient.b2.begin(), gradient.b2.end());
  return result;
}

/**
 * Centralized reference: one FP64 loop over the global sample set, one summed
 * gradient per global step, one division by the step's total valid samples and
 * one AdamW update.  It never calls the product aggregator or optimizer.
 */
std::vector<double>
centralMlpAdamWReference(const std::vector<TrainingSample>& global,
                         const std::vector<double>& initial, std::uint64_t steps,
                         std::uint64_t batch, const TrainingOptimizerConfig& optimizer,
                         AdamWReferenceState& moments)
{
  auto theta = initial;
  for (std::uint64_t step = 0; step < steps; ++step) {
    const auto rows = oracleBatch(global, step * batch, batch);
    const auto gradient = mlpGradient(fullMlpReference(theta), rows.features, rows.labels,
                                      rows.mask, rows.rows);
    auto flat = flattenMlpGradient(gradient);
    for (auto& value : flat)
      value /= static_cast<double>(rows.rows);
    theta = adamwUpdate(theta, flat, optimizer.learningRate, optimizer.beta1, optimizer.beta2,
                        optimizer.epsilon, optimizer.weightDecay, moments);
  }
  return theta;
}

std::vector<double>
mlpPredictions(const std::vector<double>& theta, const std::vector<double>& probe,
               std::size_t rows)
{
  return mlpPredictReference(fullMlpReference(theta), probe, rows);
}

// ---------------------------------------------------------------------------
// Decision record and snapshot helpers
// ---------------------------------------------------------------------------

/** Plan digest every store-level decision record of this suite belongs to. */
std::string
decisionPlanDigest()
{
  return nativePlanningDigest("recovery-decision-plan");
}

/** One valid decision record of one committed version. */
TrainingDecisionRecord
makeDecision(std::uint64_t version)
{
  TrainingDecisionRecord decision;
  decision.planDigest = decisionPlanDigest();
  decision.requestId = "/recovery-decisions";
  decision.attemptEpoch = 7;
  decision.version = version;
  decision.members = {"trainer-0", "trainer-1"};
  decision.parameterDigest = nativePlanningDigest("recovery-theta-" + std::to_string(version));
  return decision;
}

TrainingDecisionKey
keyOf(std::uint64_t version)
{
  return TrainingDecisionKey{decisionPlanDigest(), "/recovery-decisions", 7, version};
}

TrainingDecisionLog::Options
decisionLogOptions(const std::filesystem::path& directory,
                   const std::shared_ptr<TestClock>& clock, std::uint64_t maxRecords)
{
  TrainingDecisionLog::Options options;
  options.directory = directory;
  options.retention.requestValidityMs = 1000;
  options.retention.replayWindowMs = 500;
  options.maxRecords = maxRecords;
  options.nowMs = [clock] { return (*clock)(); };
  return options;
}

TrainingCheckpointStore::Options
checkpointStoreOptions(const std::filesystem::path& directory,
                       const std::shared_ptr<TestClock>& clock, std::uint64_t quotaBytes)
{
  TrainingCheckpointStore::Options options;
  options.directory = directory;
  options.quotaBytes = quotaBytes;
  options.validityMs = SNAPSHOT_VALIDITY_MS;
  options.nowMs = [clock] { return (*clock)(); };
  return options;
}

/** Producer-identity publication of one complete snapshot file. */
TrainingCheckpointPublication
saverPublication(const std::shared_ptr<TrainingCheckpointPublisher>& publisher)
{
  TrainingCheckpointPublication publication;
  publication.publisher = publisher;
  publication.saverIdentity = SAVER_IDENTITY;
  publication.producerPrefix = SAVER_PREFIX;
  return publication;
}

/** Applied decision credentials of versions 1..version; only the last one
 *  describes `parameters`. */
std::vector<TrainingDecisionRecord>
makeDecisionChain(std::uint64_t version, const std::string& lastParameterDigest,
                  const std::string& requestId, std::uint64_t attemptEpoch,
                  const std::string& planDigest)
{
  std::vector<TrainingDecisionRecord> decisions;
  for (std::uint64_t index = 1; index <= version; ++index) {
    auto decision = makeDecision(index);
    decision.planDigest = planDigest;
    decision.requestId = requestId;
    decision.attemptEpoch = attemptEpoch;
    if (index == version)
      decision.parameterDigest = lastParameterDigest;
    decisions.push_back(std::move(decision));
  }
  return decisions;
}

/** One complete snapshot of `version` over `parameters`. */
TrainingCheckpointSnapshot
makeSnapshot(const RecoveryFixture& fixture, std::uint64_t version,
             const std::vector<float>& parameters, const AdamWState& adam)
{
  TrainingCheckpointSnapshot snapshot;
  snapshot.contract = TrainingCheckpointContract::fromPlan(*fixture.plan);
  snapshot.completedVersion = version;
  snapshot.parentVersion = version - 1;
  snapshot.parameters = parameters;
  snapshot.parameterDigest = nativeTrainingParameterDigest(fixture.layout, parameters);
  snapshot.adam = adam;
  snapshot.updates = version;
  snapshot.nextRanges = trainingNextRanges(*fixture.plan, version);
  snapshot.decisions = makeDecisionChain(version, snapshot.parameterDigest, fixture.requestId,
                                         fixture.attemptEpoch,
                                         fixture.bindings.front().planDigest);
  snapshot.originalRequestId = fixture.requestId;
  snapshot.originalAttemptEpoch = fixture.attemptEpoch;
  snapshot.saverIdentity = SAVER_IDENTITY;
  return snapshot;
}

/** Zero moments of one committed version. */
AdamWState
zeroMoments(std::uint64_t parameterCount, std::uint64_t step)
{
  AdamWState adam;
  adam.m.assign(static_cast<std::size_t>(parameterCount), 0.0f);
  adam.v.assign(static_cast<std::size_t>(parameterCount), 0.0f);
  adam.step = step;
  return adam;
}

/** Initial parameter vector of one fixture's own program, in layout order. */
std::vector<float>
initialParameters(const RecoveryFixture& fixture)
{
  std::vector<float> parameters;
  for (const auto& row : fixture.initialValues)
    parameters.insert(parameters.end(), row.begin(), row.end());
  BOOST_REQUIRE_EQUAL(parameters.size(), static_cast<std::size_t>(fixture.parameterCount));
  return parameters;
}

/** Every parameter of `base` moved by a small deterministic offset. */
std::vector<float>
shiftedParameters(const std::vector<float>& base, float offset)
{
  auto parameters = base;
  for (std::size_t index = 0; index < parameters.size(); ++index)
    parameters[index] = base[index] + offset * static_cast<float>(index % 5 + 1);
  return parameters;
}

/**
 * Producer-identity publication double.  It records whether the complete file
 * was already on disk when the immutable reference was published, and it keeps
 * the exact wire of every published reference so a later authorized read can
 * recover it.
 */
class RecordingPublisher final : public TrainingCheckpointPublisher
{
public:
  struct Published
  {
    TrainingCheckpointReference reference;
    std::vector<std::uint8_t> wire;
    bool fileComplete = false;
  };

  explicit RecordingPublisher(std::filesystem::path directory)
    : m_directory(std::move(directory))
  {
  }

  void
  publish(const TrainingCheckpointReference& reference) override
  {
    Published entry;
    entry.reference = reference;
    const auto entries = directoryEntries(m_directory);
    if (entries.size() == 1) {
      const auto bytes = fileBytes(m_directory / entries.front());
      entry.wire.assign(bytes.begin(), bytes.end());
      entry.fileComplete = entry.wire.size() == reference.wireBytes &&
        nativeTrainingCheckpointReference(entry.wire) == reference.reference;
    }
    m_published.push_back(std::move(entry));
  }

  const std::vector<Published>&
  published() const noexcept
  {
    return m_published;
  }

  const Published*
  find(const std::string& reference) const
  {
    for (const auto& entry : m_published)
      if (entry.reference.reference == reference)
        return &entry;
    return nullptr;
  }

private:
  std::filesystem::path m_directory;
  std::vector<Published> m_published;
};

/**
 * Authorized read port of the original saver.  It refuses a read while the
 * saver is offline or the reader is not authorized, an unknown reference and a
 * reference whose validity has ended.
 */
class RecordingSource final : public TrainingCheckpointSource
{
public:
  explicit RecordingSource(std::shared_ptr<TestClock> clock)
    : m_clock(std::move(clock))
  {
  }

  void
  add(const TrainingCheckpointReference& reference, std::vector<std::uint8_t> wire)
  {
    m_objects.push_back(Entry{reference, std::move(wire)});
  }

  std::vector<std::uint8_t>
  recover(const std::string& reference) override
  {
    if (!online)
      throw std::runtime_error("the original snapshot saver is not online");
    if (!authorized)
      throw std::runtime_error("this reader is not authorized to read the snapshot");
    for (const auto& entry : m_objects) {
      if (entry.reference.reference != reference)
        continue;
      if ((*m_clock)() > entry.reference.validUntilMs)
        throw std::runtime_error("training snapshot validity has ended");
      return entry.wire;
    }
    throw std::invalid_argument("training snapshot reference is unknown to its saver");
  }

  bool online = true;
  bool authorized = true;

private:
  struct Entry
  {
    TrainingCheckpointReference reference;
    std::vector<std::uint8_t> wire;
  };

  std::shared_ptr<TestClock> m_clock;
  std::vector<Entry> m_objects;
};

/** Re-encode one snapshot envelope after `mutate` changed its body. */
std::vector<std::uint8_t>
reencodeEnvelope(const std::vector<std::uint8_t>& wire,
                 const std::function<void(NativeJson&)>& mutate, bool fixChecksum)
{
  auto envelope = nativeParseJson(std::string(wire.begin(), wire.end()));
  auto body = envelope.at("body");
  mutate(body);
  if (fixChecksum)
    envelope["body_digest"] = nativePlanningDigest(nativeCanonicalJson(body));
  envelope["body"] = body;
  const auto text = nativeCanonicalJson(envelope);
  return std::vector<std::uint8_t>(text.begin(), text.end());
}

} // namespace

BOOST_AUTO_TEST_SUITE(DiTrainingRecovery)

// ---------------------------------------------------------------------------
// 1. A decision never takes effect twice
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(DecisionLogAcceptsOnlyAnEmptySlotOrAnIdenticalReplay)
{
  FixtureDirectory directory;
  const auto clock = std::make_shared<TestClock>();
  TrainingDecisionLog log(decisionLogOptions(directory.root() / "decisions", clock, 4));

  const auto decision = makeDecision(1);
  TrainingDecisionRecord stored;
  BOOST_CHECK(log.lookup(keyOf(1), &stored) == TrainingDecisionLookup::Undecided);
  BOOST_CHECK(log.record(decision) == TrainingDecisionLookup::Decided);
  // A byte-identical replay of the same decision is accepted and rewrites nothing.
  BOOST_CHECK(log.record(decision) == TrainingDecisionLookup::Decided);
  BOOST_REQUIRE(log.lookup(keyOf(1), &stored) == TrainingDecisionLookup::Decided);
  BOOST_CHECK_EQUAL(nativeTrainingDecisionRecordCanonical(stored),
                    nativeTrainingDecisionRecordCanonical(decision));
  BOOST_CHECK_EQUAL(log.retainedRecords(), 1U);

  // A different decision for the same key is refused and the slot is untouched.
  auto other = decision;
  other.parameterDigest = nativePlanningDigest("recovery-theta-other");
  BOOST_CHECK_THROW(log.record(other), std::invalid_argument);
  auto narrower = decision;
  narrower.members = {"trainer-0"};
  BOOST_CHECK_THROW(log.record(narrower), std::invalid_argument);
  TrainingDecisionRecord after;
  BOOST_REQUIRE(log.lookup(keyOf(1), &after) == TrainingDecisionLookup::Decided);
  BOOST_CHECK_EQUAL(nativeTrainingDecisionRecordCanonical(after),
                    nativeTrainingDecisionRecordCanonical(decision));
  BOOST_CHECK_EQUAL(log.retainedRecords(), 1U);

  // Another version is another slot; an invalid decision never opens one.
  BOOST_CHECK(log.lookup(keyOf(2)) == TrainingDecisionLookup::Undecided);
  auto invalid = makeDecision(2);
  invalid.members.clear();
  BOOST_CHECK_THROW(log.record(invalid), std::invalid_argument);
  auto foreign = makeDecision(2);
  foreign.attemptEpoch = 0;
  BOOST_CHECK_THROW(log.record(foreign), std::invalid_argument);
  BOOST_CHECK(log.lookup(keyOf(2)) == TrainingDecisionLookup::Undecided);
  BOOST_CHECK_EQUAL(log.retainedRecords(), 1U);
}

BOOST_AUTO_TEST_CASE(ConcurrentProcessesCannotReplaceAnAlreadyClaimedDecisionSlot)
{
  FixtureDirectory directory;
  const auto path = directory.root() / "decisions";
  const auto clock = std::make_shared<TestClock>();
  const auto options = decisionLogOptions(path, clock, 4);
  TrainingDecisionLog competitor(options);
  const auto first = makeDecision(1);
  auto second = first;
  second.parameterDigest = nativePlanningDigest("conflicting writer");
  int ready[2];
  BOOST_REQUIRE_EQUAL(::pipe(ready), 0);
  const auto child = ::fork();
  if (child == 0) {
    ::close(ready[0]);
    ::alarm(10);
    try {
      auto paused = options;
      paused.nowMs = [&] {
        // Pause after the empty-slot lookup. Without serialization a second
        // writer can publish here and the first will replace its decision.
        if (::write(ready[1], "1", 1) != 1)
          ::_exit(91);
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        return (*clock)();
      };
      TrainingDecisionLog writer(std::move(paused));
      writer.record(first, true);
      ::_exit(0);
    }
    catch (...) {
      ::_exit(92);
    }
  }
  ::close(ready[1]);
  char byte = 0;
  const auto count = ::read(ready[0], &byte, 1);
  ::close(ready[0]);
  BOOST_REQUIRE_GE(child, 0);
  BOOST_CHECK_EQUAL(count, 1);
  BOOST_CHECK_THROW(competitor.record(first, true), std::runtime_error);
  BOOST_CHECK_THROW(competitor.record(second), std::invalid_argument);
  int status = 0;
  pid_t waited;
  do {
    waited = ::waitpid(child, &status, 0);
  } while (waited < 0 && errno == EINTR);
  BOOST_REQUIRE_EQUAL(waited, child);
  BOOST_REQUIRE(WIFEXITED(status));
  BOOST_REQUIRE_EQUAL(WEXITSTATUS(status), 0);
  TrainingDecisionLog reopened(options);
  TrainingDecisionRecord stored;
  BOOST_REQUIRE(reopened.lookup(keyOf(1), &stored) == TrainingDecisionLookup::Decided);
  BOOST_CHECK_EQUAL(nativeTrainingDecisionRecordCanonical(stored),
                    nativeTrainingDecisionRecordCanonical(first));
  BOOST_CHECK(reopened.record(first) == TrainingDecisionLookup::Decided);
  BOOST_CHECK_EQUAL(reopened.retainedRecords(), 1U);
}

BOOST_AUTO_TEST_CASE(DecisionLogLookupSeparatesUndecidedDecidedAndReadFailure)
{
  FixtureDirectory directory;
  const auto logDirectory = directory.root() / "decisions";
  const auto clock = std::make_shared<TestClock>();
  TrainingDecisionLog log(decisionLogOptions(logDirectory, clock, 4));
  const auto decision = makeDecision(1);
  BOOST_REQUIRE(log.record(decision) == TrainingDecisionLookup::Decided);

  const auto entries = decisionEntries(logDirectory);
  BOOST_REQUIRE_EQUAL(entries.size(), 1U);
  const auto slot = logDirectory / entries.front();
  const auto intact = fileBytes(slot);

  // A half-written slot is a read failure, never an empty slot.
  writeBytes(slot, intact.substr(0, intact.size() / 2));
  BOOST_CHECK(log.lookup(keyOf(1)) == TrainingDecisionLookup::ReadFailure);
  BOOST_CHECK_THROW(log.record(decision), std::runtime_error);
  BOOST_CHECK_EQUAL(fileBytes(slot), intact.substr(0, intact.size() / 2));

  // A slot that is not a decision record at all is a read failure too.
  writeBytes(slot, "{\"schema\":\"foreign\"}");
  BOOST_CHECK(log.lookup(keyOf(1)) == TrainingDecisionLookup::ReadFailure);
  BOOST_CHECK_THROW(log.record(decision), std::runtime_error);

  // A slot that decodes but describes another key is a read failure.
  const auto foreign = makeDecision(2);
  const auto foreignWire = nativeCanonicalJson(NativeJson{
    {"schema", "ndnsf-di-training-decision-slot-v1"},
    {"record_digest", nativePlanningDigest(nativeTrainingDecisionRecordCanonical(foreign))},
    {"record", nativeParseJson(nativeTrainingDecisionRecordCanonical(foreign))},
    {"expires_at_ms", (*clock)() + 1500}});
  writeBytes(slot, foreignWire);
  BOOST_CHECK(log.lookup(keyOf(1)) == TrainingDecisionLookup::ReadFailure);

  // An unreadable slot still counts as retained: its history is unknown.
  BOOST_CHECK_EQUAL(log.retainedRecords(), 1U);
  // The other slots of the log are unaffected.
  BOOST_CHECK(log.lookup(keyOf(2)) == TrainingDecisionLookup::Undecided);
}

BOOST_AUTO_TEST_CASE(ReopenedDecisionLogRejectsLinkedSlots)
{
  FixtureDirectory directory;
  const auto clock = std::make_shared<TestClock>();
  const auto options = decisionLogOptions(directory.root() / "decisions", clock, 4);
  const auto decision = makeDecision(1);
  BOOST_REQUIRE(TrainingDecisionLog(options).record(decision) == TrainingDecisionLookup::Decided);
  const auto entries = decisionEntries(options.directory);
  BOOST_REQUIRE_EQUAL(entries.size(), 1U);
  const auto slot = options.directory / entries.front();
  const auto outside = directory.root() / "outside";
  std::filesystem::rename(slot, outside);
  std::filesystem::create_symlink(outside, slot);
  for (bool dangling : {false, true}) {
    if (dangling)
      std::filesystem::remove(outside);
    TrainingDecisionLog reopened(options);
    BOOST_CHECK(reopened.lookup(keyOf(1)) == TrainingDecisionLookup::ReadFailure);
    BOOST_CHECK(reopened.scan(decision.planDigest, decision.requestId, decision.attemptEpoch) ==
                TrainingDecisionScan::ReadFailure);
    BOOST_CHECK_THROW(reopened.record(decision), std::runtime_error);
    BOOST_CHECK(std::filesystem::is_symlink(slot));
  }
}

BOOST_AUTO_TEST_CASE(DecisionLogScanReportsTheAttemptHistoryAndNeverSkipsAnUnreadableSlot)
{
  FixtureDirectory directory;
  const auto logDirectory = directory.root() / "decisions";
  const auto clock = std::make_shared<TestClock>();
  TrainingDecisionLog log(decisionLogOptions(logDirectory, clock, 4));

  std::vector<TrainingDecisionRecord> records;
  BOOST_CHECK(log.scan(decisionPlanDigest(), "/recovery-decisions", 7, &records) ==
              TrainingDecisionScan::None);
  BOOST_CHECK(records.empty());

  BOOST_REQUIRE(log.record(makeDecision(2)) == TrainingDecisionLookup::Decided);
  BOOST_REQUIRE(log.record(makeDecision(1)) == TrainingDecisionLookup::Decided);
  BOOST_REQUIRE(log.record(makeDecision(3)) == TrainingDecisionLookup::Decided);
  BOOST_CHECK(log.scan(decisionPlanDigest(), "/recovery-decisions", 7, &records) ==
              TrainingDecisionScan::Decided);
  BOOST_REQUIRE_EQUAL(records.size(), 3U);
  BOOST_CHECK_EQUAL(records[0].version, 1U);
  BOOST_CHECK_EQUAL(records[1].version, 2U);
  BOOST_CHECK_EQUAL(records[2].version, 3U);

  // Another attempt of the same plan and request holds nothing.
  BOOST_CHECK(log.scan(decisionPlanDigest(), "/recovery-decisions", 8) ==
              TrainingDecisionScan::None);

  // One unreadable slot makes the attempt's history unknown; it is not skipped.
  for (const auto& name : decisionEntries(logDirectory)) {
    if (contains(name, "-2.json"))
      writeBytes(logDirectory / name, "not-json");
  }
  BOOST_CHECK(log.scan(decisionPlanDigest(), "/recovery-decisions", 7, &records) ==
              TrainingDecisionScan::ReadFailure);
  BOOST_REQUIRE_EQUAL(records.size(), 2U);
  BOOST_CHECK_EQUAL(records[0].version, 1U);
  BOOST_CHECK_EQUAL(records[1].version, 3U);
}

BOOST_AUTO_TEST_CASE(DecisionLogRetentionIsBoundedByValidityPlusReplayWindow)
{
  FixtureDirectory directory;
  const auto logDirectory = directory.root() / "decisions";
  const auto clock = std::make_shared<TestClock>();
  TrainingDecisionRetention retention;
  retention.requestValidityMs = 1000;
  retention.replayWindowMs = 500;
  BOOST_CHECK_EQUAL(retention.boundMs(), 1500U);
  TrainingDecisionRetention overflowing;
  overflowing.requestValidityMs = std::numeric_limits<std::uint64_t>::max() - 1;
  overflowing.replayWindowMs = 5;
  BOOST_CHECK_THROW(overflowing.boundMs(), std::overflow_error);
  auto badOptions = decisionLogOptions(logDirectory, clock, 4);
  badOptions.retention = overflowing;
  BOOST_CHECK_THROW(TrainingDecisionLog{badOptions}, std::overflow_error);

  TrainingDecisionLog log(decisionLogOptions(logDirectory, clock, 2));
  BOOST_REQUIRE(log.record(makeDecision(1)) == TrainingDecisionLookup::Decided);
  BOOST_REQUIRE(log.record(makeDecision(2)) == TrainingDecisionLookup::Decided);
  // The reserved capacity is checked before a new slot is written.
  BOOST_CHECK_THROW(log.record(makeDecision(3)), std::runtime_error);
  BOOST_CHECK(log.lookup(keyOf(3)) == TrainingDecisionLookup::Undecided);
  BOOST_CHECK_EQUAL(log.retainedRecords(), 2U);

  // A record is retained for the request validity plus the replay window.
  clock->now = 1000000 + 1499;
  BOOST_CHECK_EQUAL(log.pruneExpired(), 0U);
  BOOST_CHECK_EQUAL(log.retainedRecords(), 2U);
  clock->now = 1000000 + 1500;
  BOOST_CHECK_EQUAL(log.pruneExpired(), 2U);
  BOOST_CHECK_EQUAL(log.retainedRecords(), 0U);
  BOOST_CHECK(log.lookup(keyOf(1)) == TrainingDecisionLookup::Undecided);
  // The reclaimed capacity is usable again.
  BOOST_CHECK(log.record(makeDecision(3)) == TrainingDecisionLookup::Decided);
  BOOST_CHECK_EQUAL(log.retainedRecords(), 1U);
}

BOOST_AUTO_TEST_CASE(DecisionLogPersistsOnlySmallDigests)
{
  FixtureDirectory directory;
  const auto logDirectory = directory.root() / "decisions";
  const auto clock = std::make_shared<TestClock>();
  TrainingDecisionLog log(decisionLogOptions(logDirectory, clock, 4));
  BOOST_REQUIRE(log.record(makeDecision(1)) == TrainingDecisionLookup::Decided);

  const auto canonical = nativeTrainingDecisionRecordCanonical(makeDecision(1));
  const auto parsed = nativeParseJson(canonical);
  // Exactly the small decision facts: no parameter, gradient, moment or sample.
  const std::set<std::string> keys{"schema", "plan_digest", "request_id", "attempt_epoch",
                                   "version", "members", "parameter_digest"};
  std::set<std::string> actual;
  for (const auto& entry : parsed.items())
    actual.insert(entry.key());
  BOOST_CHECK(actual == keys);
  BOOST_CHECK_EQUAL(parsed.at("members").size(), 2U);

  const auto entries = decisionEntries(logDirectory);
  BOOST_REQUIRE_EQUAL(entries.size(), 1U);
  const auto bytes = fileBytes(logDirectory / entries.front());
  BOOST_CHECK_LT(bytes.size(), 1024U);
  // The one stored value digest is the digest of the record, not a parameter.
  BOOST_CHECK(contains(bytes, nativePlanningDigest(canonical)));
}

// ---------------------------------------------------------------------------
// 2. Cross-process restart
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(DecisionLogSurvivesAFreshInstanceOfTheSameDirectory)
{
  FixtureDirectory directory;
  const auto logDirectory = directory.root() / "decisions";
  const auto firstClock = std::make_shared<TestClock>();
  const auto first = makeDecision(1);
  const auto second = makeDecision(2);
  {
    TrainingDecisionLog log(decisionLogOptions(logDirectory, firstClock, 4));
    BOOST_REQUIRE(log.record(first) == TrainingDecisionLookup::Decided);
    BOOST_REQUIRE(log.record(second) == TrainingDecisionLookup::Decided);
  }

  // A fresh instance, as after a process restart, reads the same records.
  const auto secondClock = std::make_shared<TestClock>();
  secondClock->now = firstClock->now.load() + 10;
  TrainingDecisionLog restarted(decisionLogOptions(logDirectory, secondClock, 4));
  TrainingDecisionRecord stored;
  BOOST_REQUIRE(restarted.lookup(keyOf(1), &stored) == TrainingDecisionLookup::Decided);
  BOOST_CHECK_EQUAL(nativeTrainingDecisionRecordCanonical(stored),
                    nativeTrainingDecisionRecordCanonical(first));
  BOOST_REQUIRE(restarted.lookup(keyOf(2), &stored) == TrainingDecisionLookup::Decided);
  BOOST_CHECK_EQUAL(nativeTrainingDecisionRecordCanonical(stored),
                    nativeTrainingDecisionRecordCanonical(second));
  BOOST_CHECK(restarted.lookup(keyOf(3)) == TrainingDecisionLookup::Undecided);

  // The restarted log confirms an existing decision and still refuses another.
  BOOST_CHECK(restarted.record(first) == TrainingDecisionLookup::Decided);
  auto other = first;
  other.members = {"trainer-0"};
  BOOST_CHECK_THROW(restarted.record(other), std::invalid_argument);
  std::vector<TrainingDecisionRecord> records;
  BOOST_CHECK(restarted.scan(decisionPlanDigest(), "/recovery-decisions", 7, &records) ==
              TrainingDecisionScan::Decided);
  BOOST_REQUIRE_EQUAL(records.size(), 2U);
  BOOST_CHECK_EQUAL(records.back().version, 2U);
}

// ---------------------------------------------------------------------------
// 3. Snapshot content and restore at the store level
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(StateStoreSaveAndRestoreValidateTheCommittedState)
{
  FixtureDirectory directory;
  RecoveryOptions options;
  const auto fixture = makeFullMlpFixture(directory, "state-store", twoRoleFourStepShape(),
                                          mlpGlobalSamples(36), options);
  const auto initial = initialParameters(fixture);
  const auto candidate = shiftedParameters(initial, 0.01f);
  TrainingStateStore store(fixture.bindings.front().planDigest, fixture.requestId,
                           fixture.attemptEpoch, fixture.layout, initial);
  BOOST_CHECK_EQUAL(store.committedVersion(), 0U);

  TrainingDecisionRecord decision;
  decision.planDigest = fixture.bindings.front().planDigest;
  decision.requestId = fixture.requestId;
  decision.attemptEpoch = fixture.attemptEpoch;
  decision.version = 1;
  decision.members = {"trainer-0", "trainer-1"};
  decision.parameterDigest = nativeTrainingParameterDigest(fixture.layout, candidate);
  const auto committed = store.commit(decision, candidate);
  BOOST_CHECK_EQUAL(committed.version, 1U);
  BOOST_CHECK_EQUAL(store.committedVersion(), 1U);

  TrainingCommittedState state;
  state.version = 1;
  state.parameters = candidate;
  state.adam = zeroMoments(fixture.parameterCount, 1);
  state.updates = 1;
  state.decisions = {decision};
  const auto saved = store.saveCheckpoint(state);
  BOOST_CHECK_EQUAL(saved.version, 1U);
  BOOST_CHECK_EQUAL(saved.parameters.size(), candidate.size());
  BOOST_CHECK_EQUAL(saved.adam.step, 1U);

  // A state that does not describe the committed version is refused.
  auto wrongVersion = state;
  wrongVersion.version = 2;
  BOOST_CHECK_THROW(store.saveCheckpoint(wrongVersion), std::invalid_argument);
  auto wrongParameters = state;
  wrongParameters.parameters = initial;
  BOOST_CHECK_THROW(store.saveCheckpoint(wrongParameters), std::invalid_argument);
  auto wrongUpdates = state;
  wrongUpdates.updates = 2;
  BOOST_CHECK_THROW(store.saveCheckpoint(wrongUpdates), std::invalid_argument);
  auto wrongMoments = state;
  wrongMoments.adam = zeroMoments(fixture.parameterCount, 2);
  BOOST_CHECK_THROW(store.saveCheckpoint(wrongMoments), std::invalid_argument);
  auto wrongDecision = state;
  wrongDecision.decisions = {makeDecision(1)};
  BOOST_CHECK_THROW(store.saveCheckpoint(wrongDecision), std::invalid_argument);
  BOOST_CHECK_EQUAL(store.committedVersion(), 1U);

  // A fresh store adopts the verified state; a used store never does.
  TrainingStateStore restored(fixture.bindings.front().planDigest, "/recovery-restore", 2,
                              fixture.layout, initial);
  restored.restoreCommittedState(saved);
  BOOST_CHECK_EQUAL(restored.committedVersion(), 1U);
  BOOST_CHECK(restored.committedParameters() == candidate);
  BOOST_REQUIRE(restored.lastDecision().has_value());
  BOOST_CHECK_EQUAL(restored.lastDecision()->version, 1U);
  BOOST_CHECK_THROW(store.restoreCommittedState(saved), std::logic_error);
  BOOST_CHECK_EQUAL(store.committedVersion(), 1U);
}

// ---------------------------------------------------------------------------
// 4. Snapshot file discipline
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(CheckpointStoreKeepsOneCompleteFileAndPublishesAfterItIsComplete)
{
  FixtureDirectory directory;
  RecoveryOptions options;
  const auto fixture = makeFullMlpFixture(directory, "checkpoint-file", twoRoleFourStepShape(),
                                          mlpGlobalSamples(36), options);
  const auto clock = std::make_shared<TestClock>();
  const auto storeDirectory = directory.root() / "checkpoints";
  const auto initial = initialParameters(fixture);
  const auto contract = TrainingCheckpointContract::fromPlan(*fixture.plan);

  // The store needs a reserved quota and a validity.
  BOOST_CHECK_THROW(TrainingCheckpointStore{checkpointStoreOptions(storeDirectory, clock, 0)},
                    std::invalid_argument);
  auto noValidity = checkpointStoreOptions(storeDirectory, clock, 1U << 20);
  noValidity.validityMs = 0;
  BOOST_CHECK_THROW(TrainingCheckpointStore{noValidity}, std::invalid_argument);

  TrainingCheckpointStore store(checkpointStoreOptions(storeDirectory, clock, 1U << 20));
  const auto publisher = std::make_shared<RecordingPublisher>(storeDirectory);
  const auto publication = saverPublication(publisher);

  // The store stamps the timestamps itself; a refused save publishes nothing.
  auto stamped = makeSnapshot(fixture, 1, initial, zeroMoments(fixture.parameterCount, 1));
  stamped.createdAtMs = 5;
  BOOST_CHECK_THROW(store.saveCheckpoint(stamped, publication), std::invalid_argument);
  BOOST_CHECK(publisher->published().empty());

  const auto first = store.saveCheckpoint(makeSnapshot(fixture, 1, initial,
                                                       zeroMoments(fixture.parameterCount, 1)),
                                          publication);
  BOOST_CHECK_EQUAL(first.reference, nativeTrainingCheckpointReference(first.wire));
  BOOST_CHECK_EQUAL(first.validUntilMs, (*clock)() + SNAPSHOT_VALIDITY_MS);

  // One complete file, no temporary file left behind, and the published
  // reference exists only after that file was complete.
  const auto entries = directoryEntries(storeDirectory);
  BOOST_REQUIRE_EQUAL(entries.size(), 1U);
  BOOST_CHECK(std::filesystem::is_regular_file(storeDirectory / entries.front()));
  BOOST_CHECK_EQUAL(fileBytes(first.path), std::string(first.wire.begin(), first.wire.end()));
  BOOST_REQUIRE_EQUAL(publisher->published().size(), 1U);
  const auto& published = publisher->published().front();
  BOOST_CHECK(published.fileComplete);
  BOOST_CHECK_EQUAL(published.reference.reference, first.reference);
  BOOST_CHECK_EQUAL(published.reference.saverIdentity, std::string(SAVER_IDENTITY));
  BOOST_CHECK_EQUAL(published.reference.producerPrefix, std::string(SAVER_PREFIX));
  BOOST_CHECK_EQUAL(published.reference.wireBytes, first.wire.size());
  BOOST_CHECK_EQUAL(published.reference.validUntilMs, first.validUntilMs);
  BOOST_CHECK_EQUAL(published.reference.objectName(),
                    std::string(SAVER_PREFIX) + "/training-checkpoint/" +
                    first.reference.substr(7));

  // The retained file decodes to exactly the saved content.
  const auto loaded = store.loadCheckpoint(first.reference, contract);
  BOOST_CHECK_EQUAL(loaded.completedVersion, 1U);
  BOOST_CHECK_EQUAL(loaded.parentVersion, 0U);
  BOOST_CHECK(loaded.parameters == initial);
  BOOST_CHECK_EQUAL(loaded.parameterDigest,
                    nativeTrainingParameterDigest(fixture.layout, initial));
  BOOST_CHECK_EQUAL(loaded.updates, 1U);
  BOOST_CHECK_EQUAL(loaded.adam.step, 1U);
  BOOST_CHECK_EQUAL(loaded.adam.m.size(), initial.size());
  BOOST_CHECK_EQUAL(loaded.originalRequestId, fixture.requestId);
  BOOST_CHECK_EQUAL(loaded.originalAttemptEpoch, fixture.attemptEpoch);
  BOOST_CHECK_EQUAL(loaded.saverIdentity, std::string(SAVER_IDENTITY));
  BOOST_CHECK_EQUAL(loaded.createdAtMs, (*clock)());
  BOOST_CHECK_EQUAL(loaded.validUntilMs, first.validUntilMs);
  const auto expectedRanges = trainingNextRanges(*fixture.plan, 1);
  BOOST_REQUIRE_EQUAL(loaded.nextRanges.size(), expectedRanges.size());
  for (std::size_t index = 0; index < expectedRanges.size(); ++index) {
    BOOST_CHECK_EQUAL(loaded.nextRanges[index].id, expectedRanges[index].id);
    BOOST_CHECK_EQUAL(loaded.nextRanges[index].begin, expectedRanges[index].begin);
    BOOST_CHECK_EQUAL(loaded.nextRanges[index].count, expectedRanges[index].count);
    BOOST_CHECK_EQUAL(loaded.nextRanges[index].digest, expectedRanges[index].digest);
  }
  BOOST_REQUIRE_EQUAL(loaded.decisions.size(), 1U);
  BOOST_CHECK_EQUAL(loaded.decisions.back().version, 1U);
  BOOST_CHECK_EQUAL(loaded.decisions.back().parameterDigest, loaded.parameterDigest);

  // The most recent complete snapshot is kept; the replaced one is gone.
  clock->now = (*clock)() + 1000;
  const auto secondParameters = shiftedParameters(initial, 0.01f);
  const auto second = store.saveCheckpoint(makeSnapshot(fixture, 2, secondParameters,
                                                        zeroMoments(fixture.parameterCount, 2)),
                                           publication);
  BOOST_CHECK_EQUAL(directoryEntries(storeDirectory).size(), 1U);
  BOOST_REQUIRE_EQUAL(publisher->published().size(), 2U);
  BOOST_CHECK(publisher->published().back().fileComplete);
  BOOST_CHECK_THROW(store.loadCheckpoint(first.reference, contract), std::invalid_argument);
  const auto latest = store.loadCheckpoint(second.reference, contract);
  BOOST_CHECK_EQUAL(latest.completedVersion, 2U);
  BOOST_CHECK(latest.parameters == secondParameters);
  // The final version of the plan has no next range.
  const auto finalSnapshot = makeSnapshot(fixture, 4, secondParameters,
                                          zeroMoments(fixture.parameterCount, 4));
  BOOST_CHECK(finalSnapshot.nextRanges.empty());
}

BOOST_AUTO_TEST_CASE(CheckpointStoreRefusesASaveBeyondTheReservedQuota)
{
  FixtureDirectory directory;
  RecoveryOptions options;
  const auto fixture = makeFullMlpFixture(directory, "checkpoint-quota", twoRoleFourStepShape(),
                                          mlpGlobalSamples(36), options);
  const auto clock = std::make_shared<TestClock>();
  const auto storeDirectory = directory.root() / "checkpoints";
  const auto initial = initialParameters(fixture);
  const auto snapshot = makeSnapshot(fixture, 1, initial, zeroMoments(fixture.parameterCount, 1));

  TrainingCheckpointStore roomy(checkpointStoreOptions(storeDirectory, clock, 1U << 20));
  const auto first = roomy.saveCheckpoint(snapshot);
  const auto wireBytes = first.wire.size();
  BOOST_REQUIRE(wireBytes > 0U);
  const auto retained = fileBytes(first.path);

  // A save that does not fit the quota is refused, leaves no partial or
  // temporary file behind and keeps the retained snapshot intact.
  TrainingCheckpointStore tight(checkpointStoreOptions(storeDirectory, clock, wireBytes - 1));
  BOOST_CHECK_THROW(tight.saveCheckpoint(snapshot), std::runtime_error);
  BOOST_CHECK_EQUAL(directoryEntries(storeDirectory).size(), 1U);
  BOOST_CHECK_EQUAL(fileBytes(first.path), retained);

  // The quota counts the replaced snapshot, which coexists with the new
  // temporary file during the atomic replace.
  TrainingCheckpointStore halfRoom(checkpointStoreOptions(storeDirectory, clock,
                                                          2 * wireBytes - 1));
  BOOST_CHECK_THROW(halfRoom.saveCheckpoint(snapshot), std::runtime_error);
  BOOST_CHECK_EQUAL(fileBytes(first.path), retained);

  // Exactly enough room for both succeeds and yields the same content reference.
  TrainingCheckpointStore exact(checkpointStoreOptions(storeDirectory, clock, 2 * wireBytes));
  const auto again = exact.saveCheckpoint(snapshot);
  BOOST_CHECK_EQUAL(again.reference, first.reference);
  BOOST_CHECK_EQUAL(directoryEntries(storeDirectory).size(), 1U);
  BOOST_CHECK_EQUAL(fileBytes(again.path), retained);
}

BOOST_AUTO_TEST_CASE(CheckpointCannotCrossSynchronousReductionStrategies)
{
  FixtureDirectory directory;
  RecoveryOptions options;
  options.hierarchical = true;
  const DpShape shape{4, 2, {1, 2, 3, 4}, 2, 2, 0.001};
  const auto fixture = makeFullMlpFixture(directory, "checkpoint-pairs", shape,
                                         mlpGlobalSamples(20), options);
  auto snapshot = makeSnapshot(fixture, 1, initialParameters(fixture),
                               zeroMoments(fixture.parameterCount, 1));
  snapshot.decisions.front().members = fixture.plan->roles();
  const auto paired = snapshot.contract;
  BOOST_REQUIRE(paired.hierarchical);
  const auto pairedWire = encodeTrainingCheckpoint(snapshot);
  BOOST_CHECK(decodeTrainingCheckpoint(pairedWire, paired).contract.hierarchical);

  // Keep all model, optimizer, member and shard identities identical.
  snapshot.contract.hierarchical = false;
  const auto& flat = snapshot.contract;
  BOOST_CHECK(!flat.canonicalJson().contains("hierarchical"));
  BOOST_CHECK_NE(flat.digest(), paired.digest());
  const auto flatWire = encodeTrainingCheckpoint(snapshot);
  BOOST_CHECK(!decodeTrainingCheckpoint(flatWire, flat).contract.hierarchical);
  const auto wrongStrategy = [] (const std::invalid_argument& error) {
    return std::string(error.what()) ==
      "training snapshot contract differs from the restore contract";
  };
  BOOST_CHECK_EXCEPTION(decodeTrainingCheckpoint(pairedWire, flat), std::invalid_argument,
                        wrongStrategy);
  BOOST_CHECK_EXCEPTION(decodeTrainingCheckpoint(flatWire, paired), std::invalid_argument,
                        wrongStrategy);
}

BOOST_AUTO_TEST_CASE(CheckpointWireRejectsHalfWrittenWrongLayoutAndWrongMoments)
{
  FixtureDirectory directory;
  RecoveryOptions options;
  const auto fixture = makeFullMlpFixture(directory, "checkpoint-wire", twoRoleFourStepShape(),
                                          mlpGlobalSamples(36), options);
  const auto lora = makeLoraMlpFixture(directory, "checkpoint-wire-lora", twoRoleFourStepShape(),
                                       mlpGlobalSamples(36), options);
  const auto clock = std::make_shared<TestClock>();
  const auto storeDirectory = directory.root() / "checkpoints";
  const auto initial = initialParameters(fixture);
  const auto contract = TrainingCheckpointContract::fromPlan(*fixture.plan);
  const auto loraContract = TrainingCheckpointContract::fromPlan(*lora.plan);
  BOOST_CHECK(contract.digest() != loraContract.digest());

  TrainingCheckpointStore store(checkpointStoreOptions(storeDirectory, clock, 1U << 20));
  const auto file = store.saveCheckpoint(makeSnapshot(fixture, 1, initial,
                                                      zeroMoments(fixture.parameterCount, 1)));
  const auto wire = file.wire;
  const std::string text(wire.begin(), wire.end());

  // A half-written or empty file is rejected before any field is trusted.
  const std::vector<std::uint8_t> half(wire.begin(), wire.begin() + wire.size() / 2);
  BOOST_CHECK_THROW(decodeTrainingCheckpoint(half, contract), std::invalid_argument);
  BOOST_CHECK_THROW(decodeTrainingCheckpoint({}, contract), std::invalid_argument);
  writeBytes(file.path, std::string(half.begin(), half.end()));
  BOOST_CHECK_THROW(store.loadCheckpoint(file.reference, contract), std::invalid_argument);
  writeBytes(file.path, text);

  // A changed body that does not match the checksum is rejected.
  const auto tampered = reencodeEnvelope(wire, [] (NativeJson& body) {
    body["completed_version"] = 2;
  }, false);
  BOOST_CHECK_THROW(decodeTrainingCheckpoint(tampered, contract), std::invalid_argument);

  // A consistent envelope with moments of the wrong length is rejected.
  const auto shortMoments = reencodeEnvelope(wire, [] (NativeJson& body) {
    auto moments = body.at("adam_m");
    moments.erase(moments.begin());
    body["adam_m"] = moments;
  }, true);
  BOOST_CHECK_THROW(decodeTrainingCheckpoint(shortMoments, contract), std::invalid_argument);

  // A snapshot of another layout is rejected against this restore contract.
  const auto loraParameters = initialParameters(lora);
  const auto loraWire = encodeTrainingCheckpoint(
    makeSnapshot(lora, 1, loraParameters, zeroMoments(lora.parameterCount, 1)));
  BOOST_CHECK_THROW(decodeTrainingCheckpoint(loraWire, contract), std::invalid_argument);
  const auto loraDecoded = decodeTrainingCheckpoint(loraWire, loraContract);
  BOOST_CHECK_EQUAL(loraDecoded.contract.layoutDigest, loraContract.layoutDigest);
  BOOST_CHECK_EQUAL(loraDecoded.parameters.size(), loraParameters.size());

  // A snapshot that carries wrong moments or a wrong parent never encodes.
  auto wrongStep = makeSnapshot(fixture, 1, initial, zeroMoments(fixture.parameterCount, 2));
  BOOST_CHECK_THROW(wrongStep.validate(), std::invalid_argument);
  auto shortAdam = makeSnapshot(fixture, 1, initial, zeroMoments(fixture.parameterCount - 1, 1));
  BOOST_CHECK_THROW(shortAdam.validate(), std::invalid_argument);
  auto nonFinite = makeSnapshot(fixture, 1, initial, zeroMoments(fixture.parameterCount, 1));
  nonFinite.adam.v[0] = std::numeric_limits<float>::quiet_NaN();
  BOOST_CHECK_THROW(nonFinite.validate(), std::invalid_argument);
  auto wrongParent = makeSnapshot(fixture, 2, initial, zeroMoments(fixture.parameterCount, 2));
  wrongParent.parentVersion = 0;
  BOOST_CHECK_THROW(wrongParent.validate(), std::invalid_argument);
  auto noDecision = makeSnapshot(fixture, 1, initial, zeroMoments(fixture.parameterCount, 1));
  noDecision.decisions.clear();
  BOOST_CHECK_THROW(noDecision.validate(), std::invalid_argument);
  auto wrongSaver = makeSnapshot(fixture, 1, initial, zeroMoments(fixture.parameterCount, 1));
  wrongSaver.saverIdentity.clear();
  BOOST_CHECK_THROW(wrongSaver.validate(), std::invalid_argument);
  // The intact file still loads.
  BOOST_CHECK_EQUAL(store.loadCheckpoint(file.reference, contract).completedVersion, 1U);
}

BOOST_AUTO_TEST_CASE(CheckpointStoreRejectsExpiredForeignAndUnauthorizedReads)
{
  FixtureDirectory directory;
  RecoveryOptions options;
  const auto fixture = makeFullMlpFixture(directory, "checkpoint-read", twoRoleFourStepShape(),
                                          mlpGlobalSamples(36), options);
  const auto clock = std::make_shared<TestClock>();
  const auto storeDirectory = directory.root() / "checkpoints";
  const auto initial = initialParameters(fixture);
  const auto contract = TrainingCheckpointContract::fromPlan(*fixture.plan);

  TrainingCheckpointStore store(checkpointStoreOptions(storeDirectory, clock, 1U << 20));
  const auto file = store.saveCheckpoint(makeSnapshot(fixture, 1, initial,
                                                      zeroMoments(fixture.parameterCount, 1)));

  // A reference that is not a content digest, and a foreign reference, are refused.
  BOOST_CHECK_THROW(store.loadCheckpoint("not-a-digest", contract), std::invalid_argument);
  BOOST_CHECK_THROW(store.loadCheckpoint(nativePlanningDigest("foreign-snapshot"), contract),
                    std::invalid_argument);
  // A read against another computation contract is refused.
  const auto lora = makeLoraMlpFixture(directory, "checkpoint-read-lora", twoRoleFourStepShape(),
                                       mlpGlobalSamples(36), options);
  BOOST_CHECK_THROW(store.loadCheckpoint(file.reference,
                                         TrainingCheckpointContract::fromPlan(*lora.plan)),
                    std::invalid_argument);

  // Validity is defined: the snapshot is readable up to and including its
  // validity deadline, and refused afterwards, also by a fresh store instance.
  clock->now = file.validUntilMs;
  BOOST_CHECK_EQUAL(store.loadCheckpoint(file.reference, contract).completedVersion, 1U);
  clock->now = file.validUntilMs + 1;
  BOOST_CHECK_THROW(store.loadCheckpoint(file.reference, contract), std::runtime_error);
  TrainingCheckpointStore restarted(checkpointStoreOptions(storeDirectory, clock, 1U << 20));
  BOOST_CHECK_THROW(restarted.loadCheckpoint(file.reference, contract), std::runtime_error);

  // An unknown reference of an empty restricted directory is not a snapshot.
  const auto emptyDirectory = directory.root() / "empty-checkpoints";
  TrainingCheckpointStore empty(checkpointStoreOptions(emptyDirectory, clock, 1U << 20));
  BOOST_CHECK_THROW(empty.loadCheckpoint(file.reference, contract), std::runtime_error);

  // A directory that is not owner-only is refused before anything is written.
  const auto sharedDirectory = directory.root() / "shared-checkpoints";
  std::filesystem::create_directories(sharedDirectory);
  std::filesystem::permissions(sharedDirectory, std::filesystem::perms::owner_all |
                             std::filesystem::perms::group_read |
                             std::filesystem::perms::group_exec,
                             std::filesystem::perm_options::replace);
  BOOST_CHECK_THROW(TrainingCheckpointStore{checkpointStoreOptions(sharedDirectory, clock,
                                                                   1U << 20)},
                    std::runtime_error);
  BOOST_CHECK(directoryEntries(sharedDirectory).empty());
}

// ---------------------------------------------------------------------------
// Session-level decision and restart boundaries
// ---------------------------------------------------------------------------

/** Ports of one coordinator that saves and records through its own directory. */
SessionPorts
saverPorts(const std::shared_ptr<TrainingCheckpointStore>& store,
           const std::shared_ptr<TrainingCheckpointPublisher>& publisher,
           const std::shared_ptr<TrainingDecisionLog>& log)
{
  SessionPorts ports;
  ports.checkpointing.store = store;
  ports.checkpointing.publisher = publisher;
  ports.checkpointing.decisions = log;
  ports.checkpointing.saverIdentity = SAVER_IDENTITY;
  ports.checkpointing.producerPrefix = SAVER_PREFIX;
  return ports;
}

BOOST_AUTO_TEST_CASE(CoordinatorReusesThePublishedDecisionPackageWithinOneAttempt)
{
  FixtureDirectory directory;
  auto shape = twoRoleFourStepShape();
  shape.steps = 2;
  const auto global = mlpGlobalSamples(18);
  RecoveryOptions options;
  const auto fixture = makeFullMlpFixture(directory, "reuse", shape, global, options);
  const auto clock = std::make_shared<TestClock>();
  const auto log = std::make_shared<TrainingDecisionLog>(
    decisionLogOptions(directory.root() / "decisions", clock, 16));

  RecoverySessions owner;
  makeSessions(fixture, owner, [&log] (std::uint64_t role) {
    SessionPorts ports;
    if (role == 0)
      ports.checkpointing.decisions = log;
    return ports;
  });
  BOOST_REQUIRE_EQUAL(owner.sessions.size(), 2U);

  // The first decision package is stored and delivered, but the coordinator
  // cannot know that its publication succeeded.
  unsigned attempts = 0;
  owner.io->publicationFault = [&] (const auto& kind, const TensorBundle&, bool sent) {
    if (kind == "DECISION" && sent && ++attempts == 1)
      throw std::runtime_error("training object publish outcome is unknown");
  };
  const auto drive = driveSessions(owner.sessions);
  BOOST_REQUIRE_MESSAGE(!drive.failed, "unexpected rejection: " + drive.failure);
  BOOST_CHECK(drive.completed);
  BOOST_CHECK_EQUAL(attempts, 2U);

  // The already published package is reused; it is never republished under its
  // original name, and the attempt still reaches its plan's end.
  const auto firstDecision = derivedObjectName(sealedOutputEdge(fixture, "trainer-0", "DECISION"),
                                               0, 0);
  BOOST_CHECK_EQUAL(owner.io->publishes(firstDecision), 1U);
  BOOST_CHECK_EQUAL(owner.io->publishesOfKind("DECISION"), 2U);
  for (const auto& session : owner.sessions) {
    BOOST_CHECK(session->terminal());
    BOOST_CHECK_EQUAL(session->committedVersion(), 2U);
    const auto result = resultJson(*session);
    BOOST_CHECK_EQUAL(result.at("final_version").get<std::uint64_t>(), 2U);
    BOOST_CHECK_EQUAL(result.at("member_count").get<std::uint64_t>(), 2U);
  }

  // The recorded decisions describe exactly the committed versions.
  std::vector<TrainingDecisionRecord> records;
  BOOST_REQUIRE(log->scan(fixture.bindings.front().planDigest, fixture.requestId,
                          fixture.attemptEpoch, &records) == TrainingDecisionScan::Decided);
  BOOST_REQUIRE_EQUAL(records.size(), 2U);
  BOOST_CHECK_EQUAL(records[0].version, 1U);
  BOOST_CHECK_EQUAL(records[1].version, 2U);
  const auto result = resultJson(*owner.sessions.front());
  BOOST_CHECK_EQUAL(records.back().parameterDigest,
                    result.at("parameter_digest").get<std::string>());
  BOOST_CHECK_EQUAL(records.back().requestId, fixture.requestId);
  BOOST_CHECK_EQUAL(records.back().attemptEpoch, fixture.attemptEpoch);
}

BOOST_AUTO_TEST_CASE(RestartWithRecordedDecisionsRefusesToReExecuteTheAttempt)
{
  FixtureDirectory directory;
  auto shape = twoRoleFourStepShape();
  shape.steps = 2;
  const auto global = mlpGlobalSamples(18);
  RecoveryOptions options;
  const auto fixture = makeFullMlpFixture(directory, "restart", shape, global, options);
  const auto clock = std::make_shared<TestClock>();
  const auto logDirectory = directory.root() / "decisions";
  {
    const auto log = std::make_shared<TrainingDecisionLog>(
      decisionLogOptions(logDirectory, clock, 16));
    RecoverySessions owner;
    makeSessions(fixture, owner, [&log] (std::uint64_t role) {
      SessionPorts ports;
      if (role == 0)
        ports.checkpointing.decisions = log;
      return ports;
    });
    const auto drive = driveSessions(owner.sessions);
    BOOST_REQUIRE_MESSAGE(!drive.failed, "unexpected rejection: " + drive.failure);
    BOOST_REQUIRE(drive.completed);
    BOOST_CHECK_EQUAL(owner.io->publishesOfKind("DECISION"), 2U);
  }

  // A fresh process reads the record only to confirm the existing decisions.
  const auto restartedLog = std::make_shared<TrainingDecisionLog>(
    decisionLogOptions(logDirectory, clock, 16));
  for (std::uint64_t role = 0; role < 2; ++role) {
    RecoverySessions restarted;
    restarted.reports->resize(2);
    SessionPorts ports;
    ports.checkpointing.decisions = restartedLog;
    const auto session = makeSession(fixture, role, restarted, ports);
    const auto loadsBefore = fixture.shards->loads();
    BOOST_CHECK_THROW(session->advance(), std::runtime_error);
    try {
      session->advance();
      BOOST_FAIL("a restarted attempt must not re-execute from an empty state");
    }
    catch (const std::runtime_error& error) {
      BOOST_CHECK(contains(error.what(), "already holds committed decisions"));
    }
    // Nothing was recomputed, re-encrypted or republished.
    BOOST_CHECK(!session->started());
    BOOST_CHECK(!session->terminal());
    BOOST_CHECK_EQUAL(session->committedVersion(), 0U);
    BOOST_CHECK_EQUAL(fixture.shards->loads(), loadsBefore);
    BOOST_CHECK_EQUAL(restarted.io->publishesOfKind("DECISION"), 0U);
    BOOST_CHECK_EQUAL(restarted.io->fetchCount(), 0U);
    BOOST_CHECK(!restarted.io->publishedAny("GRADIENT"));
  }

  // The confirmed record still holds the original decisions.
  std::vector<TrainingDecisionRecord> records;
  BOOST_REQUIRE(restartedLog->scan(fixture.bindings.front().planDigest, fixture.requestId,
                                   fixture.attemptEpoch, &records) ==
                TrainingDecisionScan::Decided);
  BOOST_REQUIRE_EQUAL(records.size(), 2U);
  BOOST_CHECK_EQUAL(records.back().version, 2U);

  // An unreadable record is not an empty attempt: the state is unknown.
  for (const auto& name : decisionEntries(logDirectory))
    writeBytes(logDirectory / name, "not-json");
  RecoverySessions unknown;
  unknown.reports->resize(2);
  SessionPorts ports;
  ports.checkpointing.decisions = restartedLog;
  const auto session = makeSession(fixture, 0, unknown, ports);
  try {
    session->advance();
    BOOST_FAIL("an unreadable decision history must not be re-executed");
  }
  catch (const std::runtime_error& error) {
    BOOST_CHECK(contains(error.what(), "cannot be read"));
  }
  BOOST_CHECK(!session->started());
  BOOST_CHECK_EQUAL(unknown.io->publishesOfKind("DECISION"), 0U);
}

// ---------------------------------------------------------------------------
// 3. Snapshot content and restore through the session
// ---------------------------------------------------------------------------

/** Snapshot wire and reference one coordinator published. */
struct SavedSnapshot
{
  TrainingCheckpointReference reference;
  std::vector<std::uint8_t> wire;
};

std::vector<SavedSnapshot>
savedSnapshots(const RecordingPublisher& publisher)
{
  std::vector<SavedSnapshot> result;
  for (const auto& entry : publisher.published())
    result.push_back(SavedSnapshot{entry.reference, entry.wire});
  return result;
}

BOOST_AUTO_TEST_CASE(RestoreContinuesFromTheSnapshotAndMatchesContinuousExecution)
{
  FixtureDirectory directory;
  const auto shape = twoRoleFourStepShape();
  const auto global = mlpGlobalSamples(36);
  const auto clock = std::make_shared<TestClock>();
  const auto contract = [&] (const RecoveryFixture& fixture) {
    return TrainingCheckpointContract::fromPlan(*fixture.plan);
  };

  // Continuous execution of the same plan, saving every second version.
  RecoveryOptions continuousOptions;
  continuousOptions.requestSuffix = "-continuous";
  continuousOptions.checkpointEvery = 2;
  const auto continuous = makeFullMlpFixture(directory, "restore", shape, global,
                                             continuousOptions);
  const auto continuousStore = std::make_shared<TrainingCheckpointStore>(
    checkpointStoreOptions(directory.root() / "checkpoints-continuous", clock, 1U << 20));
  const auto continuousPublisher = std::make_shared<RecordingPublisher>(
    directory.root() / "checkpoints-continuous");
  const auto continuousLog = std::make_shared<TrainingDecisionLog>(
    decisionLogOptions(directory.root() / "decisions-continuous", clock, 16));
  RecoverySessions continuousOwner;
  makeSessions(continuous, continuousOwner, [&] (std::uint64_t role) {
    return role == 0 ? saverPorts(continuousStore, continuousPublisher, continuousLog)
                     : SessionPorts{};
  });
  const auto continuousDrive = driveSessions(continuousOwner.sessions);
  BOOST_REQUIRE_MESSAGE(!continuousDrive.failed, "unexpected rejection: " +
                                                 continuousDrive.failure);
  BOOST_REQUIRE(continuousDrive.completed);
  const auto continuousResult = resultJson(*continuousOwner.sessions.front());
  const auto continuousParameters = resultParameters(*continuousOwner.sessions.front());
  BOOST_CHECK_EQUAL(continuousResult.at("final_version").get<std::uint64_t>(), 4U);
  const auto continuousSaved = savedSnapshots(*continuousPublisher);
  BOOST_REQUIRE_EQUAL(continuousSaved.size(), 2U);

  // The original attempt stops right after its first configured save.
  RecoveryOptions originalOptions;
  originalOptions.requestSuffix = "-original";
  originalOptions.checkpointEvery = 2;
  const auto original = makeFullMlpFixture(directory, "restore", shape, global,
                                           originalOptions);
  const auto originalStore = std::make_shared<TrainingCheckpointStore>(
    checkpointStoreOptions(directory.root() / "checkpoints-original", clock, 1U << 20));
  const auto originalPublisher = std::make_shared<RecordingPublisher>(
    directory.root() / "checkpoints-original");
  const auto originalLog = std::make_shared<TrainingDecisionLog>(
    decisionLogOptions(directory.root() / "decisions-original", clock, 16));
  RecoverySessions originalOwner;
  makeSessions(original, originalOwner, [&] (std::uint64_t role) {
    return role == 0 ? saverPorts(originalStore, originalPublisher, originalLog)
                     : SessionPorts{};
  });
  const auto originalDrive = driveSessions(originalOwner.sessions, [&] {
    return !originalOwner.sessions.front()->latestSnapshotReference().empty();
  });
  BOOST_REQUIRE_MESSAGE(!originalDrive.failed, "unexpected rejection: " + originalDrive.failure);
  BOOST_REQUIRE(originalDrive.stopped);
  BOOST_CHECK_EQUAL(originalOwner.sessions.front()->committedVersion(), 2U);
  const auto originalSaved = savedSnapshots(*originalPublisher);
  BOOST_REQUIRE_EQUAL(originalSaved.size(), 1U);
  const auto reference = originalSaved.front().reference.reference;
  BOOST_CHECK_EQUAL(reference, originalOwner.sessions.front()->latestSnapshotReference());

  // The saved snapshot holds one global theta, the moments and step number, each
  // shard's next range, the data order, the program and layout, the member
  // logical order, the hyperparameters, the applied decision credentials and
  // the parent version.
  const auto snapshot = decodeTrainingCheckpoint(originalSaved.front().wire,
                                                 contract(original));
  BOOST_CHECK_EQUAL(snapshot.completedVersion, 2U);
  BOOST_CHECK_EQUAL(snapshot.parentVersion, 1U);
  BOOST_CHECK_EQUAL(snapshot.updates, 2U);
  BOOST_CHECK_EQUAL(snapshot.adam.step, 2U);
  BOOST_CHECK_EQUAL(snapshot.parameters.size(), static_cast<std::size_t>(original.parameterCount));
  BOOST_CHECK_EQUAL(snapshot.parameterDigest,
                    nativeTrainingParameterDigest(original.layout, snapshot.parameters));
  BOOST_CHECK_EQUAL(snapshot.adam.m.size(), snapshot.parameters.size());
  BOOST_CHECK_EQUAL(snapshot.adam.v.size(), snapshot.parameters.size());
  const auto nextRanges = trainingNextRanges(*original.plan, 2);
  BOOST_REQUIRE_EQUAL(snapshot.nextRanges.size(), 2U);
  for (std::size_t index = 0; index < nextRanges.size(); ++index) {
    BOOST_CHECK_EQUAL(snapshot.nextRanges[index].id, nextRanges[index].id);
    BOOST_CHECK_EQUAL(snapshot.nextRanges[index].begin, nextRanges[index].begin);
    BOOST_CHECK_EQUAL(snapshot.nextRanges[index].count, nextRanges[index].count);
    BOOST_CHECK_EQUAL(snapshot.nextRanges[index].batchRows, nextRanges[index].batchRows);
  }
  const auto& savedContract = snapshot.contract;
  BOOST_CHECK_EQUAL(savedContract.digest(), contract(original).digest());
  BOOST_CHECK_EQUAL(savedContract.programDigest, original.program.digest());
  BOOST_CHECK_EQUAL(savedContract.layoutDigest, original.program.layoutDigest());
  BOOST_CHECK_EQUAL(savedContract.initializerDigest, original.program.initializerDigest());
  BOOST_CHECK_EQUAL(savedContract.mode, std::string("sync-dp"));
  BOOST_CHECK_EQUAL(savedContract.replicas, 2U);
  BOOST_CHECK_EQUAL(savedContract.totalSteps, 4U);
  BOOST_CHECK_EQUAL(savedContract.accumulation, shape.accumulation);
  BOOST_CHECK_EQUAL(savedContract.roleOrder.size(), 2U);
  BOOST_CHECK_EQUAL(savedContract.roleOrder[0], std::string("trainer-0"));
  BOOST_CHECK_EQUAL(savedContract.roleOrder[1], std::string("trainer-1"));
  BOOST_CHECK_EQUAL(savedContract.roles[1].shard.id, std::string("restore-role1"));
  BOOST_REQUIRE_EQUAL(savedContract.steps.size(), 4U);
  BOOST_CHECK_EQUAL(savedContract.steps[3].ranges[0].range.begin, 9U);
  BOOST_CHECK(savedContract.optimizer.kind == TrainingOptimizerKind::AdamW);
  BOOST_CHECK_EQUAL(savedContract.optimizer.learningRate, shape.learningRate);
  BOOST_CHECK_EQUAL(savedContract.optimizer.weightDecay, 0.01);
  BOOST_REQUIRE_EQUAL(snapshot.decisions.size(), 2U);
  BOOST_CHECK_EQUAL(snapshot.decisions[0].version, 1U);
  BOOST_CHECK_EQUAL(snapshot.decisions[1].version, 2U);
  BOOST_CHECK_EQUAL(snapshot.decisions[1].parameterDigest, snapshot.parameterDigest);
  BOOST_CHECK_EQUAL(snapshot.decisions[1].requestId, original.requestId);
  BOOST_CHECK_EQUAL(snapshot.originalRequestId, original.requestId);
  BOOST_CHECK_EQUAL(snapshot.originalAttemptEpoch, original.attemptEpoch);
  BOOST_CHECK_EQUAL(snapshot.saverIdentity, std::string(SAVER_IDENTITY));

  // The original attempt is over; nothing of it may continue.
  for (const auto& session : originalOwner.sessions)
    session->release();
  originalOwner.io->settleAll();

  // The restore names the reference explicitly with a new request and a new
  // attempt, and re-runs authorization through the original saver.
  RecoveryOptions branchOptions;
  branchOptions.requestSuffix = "-branch";
  branchOptions.attemptEpoch = RESTORE_ATTEMPT_EPOCH;
  branchOptions.checkpointEvery = 2;
  branchOptions.restoreReference = reference;
  const auto branch = makeFullMlpFixture(directory, "restore", shape, global, branchOptions);
  const auto branchStore = std::make_shared<TrainingCheckpointStore>(
    checkpointStoreOptions(directory.root() / "checkpoints-branch", clock, 1U << 20));
  const auto branchPublisher = std::make_shared<RecordingPublisher>(
    directory.root() / "checkpoints-branch");
  const auto branchLog = std::make_shared<TrainingDecisionLog>(
    decisionLogOptions(directory.root() / "decisions-branch", clock, 16));
  const auto source = std::make_shared<RecordingSource>(clock);
  source->add(originalSaved.front().reference, originalSaved.front().wire);
  RecoverySessions branchOwner;
  makeSessions(branch, branchOwner, [&] (std::uint64_t role) {
    auto ports = role == 0 ? saverPorts(branchStore, branchPublisher, branchLog) : SessionPorts{};
    ports.checkpointing.source = source;
    ports.checkpointing.originalAttemptActive = [] { return false; };
    return ports;
  });
  const auto branchDrive = driveSessions(branchOwner.sessions);
  BOOST_REQUIRE_MESSAGE(!branchDrive.failed, "unexpected rejection: " + branchDrive.failure);
  BOOST_REQUIRE(branchDrive.completed);

  for (std::size_t index = 0; index < branchOwner.sessions.size(); ++index) {
    const auto& session = *branchOwner.sessions[index];
    BOOST_CHECK(session.terminal());
    BOOST_CHECK_EQUAL(session.committedVersion(), 4U);
    const auto result = resultJson(session);
    BOOST_CHECK_EQUAL(result.at("final_version").get<std::uint64_t>(), 4U);
    BOOST_CHECK_EQUAL(result.at("request_id").get<std::string>(), branch.requestId);
    BOOST_CHECK_EQUAL(result.at("parameter_digest").get<std::string>(),
                      continuousResult.at("parameter_digest").get<std::string>());
    // Progress continued from the snapshot's completed count to the original
    // plan's absolute end.
    const auto& reports = (*branchOwner.reports)[index];
    BOOST_REQUIRE(!reports.empty());
    BOOST_CHECK_EQUAL(reports.front().completed, 2U);
    BOOST_CHECK_EQUAL(reports.front().total, 4U);
    BOOST_CHECK_EQUAL(reports.back().phase, std::string("complete"));
    BOOST_CHECK_EQUAL(reports.back().completed, 4U);
    const auto matches = [&] (const NativeJson& details) {
      return NativeTrainingProgressReport::matchesPlan(details, session.role(), *branch.plan);
    };
    for (const auto& report : reports) {
      BOOST_CHECK_GE(report.completed, 2U);
      BOOST_CHECK(matches(nativeParseJson(report.details)));
    }
    const auto complete = nativeParseJson(reports.back().details);
    const auto reject = [&] (const auto& key, const auto& value) {
      auto invalid = complete;
      invalid[key] = value;
      BOOST_CHECK(!matches(invalid));
    };
    reject("loss_basis", index == 0 ? "local" : "global");
    reject("role", index == 0 ? "trainer-1" : "trainer-0");
    reject("total", 5U);
    reject("completed", 5U);
    reject("completed", 3U);
    reject("sequence", 0U);
    reject("schema", 1U);
    reject("failure_boundary", false);
  }
  BOOST_CHECK_EQUAL(branchOwner.sessions.front()->latestSnapshotReference().empty(), false);

  // The restored result matches continuous execution: parameters, moments and
  // predictions.
  const auto restoredParameters = resultParameters(*branchOwner.sessions.front());
  BOOST_CHECK_SMALL(maxDifference(restoredParameters, continuousParameters), 1e-6);
  const auto branchSaved = savedSnapshots(*branchPublisher);
  BOOST_REQUIRE_EQUAL(branchSaved.size(), 1U);
  const auto branchFinal = decodeTrainingCheckpoint(branchSaved.front().wire, contract(branch));
  const auto continuousFinal = decodeTrainingCheckpoint(continuousSaved.back().wire,
                                                        contract(continuous));
  BOOST_CHECK_EQUAL(branchFinal.completedVersion, 4U);
  BOOST_CHECK_EQUAL(continuousFinal.completedVersion, 4U);
  BOOST_CHECK_EQUAL(branchFinal.adam.step, 4U);
  BOOST_CHECK_EQUAL(branchFinal.updates, 4U);
  BOOST_CHECK_SMALL(maxDifference(branchFinal.parameters, continuousFinal.parameters), 1e-6);
  BOOST_CHECK_SMALL(maxDifference(branchFinal.adam.m, continuousFinal.adam.m), 1e-6);
  BOOST_CHECK_SMALL(maxDifference(branchFinal.adam.v, continuousFinal.adam.v), 1e-6);
  BOOST_CHECK(branchFinal.nextRanges.empty());

  const auto features = mlpFeatures();
  const std::vector<float> probe(features.begin(), features.end());
  const std::vector<double> probeReference(features.begin(), features.end());
  const auto restoredPredictions = productPredictions(branch, restoredParameters, probe, 4);
  const auto continuousPredictions = productPredictions(continuous, continuousParameters,
                                                        probe, 4);
  BOOST_CHECK_SMALL(maxDifference(restoredPredictions, continuousPredictions), 1e-6);

  // Independent FP64 reference over the same global sample set.
  AdamWReferenceState moments;
  const auto referenceTheta = centralMlpAdamWReference(
    global, flattenInitial(mlpInitialValues(false)), 4, globalBatch(shape),
    branch.plan->spec.optimizer, moments);
  BOOST_CHECK_SMALL(maxViolation(restoredParameters, referenceTheta, 5e-5, 5e-4), 1e-9);
  BOOST_CHECK_SMALL(maxViolation(branchFinal.adam.m, moments.m, 1e-5, 1e-4), 1e-9);
  BOOST_CHECK_SMALL(maxViolation(branchFinal.adam.v, moments.v, 1e-5, 1e-4), 1e-9);
  const auto referencePredictions = mlpPredictions(referenceTheta, probeReference, 4);
  BOOST_CHECK_SMALL(maxViolation(restoredPredictions, referencePredictions, 5e-5, 5e-4), 1e-9);
  BOOST_CHECK_EQUAL(moments.step, 4U);
}

static void
checkFedAvgLoraRestore(bool singlePass)
{
  FixtureDirectory directory;
  auto shape = twoRoleFourStepShape();
  shape.accumulation = 1;
  shape.roleStepCounts = {2, 4};
  shape.batchRows = 3;
  const auto samples = mlpGlobalSamples(globalBatch(shape) * shape.steps);
  RecoveryOptions options;
  options.fedAvg = true;
  options.singlePass = singlePass;
  options.adamw = false;
  options.checkpointEvery = 2;
  options.checkpointOnce = true;
  const auto original = makeLoraMlpFixture(directory, "fedavg-lora", shape, samples, options);

  NativeTrainingProviderConfig config;
  config.checkpointDirectory = directory.root() / "protected";
  config.checkpointQuotaBytes = 1U << 20;
  config.checkpointValidityMs = SNAPSHOT_VALIDITY_MS;
  config.saverIdentity = SAVER_IDENTITY;
  config.producerPrefix = SAVER_PREFIX;
  config.decisionLogDirectory = directory.root() / "decisions";
  config.decisionRequestValidityMs = SNAPSHOT_VALIDITY_MS;
  config.decisionReplayWindowMs = 1000;
  config.decisionMaxRecords = 16;
  ndn::KeyChain keys("pib-sqlite3:" + directory.root().string(),
                     "tpm-file:" + directory.root().string());
  const auto certificate = keys.createIdentity(ndn::Name(config.saverIdentity),
    ndn::RsaKeyParams(2048)).getDefaultKey().getDefaultCertificate();
  config.checkpointKeys = NativeTrainingProviderConfig::CheckpointKeys{
    certificate, keys.getPib().getPibLocator(), keys.getTpm().getTpmLocator()};
  config.shardPermissions.push_back({"/requester", original.plan->programDigest,
    original.plan->trainingSourceDigest, original.plan->trainingGraphDigest,
    original.bindings.front().shards, {"/provider-trainer-1"}});
  config.validate();
  const auto coordinator = [&] (const RecoveryFixture& fixture) {
    NativeTrainingRoleAdmission role;
    role.plan = fixture.plan;
    role.binding = fixture.bindings.front();
    role.requesterIdentity = "/requester";
    role.requestId = fixture.requestId;
    role.attemptEpoch = fixture.attemptEpoch;
    role.role = fixture.plan->coordinatorRole();
    role.answers = true;
    return makeNativeTrainingCheckpointing(role, config);
  };
  RecoverySessions continuous;
  makeSessions(original, continuous, [&] (std::uint64_t role) {
    SessionPorts ports;
    if (role == 0)
      ports.checkpointing = coordinator(original);
    return ports;
  });
  const auto referenceDrive = driveSessions(continuous.sessions);
  BOOST_REQUIRE_MESSAGE(referenceDrive.completed, referenceDrive.failure);
  const auto result = resultJson(*continuous.sessions.front());
  const auto parameters = resultParameters(*continuous.sessions.front());
  BOOST_REQUIRE_EQUAL(result.at("final_version").get<std::uint64_t>(), 4U);
  BOOST_REQUIRE(!result.contains("optimizer_digest"));
  BOOST_REQUIRE(parameters != initialParameters(original));

  // Exercise the requester with a real protected reference. Vary the restore
  // point and save interval independently of the four-round session below.
  const auto checkReference = [&] (std::uint64_t restored, std::uint64_t interval, bool due) {
    const auto& plan = *original.plan;
    auto expected = std::make_shared<TrainingResultExpectation>();
    expected->programDigest = plan.programDigest;
    expected->layoutDigest = plan.layoutDigest;
    expected->initializerDigest = plan.initializerDigest;
    expected->frozenBaseDigest = plan.frozenBaseDigest;
    expected->totalSteps = plan.totalSteps();
    expected->memberCount = plan.spec.replicas;
    expected->maxResultBytes = plan.spec.maxResultBytes;
    expected->expectsRestore = restored != 0;
    expected->checkpointEvery = interval;
    for (const auto& parameter : original.layout.parameters)
      expected->parameters.push_back({parameter.name, parameter.shape});
    const auto validate = [&] (bool includeReference) {
      auto row = result;
      if (restored != 0)
        row["restored_version"] = restored;
      if (!includeReference)
        row.erase("checkpoint");
      const auto wire = nativeCanonicalJson(row);
      Result reply;
      reply.requestId = original.requestId;
      reply.trainingExpectation = expected;
      reply.payload.assign(wire.begin(), wire.end());
      reply.training();
    };
    BOOST_TEST_CONTEXT("restored=" << restored << " interval=" << interval) {
      BOOST_CHECK_NO_THROW(validate(due));
      BOOST_CHECK_EXCEPTION(validate(!due), DiError, [] (const DiError& error) {
        return error.code() == "TRAINING_RESULT_STATE_MISMATCH";
      });
    }
  };
  checkReference(0, 2, true);  // checkpointOnce keeps the round-two reference.
  checkReference(4, 2, false); // Restoring the final round performs no new commits.
  checkReference(3, 3, false); // The only save point belongs to the old request.
  checkReference(2, 3, true);  // Round three saved before the final round.
  checkReference(2, 2, true);  // Round four itself is a save point.
  checkReference(2, 0, false);

  for (const auto& session : continuous.sessions)
    session->release();

  options.requestSuffix = "-branch";
  options.attemptEpoch = RESTORE_ATTEMPT_EPOCH;
  options.checkpointEvery = shape.steps;
  options.checkpointOnce = false;
  options.protectedRestore = TrainingRestoreReferenceV1::fromCanonicalJson(
    nativeCanonicalJson(result.at("checkpoint")));
  options.restoreReference = options.protectedRestore->snapshotDigest;
  const auto branch = makeLoraMlpFixture(directory, "fedavg-lora", shape, samples, options);
  {
    const auto ports = coordinator(branch);
    const auto wire = ports.source->recover(options.restoreReference);
    const auto saved = decodeTrainingCheckpoint(wire,
      TrainingCheckpointContract::fromPlan(*branch.plan));
    BOOST_CHECK_EQUAL(saved.completedVersion, 2U);
    BOOST_CHECK_EQUAL(saved.updates, 2U);
    BOOST_CHECK_EQUAL(saved.contract.mode, "fedavg");
    BOOST_CHECK(saved.adam.m.empty() && saved.adam.v.empty() && saved.adam.step == 0);
    BOOST_REQUIRE_EQUAL(saved.nextRanges.size(), shape.replicas);
    for (std::size_t role = 0; role < saved.nextRanges.size(); ++role) {
      const auto& shard = original.plan->spec.roles[role].shard;
      const auto& cursor = saved.nextRanges[role];
      BOOST_CHECK_EQUAL(cursor.id, shard.id);
      BOOST_CHECK_EQUAL(cursor.digest, shard.digest);
      BOOST_CHECK_EQUAL(cursor.version, shard.version);
      BOOST_CHECK_EQUAL(cursor.begin, singlePass ? 2 * shape.roleStepCounts[role] : 0U);
      BOOST_CHECK_EQUAL(cursor.count, singlePass ? shape.roleStepCounts[role] : shard.count);
      BOOST_CHECK_EQUAL(cursor.batchRows, shape.batchRows);
    }
    if (singlePass) {
      // Rewind only the second role to an already committed slice. Give the
      // source a consistent checksum and reference to isolate cursor admission.
      const auto stale = reencodeEnvelope(wire, [&] (NativeJson& body) {
        body.at("next_ranges").at(1).at("begin") = shape.roleStepCounts[1];
      }, true);
      auto replay = options;
      replay.requestSuffix = "-stale-cursor";
      replay.checkpointEvery = 0;
      replay.protectedRestore.reset();
      replay.restoreReference = nativeTrainingCheckpointReference(stale);
      const auto invalid = makeLoraMlpFixture(directory, "fedavg-lora", shape, samples, replay);
      const auto clock = std::make_shared<TestClock>();
      clock->now = saved.createdAtMs;
      const auto source = std::make_shared<RecordingSource>(clock);
      source->add({SAVER_IDENTITY, SAVER_PREFIX, replay.restoreReference, stale.size(),
                   saved.validUntilMs}, stale);
      SessionPorts injected;
      injected.checkpointing.source = source;
      injected.checkpointing.originalAttemptActive = [] { return false; };
      RecoverySessions refused;
      refused.reports->resize(shape.replicas);
      const auto session = makeSession(invalid, 0, refused, injected);
      for (unsigned attempt = 0; attempt < 2; ++attempt) {
        BOOST_CHECK_EXCEPTION(session->advance(), std::invalid_argument, [] (const auto& error) {
          return std::string(error.what()) ==
            "training snapshot next ranges differ from the sealed plan";
        });
      }
      BOOST_CHECK(!session->started());
      BOOST_CHECK_THROW(session->terminalResult(), std::logic_error);
      BOOST_CHECK_EQUAL(session->committedVersion(), 0U);
      BOOST_CHECK_EQUAL(invalid.shards->loads(), 0U);
      BOOST_CHECK(!refused.io->publishedAny("START"));
      BOOST_CHECK(!refused.io->publishedAny("DECISION"));
    }
  }
  RecoverySessions resumed;
  makeSessions(branch, resumed, [&] (std::uint64_t role) {
    SessionPorts ports;
    if (role == 0)
      ports.checkpointing = coordinator(branch);
    return ports;
  });
  const auto drive = driveSessions(resumed.sessions);
  BOOST_REQUIRE_MESSAGE(drive.completed, drive.failure);
  // One restore START plus the two ordinary rounds. Each role reads its full
  // shard twice, never replaying the first two local epochs.
  BOOST_CHECK_EQUAL(resumed.io->publishesOfKind("START"), 3U);
  BOOST_CHECK_EQUAL(branch.shards->loads(), 4U);
  BOOST_CHECK_EQUAL(resumed.io->publishesOfKind("DECISION"), 2U);
  for (std::size_t role = 0; role < shape.replicas; ++role) {
    const auto details = nativeParseJson(resumed.reports->at(role).back().details);
    const auto rows = singlePass ? shape.roleStepCounts[role] : branch.plan->spec.roles[role].shard.count;
    BOOST_CHECK_EQUAL(details.at("local_valid_samples").get<std::uint64_t>(), 2 * rows);
  }
  for (const auto& session : resumed.sessions) {
    const auto final = resultJson(*session);
    BOOST_CHECK_EQUAL(final.at("restored_version").get<std::uint64_t>(), 2U);
    BOOST_CHECK_EQUAL(final.at("final_version").get<std::uint64_t>(), 4U);
    BOOST_CHECK(!final.contains("optimizer_digest"));
    BOOST_CHECK(final.at("parameter_digest") == result.at("parameter_digest"));
    BOOST_CHECK(final.at("parameters") == result.at("parameters"));
    BOOST_CHECK(final.at("frozen_base_digest") == result.at("frozen_base_digest"));
  }
  const auto features = mlpFeatures();
  const std::vector<float> probe(features.begin(), features.end());
  const auto actual = productPredictions(branch, resultParameters(*resumed.sessions.front()),
                                          probe, 4);
  BOOST_CHECK_SMALL(maxDifference(actual, productPredictions(original, parameters, probe, 4)),
                    1e-6);

  // Restore the final checkpoint under another request. No update remains,
  // but the coordinator still needs every member to confirm the restore START.
  const auto saved = resultJson(*resumed.sessions.front());
  BOOST_REQUIRE(saved.contains("checkpoint"));
  for (const auto& session : resumed.sessions)
    session->release();
  options.requestSuffix = "-terminal";
  ++options.attemptEpoch;
  options.protectedRestore = TrainingRestoreReferenceV1::fromCanonicalJson(
    nativeCanonicalJson(saved.at("checkpoint")));
  options.restoreReference = options.protectedRestore->snapshotDigest;
  const auto endpoint = makeLoraMlpFixture(directory, "fedavg-lora", shape, samples, options);
  RecoverySessions restored;
  makeSessions(endpoint, restored, [&] (std::uint64_t role) {
    SessionPorts ports;
    if (role == 0)
      ports.checkpointing = coordinator(endpoint);
    return ports;
  });
  restored.io->publicationFault = [&] (const auto& kind, const TensorBundle& bundle, bool sent) {
    if (sent && kind == "COMPLETE") {
      const auto facts = admitTrainingObject(bundle, kind).facts;
      BOOST_CHECK_EQUAL(facts.parentVersion, 0U);
      BOOST_CHECK_EQUAL(facts.version, shape.steps);
      BOOST_CHECK_EQUAL(facts.advanceDigest, options.restoreReference);
    }
  };
  const auto& leader = restored.sessions.front();
  BOOST_REQUIRE(leader->advance().state == NativeTrainingAdvance::Wait);
  BOOST_CHECK_THROW(leader->terminalResult(), std::logic_error);
  BOOST_CHECK(!restored.io->publishedAny("COMPLETE"));
  const auto finalDrive = driveSessions(restored.sessions);
  BOOST_REQUIRE_MESSAGE(finalDrive.completed, finalDrive.failure);
  BOOST_CHECK_EQUAL(restored.io->publishesOfKind("START"), 1U);
  BOOST_CHECK_EQUAL(restored.io->publishesOfKind("COMPLETE"), shape.replicas - 1);
  BOOST_CHECK(!restored.io->publishedAny("DECISION"));
  BOOST_CHECK(!restored.io->publishedAny("ADVANCE"));
  BOOST_CHECK_EQUAL(endpoint.shards->loads(), 0U);
  for (const auto& session : restored.sessions) {
    const auto final = resultJson(*session);
    BOOST_CHECK_EQUAL(final.at("restored_version").get<std::uint64_t>(), shape.steps);
    BOOST_CHECK_EQUAL(final.at("final_version").get<std::uint64_t>(), shape.steps);
    BOOST_CHECK(final.at("parameters") == result.at("parameters"));
    BOOST_CHECK(!final.contains("checkpoint"));
  }
}

BOOST_AUTO_TEST_CASE(FedAvgLoraRestoresRoundTwoOverStartAndMatchesContinuousExecution)
{
  checkFedAvgLoraRestore(false);
}

BOOST_AUTO_TEST_CASE(FedAvgLoraRestoresTheNextSliceInASinglePass)
{
  checkFedAvgLoraRestore(true);
}

BOOST_AUTO_TEST_CASE(RestoreRequiresANewRequestANewAttemptAndATerminatedOriginal)
{
  FixtureDirectory directory;
  auto shape = twoRoleFourStepShape();
  shape.steps = 2;
  const auto global = mlpGlobalSamples(18);
  const auto clock = std::make_shared<TestClock>();
  RecoveryOptions originalOptions;
  originalOptions.requestSuffix = "-original";
  originalOptions.checkpointEvery = 1;
  const auto original = makeFullMlpFixture(directory, "refuse", shape, global, originalOptions);
  const auto originalStore = std::make_shared<TrainingCheckpointStore>(
    checkpointStoreOptions(directory.root() / "checkpoints-original", clock, 1U << 20));
  const auto originalPublisher = std::make_shared<RecordingPublisher>(
    directory.root() / "checkpoints-original");
  const auto originalLog = std::make_shared<TrainingDecisionLog>(
    decisionLogOptions(directory.root() / "decisions-original", clock, 16));
  RecoverySessions originalOwner;
  makeSessions(original, originalOwner, [&] (std::uint64_t role) {
    return role == 0 ? saverPorts(originalStore, originalPublisher, originalLog)
                     : SessionPorts{};
  });
  const auto originalDrive = driveSessions(originalOwner.sessions, [&] {
    return !originalOwner.sessions.front()->latestSnapshotReference().empty();
  });
  BOOST_REQUIRE_MESSAGE(!originalDrive.failed, "unexpected rejection: " + originalDrive.failure);
  BOOST_REQUIRE(originalDrive.stopped);
  const auto originalSaved = savedSnapshots(*originalPublisher);
  BOOST_REQUIRE_EQUAL(originalSaved.size(), 1U);
  const auto& saved = originalSaved.front();
  const auto source = std::make_shared<RecordingSource>(clock);
  source->add(saved.reference, saved.wire);

  // One restore plan that is refused for a reason of the session, not of the
  // source, is reused with different ports.
  RecoveryOptions branchOptions;
  branchOptions.requestSuffix = "-branch";
  branchOptions.attemptEpoch = RESTORE_ATTEMPT_EPOCH;
  branchOptions.restoreReference = saved.reference.reference;
  const auto branch = makeFullMlpFixture(directory, "refuse", shape, global, branchOptions);

  const auto expectRefused = [&] (const RecoveryFixture& fixture, const SessionPorts& ports,
                                 const std::string& expected, bool invalidArgument) {
    RecoverySessions owner;
    owner.reports->resize(2);
    const auto loadsBefore = fixture.shards->loads();
    if (invalidArgument) {
      BOOST_CHECK_THROW(makeSession(fixture, 0, owner, ports), std::invalid_argument);
    }
    else {
      const auto session = makeSession(fixture, 0, owner, ports);
      try {
        session->advance();
        BOOST_FAIL("the restore must be refused: " + expected);
      }
      catch (const std::exception& error) {
        BOOST_CHECK_MESSAGE(contains(error.what(), expected), error.what());
      }
      BOOST_CHECK(!session->started());
      BOOST_CHECK_EQUAL(session->committedVersion(), 0U);
    }
    // No sample was read and nothing was published.
    BOOST_CHECK_EQUAL(fixture.shards->loads(), loadsBefore);
    BOOST_CHECK_EQUAL(owner.io->fetchCount(), 0U);
    BOOST_CHECK_EQUAL(owner.io->publishesOfKind("DECISION"), 0U);
  };

  // A restore without an authorized source and an original-attempt check is
  // not admitted at all.
  expectRefused(branch, SessionPorts{}, "restore requires an authorized snapshot source", true);

  auto ports = SessionPorts{};
  ports.checkpointing.source = source;
  ports.checkpointing.originalAttemptActive = [] { return false; };
  // The original attempt may still continue: a concurrent continuation of an
  // old attempt is refused.
  auto active = ports;
  active.checkpointing.originalAttemptActive = [] { return true; };
  expectRefused(branch, active, "may still continue", false);
  // The original saver must be online and the reader authorized.
  source->authorized = false;
  expectRefused(branch, ports, "not authorized", false);
  source->authorized = true;
  source->online = false;
  expectRefused(branch, ports, "not online", false);
  source->online = true;
  // An expired reference is refused.
  clock->now = saved.reference.validUntilMs + 1;
  expectRefused(branch, ports, "validity has ended", false);
  clock->now = 1000000;
  // An unknown reference is refused.
  auto unknown = ports;
  const auto unknownSource = std::make_shared<RecordingSource>(clock);
  unknown.checkpointing.source = unknownSource;
  expectRefused(branch, unknown, "unknown to its saver", false);

  // The same request as the snapshot's original request is refused.
  RecoveryOptions sameRequest = branchOptions;
  sameRequest.requestSuffix = "-original";
  const auto reused = makeFullMlpFixture(directory, "refuse", shape, global, sameRequest);
  expectRefused(reused, ports, "requires a new request and a new attempt", false);

  // The same attempt as the snapshot's original attempt is refused.
  RecoveryOptions sameAttempt = branchOptions;
  sameAttempt.attemptEpoch = original.attemptEpoch;
  const auto continued = makeFullMlpFixture(directory, "refuse", shape, global, sameAttempt);
  expectRefused(continued, ports, "requires a new request and a new attempt", false);

  // A snapshot of another computation contract is refused.
  const auto lora = makeLoraMlpFixture(directory, "refuse-lora", shape, global, branchOptions);
  expectRefused(lora, ports, "contract differs from the restore contract", false);

  // A snapshot whose parameters do not match their recorded digest is refused
  // before any state is installed, even with a consistent envelope checksum.
  const auto tampered = reencodeEnvelope(saved.wire, [] (NativeJson& body) {
    auto values = body.at("parameters");
    values[0] = values[0].get<double>() + 1.0;
    body["parameters"] = values;
  }, true);
  RecoveryOptions tamperedOptions = branchOptions;
  tamperedOptions.requestSuffix = "-tampered";
  tamperedOptions.restoreReference = nativeTrainingCheckpointReference(tampered);
  const auto tamperedFixture = makeFullMlpFixture(directory, "refuse", shape, global,
                                                  tamperedOptions);
  const auto tamperedSource = std::make_shared<RecordingSource>(clock);
  TrainingCheckpointReference tamperedReference;
  tamperedReference.saverIdentity = SAVER_IDENTITY;
  tamperedReference.producerPrefix = SAVER_PREFIX;
  tamperedReference.reference = tamperedOptions.restoreReference;
  tamperedReference.wireBytes = tampered.size();
  tamperedReference.validUntilMs = saved.reference.validUntilMs;
  tamperedSource->add(tamperedReference, tampered);
  auto tamperedPorts = SessionPorts{};
  tamperedPorts.checkpointing.source = tamperedSource;
  tamperedPorts.checkpointing.originalAttemptActive = [] { return false; };
  expectRefused(tamperedFixture, tamperedPorts, "parameters differ from this program layout",
                false);
}

BOOST_AUTO_TEST_CASE(RestoringAnOlderSnapshotIsAnExplicitNewBranch)
{
  FixtureDirectory directory;
  const auto shape = twoRoleFourStepShape();
  const auto global = mlpGlobalSamples(36);
  const auto clock = std::make_shared<TestClock>();
  RecoveryOptions originalOptions;
  originalOptions.checkpointEvery = 2;
  const auto original = makeFullMlpFixture(directory, "branch", shape, global, originalOptions);
  const auto originalStore = std::make_shared<TrainingCheckpointStore>(
    checkpointStoreOptions(directory.root() / "checkpoints-original", clock, 1U << 20));
  const auto originalPublisher = std::make_shared<RecordingPublisher>(
    directory.root() / "checkpoints-original");
  const auto originalLog = std::make_shared<TrainingDecisionLog>(
    decisionLogOptions(directory.root() / "decisions-original", clock, 16));
  RecoverySessions originalOwner;
  makeSessions(original, originalOwner, [&] (std::uint64_t role) {
    return role == 0 ? saverPorts(originalStore, originalPublisher, originalLog)
                     : SessionPorts{};
  });
  const auto originalDrive = driveSessions(originalOwner.sessions);
  BOOST_REQUIRE_MESSAGE(!originalDrive.failed, "unexpected rejection: " + originalDrive.failure);
  BOOST_REQUIRE(originalDrive.completed);
  const auto saved = savedSnapshots(*originalPublisher);
  BOOST_REQUIRE_EQUAL(saved.size(), 2U);
  const auto older = saved.front();
  const auto newer = saved.back();
  BOOST_CHECK(older.reference.reference != newer.reference.reference);
  // The coordinator's directory keeps only the most recent complete snapshot,
  // while both immutable published objects remain readable from their saver.
  BOOST_CHECK_THROW(originalStore->loadCheckpoint(older.reference.reference,
                                                  TrainingCheckpointContract::fromPlan(
                                                    *original.plan)),
                    std::invalid_argument);
  BOOST_CHECK_EQUAL(originalStore->loadCheckpoint(newer.reference.reference,
                                                 TrainingCheckpointContract::fromPlan(
                                                   *original.plan)).completedVersion, 4U);

  // The older snapshot is restored as an explicit new branch.
  RecoveryOptions branchOptions;
  branchOptions.requestSuffix = "-branch";
  branchOptions.attemptEpoch = RESTORE_ATTEMPT_EPOCH;
  branchOptions.checkpointEvery = 2;
  branchOptions.restoreReference = older.reference.reference;
  const auto branch = makeFullMlpFixture(directory, "branch", shape, global, branchOptions);
  const auto branchStore = std::make_shared<TrainingCheckpointStore>(
    checkpointStoreOptions(directory.root() / "checkpoints-branch", clock, 1U << 20));
  const auto branchPublisher = std::make_shared<RecordingPublisher>(
    directory.root() / "checkpoints-branch");
  const auto branchLog = std::make_shared<TrainingDecisionLog>(
    decisionLogOptions(directory.root() / "decisions-branch", clock, 16));
  const auto source = std::make_shared<RecordingSource>(clock);
  source->add(older.reference, older.wire);
  source->add(newer.reference, newer.wire);
  RecoverySessions branchOwner;
  makeSessions(branch, branchOwner, [&] (std::uint64_t role) {
    auto ports = role == 0 ? saverPorts(branchStore, branchPublisher, branchLog) : SessionPorts{};
    ports.checkpointing.source = source;
    ports.checkpointing.originalAttemptActive = [] { return false; };
    return ports;
  });
  const auto branchDrive = driveSessions(branchOwner.sessions);
  BOOST_REQUIRE_MESSAGE(!branchDrive.failed, "unexpected rejection: " + branchDrive.failure);
  BOOST_REQUIRE(branchDrive.completed);

  // The later work is recomputed from version 2 and reaches the plan's end.
  const auto& reports = (*branchOwner.reports)[0];
  BOOST_REQUIRE(!reports.empty());
  BOOST_CHECK_EQUAL(reports.front().completed, 2U);
  BOOST_CHECK_EQUAL(reports.back().completed, 4U);
  const auto branchResult = resultJson(*branchOwner.sessions.front());
  BOOST_CHECK_EQUAL(branchResult.at("final_version").get<std::uint64_t>(), 4U);
  BOOST_CHECK_EQUAL(branchResult.at("request_id").get<std::string>(), branch.requestId);
  BOOST_CHECK(branchResult.at("plan_digest").get<std::string>() !=
              original.bindings.front().planDigest);
  // Recomputing the later work from the older snapshot reproduces the same end
  // state as the original attempt.
  const auto originalResult = resultJson(*originalOwner.sessions.front());
  BOOST_CHECK_EQUAL(branchResult.at("parameter_digest").get<std::string>(),
                    originalResult.at("parameter_digest").get<std::string>());

  // The branch claims only its own decisions: nothing of the original attempt
  // and nothing of the versions the older snapshot already held.
  std::vector<TrainingDecisionRecord> records;
  BOOST_REQUIRE(branchLog->scan(branch.bindings.front().planDigest, branch.requestId,
                                branch.attemptEpoch, &records) == TrainingDecisionScan::Decided);
  BOOST_REQUIRE_EQUAL(records.size(), 2U);
  BOOST_CHECK_EQUAL(records[0].version, 3U);
  BOOST_CHECK_EQUAL(records[1].version, 4U);
  for (const auto& record : records) {
    BOOST_CHECK_EQUAL(record.requestId, branch.requestId);
    BOOST_CHECK_EQUAL(record.attemptEpoch, branch.attemptEpoch);
  }
  const auto branchSaved = savedSnapshots(*branchPublisher);
  BOOST_REQUIRE_EQUAL(branchSaved.size(), 1U);
  const auto branchSnapshot = decodeTrainingCheckpoint(
    branchSaved.front().wire, TrainingCheckpointContract::fromPlan(*branch.plan));
  BOOST_CHECK_EQUAL(branchSnapshot.originalRequestId, branch.requestId);
  BOOST_CHECK_EQUAL(branchSnapshot.originalAttemptEpoch, branch.attemptEpoch);
  BOOST_REQUIRE_EQUAL(branchSnapshot.decisions.size(), 2U);
  BOOST_CHECK_EQUAL(branchSnapshot.decisions.front().version, 3U);
  BOOST_CHECK_EQUAL(branchSnapshot.decisions.back().version, 4U);
  BOOST_CHECK_EQUAL(branchOwner.sessions.front()->latestSnapshotReference(),
                    branchSaved.front().reference.reference);
}

// ---------------------------------------------------------------------------
// 6. No save configuration persists nothing
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(NoSaveConfigurationPersistsNothingAndRefusesASnapshotStore)
{
  FixtureDirectory directory;
  auto shape = twoRoleFourStepShape();
  shape.steps = 2;
  const auto global = mlpGlobalSamples(18);
  const auto clock = std::make_shared<TestClock>();
  RecoveryOptions options;
  const auto fixture = makeFullMlpFixture(directory, "nothing", shape, global, options);

  RecoverySessions owner;
  makeSessions(fixture, owner);
  const auto drive = driveSessions(owner.sessions);
  BOOST_REQUIRE_MESSAGE(!drive.failed, "unexpected rejection: " + drive.failure);
  BOOST_REQUIRE(drive.completed);
  BOOST_CHECK_EQUAL(resultJson(*owner.sessions.front()).at("final_version").get<std::uint64_t>(),
                    2U);
  for (const auto& session : owner.sessions) {
    BOOST_CHECK(session->latestSnapshotReference().empty());
    BOOST_CHECK(session->failureBoundary().empty());
    BOOST_CHECK(session->releaseFailure().empty());
  }

  // The work root holds only the fixture's own graphs and shards: no
  // parameters, gradients, moments or samples were persisted.
  const std::vector<std::string> expected{"nothing-role0.shard", "nothing-role1.shard",
                                          "predict.onnx", "train.onnx"};
  BOOST_CHECK(directoryEntries(fixture.directory) == expected);

  // With no save interval a snapshot store or publisher is refused outright.
  const auto store = std::make_shared<TrainingCheckpointStore>(
    checkpointStoreOptions(directory.root() / "checkpoints", clock, 1U << 20));
  const auto publisher = std::make_shared<RecordingPublisher>(directory.root() / "checkpoints");
  for (std::uint64_t role = 0; role < 2; ++role) {
    RecoverySessions refused;
    refused.reports->resize(2);
    auto ports = SessionPorts{};
    ports.checkpointing.store = store;
    BOOST_CHECK_THROW(makeSession(fixture, role, refused, ports), std::invalid_argument);
    auto publishing = SessionPorts{};
    publishing.checkpointing.publisher = publisher;
    BOOST_CHECK_THROW(makeSession(fixture, role, refused, publishing), std::invalid_argument);
  }
  BOOST_CHECK(directoryEntries(directory.root() / "checkpoints").empty());

  // A save interval needs the coordinator's store, publisher and Producer
  // identity, and only the coordinator may carry them.
  RecoveryOptions savingOptions;
  savingOptions.checkpointEvery = 1;
  const auto saving = makeFullMlpFixture(directory, "nothing-saving", shape, global,
                                         savingOptions);
  {
    RecoverySessions refused;
    refused.reports->resize(2);
    BOOST_CHECK_THROW(makeSession(saving, 0, refused, SessionPorts{}), std::invalid_argument);
    auto withoutIdentity = SessionPorts{};
    withoutIdentity.checkpointing.store = store;
    withoutIdentity.checkpointing.publisher = publisher;
    BOOST_CHECK_THROW(makeSession(saving, 0, refused, withoutIdentity), std::invalid_argument);
    // A member carrying the saver's ports is refused.
    BOOST_CHECK_THROW(makeSession(saving, 1, refused, saverPorts(store, publisher, nullptr)),
                      std::invalid_argument);
  }
}

// ---------------------------------------------------------------------------
// 7. Failure and cleanup
// ---------------------------------------------------------------------------

/** Earliest of the request, lease and local resource deadlines. */
std::function<std::chrono::steady_clock::time_point()>
earliestDeadline(std::chrono::steady_clock::time_point request,
                 std::chrono::steady_clock::time_point lease,
                 std::chrono::steady_clock::time_point resource)
{
  return [=] { return std::min({request, lease, resource}); };
}

/** The parent must reopen the exact plan sealed by the child, including its save interval. */
RecoveryFixture
makeFaultFixture(const FixtureDirectory& directory, bool save)
{
  RecoveryOptions options;
  options.checkpointEvery = save ? 1 : 0;
  return makeFullMlpFixture(directory, save ? "fault-saving" : "fault", twoRoleFourStepShape(),
                            mlpGlobalSamples(36), options);
}

SessionPorts
faultSessionPorts(const RecoveryFixture& fixture, std::uint64_t role,
                  const std::filesystem::path& root, const std::shared_ptr<TestClock>& clock,
                  const std::shared_ptr<TrainingDecisionLog>& log)
{
  if (role == 0 && fixture.plan->spec.checkpointEvery) {
    // A valid store with just one byte of space fails only after every member applied.
    const auto path = root / "checkpoints";
    const auto options = checkpointStoreOptions(path, clock, 1);
    return saverPorts(std::make_shared<TrainingCheckpointStore>(options),
                      std::make_shared<RecordingPublisher>(path), log);
  }
  SessionPorts ports;
  ports.checkpointing.decisions = log;
  return ports;
}

/** Executed in a fresh image so the child owns its ONNX threads and all session state. */
void
runFaultChild(const std::filesystem::path& root, const std::string& fault)
{
  // An abrupt exit skips destructors. Keep all child artifacts under the
  // parent fixture's cleanup scope, including the fixture's own model files.
  ScopedEnv tmp("TMPDIR", root.c_str());
  FixtureDirectory directory;
  const auto fixture = makeFaultFixture(directory, fault == "save-quota");
  const auto applied = derivedObjectName(sealedOutputEdge(fixture, "trainer-1", "APPLIED"), 0, 0);
  RecoverySessions owner;
  const auto clock = std::make_shared<TestClock>();
  makeSessions(fixture, owner, [&] (std::uint64_t role) {
    auto log = decisionLogOptions(root / std::to_string(role), clock, 16);
    if (role == 0 && fault == "before-record") {
      // record() checks the empty slot, then reads the retention clock,
      // before the first byte of the durable decision can be written.
      log.nowMs = [] () -> std::uint64_t { ::_exit(43); };
    }
    auto ports = faultSessionPorts(fixture, role, root, clock,
                                   std::make_shared<TrainingDecisionLog>(std::move(log)));
    if (role == 0 && (fault == "lease" || fault == "lost-applied" || fault == "lost-decision")) {
      ports.waitDeadline = [&] {
        const auto now = std::chrono::steady_clock::now();
        const bool expired = fault == "lease" ? owner.io->publishedAny("READY") :
          fault == "lost-decision" ? owner.io->fetches(applied) > 0 :
          owner.io->fetches(applied) >= 2 && owner.io->publishedAny("APPLIED");
        return earliestDeadline(now + std::chrono::hours(1),
          now + std::chrono::milliseconds(expired ? -1 : 10), now + std::chrono::minutes(1))();
      };
    }
    return ports;
  });
  unsigned decisionAttempts = 0;
  owner.io->publicationFault = [&] (const auto& kind, const TensorBundle& bundle, bool sent) {
    if (kind == "READY" && !sent && fault == "before-ready")
      ::_exit(41);
    if (kind == "READY" && sent && fault == "after-ready") {
      writeBytes(root / "ready.wire", std::string(bundle.payload.begin(), bundle.payload.end()));
      ::_exit(42);
    }
    if (kind == "DECISION" && !sent && fault == "after-record")
      ::_exit(44);
    if (kind == "DECISION" && !sent && fault == "lost-decision") {
      ++decisionAttempts;
      throw std::runtime_error("training decision never reached the transport");
    }
  };
  if (fault == "cancel") {
    owner.sessions.front()->setExecutionGuard([&] {
      if (owner.io->publishedAny("READY"))
        throw std::runtime_error("training request cancelled");
    });
  }
  if (fault == "lost-applied" || fault == "retry-applied")
    owner.io->failFirstRead(applied);
  if (fault == "lost-applied")
    owner.io->hold(applied);

  const auto drive = driveSessions(owner.sessions);
  const auto& coordinator = *owner.sessions.front();
  if (fault == "retry-applied") {
    BOOST_REQUIRE_MESSAGE(drive.completed, drive.failure);
    BOOST_CHECK_EQUAL(coordinator.committedVersion(), 4U);
    BOOST_CHECK_EQUAL(owner.io->fetches(applied), 2U);
    BOOST_CHECK_EQUAL(owner.io->publishes(applied), 1U);
    BOOST_CHECK_EQUAL(owner.io->publishesOfKind("DECISION"), 4U);
    return;
  }
  BOOST_REQUIRE_MESSAGE(drive.failed, "expected failure at " << fault);
  BOOST_CHECK_EQUAL(drive.failedRole, coordinator.role());
  const auto expectedFailure = fault == "save-quota"
    ? "snapshot exceeds the reserved checkpoint quota"
    : (fault == "cancel" ? "cancelled" : "wait deadline expired");
  BOOST_CHECK_MESSAGE(contains(drive.failure, expectedFailure), drive.failure);
  BOOST_CHECK(!coordinator.terminal());
  BOOST_CHECK_THROW(coordinator.terminalResult(), std::logic_error);
  const auto committed =
    fault == "lost-applied" || fault == "lost-decision" || fault == "save-quota" ? 1U : 0U;
  BOOST_CHECK_EQUAL(coordinator.committedVersion(), committed);
  const auto delivered = fault == "lost-decision" ? 0U : committed;
  BOOST_CHECK_EQUAL(owner.io->publishesOfKind("DECISION"), delivered);
  BOOST_CHECK(!owner.io->publishedAny("ADVANCE"));
  if (fault == "lost-decision") {
    BOOST_CHECK_EQUAL(decisionAttempts, 1U);
    BOOST_CHECK_EQUAL(owner.sessions.back()->committedVersion(), 0U);
    BOOST_CHECK(!owner.io->publishedAny("APPLIED"));
  }
  if (fault == "lost-decision" || fault == "lost-applied") {
    BOOST_REQUIRE(!owner.reports->front().empty());
    for (const auto& report : owner.reports->front()) {
      BOOST_CHECK_EQUAL(report.completed, 0U);
      BOOST_CHECK_NE(report.phase, "applied");
    }
  }
  if (fault == "save-quota") {
    BOOST_CHECK_EQUAL(owner.io->publishes(applied), 1U);
    BOOST_CHECK_EQUAL(owner.sessions.back()->committedVersion(), 1U);
    BOOST_CHECK_THROW(owner.sessions.back()->terminalResult(), std::logic_error);
    BOOST_CHECK(coordinator.latestSnapshotReference().empty());
    BOOST_CHECK_EQUAL(coordinator.failureBoundary(), drive.failure);
    BOOST_REQUIRE(!owner.reports->front().empty());
    const auto& last = owner.reports->front().back();
    BOOST_CHECK_EQUAL(last.phase, "failed");
    BOOST_CHECK_EQUAL(last.completed, 1U);
    BOOST_CHECK(directoryEntries(root / "checkpoints").empty());
  }
  if (fault == "lost-applied") {
    BOOST_CHECK_EQUAL(owner.io->fetches(applied), 2U);
    BOOST_CHECK_EQUAL(owner.io->publishes(applied), 1U);
    owner.io->release(applied);
    BOOST_CHECK_THROW(owner.sessions.front()->advance(), std::runtime_error);
    BOOST_CHECK(!owner.io->publishedAny("ADVANCE"));
  }
}

BOOST_AUTO_TEST_CASE(ProcessFaultsPreserveCommittedBoundaries)
{
  const auto& args = boost::unit_test::framework::master_test_suite();
  if (std::string(args.argv[0]) == "spec294-recovery-child") {
    BOOST_REQUIRE_EQUAL(args.argc, 3);
    runFaultChild(args.argv[1], args.argv[2]);
    return;
  }
  FixtureDirectory directory;
  const auto ordinary = makeFaultFixture(directory, false);
  const auto saving = makeFaultFixture(directory, true);
  const auto clock = std::make_shared<TestClock>();
  struct Case
  {
    const char* name;
    int exitCode;
    std::uint64_t coordinator;
    std::uint64_t member;
  };
  const Case cases[] = {
    {"before-ready", 41, 0, 0}, {"after-ready", 42, 0, 0},
    {"before-record", 43, 0, 0}, {"after-record", 44, 1, 0},
    {"cancel", 0, 0, 0}, {"lease", 0, 0, 0},
    {"lost-decision", 0, 1, 0},
    {"lost-applied", 0, 1, 1}, {"retry-applied", 0, 4, 4}, {"save-quota", 0, 1, 1}
  };
  for (const auto& scenario : cases) {
    BOOST_TEST_CONTEXT("child fault " << scenario.name) {
      const auto& fixture = std::string(scenario.name) == "save-quota" ? saving : ordinary;
      const auto root = directory.root() / scenario.name;
      std::filesystem::create_directory(root);
      const auto child = ::fork();
      if (child == 0) {
        ::alarm(30);
        ::execl("/proc/self/exe", "spec294-recovery-child",
                "--run_test=DiTrainingRecovery/ProcessFaultsPreserveCommittedBoundaries",
                "--report_level=no", "--log_level=error", "--", root.c_str(), scenario.name,
                static_cast<char*>(nullptr));
        ::_exit(127);
      }
      BOOST_REQUIRE_GE(child, 0);
      int status = 0;
      pid_t waited;
      do {
        waited = ::waitpid(child, &status, 0);
      } while (waited < 0 && errno == EINTR);
      BOOST_REQUIRE_EQUAL(waited, child);
      BOOST_REQUIRE(WIFEXITED(status));
      BOOST_REQUIRE_EQUAL(WEXITSTATUS(status), scenario.exitCode);
      for (const auto& entry : std::filesystem::recursive_directory_iterator(root))
        BOOST_CHECK(entry.path().filename().string().find("latest-snapshot") != 0);

      std::vector<std::string> decisions;
      for (std::size_t role = 0; role < 2; ++role) {
        const auto path = root / std::to_string(role);
        BOOST_REQUIRE(std::filesystem::is_directory(path));
        auto log = std::make_shared<TrainingDecisionLog>(decisionLogOptions(path, clock, 16));
        const auto expected = role == 0 ? scenario.coordinator : scenario.member;
        std::vector<TrainingDecisionRecord> history;
        const auto state = log->scan(fixture.bindings[role].planDigest, fixture.requestId,
                                     fixture.attemptEpoch, &history);
        BOOST_CHECK(state == (expected ? TrainingDecisionScan::Decided : TrainingDecisionScan::None));
        BOOST_REQUIRE_EQUAL(history.size(), expected);
        BOOST_CHECK_EQUAL(decisionEntries(path).size(), expected);
        for (std::size_t index = 0; index < history.size(); ++index) {
          const auto& record = history[index];
          BOOST_CHECK_EQUAL(record.version, index + 1);
          if (role == 0)
            decisions.push_back(nativeTrainingDecisionRecordCanonical(record));
          else
            BOOST_CHECK_EQUAL(nativeTrainingDecisionRecordCanonical(record), decisions.at(index));
          BOOST_CHECK(log->record(record) == TrainingDecisionLookup::Decided);
          auto changed = record;
          changed.parameterDigest = nativePlanningDigest("conflicting replay");
          BOOST_CHECK_THROW(log->record(changed), std::invalid_argument);
        }
        if (expected != 0) {
          RecoverySessions reopened;
          reopened.reports->resize(2);
          const auto ports = faultSessionPorts(fixture, role, root, clock, log);
          const auto session = makeSession(fixture, role, reopened, ports);
          BOOST_CHECK_THROW(session->advance(), std::runtime_error);
          BOOST_CHECK_THROW(session->terminalResult(), std::logic_error);
          BOOST_CHECK(!session->started());
          BOOST_CHECK_EQUAL(reopened.io->fetchCount(), 0U);
          BOOST_CHECK_EQUAL(fixture.shards->loads(), 0U);
        }
      }
    }
  }

  // Replay the exact Ready bytes from the interrupted child into the new
  // attempt. Only the attempt changed. The new coordinator must reject them.
  const auto late = fileBytes(directory.root() / "after-ready" / "ready.wire");
  BOOST_REQUIRE(!late.empty());
  auto next = ordinary;
  next.attemptEpoch = RESTORE_ATTEMPT_EPOCH;
  RecoverySessions resumed;
  makeSessions(next, resumed);
  resumed.io->publicationFault = [&] (const auto& kind, TensorBundle& bundle, bool sent) {
    if (kind == "READY" && !sent)
      bundle.payload.assign(late.begin(), late.end());
  };
  const auto drive = driveSessions(resumed.sessions);
  BOOST_REQUIRE(drive.failed);
  BOOST_CHECK_MESSAGE(contains(drive.failure, "attempt that is not current"), drive.failure);
  BOOST_CHECK(!resumed.io->publishedAny("DECISION"));
  BOOST_CHECK_THROW(resumed.sessions.front()->terminalResult(), std::logic_error);
}

BOOST_AUTO_TEST_CASE(ExpiredWaitDeadlineStopsTheAttemptWithoutImplyingAnyRollback)
{
  FixtureDirectory directory;
  auto shape = twoRoleFourStepShape();
  shape.steps = 2;
  const auto global = mlpGlobalSamples(18);
  RecoveryOptions options;
  const auto fixture = makeFullMlpFixture(directory, "deadline", shape, global, options);

  // The lease deadline is the earliest and has already passed.
  const auto now = std::chrono::steady_clock::now();
  const auto ports = SessionPorts{};
  RecoverySessions owner;
  owner.reports->resize(2);
  for (std::uint64_t role = 0; role < 2; ++role) {
    auto rolePorts = ports;
    rolePorts.waitDeadline = earliestDeadline(now + std::chrono::hours(1),
                                             now - std::chrono::seconds(1),
                                             now + std::chrono::minutes(1));
    owner.sessions.push_back(makeSession(fixture, role, owner, rolePorts));
  }

  for (const auto& session : owner.sessions) {
    try {
      session->advance();
      BOOST_FAIL("an expired wait deadline must bound the attempt");
    }
    catch (const std::runtime_error& error) {
      BOOST_CHECK(contains(error.what(), "wait deadline expired"));
      BOOST_CHECK(contains(error.what(), "no peer state is implied"));
    }
    BOOST_CHECK(!session->started());
    BOOST_CHECK(!session->terminal());
    BOOST_CHECK_EQUAL(session->committedVersion(), 0U);
    BOOST_CHECK_THROW(session->terminalResult(), std::logic_error);
    // The failure boundary of the attempt is recorded.
    BOOST_CHECK(!session->failureBoundary().empty());
  }
  // The timeout implies nothing about any other node: nothing was decided,
  // nothing was rolled back and no object was produced or read.
  BOOST_CHECK_EQUAL(owner.io->fetchCount(), 0U);
  BOOST_CHECK_EQUAL(owner.io->publishesOfKind("DECISION"), 0U);
  BOOST_CHECK(!owner.io->publishedAny("GRADIENT"));
  BOOST_CHECK(!owner.io->publishedAny("ADVANCE"));

  // The attempt neither resumes nor reselects: a later advance is bounded again.
  for (const auto& session : owner.sessions)
    BOOST_CHECK_THROW(session->advance(), std::runtime_error);
  BOOST_CHECK_EQUAL(owner.io->publishesOfKind("DECISION"), 0U);
}

BOOST_AUTO_TEST_CASE(MemberCrashEndsTheAttemptWithAnExplicitFailureAndNoResume)
{
  FixtureDirectory directory;
  auto shape = twoRoleFourStepShape();
  shape.steps = 2;
  const auto global = mlpGlobalSamples(18);
  RecoveryOptions options;
  const auto fixture = makeFullMlpFixture(directory, "crash", shape, global, options);

  RecoverySessions owner;
  owner.reports->resize(2);
  const auto now = std::chrono::steady_clock::now();
  auto coordinatorPorts = SessionPorts{};
  coordinatorPorts.waitDeadline = earliestDeadline(now + std::chrono::hours(1),
                                                   now + std::chrono::milliseconds(30),
                                                   now + std::chrono::hours(1));
  const auto coordinatorSession = makeSession(fixture, 0, owner, coordinatorPorts);
  // The member exists but never advances: its process is gone.
  const auto memberSession = makeSession(fixture, 1, owner, SessionPorts{});
  std::vector<std::shared_ptr<NativeTrainingSession>> driven{coordinatorSession};

  const auto drive = driveSessions(driven, {}, std::chrono::milliseconds(2));
  BOOST_REQUIRE(drive.failed);
  BOOST_CHECK(contains(drive.failure, "wait deadline expired"));
  auto& coordinator = *coordinatorSession;
  BOOST_CHECK_EQUAL(drive.failedRole, coordinator.role());
  BOOST_CHECK(!coordinator.terminal());
  BOOST_CHECK_EQUAL(coordinator.committedVersion(), 0U);
  BOOST_CHECK_THROW(coordinator.terminalResult(), std::logic_error);
  // An explicit failure with an unknown state, not a success and not an abort
  // that would imply the member rolled back.
  BOOST_CHECK(!coordinator.failureBoundary().empty());
  BOOST_CHECK_EQUAL(owner.io->publishesOfKind("DECISION"), 0U);
  BOOST_CHECK(!owner.io->publishedAny("ADVANCE"));
  auto& member = *memberSession;
  BOOST_CHECK_EQUAL(member.committedVersion(), 0U);
  BOOST_CHECK(!member.started());
  BOOST_CHECK(!member.terminal());

  // The attempt is not resumed and nothing is reselected automatically.
  BOOST_CHECK_THROW(coordinator.advance(), std::runtime_error);
  BOOST_CHECK_EQUAL(owner.io->publishesOfKind("DECISION"), 0U);
  BOOST_CHECK_EQUAL(coordinator.committedVersion(), 0U);
}

BOOST_AUTO_TEST_CASE(LatePackageAndOldCallbackDoNotReviveAWorkItem)
{
  FixtureDirectory directory;
  auto shape = twoRoleFourStepShape();
  shape.steps = 2;
  const auto global = mlpGlobalSamples(18);
  RecoveryOptions options;
  const auto fixture = makeFullMlpFixture(directory, "late", shape, global, options);

  RecoverySessions owner;
  owner.reports->resize(2);
  const auto now = std::chrono::steady_clock::now();
  auto ports = SessionPorts{};
  ports.waitDeadline = earliestDeadline(now + std::chrono::hours(1),
                                        now + std::chrono::milliseconds(30),
                                        now + std::chrono::hours(1));
  owner.sessions.push_back(makeSession(fixture, 0, owner, ports));
  owner.sessions.push_back(makeSession(fixture, 1, owner, SessionPorts{}));

  // The member's first-step contributions are withheld, so the coordinator
  // parks on an outstanding read.
  const auto memberGradient = sealedOutputEdge(fixture, "trainer-1", "GRADIENT");
  std::vector<std::string> held;
  for (std::uint64_t bucket = 0; bucket < fixture.plan->bucketBytes.size(); ++bucket)
    held.push_back(derivedObjectName(memberGradient, 0, bucket));
  for (const auto& name : held)
    owner.io->hold(name);

  const auto drive = driveSessions(owner.sessions, {}, std::chrono::milliseconds(2));
  BOOST_REQUIRE(drive.failed);
  BOOST_CHECK(contains(drive.failure, "wait deadline expired"));
  auto& coordinator = *owner.sessions.front();
  BOOST_CHECK_EQUAL(coordinator.committedVersion(), 0U);
  BOOST_CHECK_EQUAL(owner.io->publishesOfKind("DECISION"), 0U);
  // The attempt ended while reads were outstanding, and its teardown cancelled
  // and drained them in that order, so no reader stays parked on the attempt.
  const auto teardown = owner.io->teardownCalls();
  BOOST_REQUIRE_GE(teardown.size(), 2U);
  BOOST_CHECK_EQUAL(teardown[0], std::string("cancel"));
  BOOST_CHECK_EQUAL(teardown[1], std::string("drain"));
  BOOST_CHECK_EQUAL(owner.io->pendingCount(), 0U);

  // The late package arrives after the attempt ended: it revives nothing.
  for (const auto& name : held)
    owner.io->release(name);
  BOOST_CHECK_THROW(coordinator.advance(), std::runtime_error);
  BOOST_CHECK_EQUAL(coordinator.committedVersion(), 0U);
  BOOST_CHECK_EQUAL(owner.io->publishesOfKind("DECISION"), 0U);
  BOOST_CHECK(!coordinator.terminal());

  // An old callback cannot revive a released work item either.
  coordinator.release();
  const auto released = coordinator.advance();
  BOOST_CHECK(released.state == NativeTrainingAdvance::Terminal);
  BOOST_CHECK_EQUAL(coordinator.committedVersion(), 0U);
  BOOST_CHECK_EQUAL(owner.io->publishesOfKind("DECISION"), 0U);
  for (const auto& name : held)
    owner.io->release(name);
  BOOST_CHECK_EQUAL(coordinator.committedVersion(), 0U);
  BOOST_CHECK(!coordinator.terminal());
}

BOOST_AUTO_TEST_CASE(TeardownStopsProducingDrainsIoAndRecordsFailuresSeparately)
{
  FixtureDirectory directory;
  auto shape = twoRoleFourStepShape();
  shape.steps = 2;
  const auto global = mlpGlobalSamples(18);
  RecoveryOptions options;
  const auto fixture = makeFullMlpFixture(directory, "teardown", shape, global, options);

  RecoverySessions owner;
  owner.reports->resize(2);
  owner.sessions.push_back(makeSession(fixture, 0, owner));
  owner.sessions.push_back(makeSession(fixture, 1, owner));
  const auto memberGradient = sealedOutputEdge(fixture, "trainer-1", "GRADIENT");
  for (std::uint64_t bucket = 0; bucket < fixture.plan->bucketBytes.size(); ++bucket)
    owner.io->hold(derivedObjectName(memberGradient, 0, bucket));

  // Drive until the coordinator parks on the withheld contributions.
  const auto parked = driveSessions(owner.sessions, [&] {
    return owner.io->pendingCount() > 0;
  }, {}, 64);
  BOOST_REQUIRE_MESSAGE(!parked.failed, "unexpected rejection: " + parked.failure);
  BOOST_REQUIRE(parked.stopped);
  BOOST_CHECK_GT(owner.io->pendingCount(), 0U);
  auto& coordinator = *owner.sessions.front();
  const auto publishedBefore = owner.io->publishesOfKind("DECISION");
  BOOST_CHECK_EQUAL(publishedBefore, 0U);

  // Teardown order: stop producing, cancel and drain I/O, then release the
  // working copies and the retained result.
  coordinator.release();
  const std::vector<std::string> expectedTeardown{"cancel", "drain"};
  BOOST_CHECK(owner.io->teardownCalls() == expectedTeardown);
  BOOST_CHECK_EQUAL(owner.io->pendingCount(), 0U);
  const auto afterRelease = coordinator.advance();
  BOOST_CHECK(afterRelease.state == NativeTrainingAdvance::Terminal);
  BOOST_CHECK_EQUAL(owner.io->publishesOfKind("DECISION"), publishedBefore);
  BOOST_CHECK_THROW(coordinator.terminalResult(), std::logic_error);
  // A clean teardown records no failure boundary and no release failure.
  BOOST_CHECK(coordinator.failureBoundary().empty());
  BOOST_CHECK(coordinator.releaseFailure().empty());

  // A failed attempt keeps its failure boundary across teardown, and a release
  // failure is recorded separately from it.
  RecoverySessions failed;
  failed.reports->resize(2);
  const auto now = std::chrono::steady_clock::now();
  auto ports = SessionPorts{};
  ports.waitDeadline = earliestDeadline(now + std::chrono::hours(1),
                                        now - std::chrono::seconds(1),
                                        now + std::chrono::hours(1));
  const auto session = makeSession(fixture, 0, failed, ports);
  BOOST_CHECK_THROW(session->advance(), std::runtime_error);
  const auto boundary = session->failureBoundary();
  BOOST_CHECK(!boundary.empty());
  session->release();
  BOOST_CHECK_EQUAL(session->failureBoundary(), boundary);
  BOOST_CHECK(session->releaseFailure().empty());
  BOOST_CHECK_THROW(session->terminalResult(), std::logic_error);
}

BOOST_AUTO_TEST_SUITE_END()

} // namespace ndnsf::di::test
