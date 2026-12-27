// Spec 294 T005: federated averaging on the T004 session and delivery.
//
// The cases drive real NativeTrainingSession instances of every sealed role of
// one sealed FedAvg plan over a real ONNX Runtime training graph,
// filesystem-backed shards and an in-memory DependencyIo double that carries the
// sealed object names.  Expected values come from an independent FP64 per-end
// simulation built on tests/fixtures/spec294/training-oracle.hpp: every end runs
// local SGD or AdamW over its shard and the coordinator merges the deltas by
// sample count.  No case calls the product aggregator or the product optimizer
// to produce an expected value.
//
// Scope boundary: the double replaces the NDNSF_DATA_V1 transport hop only.  It
// enforces the sealed name, the sealed readers and the reconstruction contract
// (one segment, payload-sized bytes) and models lost, held and tampered
// objects.  It does not sign or verify packets.
//
// Wire facts are read and rewritten as canonical control JSON, so this suite
// states what the T005 object contract requires without depending on the C++
// field names of the DELTA and CANDIDATE fact sets.

#include "tests/boost-test.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeSelectionJsonValues.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-training-session.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/request-work-statistics.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-decision-log.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-local.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-object-delivery.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-plan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-program.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-shard-reader.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-state-store.hpp"
#include "tests/fixtures/spec294/training-constants.hpp"
#include "tests/fixtures/spec294/training-layouts.hpp"
#include "tests/fixtures/spec294/training-models.hpp"
#include "tests/fixtures/spec294/training-oracle.hpp"
#include "tests/fixtures/spec294/training-runtime-fixture.hpp"

#include <algorithm>
#include <atomic>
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
#include <utility>
#include <vector>

namespace ndnsf::di::test {
namespace {

using namespace ndnsf::di::training_fixture;

/** Current attempt every admitted session, edge and object is bound to. */
constexpr std::uint64_t ATTEMPT_EPOCH = 1;
/** Header of the fixture-owned shard file. */
constexpr char SHARD_FILE_MAGIC[] = "ndnsf-di-training-shard-file-v1";
/** Protected dependency profile every sealed training edge carries. */
constexpr char TRAINING_SECURITY_PROFILE[] = "NDNSF_DATA_V1";
/** Segment count sealed into every projected training endpoint. */
constexpr std::size_t TRAINING_SEGMENT_COUNT = 8;
/** Every object kind a FedAvg round may publish; GRADIENT is not one of them. */
const std::set<std::string> FEDAVG_OBJECT_KINDS{
  "START", "DELTA", "CANDIDATE", "READY", "DECISION", "APPLIED", "ADVANCE", "COMPLETE"};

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
  std::ifstream input(path, std::ios::binary);
  const std::string bytes((std::istreambuf_iterator<char>(input)),
                          std::istreambuf_iterator<char>());
  if (bytes.empty())
    throw std::runtime_error("training shard file is empty");
  return nativePlanningDigest(bytes);
}

/**
 * Filesystem-backed shard source of exactly one role.  It verifies the stored
 * shard version and the digest over the complete shard file against the admitted
 * identity before it builds a reader, and it records every shard id it was
 * asked for, so a case can prove a role never loaded another role's samples.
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
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      m_loadedIds.push_back(shard.id);
    }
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

  /** Every shard id this source was asked to load, in request order. */
  std::vector<std::string>
  loadedIds() const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_loadedIds;
  }

private:
  std::filesystem::path m_root;
  std::size_t m_sampleCapacity;
  mutable std::mutex m_mutex;
  mutable std::vector<std::string> m_loadedIds;
};

// ---------------------------------------------------------------------------
// Deterministic, non-identically-distributed sample sets owned by this suite
// ---------------------------------------------------------------------------

/**
 * Samples of one member.  Every member draws from a different region of the
 * input and label space, so the shards are not identically distributed and a
 * merge that ignores the sample counts is visibly wrong.  `separation` scales
 * that per-member offset and `alternateLabelSign` negates the labels of odd
 * members, which pulls the ends' factor deltas in opposite directions.
 */
std::vector<TrainingSample>
memberSamples(std::size_t member, std::size_t count, double separation = 1.0,
              bool alternateLabelSign = false)
{
  std::vector<TrainingSample> samples;
  samples.reserve(count);
  const auto offset = static_cast<double>(member) * separation;
  for (std::size_t index = 0; index < count; ++index) {
    TrainingSample sample;
    sample.features = {
      static_cast<float>(0.10 + 0.07 * offset + 0.05 * static_cast<double>(index % 9)),
      static_cast<float>(-0.20 + 0.03 * offset + 0.02 * static_cast<double>(index % 5)),
      static_cast<float>(0.25 - 0.04 * static_cast<double>(index % 7) + 0.01 * offset),
      static_cast<float>(0.10 * static_cast<double>((index % 3) + 1) + 0.05 * offset)};
    sample.labels = {
      static_cast<float>(0.20 + 0.02 * static_cast<double>(index % 6) + 0.03 * offset),
      static_cast<float>(-0.10 + 0.05 * static_cast<double>(index % 4)),
      static_cast<float>(0.15 * static_cast<double>((index % 5) + 1) - 0.02 * offset)};
    if (alternateLabelSign && (member % 2) == 1)
      for (auto& value : sample.labels)
        value = -value;
    samples.push_back(std::move(sample));
  }
  return samples;
}

// ---------------------------------------------------------------------------
// Shape of one federated configuration
// ---------------------------------------------------------------------------

/** One sealed FedAvg configuration over per-member owned shards. */
struct FedAvgShape
{
  std::uint64_t members = 2;
  std::uint64_t rounds = 1;
  /** Local batch row cap; the fixed graph capacity is four rows. */
  std::uint64_t batchRows = 2;
  double learningRate = 0.05;
  /** Samples each member owns; the shards are unequal by construction. */
  std::vector<std::uint64_t> shardSizes;
  /** Scales the per-member sample offset of the non-identical distributions. */
  double separation = 1.0;
  /** Negates the labels of odd members so the ends pull in opposite directions. */
  bool alternateLabelSign = false;
  /** Optional successive row counts by round and role for a single pass. */
  std::vector<std::vector<std::uint64_t>> roundCounts;
  bool hierarchical = false;
  std::vector<std::uint64_t> lookaheadRoles;
  TrainingOptimizerKind optimizer = TrainingOptimizerKind::Sgd;
};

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

/** Everything one case needs to admit and drive every sealed role. */
struct FedAvgFixture
{
  std::filesystem::path directory;
  std::string stem;
  std::string requestId;
  FedAvgShape shape;
  bool lora = false;
  TrainingLayout layout;
  TrainingProgram program;
  std::shared_ptr<const NativeTrainingPlanV1> plan;
  std::vector<NativeTrainingRoleBindingV1> bindings;
  /** One source per role, so a case can prove which shard a role loaded. */
  std::vector<std::shared_ptr<FileShardSource>> shards;
  std::shared_ptr<NativeModelRunner> trainingRunner;
  std::shared_ptr<NativeModelRunner> predictionRunner;
  std::filesystem::path trainingModelPath;
  std::vector<std::string> trainingInputs;
  std::vector<std::string> trainingOutputs;
  std::vector<std::string> predictionInputs;
  std::vector<std::string> predictionOutputs;
  std::vector<std::uint64_t> bucketBytes;
  std::vector<std::vector<TrainingSample>> roleSamples;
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
    throw std::runtime_error("failed to serialize the FedAvg training graph");
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  output.write(wire.data(), static_cast<std::streamsize>(wire.size()));
  if (!output)
    throw std::runtime_error("failed to write the FedAvg training graph");
}

/**
 * Write the fixture graphs and shards, then seal the FedAvg plan that matches
 * them: `rounds` rounds, optional round ranges, accumulation one, one distinct
 * shard per role.
 */
FedAvgFixture
makeFedAvgFixture(const FixtureDirectory& fixture, const std::string& stem, bool lora,
                  const std::vector<std::vector<float>>& initialValues,
                  const onnx::ModelProto& trainingModel, const onnx::ModelProto& predictionModel,
                  const FedAvgShape& shape, const std::vector<std::uint64_t>& bucketBytes)
{
  FedAvgFixture result;
  result.stem = stem;
  result.requestId = "/fedavg-" + stem;
  result.shape = shape;
  result.lora = lora;
  result.layout = lora ? mlpLayout(true) : mlpLayout(false);
  result.bucketBytes = bucketBytes;
  result.directory = fixture.root() / stem;
  std::filesystem::create_directories(result.directory);
  result.trainingModelPath = result.directory / "train.onnx";
  writeModel(result.trainingModelPath, trainingModel);
  writeModel(result.directory / "predict.onnx", predictionModel);

  result.featureWidth = portWidth(result.layout.input(TRAINING_FEATURES_INPUT));
  result.labelWidth = portWidth(result.layout.input(TRAINING_LABELS_INPUT));
  result.program = TrainingProgram("train", "predict", result.layout, initialValues,
                                   nativePlanningDigest(stem + "-frozen-base"));
  result.parameterCount = result.layout.parameterCount();

  TrainingSpec spec;
  spec.mode = TrainingReplicaMode::FedAvg;
  spec.hierarchical = shape.hierarchical;
  spec.lookaheadRoles = shape.lookaheadRoles;
  spec.replicas = shape.members;
  spec.rounds = shape.rounds;
  spec.accumulation = 1;
  spec.maxResultBytes = 64ULL << 20;
  spec.optimizer.kind = shape.optimizer;
  if (shape.optimizer == TrainingOptimizerKind::LocalAdamW)
    spec.optimizer.epsilon = 1e-4;
  spec.optimizer.learningRate = shape.learningRate;
  spec.optimizer.weightDecay = 0.0;
  for (std::uint64_t role = 0; role < shape.members; ++role) {
    const auto index = static_cast<std::size_t>(role);
    TrainingRoleAssignment assignment;
    assignment.roleIndex = role;
    assignment.shard.id = stem + "-role" + std::to_string(role);
    assignment.shard.version = "v1";
    assignment.shard.digest = nativePlanningDigest("placeholder");
    assignment.shard.begin = 0;
    assignment.shard.count = shape.shardSizes.at(index);
    assignment.shard.batchRows = shape.batchRows;
    spec.roles.push_back(std::move(assignment));
    const auto owned = static_cast<std::size_t>(shape.shardSizes.at(index));
    result.roleSamples.push_back(memberSamples(index, owned, shape.separation,
                                              shape.alternateLabelSign));
  }

  for (std::uint64_t role = 0; role < shape.members; ++role) {
    const auto index = static_cast<std::size_t>(role);
    ShardFile shard;
    shard.version = "v1";
    shard.featureWidth = result.featureWidth;
    shard.labelWidth = result.labelWidth;
    shard.samples = result.roleSamples.at(index);
    const auto path = result.directory / (spec.roles[index].shard.id + ".shard");
    writeShardFile(path, shard);
    spec.roles[index].shard.digest = shardFileDigest(path);
  }
  std::vector<std::uint64_t> offsets(shape.members, 0);
  for (const auto& counts : shape.roundCounts) {
    TrainingStepAssignment step{spec.steps.size(), {}};
    for (const auto& role : spec.roles) {
      auto range = role.shard;
      range.begin = offsets[role.roleIndex];
      range.count = counts.at(role.roleIndex);
      offsets[role.roleIndex] += range.count;
      step.ranges.push_back({role.roleIndex, range});
    }
    spec.steps.push_back(std::move(step));
  }
  spec.validate();

  const auto geometry = nativeTrainingGeometryFromLayout(result.layout);
  auto plan = buildNativeTrainingPlanV1(spec, geometry, result.program.digest(),
    result.program.layoutDigest(), result.program.initializerDigest(),
    result.program.frozenBaseDigest(), nativePlanningDigest(stem + "-source"),
    nativePlanningDigest(stem + "-graph"), parameterByteSizes(result.layout));
  plan.bucketBytes = bucketBytes;
  plan.validate();
  result.plan = std::make_shared<const NativeTrainingPlanV1>(plan);
  for (std::uint64_t role = 0; role < shape.members; ++role) {
    result.bindings.push_back(nativeTrainingRoleBindingFor(*result.plan, role));
    result.shards.push_back(std::make_shared<FileShardSource>(result.directory,
                                                             result.layout.sampleCapacity));
  }

  result.trainingInputs = graphInputNames(result.layout);
  result.trainingOutputs = graphOutputNames(result.layout);
  result.predictionInputs = predictionInputNames(result.layout);
  result.predictionOutputs = result.layout.predictionOutputNames;
  result.trainingRunner = createOnnxRunner(result.trainingModelPath, result.trainingInputs,
                                           result.trainingOutputs, "training-output");
  result.predictionRunner = createOnnxRunner(result.directory / "predict.onnx",
                                             result.predictionInputs, result.predictionOutputs,
                                             "prediction-output");
  return result;
}

/** Full-parameter MLP program of one case. */
FedAvgFixture
makeFullMlpFixture(const FixtureDirectory& fixture, const std::string& stem,
                   const FedAvgShape& shape)
{
  return makeFedAvgFixture(fixture, stem, false, mlpInitialValues(false), mlpTrainingModel(false),
                           mlpPredictionModel(false), shape, {96, 24, 72, 12});
}

/** LoRA MLP program of one case. */
FedAvgFixture
makeLoraMlpFixture(const FixtureDirectory& fixture, const std::string& stem,
                   const FedAvgShape& shape,
                   const std::vector<std::vector<float>>& initialValues = mlpInitialValues(true))
{
  return makeFedAvgFixture(fixture, stem, true, initialValues, mlpTrainingModel(true),
                           mlpPredictionModel(true), shape, {16, 24, 24, 12});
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
makeSealedTrainingEdge(const FedAvgFixture& fixture, const NativeTrainingPlanEdgeV1& sealed,
                       const std::string& reader)
{
  const auto writer = sealed.writers.front();
  NativeTensorEndpointV3 endpoint;
  endpoint.producerNamespace = "/provider-" + writer;
  endpoint.requester = "/requester";
  endpoint.requestId = fixture.requestId;
  endpoint.attempt = ATTEMPT_EPOCH;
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
sealedPlanEdge(const FedAvgFixture& fixture, const std::string& kind, const std::string& writer)
{
  for (const auto& edge : fixture.plan->edges)
    if (edge.operationKind == kind && edge.writers.front() == writer)
      return edge;
  throw std::invalid_argument("training plan has no sealed edge for " + kind + "/" + writer);
}

/** The sealed projected edge one role writes for one kind. */
DependencyEdge
sealedOutputEdge(const FedAvgFixture& fixture, const std::string& role, const std::string& kind)
{
  const auto& sealed = sealedPlanEdge(fixture, kind, role);
  return makeSealedTrainingEdge(fixture, sealed, sealed.readers.front());
}

/** The sealed projected edge one role reads for one kind and writer. */
DependencyEdge
sealedInputEdge(const FedAvgFixture& fixture, const std::string& role, const std::string& kind,
                const std::string& writer)
{
  return makeSealedTrainingEdge(fixture, sealedPlanEdge(fixture, kind, writer), role);
}

/** The sealed object name one reader instantiates for one round and bucket. */
std::string
derivedObjectName(const DependencyEdge& sealed, std::uint64_t round, std::uint64_t bucket)
{
  return deriveTrainingObjectEdge(sealed, round, bucket).plannedDataName;
}

NativeTrainingTransport
makeTransport(const FedAvgFixture& fixture, std::uint64_t roleIndex,
              const std::shared_ptr<DependencyIo>& io)
{
  const auto role = fixture.plan->roles()[static_cast<std::size_t>(roleIndex)];
  NativeTrainingTransport transport;
  transport.io = io;
  transport.sessionId = "fedavg-session-" + fixture.stem;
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
  /** Sealed readers of the publishing edge. */
  std::vector<std::string> readers;
  TensorBundle bundle;
};

/**
 * In-memory DependencyIo that carries the sealed training object names.
 *
 * It honours the sealed name (an object is only reachable under the exact name
 * its writer published), the sealed readers (a reader outside `consumerRoles`
 * is refused) and the reconstruction contract of the protected dependency path
 * (one segment whose bytes are the payload).  A case can hold an object to
 * deliver it later in another order, drop it, fail its first read once, or
 * rewrite the object a specific reader receives.  It records which reader
 * fetched which sealed name, so a case can prove a member never read another
 * member's Delta.
 */
class MemoryDependencyIo final : public DependencyIo
{
public:
  using Rewrite = std::function<TensorBundle(const TensorBundle&)>;

  std::future<TensorBundle>
  prefetchInput(const std::string&, const DependencyEdge& edge) override
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto name = edge.plannedDataName;
    ++m_fetches[name];
    ++m_readerFetches[std::make_pair(name, edge.consumerRole)];
    if (std::find(edge.consumerRoles.begin(), edge.consumerRoles.end(), edge.consumerRole) ==
        edge.consumerRoles.end())
      return failed("training object reader is outside the sealed readers: " + name);
    if (m_failOnce.erase(name) != 0)
      return failed("training object was lost in transit: " + name);
    if (m_drop.count(name) != 0)
      return failed("training object is not available: " + name);
    if (m_objects.count(name) != 0 && m_hold.count(name) == 0)
      return ready(served(name, edge.consumerRole));
    // Every fetch of the same sealed name gets its own promise and therefore its
    // own future; a re-armed or repeated read never observes a future that was
    // already handed out.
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
    ++m_publishes[name];
    m_objects[name] = bundle;
    m_published.push_back(PublishedObject{name, edge.operationKind, edge.producerRole,
                                          edge.microbatch, edge.consumerRoles, bundle});
    if (m_hold.count(name) == 0)
      fulfill(name);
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

  /** Fail the next read of one sealed object name exactly once. */
  void
  failOnce(const std::string& name)
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_failOnce.insert(name);
  }

  /** Rewrite the object one specific reader receives under one sealed name. */
  void
  rewrite(const std::string& name, const std::string& consumer, Rewrite rewrite)
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_rewrites[std::make_pair(name, consumer)] = std::move(rewrite);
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

  unsigned
  fetches(const std::string& name) const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto found = m_fetches.find(name);
    return found == m_fetches.end() ? 0U : found->second;
  }

  /** Reads one specific reader started for one sealed object name. */
  unsigned
  readerFetches(const std::string& name, const std::string& consumer) const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto found = m_readerFetches.find(std::make_pair(name, consumer));
    return found == m_readerFetches.end() ? 0U : found->second;
  }

  /** Names whose outstanding reads were settled, in delivery order. */
  std::vector<std::string>
  deliveries() const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_deliveries;
  }

  /** Every published object of one kind, writer and bucket, in publish order. */
  std::vector<PublishedObject>
  publishedOf(const std::string& kind, const std::string& writer,
              std::uint64_t bucket = 0) const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<PublishedObject> result;
    for (const auto& entry : m_published)
      if (entry.kind == kind && entry.writer == writer && entry.bucket == bucket)
        result.push_back(entry);
    return result;
  }

  /** The single published object of one kind and writer; bucket 0 by default. */
  PublishedObject
  publishedObject(const std::string& kind, const std::string& writer,
                  std::uint64_t bucket = 0) const
  {
    auto found = publishedOf(kind, writer, bucket);
    if (found.size() != 1)
      throw std::runtime_error("expected exactly one published " + kind + " object of " + writer);
    return std::move(found.front());
  }

  bool
  publishedAny(const std::string& kind) const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    return std::any_of(m_published.begin(), m_published.end(),
                       [&kind] (const PublishedObject& entry) { return entry.kind == kind; });
  }

  /** Every published object, in publish order. */
  std::vector<PublishedObject>
  publishedAll() const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_published;
  }

  /** Every published object kind, sorted. */
  std::set<std::string>
  publishedKinds() const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::set<std::string> kinds;
    for (const auto& entry : m_published)
      kinds.insert(entry.kind);
    return kinds;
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
    const auto found = m_rewrites.find(std::make_pair(name, consumer));
    if (found != m_rewrites.end())
      bundle = found->second(bundle);
    // The protected dependency path reconstructs one segment whose bytes are
    // the encoded payload; the sealed edge declares no exact member geometry.
    bundle.expectedSegments = 1;
    bundle.expectedBytes = bundle.payload.size();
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
    m_deliveries.push_back(name);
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
  std::map<std::pair<std::string, std::string>, unsigned> m_readerFetches;
  std::map<std::pair<std::string, std::string>, Rewrite> m_rewrites;
  std::set<std::string> m_hold;
  std::set<std::string> m_drop;
  std::set<std::string> m_failOnce;
  std::vector<std::string> m_deliveries;
  std::vector<PublishedObject> m_published;
};

// ---------------------------------------------------------------------------
// Wire-level object access and rewriting
// ---------------------------------------------------------------------------

/** Tensor names of one published object, sorted. */
std::set<std::string>
objectTensorNames(const TensorBundle& bundle)
{
  std::set<std::string> names;
  for (const auto& tensor : decodeTensorBundleViews(bundle))
    names.insert(tensor.name);
  return names;
}

/** Canonical control payload of one published object. */
NativeJson
objectControl(const TensorBundle& bundle)
{
  const auto controlName = trainingObjectControlTensorName(bundle.name);
  for (const auto& tensor : decodeTensorBundleViews(bundle)) {
    if (tensor.name != controlName)
      continue;
    const std::string wire(reinterpret_cast<const char*>(tensor.payload.data()),
                           tensor.payload.size());
    return nativeParseJson(wire);
  }
  throw std::runtime_error("training object carries no control tensor");
}

/** Float32 values of one published object; empty when it carries none. */
std::vector<float>
objectValues(const TensorBundle& bundle)
{
  const auto valueName = trainingObjectValueTensorName(bundle.name);
  for (const auto& tensor : decodeTensorBundleViews(bundle)) {
    if (tensor.name != valueName)
      continue;
    std::vector<float> values(tensor.payload.size() / sizeof(float));
    if (!values.empty())
      std::memcpy(values.data(), tensor.payload.data(), values.size() * sizeof(float));
    return values;
  }
  return {};
}

/** Rebuild one object from a rewritten control payload and value slice. */
TensorBundle
rebuildObject(const TensorBundle& bundle, const NativeJson& control,
              const std::vector<float>& values)
{
  const auto controlWire = nativeCanonicalJson(control);
  std::vector<NamedTensor> tensors;
  NamedTensor controlTensor;
  controlTensor.name = trainingObjectControlTensorName(bundle.name);
  controlTensor.elementType = TensorElementType::UInt8;
  controlTensor.shape = {static_cast<std::int64_t>(controlWire.size())};
  controlTensor.payload.assign(controlWire.begin(), controlWire.end());
  tensors.push_back(std::move(controlTensor));
  if (!values.empty()) {
    NamedTensor valueTensor;
    valueTensor.name = trainingObjectValueTensorName(bundle.name);
    valueTensor.elementType = TensorElementType::Float32;
    valueTensor.shape = {static_cast<std::int64_t>(values.size())};
    valueTensor.payload.resize(values.size() * sizeof(float));
    std::memcpy(valueTensor.payload.data(), values.data(), valueTensor.payload.size());
    tensors.push_back(std::move(valueTensor));
  }
  TensorBundle result;
  result.name = bundle.name;
  result.payload = encodeTensorBundle(tensors);
  result.expectedSegments = 1;
  result.expectedBytes = result.payload.size();
  return result;
}

/** Rewrite only the control payload of one object. */
TensorBundle
rewriteControl(const TensorBundle& bundle, const std::function<void(NativeJson&)>& mutate)
{
  auto control = objectControl(bundle);
  mutate(control);
  return rebuildObject(bundle, control, objectValues(bundle));
}

/** Rewrite only the value slice of one object. */
TensorBundle
rewriteValues(const TensorBundle& bundle, const std::function<void(std::vector<float>&)>& mutate)
{
  auto values = objectValues(bundle);
  mutate(values);
  return rebuildObject(bundle, objectControl(bundle), values);
}

// ---------------------------------------------------------------------------
// Sessions and the round-robin driver
// ---------------------------------------------------------------------------

/** Every admitted role of one case, its progress log and the shared transport. */
struct FedAvgSessions
{
  using ProgressLogs = std::vector<std::vector<NativeTrainingProgressReport>>;

  std::shared_ptr<MemoryDependencyIo> io = std::make_shared<MemoryDependencyIo>();
  std::vector<std::shared_ptr<NativeTrainingSession>> sessions;
  // Shared and never copied: the progress sink of a session owns a reference to
  // this log, so the log must not move with the owner.
  std::shared_ptr<ProgressLogs> reports = std::make_shared<ProgressLogs>();

  FedAvgSessions() = default;
  FedAvgSessions(const FedAvgSessions&) = delete;
  FedAvgSessions& operator=(const FedAvgSessions&) = delete;
  FedAvgSessions(FedAvgSessions&&) = delete;
  FedAvgSessions& operator=(FedAvgSessions&&) = delete;

  ~FedAvgSessions()
  {
    // No reader may stay parked on an unsettled read when a session is destroyed.
    io->settleAll();
  }
};

std::shared_ptr<NativeTrainingSession>
makeSession(const FedAvgFixture& fixture, std::uint64_t roleIndex, FedAvgSessions& owner,
            std::shared_ptr<TrainingDecisionLog> decisions = {})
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
  admission.attemptEpoch = ATTEMPT_EPOCH;
  admission.checkpointing.decisions = std::move(decisions);
  admission.adapterId = "onnxruntime-cpu";
  admission.trainingRunner = fixture.trainingRunner;
  admission.shards = fixture.shards.at(index);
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
makeSessions(const FedAvgFixture& fixture, FedAvgSessions& owner)
{
  owner.reports->resize(static_cast<std::size_t>(fixture.shape.members));
  for (std::uint64_t role = 0; role < fixture.shape.members; ++role)
    owner.sessions.push_back(makeSession(fixture, role, owner));
}

/** Outcome of one round-robin drive of every sealed role. */
struct FedAvgDrive
{
  bool completed = false;
  bool failed = false;
  std::string failure;
  std::string failedRole;
  unsigned advances = 0;
  /** Distinct committed versions observed per role, in commit order. */
  std::map<std::string, std::vector<std::uint64_t>> versions;
  /** Coordinator global loss sampled when each Candidate was published. */
  std::vector<double> globalLosses;
};

/** Advance every role until all of them are terminal or one of them fails. */
FedAvgDrive
driveSessions(FedAvgSessions& owner, unsigned bound = 4096)
{
  FedAvgDrive drive;
  auto& sessions = owner.sessions;
  std::size_t seenCandidates = 0;
  std::vector<bool> done(sessions.size(), false);
  for (unsigned round = 0; round < bound; ++round) {
    bool pending = false;
    for (std::size_t index = 0; index < sessions.size(); ++index) {
      if (done[index]) continue;
      try {
        const auto result = sessions[index]->advance();
        ++drive.advances;
        auto& seen = drive.versions[sessions[index]->role()];
        const auto version = sessions[index]->committedVersion();
        if (version > 0 && (seen.empty() || seen.back() != version))
          seen.push_back(version);
        // Only the coordinator publishes a Candidate, and only the coordinator
        // holds a global loss; sample it as soon as the round's Candidate is
        // out, before the round is cleared.
        const auto candidates = owner.io->publishedOf("CANDIDATE", sessions[index]->role(), 0);
        if (candidates.size() > seenCandidates) {
          seenCandidates = candidates.size();
          drive.globalLosses.push_back(sessions[index]->globalRoundLoss());
        }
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
    if (!pending) {
      drive.completed = true;
      return drive;
    }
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
maxViolation(const std::vector<double>& actual, const std::vector<double>& reference,
             double atol, double rtol)
{
  if (actual.size() != reference.size())
    return std::numeric_limits<double>::infinity();
  double worst = 0.0;
  for (std::size_t index = 0; index < actual.size(); ++index) {
    const double allowed = atol + rtol * std::abs(reference[index]);
    const double error = std::abs(actual[index] - reference[index]);
    if (error > allowed)
      worst = std::max(worst, error / allowed);
  }
  return worst;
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

double
maxDifference(const std::vector<double>& left, const std::vector<double>& right)
{
  if (left.size() != right.size())
    return std::numeric_limits<double>::infinity();
  double worst = 0.0;
  for (std::size_t index = 0; index < left.size(); ++index)
    worst = std::max(worst, std::abs(left[index] - right[index]));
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

bool
contains(const std::string& text, const std::string& part)
{
  return text.find(part) != std::string::npos;
}

/** Predictions of one committed parameter vector through the real graph. */
std::vector<float>
productPredictions(const FedAvgFixture& fixture, const std::vector<float>& parameters,
                   const std::vector<float>& features, std::size_t rows)
{
  TrainingLocalExecutor executor(fixture.program, fixture.trainingRunner,
                                 fixture.plan->spec.optimizer, fixture.predictionRunner);
  TrainingLocalState state;
  state.parameters = parameters;
  return executor.predict(state, features, rows);
}

/** Feature rows of the first `rows` samples of one member, as the graph reads them. */
std::vector<float>
probeFeatureRows(const FedAvgFixture& fixture, std::size_t rows)
{
  std::vector<float> features;
  for (std::size_t row = 0; row < rows; ++row)
    for (const auto value : fixture.roleSamples.front().at(row).features)
      features.push_back(value);
  return features;
}

// ---------------------------------------------------------------------------
// Independent FP64 per-end simulation
// ---------------------------------------------------------------------------

/** Rows of one local batch as the FP64 oracle consumes them. */
struct OracleRows
{
  std::vector<double> features;
  std::vector<double> labels;
  std::vector<double> mask;
  std::size_t rows = 0;
};

OracleRows
oracleRows(const std::vector<TrainingSample>& samples, std::size_t begin, std::size_t count)
{
  OracleRows rows;
  rows.rows = count;
  for (std::size_t index = 0; index < count; ++index) {
    const auto& sample = samples.at(begin + index);
    for (const auto value : sample.features)
      rows.features.push_back(static_cast<double>(value));
    for (const auto value : sample.labels)
      rows.labels.push_back(static_cast<double>(value));
    rows.mask.push_back(1.0);
  }
  return rows;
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

MlpReference
loraMlpReference(const std::vector<double>& theta)
{
  return mlpLoraReference(std::vector<double>(theta.begin(), theta.begin() + 4),
                          std::vector<double>(theta.begin() + 4, theta.begin() + 10),
                          std::vector<double>(theta.begin() + 10, theta.begin() + 16),
                          std::vector<double>(theta.begin() + 16, theta.begin() + 19));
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

MlpReference
referenceFor(bool lora, const std::vector<double>& theta)
{
  return lora ? loraMlpReference(theta) : fullMlpReference(theta);
}

/** Summed parameter gradient of one local batch at `theta`. */
std::vector<double>
parameterGradient(bool lora, const std::vector<double>& theta, const OracleRows& rows)
{
  const auto effective = mlpGradient(referenceFor(lora, theta), rows.features, rows.labels,
                                     rows.mask, rows.rows);
  const auto gradient = lora
    ? mlpLoraGradient(effective, std::vector<double>(theta.begin(), theta.begin() + 4),
                      std::vector<double>(theta.begin() + 4, theta.begin() + 10),
                      std::vector<double>(theta.begin() + 10, theta.begin() + 16),
                      std::vector<double>(theta.begin() + 16, theta.begin() + 19))
    : effective;
  return flattenMlpGradient(gradient);
}

/** Loss sum of one local batch at `theta`, before any update. */
double
batchLossSum(bool lora, const std::vector<double>& theta, const OracleRows& rows)
{
  return mlpForward(referenceFor(lora, theta), rows.features, rows.labels, rows.mask,
                    rows.rows).lossSum;
}

/** One member's local epoch over its own shard. */
struct LocalEpoch
{
  std::vector<double> theta;
  double lossSum = 0.0;
  std::uint64_t samples = 0;
  std::size_t batches = 0;
};

/**
 * One end's local epoch: traverse the shard once in batches of at most
 * `batchRows` rows (the tail batch is never dropped), divide each batch's summed
 * gradient by that batch's valid sample count and apply the update immediately.
 */
LocalEpoch
localEpoch(bool lora, const std::vector<double>& theta, const std::vector<TrainingSample>& shard,
           std::size_t batchRows, double learningRate, AdamWReferenceState* adam = nullptr)
{
  LocalEpoch result;
  result.theta = theta;
  std::size_t offset = 0;
  while (offset < shard.size()) {
    const auto rows = std::min(batchRows, shard.size() - offset);
    const auto batch = oracleRows(shard, offset, rows);
    result.lossSum += batchLossSum(lora, result.theta, batch);
    auto gradient = parameterGradient(lora, result.theta, batch);
    for (auto& value : gradient)
      value /= static_cast<double>(rows);
    if (adam) {
      result.theta = adamwUpdate(result.theta, gradient, learningRate, 0.9, 0.999, 1e-4, 0, *adam);
    }
    else {
      for (std::size_t index = 0; index < result.theta.size(); ++index)
        result.theta[index] = sgdUpdate(result.theta[index], gradient[index], learningRate);
    }
    result.samples += rows;
    ++result.batches;
    offset += rows;
  }
  return result;
}

/** Independent per-end federated simulation. */
struct FedAvgOracle
{
  /** versions[r] is the committed parameter vector after r rounds. */
  std::vector<std::vector<double>> versions;
  /** localLossSums[round][role] and localSamples[round][role]. */
  std::vector<std::vector<double>> localLossSums;
  std::vector<std::vector<std::uint64_t>> localSamples;
  std::vector<std::vector<std::size_t>> localBatches;
  /** localThetas[round][role] is that end's parameters after its local epoch. */
  std::vector<std::vector<std::vector<double>>> localThetas;
};

FedAvgOracle
fedAvgOracle(bool lora, const std::vector<double>& initial,
             const std::vector<std::vector<TrainingSample>>& shards, std::size_t batchRows,
             std::uint64_t rounds, double learningRate,
             std::vector<AdamWReferenceState>* moments = nullptr)
{
  FedAvgOracle oracle;
  oracle.versions.push_back(initial);
  auto theta = initial;
  for (std::uint64_t round = 0; round < rounds; ++round) {
    std::vector<double> weighted(theta.size(), 0.0);
    std::uint64_t total = 0;
    std::vector<double> lossSums;
    std::vector<std::uint64_t> samples;
    std::vector<std::size_t> batches;
    std::vector<std::vector<double>> thetas;
    for (std::size_t role = 0; role < shards.size(); ++role) {
      auto* adam = moments ? &moments->at(role) : nullptr;
      const auto epoch = localEpoch(lora, theta, shards[role], batchRows, learningRate, adam);
      for (std::size_t index = 0; index < theta.size(); ++index)
        weighted[index] += static_cast<double>(epoch.samples) * (epoch.theta[index] - theta[index]);
      total += epoch.samples;
      lossSums.push_back(epoch.lossSum);
      samples.push_back(epoch.samples);
      batches.push_back(epoch.batches);
      thetas.push_back(epoch.theta);
    }
    if (total == 0)
      throw std::invalid_argument("federated reference round has no samples");
    for (std::size_t index = 0; index < theta.size(); ++index)
      theta[index] += weighted[index] / static_cast<double>(total);
    oracle.versions.push_back(theta);
    oracle.localLossSums.push_back(std::move(lossSums));
    oracle.localSamples.push_back(std::move(samples));
    oracle.localBatches.push_back(std::move(batches));
    oracle.localThetas.push_back(std::move(thetas));
  }
  return oracle;
}

/**
 * The wrong merge: every member weighted equally instead of by its sample
 * count.  A product that divides by the member count lands here.
 */
std::vector<double>
meanOfDeltasReference(const FedAvgOracle& oracle, const std::vector<double>& initial)
{
  auto theta = initial;
  for (std::size_t round = 0; round + 1 < oracle.versions.size(); ++round) {
    const auto& parent = oracle.versions[round];
    std::vector<double> sum(theta.size(), 0.0);
    for (const auto& local : oracle.localThetas[round])
      for (std::size_t index = 0; index < theta.size(); ++index)
        sum[index] += local[index] - parent[index];
    const double members = static_cast<double>(oracle.localThetas[round].size());
    for (std::size_t index = 0; index < theta.size(); ++index)
      theta[index] = parent[index] + sum[index] / members;
  }
  return theta;
}

/**
 * The wrong LoRA merge: average each end's B*A product instead of averaging the
 * A and B factors separately.  The result is an effective-weight reference that
 * no factor average can reproduce.
 */
MlpReference
loraProductAverageReference(const std::vector<double>& parent,
                            const std::vector<std::vector<double>>& localThetas,
                            const std::vector<std::uint64_t>& samples)
{
  MlpReference reference = loraMlpReference(parent);
  double total = 0.0;
  for (const auto count : samples)
    total += static_cast<double>(count);
  for (std::size_t member = 0; member < localThetas.size(); ++member) {
    const auto& local = localThetas[member];
    const double weight = static_cast<double>(samples[member]) / total;
    for (std::size_t j = 0; j < 6; ++j)
      for (std::size_t k = 0; k < 4; ++k)
        reference.w1[k * 6 + j] += weight * 2.0 * local[4 + j] * local[k];
    for (std::size_t j = 0; j < 3; ++j)
      for (std::size_t a = 0; a < 6; ++a)
        reference.w2[a * 3 + j] += weight * 2.0 * local[16 + j] * local[10 + a];
  }
  // The frozen base is already inside loraMlpReference(parent); only the
  // product-average term is added here, so remove the parent's own factor term.
  const MlpReference parentReference = loraMlpReference(parent);
  for (std::size_t index = 0; index < reference.w1.size(); ++index)
    reference.w1[index] -= parentReference.w1[index] - toDouble(mlpFrozenW1())[index];
  for (std::size_t index = 0; index < reference.w2.size(); ++index)
    reference.w2[index] -= parentReference.w2[index] - toDouble(mlpFrozenW2())[index];
  return reference;
}

/**
 * The wrong LoRA merge expressed as trainable parameters: the product-average
 * delta is projected back onto the parent's A factors, so an implementation
 * that averaged each end's B*A and re-factorized lands here instead of on the
 * separate factor average.
 */
std::vector<double>
loraProductAverageParameters(const std::vector<double>& parent,
                             const std::vector<std::vector<double>>& localThetas,
                             const std::vector<std::uint64_t>& samples)
{
  const auto product = loraProductAverageReference(parent, localThetas, samples);
  const auto frozenW1 = toDouble(mlpFrozenW1());
  const auto frozenW2 = toDouble(mlpFrozenW2());
  std::vector<double> wrong = parent;
  double normA1 = 0.0;
  for (std::size_t k = 0; k < 4; ++k)
    normA1 += parent[k] * parent[k];
  double normA2 = 0.0;
  for (std::size_t a = 0; a < 6; ++a)
    normA2 += parent[10 + a] * parent[10 + a];
  for (std::size_t j = 0; j < 6; ++j) {
    double projection = 0.0;
    for (std::size_t k = 0; k < 4; ++k)
      projection += (product.w1[k * 6 + j] - frozenW1[k * 6 + j]) / 2.0 * parent[k];
    wrong[4 + j] = projection / normA1;
  }
  for (std::size_t j = 0; j < 3; ++j) {
    double projection = 0.0;
    for (std::size_t a = 0; a < 6; ++a)
      projection += (product.w2[a * 3 + j] - frozenW2[a * 3 + j]) / 2.0 * parent[10 + a];
    wrong[16 + j] = projection / normA2;
  }
  return wrong;
}

// ---------------------------------------------------------------------------
// Configurations shared by several cases
// ---------------------------------------------------------------------------

/**
 * LoRA initial values with non-zero B factors, in layout order A1, B1, A2, B2.
 * With B = 0 the product average and the factor average differ only at second
 * order in the deltas; a non-zero B makes the two merges separate clearly.
 */
std::vector<std::vector<float>>
loraDiscriminatingInitialValues()
{
  return {
    {0.6f, -0.5f, 0.4f, 0.7f},
    {0.5f, -0.4f, 0.6f, 0.3f, -0.7f, 0.45f},
    {0.55f, -0.45f, 0.35f, 0.65f, -0.3f, 0.4f},
    {0.6f, -0.5f, 0.4f}};
}

/** Two-member configuration used by the delivery and failure cases. */
FedAvgShape
twoMemberShape()
{
  FedAvgShape shape;
  shape.members = 2;
  shape.rounds = 1;
  shape.batchRows = 2;
  shape.learningRate = 0.05;
  shape.shardSizes = {3, 5};
  return shape;
}

FedAvgShape
twoSiteShape()
{
  FedAvgShape shape;
  shape.hierarchical = true;
  shape.members = 4;
  shape.rounds = 2;
  shape.shardSizes = {7, 4, 9, 2};
  // The sites contribute 4:6 and then 7:5, with different local tail batches.
  shape.roundCounts = {{2, 2, 5, 1}, {5, 2, 4, 1}};
  shape.alternateLabelSign = true;
  return shape;
}

FedAvgShape
localAdamWShape()
{
  FedAvgShape shape;
  shape.optimizer = TrainingOptimizerKind::LocalAdamW;
  shape.learningRate = 0.003;
  shape.members = 4;
  shape.rounds = 2;
  shape.shardSizes = {32, 12, 16, 22};
  shape.roundCounts = {{16, 3, 11, 7}, {16, 9, 5, 15}};
  shape.alternateLabelSign = true;
  return shape;
}

FedAvgShape
lookaheadShape()
{
  FedAvgShape shape;
  shape.members = 4;
  shape.rounds = 3;
  shape.shardSizes = {7, 7, 6, 5};
  shape.roundCounts = {{2, 1, 3, 1}, {3, 4, 2, 1}, {2, 2, 1, 3}};
  shape.lookaheadRoles = {1, 3};
  shape.learningRate = 0.15;
  shape.alternateLabelSign = true;
  return shape;
}

std::vector<double>
oracleProbeFeatures(const FedAvgFixture& fixture, std::size_t rows)
{
  std::vector<double> features;
  for (std::size_t row = 0; row < rows; ++row)
    for (const auto value : fixture.roleSamples.front().at(row).features)
      features.push_back(static_cast<double>(value));
  return features;
}

} // namespace

BOOST_AUTO_TEST_SUITE(DiTrainingFedAvg)

BOOST_AUTO_TEST_CASE(LocalAdamWResetsEveryRoundAndWeightsLoraDeltasByCurrentRows)
{
  FixtureDirectory directory;
  const auto shape = localAdamWShape();
  const auto fixture = makeLoraMlpFixture(directory, "local-adamw", shape);
  const auto roles = fixture.plan->roles();
  FedAvgSessions owner;
  makeSessions(fixture, owner);
  const auto drive = driveSessions(owner);
  BOOST_REQUIRE_MESSAGE(drive.completed, drive.failure);
  BOOST_CHECK(owner.io->publishedKinds() == FEDAVG_OBJECT_KINDS);
  BOOST_REQUIRE_EQUAL(drive.globalLosses.size(), shape.rounds);

  auto parent = flattenInitial(mlpInitialValues(true));
  std::vector<AdamWReferenceState> previous;
  std::vector<std::size_t> batches(roles.size());
  for (std::size_t r = 0; r < shape.rounds; ++r) {
    const auto& counts = shape.roundCounts[r];
    std::vector<std::vector<TrainingSample>> slices;
    for (std::size_t i = 0; i < roles.size(); ++i) {
      const auto begin = fixture.roleSamples[i].begin() + (r ? shape.roundCounts[0][i] : 0);
      slices.emplace_back(begin, begin + counts[i]);
    }
    // Only the parameters cross the round boundary. Keep the old moments
    // separately to prove that continuing each member's Adam trajectory fails.
    std::vector<AdamWReferenceState> fresh(roles.size());
    const auto oracle = fedAvgOracle(true, parent, slices, shape.batchRows, 1,
                                     shape.learningRate, &fresh);
    const auto& expected = oracle.versions.back();
    const auto sgd = fedAvgOracle(true, parent, slices, shape.batchRows, 1, shape.learningRate);
    BOOST_CHECK_GT(maxViolation(expected, sgd.versions.back(), 5e-5, 5e-4), 1.0);
    BOOST_CHECK_GT(maxViolation(expected, meanOfDeltasReference(oracle, parent), 5e-5, 5e-4), 1.0);
    if (r > 0) {
      const auto continued = fedAvgOracle(true, parent, slices, shape.batchRows, 1,
                                          shape.learningRate, &previous);
      BOOST_CHECK_GT(maxViolation(expected, continued.versions.back(), 5e-5, 5e-4), 1.0);
    }
    previous = std::move(fresh);

    std::vector<float> staged;
    NativeJson digests;
    for (std::size_t b = 0; b < fixture.bucketBytes.size(); ++b) {
      const auto candidates = owner.io->publishedOf("CANDIDATE", roles[0], b);
      BOOST_REQUIRE_EQUAL(candidates.size(), shape.rounds);
      const auto control = objectControl(candidates[r].bundle);
      BOOST_CHECK(control.at("contribution_samples").get<std::vector<std::uint64_t>>() == counts);
      if (b == 0)
        digests = control.at("contribution_digests");
      else
        BOOST_CHECK(control.at("contribution_digests") == digests);
      const auto values = objectValues(candidates[r].bundle);
      staged.insert(staged.end(), values.begin(), values.end());
    }
    BOOST_CHECK_SMALL(maxViolation(staged, expected, 5e-5, 5e-4), 1e-9);
    double loss = 0;
    std::uint64_t rows = 0;
    for (std::size_t i = 0; i < roles.size(); ++i) {
      rows += counts[i];
      loss += oracle.localLossSums[0][i];
      batches[i] += oracle.localBatches[0][i];
      if (i == 0) continue;
      const auto ready = objectControl(owner.io->publishedOf("READY", roles[i]).at(r).bundle);
      BOOST_CHECK(!ready.contains("optimizer_digest"));
      BOOST_CHECK(ready.at("contribution_digest") == digests.at(i));
      BOOST_CHECK_EQUAL(ready.at("valid_samples").get<std::uint64_t>(), counts[i]);
      BOOST_CHECK_CLOSE(ready.at("loss_sum").get<double>(), oracle.localLossSums[0][i], 1e-2);
      std::vector<float> delivered;
      for (std::size_t b = 0; b < fixture.bucketBytes.size(); ++b) {
        const auto deltas = owner.io->publishedOf("DELTA", roles[i], b);
        BOOST_REQUIRE_EQUAL(deltas.size(), shape.rounds);
        const auto control = objectControl(deltas[r].bundle);
        BOOST_CHECK(control.at("contribution_digest") == ready.at("contribution_digest"));
        const auto values = objectValues(deltas[r].bundle);
        delivered.insert(delivered.end(), values.begin(), values.end());
      }
      auto delta = oracle.localThetas[0][i];
      for (std::size_t j = 0; j < delta.size(); ++j)
        delta[j] -= parent[j];
      BOOST_CHECK_SMALL(maxViolation(delivered, delta, 5e-5, 5e-4), 1e-9);
    }
    BOOST_CHECK_CLOSE(drive.globalLosses[r], loss / rows, 1e-2);
    parent = expected;
  }
  for (std::size_t i = 0; i < roles.size(); ++i) {
    const auto& session = *owner.sessions[i];
    BOOST_CHECK_EQUAL(session.committedVersion(), shape.rounds);
    BOOST_CHECK(!resultJson(session).contains("optimizer_digest"));
    BOOST_CHECK_SMALL(maxViolation(resultParameters(session), parent, 5e-5, 5e-4), 1e-9);
    const auto details = nativeParseJson(owner.reports->at(i).back().details);
    BOOST_CHECK_EQUAL(details.at("local_batch").get<std::uint64_t>(), batches[i]);
    BOOST_CHECK_EQUAL(details.at("local_valid_samples").get<std::uint64_t>(), shape.shardSizes[i]);
  }
}

BOOST_AUTO_TEST_CASE(LocalAdamWRejectsMissingDeltaAndDiscardsCancelledLocalUpdates)
{
  FixtureDirectory directory;
  const auto fixture = makeLoraMlpFixture(directory, "local-adamw-abort", localAdamWShape());
  const auto roles = fixture.plan->roles();
  for (const bool cancel : {false, true}) {
    FedAvgSessions owner;
    makeSessions(fixture, owner);
    if (cancel) {
      // Role 1 completes two batches in round one. Interrupt the next round
      // immediately after its first private update, before its DELTA exists.
      const auto stats = std::make_shared<NativeWorkStatistics>();
      owner.sessions[1]->setWorkStatistics(stats);
      owner.sessions[1]->setExecutionGuard([stats] {
        const auto work = stats->snapshot();
        const auto update = work.phases.find("training-update");
        if (update != work.phases.end() && update->second.calls == 3)
          throw std::runtime_error("cancelled local AdamW update");
      });
    }
    else {
      const auto edge = sealedInputEdge(fixture, roles[0], "DELTA", roles[3]);
      owner.io->drop(derivedObjectName(edge, 1, 0));
    }
    const auto drive = driveSessions(owner);
    BOOST_REQUIRE(drive.failed);
    BOOST_CHECK_EQUAL(drive.failedRole, roles[cancel ? 1 : 0]);
    const auto reason = cancel ? "cancelled local AdamW update" : "not available";
    BOOST_CHECK_MESSAGE(contains(drive.failure, reason), drive.failure);
    if (cancel)
      BOOST_CHECK_EQUAL(owner.io->publishedOf("DELTA", roles[1]).size(), 1U);
    for (const auto& kind : {"CANDIDATE", "DECISION", "ADVANCE"})
      BOOST_CHECK_EQUAL(owner.io->publishedOf(kind, roles[0]).size(), 1U);
    for (const auto& session : owner.sessions) {
      BOOST_CHECK_EQUAL(session->committedVersion(), 1U);
      BOOST_CHECK_THROW(session->terminalResult(), std::logic_error);
    }
  }
}

BOOST_AUTO_TEST_CASE(LookaheadComputesOneSliceEarlyButRequiresStartBeforePublication)
{
  FixtureDirectory directory;
  const auto shape = lookaheadShape();
  const auto fixture = makeFullMlpFixture(directory, "lookahead", shape);
  const auto roles = fixture.plan->roles();
  TrainingDecisionLog::Options options;
  options.directory = directory.root() / "member-decisions";
  options.retention = {1000, 500};
  options.maxRecords = 4;
  options.nowMs = [] { return 10000ULL; };
  FedAvgSessions owner;
  owner.reports->resize(roles.size());
  std::vector<std::shared_ptr<NativeWorkStatistics>> work;
  for (std::size_t i = 0; i < roles.size(); ++i) {
    auto log = i == 1 ? std::make_shared<TrainingDecisionLog>(options) : nullptr;
    owner.sessions.push_back(makeSession(fixture, i, owner, std::move(log)));
    work.push_back(std::make_shared<NativeWorkStatistics>());
    owner.sessions.back()->setWorkStatistics(work.back());
  }

  // No member can acknowledge the first candidate. Only roles 1 and 3 have
  // already computed a second local slice, both from authenticated version 0.
  const auto first = derivedObjectName(sealedOutputEdge(fixture, roles[0], "CANDIDATE"), 0, 0);
  const auto next = derivedObjectName(sealedOutputEdge(fixture, roles[0], "START"), 1, 0);
  owner.io->hold(first);
  owner.io->hold(next);
  const auto blocked = driveSessions(owner, 16);
  BOOST_REQUIRE_MESSAGE(!blocked.failed && !blocked.completed, blocked.failure);
  BOOST_REQUIRE_EQUAL(owner.io->publishes(first), 1U);
  BOOST_CHECK(!owner.io->publishedAny("READY"));
  for (std::size_t i = 0; i < roles.size(); ++i) {
    const bool early = i == 1 || i == 3;
    BOOST_CHECK_EQUAL(fixture.shards[i]->loadedIds().size(), early ? 2U : 1U);
    BOOST_CHECK_EQUAL(work[i]->snapshot().phases.at("training-initial-local").calls, 1U);
    if (early)
      BOOST_CHECK_EQUAL(work[i]->snapshot().phases.at("training-first-lookahead").calls, 1U);
  }
  owner.io->release(first);
  const auto waiting = driveSessions(owner, 16);
  BOOST_REQUIRE_MESSAGE(!waiting.failed && !waiting.completed, waiting.failure);
  BOOST_REQUIRE_EQUAL(owner.io->publishes(next), 1U);
  for (std::size_t i = 1; i < roles.size(); ++i) {
    BOOST_CHECK_EQUAL(owner.sessions[i]->committedVersion(), 1U);
    BOOST_CHECK_EQUAL(owner.io->readerFetches(next, roles[i]), 1U);
    for (std::size_t b = 0; b < fixture.bucketBytes.size(); ++b)
      BOOST_CHECK_EQUAL(owner.io->publishedOf("DELTA", roles[i], b).size(), 1U);
  }
  owner.io->release(next);
  const auto drive = driveSessions(owner);
  BOOST_REQUIRE_MESSAGE(drive.completed, drive.failure);

  // The local delta is relative to its actual base. Add the weighted deltas
  // to the current parent, never to the older model or the local endpoint.
  std::vector<std::vector<double>> versions{flattenInitial(mlpInitialValues(false))};
  auto synchronous = versions.front();
  std::vector<std::size_t> cursors(roles.size());
  for (std::size_t r = 0; r < shape.rounds; ++r) {
    std::vector<std::vector<TrainingSample>> slices;
    std::vector<double> sum(versions.back().size());
    std::uint64_t total = 0;
    for (std::size_t i = 0; i < roles.size(); ++i) {
      const auto n = shape.roundCounts[r][i];
      const auto begin = fixture.roleSamples[i].begin() + cursors[i];
      slices.emplace_back(begin, begin + n);
      cursors[i] += n;
      const auto base = r > 0 && (i == 1 || i == 3) ? r - 1 : r;
      const auto epoch = localEpoch(false, versions[base], slices.back(), shape.batchRows,
                                    shape.learningRate);
      std::vector<double> delta(sum.size());
      for (std::size_t j = 0; j < sum.size(); ++j) {
        delta[j] = epoch.theta[j] - versions[base][j];
        sum[j] += n * delta[j];
      }
      total += n;
      if (i == 0) continue;
      std::vector<float> delivered;
      const auto ready = objectControl(owner.io->publishedOf("READY", roles[i]).at(r).bundle);
      BOOST_CHECK_EQUAL(ready.at("delta_base_version").get<std::uint64_t>(), base);
      BOOST_CHECK_EQUAL(ready.at("valid_samples").get<std::uint64_t>(), n);
      BOOST_CHECK_CLOSE(ready.at("loss_sum").get<double>(), epoch.lossSum, 1e-2);
      for (std::size_t b = 0; b < fixture.bucketBytes.size(); ++b) {
        const auto objects = owner.io->publishedOf("DELTA", roles[i], b);
        BOOST_REQUIRE_EQUAL(objects.size(), shape.rounds);
        const auto control = objectControl(objects[r].bundle);
        BOOST_CHECK_EQUAL(control.at("parent_version").get<std::uint64_t>(), r);
        BOOST_CHECK_EQUAL(control.at("delta_base_version").get<std::uint64_t>(), base);
        BOOST_CHECK(control.at("contribution_digest") == ready.at("contribution_digest"));
        const auto values = objectValues(objects[r].bundle);
        delivered.insert(delivered.end(), values.begin(), values.end());
      }
      BOOST_CHECK_SMALL(maxViolation(delivered, delta, 5e-5, 5e-4), 1e-9);
    }
    synchronous = fedAvgOracle(false, synchronous, slices, shape.batchRows, 1,
                               shape.learningRate).versions.back();
    auto candidate = versions.back();
    for (std::size_t j = 0; j < sum.size(); ++j)
      candidate[j] += sum[j] / total;
    std::vector<float> staged;
    for (std::size_t b = 0; b < fixture.bucketBytes.size(); ++b) {
      const auto objects = owner.io->publishedOf("CANDIDATE", roles[0], b);
      BOOST_REQUIRE_EQUAL(objects.size(), shape.rounds);
      const auto values = objectValues(objects[r].bundle);
      staged.insert(staged.end(), values.begin(), values.end());
    }
    BOOST_CHECK_SMALL(maxViolation(staged, candidate, 5e-5, 5e-4), 1e-9);
    versions.push_back(std::move(candidate));
  }
  BOOST_CHECK_GT(maxViolation(versions.back(), synchronous, 5e-5, 5e-4), 1.0);
  for (std::size_t i = 0; i < roles.size(); ++i) {
    BOOST_CHECK_EQUAL(fixture.shards[i]->loadedIds().size(), shape.rounds);
    BOOST_CHECK_EQUAL(owner.sessions[i]->committedVersion(), shape.rounds);
    BOOST_CHECK_SMALL(maxViolation(resultParameters(*owner.sessions[i]), versions.back(),
                                   5e-5, 5e-4), 1e-9);
    auto stats = work[i]->snapshot();
    BOOST_CHECK_EQUAL(stats.counts["training-lookahead-calls"], (i == 1 || i == 3) ? 2U : 0U);
    const auto details = nativeParseJson(owner.reports->at(i).back().details);
    BOOST_CHECK_EQUAL(details.at("local_valid_samples").get<std::uint64_t>(), shape.shardSizes[i]);
  }

  // A fresh member session must not restart from theta_0 after a durable commit.
  FedAvgSessions reopened;
  reopened.reports->resize(roles.size());
  auto restarted = makeSession(fixture, 1, reopened,
                               std::make_shared<TrainingDecisionLog>(options));
  BOOST_CHECK_EXCEPTION(restarted->advance(), std::runtime_error, [] (const auto& error) {
    return contains(error.what(), "already holds committed decisions");
  });
  BOOST_CHECK(!restarted->started());
  BOOST_CHECK(reopened.io->publishedAll().empty());
  BOOST_CHECK_EQUAL(fixture.shards[1]->loadedIds().size(), shape.rounds);
}

BOOST_AUTO_TEST_CASE(LookaheadRejectsMisstatedBasesReplaysAndMissingDeltas)
{
  FixtureDirectory directory;
  auto shape = lookaheadShape();
  const auto fixture = makeFullMlpFixture(directory, "lookahead-faults", shape);
  const auto roles = fixture.plan->roles();
  const auto reject = [&] (const FedAvgFixture& run, const std::string& kind, std::size_t member,
                            std::uint64_t parent, const std::string& reason,
                            const MemoryDependencyIo::Rewrite& edit) {
    FedAvgSessions owner;
    makeSessions(run, owner);
    const auto edge = sealedInputEdge(run, roles[0], kind, roles[member]);
    const auto name = derivedObjectName(edge, parent, 0);
    if (edit)
      owner.io->rewrite(name, roles[0], edit);
    else
      owner.io->drop(name);
    const auto drive = driveSessions(owner);
    BOOST_REQUIRE_MESSAGE(drive.failed, kind + " accepted: " + reason);
    BOOST_CHECK_EQUAL(drive.failedRole, roles[0]);
    BOOST_CHECK_MESSAGE(contains(drive.failure, reason), drive.failure);
    BOOST_CHECK_EQUAL(owner.io->publishedOf("DECISION", roles[0]).size(), parent);
    BOOST_CHECK_EQUAL(owner.io->publishedOf("ADVANCE", roles[0]).size(), parent);
    for (const auto& session : owner.sessions)
      BOOST_CHECK_EQUAL(session->committedVersion(), parent);
  };
  const auto setBase = [] (std::optional<std::uint64_t> base) {
    return [base] (const TensorBundle& input) {
      return rewriteControl(input, [base] (NativeJson& control) {
        if (base)
          control["delta_base_version"] = *base;
        else
          control.erase("delta_base_version");
      });
    };
  };

  // Age two, a stale delta disguised as fresh, and a non-selected member
  // claiming the one-version allowance all violate the sealed role schedule.
  reject(fixture, "DELTA", 1, 2, "delta base version", setBase(0));
  reject(fixture, "DELTA", 1, 1, "delta base version", setBase(1));
  reject(fixture, "DELTA", 2, 1, "delta base version", setBase(0));
  reject(fixture, "READY", 3, 1, "delta base version", setBase(1));
  reject(fixture, "DELTA", 3, 0, "delta base version", setBase(std::nullopt));
  reject(fixture, "READY", 2, 0, "delta base version", setBase(std::nullopt));
  reject(fixture, "DELTA", 1, 1, "attempt", [] (const auto& input) {
    return rewriteControl(input, [] (NativeJson& control) {
      control["attempt_epoch"] = ATTEMPT_EPOCH + 1;
    });
  });
  reject(fixture, "DELTA", 1, 1, "digest differs from the complete buckets",
         [] (const TensorBundle& input) {
    auto control = objectControl(input);
    auto values = objectValues(input);
    values.at(0) += 1.0f;
    control["bucket_digest"] = trainingValueDigest(values);
    return rebuildObject(input, control, values);
  });
  // Both first contributions use base 0. Serving the previous target's
  // actual object under the next name must still fail at the parent check.
  FedAvgSessions prior;
  makeSessions(fixture, prior);
  prior.io->hold(derivedObjectName(sealedOutputEdge(fixture, roles[0], "CANDIDATE"), 0, 0));
  const auto blocked = driveSessions(prior, 16);
  BOOST_REQUIRE_MESSAGE(!blocked.failed && !blocked.completed, blocked.failure);
  const auto replay = prior.io->publishedObject("DELTA", roles[1]).bundle;
  reject(fixture, "DELTA", 1, 1, "parent version",
         [replay] (const TensorBundle&) { return replay; });
  reject(fixture, "DELTA", 3, 1, "not available", {});

  shape.lookaheadRoles.clear();
  const auto ordinary = makeFullMlpFixture(directory, "ordinary", shape);
  reject(ordinary, "DELTA", 1, 0, "delta base version", setBase(0));
  reject(ordinary, "READY", 2, 0, "delta base version", setBase(0));
}

BOOST_AUTO_TEST_CASE(LookaheadCancellationDiscardsTheComputedSlice)
{
  FixtureDirectory directory;
  const auto fixture = makeFullMlpFixture(directory, "lookahead-cancel", lookaheadShape());
  const auto roles = fixture.plan->roles();
  FedAvgSessions owner;
  makeSessions(fixture, owner);
  const auto stats = std::make_shared<NativeWorkStatistics>();
  auto& session = *owner.sessions[1];
  session.setWorkStatistics(stats);
  const auto cancelled = std::make_shared<std::atomic<bool>>(false);
  session.setExecutionGuard([cancelled] {
    if (cancelled->load())
      throw std::runtime_error("cancelled after lookahead");
  });
  const auto name = derivedObjectName(sealedOutputEdge(fixture, roles[0], "CANDIDATE"), 0, 0);
  owner.io->hold(name);
  const auto blocked = driveSessions(owner, 16);
  BOOST_REQUIRE_MESSAGE(!blocked.failed && !blocked.completed, blocked.failure);
  BOOST_REQUIRE_EQUAL(stats->snapshot().counts.at("training-lookahead-calls"), 1U);
  BOOST_REQUIRE_EQUAL(fixture.shards[1]->loadedIds().size(), 2U);
  cancelled->store(true);
  owner.io->release(name);
  for (int i = 0; i < 2; ++i)
    BOOST_CHECK_THROW(session.advance(), std::runtime_error);
  BOOST_CHECK_EQUAL(session.failureBoundary(), "cancelled after lookahead");
  BOOST_CHECK(session.releaseFailure().empty());
  BOOST_CHECK_EQUAL(session.committedVersion(), 0U);
  BOOST_CHECK_THROW(session.terminalResult(), std::logic_error);
  session.release();
  BOOST_CHECK(session.advance().state == NativeTrainingAdvance::Terminal);
  BOOST_CHECK_EQUAL(stats->snapshot().phases.at("training-release").calls, 1U);
  BOOST_CHECK_EQUAL(fixture.shards[1]->loadedIds().size(), 2U);
  BOOST_CHECK_EQUAL(owner.io->publishedOf("DELTA", roles[1]).size(), 1U);
  BOOST_CHECK(!owner.io->publishedAny("READY"));
  BOOST_CHECK(!owner.io->publishedAny("DECISION"));
}

BOOST_AUTO_TEST_CASE(TwoSitesSendOneWeightedSumAndMatchFlatLoraOnEveryRound)
{
  FixtureDirectory directory;
  auto shape = twoSiteShape();
  const auto initial = loraDiscriminatingInitialValues();
  const auto fixture = makeLoraMlpFixture(directory, "two-sites", shape, initial);
  FedAvgSessions owner;
  makeSessions(fixture, owner);
  const auto drive = driveSessions(owner);
  BOOST_REQUIRE_MESSAGE(drive.completed, drive.failure);

  FixtureDirectory flatDirectory;
  shape.hierarchical = false;
  const auto flat = makeLoraMlpFixture(flatDirectory, "two-sites", shape, initial);
  FedAvgSessions baseline;
  makeSessions(flat, baseline);
  const auto reference = driveSessions(baseline);
  BOOST_REQUIRE_MESSAGE(reference.completed, reference.failure);
  BOOST_CHECK_EQUAL(flat.program.digest(), fixture.program.digest());
  BOOST_CHECK(flat.bindings.front().planDigest != fixture.bindings.front().planDigest);

  const auto roles = fixture.plan->roles();
  const std::vector<std::string> group{roles[2], roles[3]};
  const std::vector<std::string> followers{roles[1], roles[2], roles[3]};
  auto kinds = FEDAVG_OBJECT_KINDS;
  kinds.insert("DELTA_GROUP");
  BOOST_CHECK(owner.io->publishedKinds() == kinds);
  BOOST_CHECK(!baseline.io->publishedAny("DELTA_GROUP"));
  BOOST_CHECK_THROW(sealedInputEdge(fixture, roles[0], "DELTA", roles[3]), std::invalid_argument);
  BOOST_CHECK_THROW(sealedInputEdge(fixture, roles[1], "DELTA_GROUP", roles[2]),
                    std::invalid_argument);
  for (const auto& object : owner.io->publishedAll()) {
    if (object.kind == "DELTA") {
      BOOST_CHECK(object.writer == roles[1] || object.writer == roles[3]);
      BOOST_REQUIRE_EQUAL(object.readers.size(), 1U);
      const auto& reader = object.writer == roles[1] ? roles[0] : roles[2];
      BOOST_CHECK_EQUAL(object.readers.front(), reader);
    }
    else if (object.kind == "DELTA_GROUP") {
      BOOST_CHECK_EQUAL(object.writer, roles[2]);
      BOOST_CHECK(object.readers == std::vector<std::string>{roles[0]});
    }
    else if (object.kind == "CANDIDATE") {
      BOOST_CHECK_EQUAL(object.writer, roles[0]);
      BOOST_CHECK(object.readers == followers);
    }
    else if (object.kind == "READY") {
      const auto ready = objectControl(object.bundle);
      BOOST_CHECK(!ready.contains("gradient_digest") && !ready.contains("optimizer_digest"));
      BOOST_CHECK(object.readers == std::vector<std::string>{roles[0]});
    }
    else {
      continue;
    }
    BOOST_CHECK_EQUAL(owner.io->publishes(object.name), 1U);
    for (const auto& role : roles) {
      const bool reads = std::find(object.readers.begin(), object.readers.end(), role) !=
                         object.readers.end();
      BOOST_CHECK_EQUAL(owner.io->readerFetches(object.name, role), reads ? 1U : 0U);
    }
  }

  BOOST_REQUIRE_EQUAL(drive.globalLosses.size(), shape.rounds);
  auto theta = flattenInitial(initial);
  for (std::size_t round = 0; round < shape.rounds; ++round) {
    const auto& counts = shape.roundCounts[round];
    std::vector<std::vector<TrainingSample>> slices;
    for (std::size_t i = 0; i < roles.size(); ++i) {
      const auto begin = fixture.roleSamples[i].begin() + (round ? shape.roundCounts[0][i] : 0);
      slices.emplace_back(begin, begin + counts[i]);
    }
    const auto oracle = fedAvgOracle(true, theta, slices, shape.batchRows, 1, shape.learningRate);
    const auto& losses = oracle.localLossSums.front();
    const auto total = round == 0 ? 10U : 12U;
    BOOST_CHECK_CLOSE(drive.globalLosses[round],
                      (losses[0] + losses[1] + losses[2] + losses[3]) / total, 1e-2);
    std::vector<double> weighted(theta.size());
    for (std::size_t j = 0; j < theta.size(); ++j) {
      for (std::size_t i : {2U, 3U})
        weighted[j] += counts[i] * (oracle.localThetas[0][i][j] - theta[j]);
    }
    std::vector<float> actual;
    std::vector<float> staged;
    std::vector<float> flatStaged;
    for (std::size_t bucket = 0; bucket < fixture.bucketBytes.size(); ++bucket) {
      const auto sums = owner.io->publishedOf("DELTA_GROUP", roles[2], bucket);
      const auto candidates = owner.io->publishedOf("CANDIDATE", roles[0], bucket);
      const auto flatCandidates = baseline.io->publishedOf("CANDIDATE", roles[0], bucket);
      BOOST_REQUIRE_EQUAL(sums.size(), shape.rounds);
      BOOST_REQUIRE_EQUAL(candidates.size(), shape.rounds);
      BOOST_REQUIRE_EQUAL(flatCandidates.size(), shape.rounds);
      const auto slice = objectValues(candidates[round].bundle);
      const auto flatSlice = objectValues(flatCandidates[round].bundle);
      staged.insert(staged.end(), slice.begin(), slice.end());
      flatStaged.insert(flatStaged.end(), flatSlice.begin(), flatSlice.end());
      const auto values = objectValues(sums[round].bundle);
      const auto sum = objectControl(sums[round].bundle);
      const auto candidate = objectControl(candidates[round].bundle);
      BOOST_CHECK_EQUAL(sum.at("parent_version").get<std::uint64_t>(), round);
      BOOST_CHECK_EQUAL(sum.at("element_offset").get<std::uint64_t>(), actual.size());
      BOOST_CHECK_EQUAL(values.size() * sizeof(float), fixture.bucketBytes[bucket]);
      actual.insert(actual.end(), values.begin(), values.end());
      BOOST_CHECK(sum.at("members").get<std::vector<std::string>>() == group);
      BOOST_CHECK(candidate.at("contribution_samples").get<std::vector<std::uint64_t>>() == counts);
      BOOST_CHECK_EQUAL(candidate.at("total_valid_samples").get<std::uint64_t>(), total);
      for (std::size_t i : {2U, 3U}) {
        BOOST_CHECK(sum.at("contribution_samples").at(i - 2) == counts[i]);
        BOOST_CHECK_CLOSE(sum.at("contribution_losses").at(i - 2).get<double>(), losses[i], 1e-2);
        BOOST_CHECK(sum.at("contribution_digests").at(i - 2) ==
                    candidate.at("contribution_digests").at(i));
      }
    }
    BOOST_CHECK_SMALL(maxViolation(actual, weighted, 5e-5, 5e-4), 1e-9);
    theta = oracle.versions.back();
    BOOST_CHECK_SMALL(maxViolation(staged, theta, 5e-5, 5e-4), 1e-9);
    BOOST_CHECK_SMALL(maxViolation(staged, toDouble(flatStaged), 5e-5, 5e-4), 1e-9);
  }
  for (std::size_t i = 0; i < roles.size(); ++i) {
    const auto actual = resultParameters(*owner.sessions[i]);
    const auto expected = resultParameters(*baseline.sessions[i]);
    BOOST_CHECK_EQUAL(owner.sessions[i]->committedVersion(), shape.rounds);
    BOOST_CHECK_SMALL(maxViolation(actual, theta, 5e-5, 5e-4), 1e-9);
    BOOST_CHECK_SMALL(maxViolation(actual, toDouble(expected), 5e-5, 5e-4), 1e-9);
  }
  const auto logits = productPredictions(fixture, resultParameters(*owner.sessions.front()),
                                         probeFeatureRows(fixture, 4), 4);
  const auto predicted = mlpPredictReference(loraMlpReference(theta),
                                             oracleProbeFeatures(fixture, 4), 4);
  BOOST_CHECK_SMALL(maxViolation(logits, predicted, 5e-5, 5e-4), 1e-9);
}

BOOST_AUTO_TEST_CASE(TwoSitesRejectMissingAndConflictingContributionsBeforeDecision)
{
  FixtureDirectory directory;
  const auto fixture = makeLoraMlpFixture(directory, "two-site-faults", twoSiteShape());
  const auto roles = fixture.plan->roles();
  const auto edge = sealedInputEdge(fixture, roles[0], "DELTA_GROUP", roles[2]);
  const auto buckets = fixture.bucketBytes.size();
  const auto reject = [&] (FedAvgSessions& owner, std::size_t role, const std::string& reason) {
    const auto drive = driveSessions(owner);
    BOOST_REQUIRE_MESSAGE(drive.failed, "accepted invalid contribution: " + reason);
    BOOST_CHECK_EQUAL(drive.failedRole, roles[role]);
    BOOST_CHECK_MESSAGE(contains(drive.failure, reason), drive.failure);
    BOOST_CHECK(!owner.io->publishedAny("DECISION"));
    BOOST_CHECK(!owner.io->publishedAny("ADVANCE"));
    for (const auto& session : owner.sessions)
      BOOST_CHECK_EQUAL(session->committedVersion(), 0U);
  };

  {
    FedAvgSessions owner;
    makeSessions(fixture, owner);
    owner.sessions.pop_back();
    const auto local = sealedInputEdge(fixture, roles[2], "DELTA", roles[3]);
    for (std::size_t bucket = 0; bucket < buckets; ++bucket)
      owner.io->drop(derivedObjectName(local, 0, bucket));
    reject(owner, 2, "not available");
    BOOST_CHECK(!owner.io->publishedAny("DELTA_GROUP"));
    BOOST_CHECK(!owner.io->publishedAny("CANDIDATE"));
  }
  {
    FedAvgSessions owner;
    makeSessions(fixture, owner);
    owner.io->drop(derivedObjectName(edge, 0, buckets - 1));
    reject(owner, 0, "not available");
    BOOST_CHECK(!owner.io->publishedAny("CANDIDATE"));
  }

  // Wait for the real group leader's complete output. Rebuild consistent
  // commitments where the rejection must come from a later admission check.
  using Edit = std::function<void(TrainingObjectFacts&, std::vector<float>&)>;
  const auto corrupt = [&] (std::size_t role, const std::string& reason, const Edit& edit,
                             bool rehash = true) {
    FedAvgSessions owner;
    makeSessions(fixture, owner);
    for (std::size_t i = 0; i < buckets; ++i)
      owner.io->hold(derivedObjectName(edge, 0, i));
    const auto waiting = driveSessions(owner, 16);
    BOOST_REQUIRE_MESSAGE(!waiting.failed && !waiting.completed, waiting.failure);
    BOOST_CHECK(!owner.io->publishedAny("CANDIDATE"));
    std::vector<TrainingObjectFacts> facts;
    std::vector<std::vector<float>> values;
    std::vector<std::string> digests;
    for (std::size_t i = 0; i < buckets; ++i) {
      const auto object = owner.io->publishedObject("DELTA_GROUP", roles[2], i);
      facts.push_back(decodeTrainingObjectFacts(objectControl(object.bundle), object.kind));
      values.push_back(objectValues(object.bundle));
      edit(facts.back(), values.back());
      facts.back().bucketDigest = trainingValueDigest(values.back());
      digests.push_back(facts.back().bucketDigest);
    }
    for (std::size_t i = 0; i < buckets; ++i) {
      const auto name = derivedObjectName(edge, 0, i);
      if (rehash)
        facts[i].contributionDigest = trainingContributionDigest(facts[i], digests);
      owner.io->rewrite(name, roles[0], [f = facts[i], v = values[i]] (const auto& input) {
        return encodeTrainingObject(input.name, f, v);
      });
      owner.io->release(name);
    }
    reject(owner, role, reason);
  };
  corrupt(0, "sealed group", [&] (auto& f, auto&) { f.members.at(1) = roles[1]; });
  corrupt(0, "sealed shard", [] (auto& f, auto&) {
    std::swap(f.contributionSamples.at(0), f.contributionSamples.at(1));
  });
  corrupt(0, "buckets disagree", [] (auto& f, auto&) {
    if (f.bucket == 1)
      f.contributionLosses.at(1) += 1.0;
  }, false);
  corrupt(0, "digest differs from the complete buckets", [] (auto& f, auto& v) {
    if (f.bucket == 2)
      v.at(0) += 1.0f;
  }, false);
  corrupt(2, "misreports a group contribution", [] (auto& f, auto&) {
    f.contributionDigests.at(1) = nativePlanningDigest("substituted delta");
  });
  corrupt(0, "Ready disagrees", [] (auto& f, auto&) { f.contributionLosses.at(1) += 1.0; });

  // The remote member also verifies its own contribution independently of its leader.
  FedAvgSessions owner;
  makeSessions(fixture, owner);
  const auto candidate = sealedInputEdge(fixture, roles[3], "CANDIDATE", roles[0]);
  for (std::size_t i = 0; i < buckets; ++i) {
    owner.io->rewrite(derivedObjectName(candidate, 0, i), roles[3], [] (const auto& input) {
      return rewriteControl(input, [] (NativeJson& control) {
        control.at("contribution_digests").at(3) = nativePlanningDigest("foreign delta");
      });
    });
  }
  reject(owner, 3, "misreports this member");
  BOOST_CHECK(owner.io->publishedOf("READY", roles[3]).empty());
}

BOOST_AUTO_TEST_CASE(SinglePassWeightsOnlyTheCurrentSliceAndRejectsForgedPeerCounts)
{
  FedAvgShape shape;
  shape.members = 3;
  shape.rounds = 2;
  shape.shardSizes = {5, 5, 7};
  shape.roundCounts = {{2, 3, 4}, {3, 2, 3}};
  FixtureDirectory directory;
  const auto fixture = makeLoraMlpFixture(directory, "single-pass", shape);
  const auto coordinator = fixture.plan->coordinatorRole();
  const auto member = fixture.plan->roles().back();
  FedAvgSessions owner;
  makeSessions(fixture, owner);
  const auto drive = driveSessions(owner);
  BOOST_REQUIRE_MESSAGE(drive.completed, drive.failure);

  auto expected = flattenInitial(mlpInitialValues(true));
  const auto candidates = owner.io->publishedOf("CANDIDATE", coordinator, 0);
  const auto decisions = owner.io->publishedOf("DECISION", coordinator);
  BOOST_REQUIRE_EQUAL(candidates.size(), 2U);
  BOOST_REQUIRE_EQUAL(decisions.size(), 2U);
  for (std::size_t round = 0; round < 2; ++round) {
    std::vector<std::vector<TrainingSample>> slices;
    for (std::size_t role = 0; role < shape.members; ++role) {
      const auto& rows = fixture.roleSamples[role];
      const auto cut = rows.begin() + shape.roundCounts[0][role];
      slices.emplace_back(round ? cut : rows.begin(), round ? rows.end() : cut);
    }
    const auto oracle = fedAvgOracle(true, expected, slices, shape.batchRows, 1,
                                     shape.learningRate);
    expected = oracle.versions.back();
    const auto candidate = objectControl(candidates[round].bundle);
    BOOST_CHECK(candidate.at("contribution_samples").get<std::vector<std::uint64_t>>() ==
                shape.roundCounts[round]);
    const auto decision = objectControl(decisions[round].bundle);
    BOOST_CHECK_EQUAL(decision.at("total_valid_samples").get<std::uint64_t>(), round ? 8U : 9U);
  }
  for (std::size_t role = 0; role < shape.members; ++role) {
    BOOST_CHECK_SMALL(maxViolation(resultParameters(*owner.sessions[role]), expected,
                                   5e-5, 5e-4), 1e-9);
    const auto details = nativeParseJson(owner.reports->at(role).back().details);
    BOOST_CHECK_EQUAL(details.at("local_valid_samples").get<std::uint64_t>(),
                      shape.shardSizes[role]);
    BOOST_CHECK_EQUAL(fixture.shards[role]->loadedIds().size(), 2U);
  }

  // The last member's own count and the total stay correct on every bucket.
  // Swapping the two peers' weights must still prevent this member's READY.
  FedAvgSessions forged;
  makeSessions(fixture, forged);
  const auto edge = sealedInputEdge(fixture, member, "CANDIDATE", coordinator);
  for (std::size_t bucket = 0; bucket < fixture.bucketBytes.size(); ++bucket) {
    forged.io->rewrite(derivedObjectName(edge, 0, bucket), member, [] (const TensorBundle& bundle) {
      return rewriteControl(bundle, [] (NativeJson& control) {
        auto& counts = control.at("contribution_samples");
        std::swap(counts.at(0), counts.at(1));
      });
    });
  }
  const auto denied = driveSessions(forged);
  BOOST_REQUIRE(denied.failed);
  BOOST_CHECK_EQUAL(denied.failedRole, member);
  BOOST_CHECK_MESSAGE(contains(denied.failure, "sealed shard"), denied.failure);
  BOOST_CHECK(forged.io->publishedOf("READY", member).empty());
  BOOST_CHECK(!forged.io->publishedAny("DECISION"));
}

BOOST_AUTO_TEST_CASE(SingleRoleSlicesMatchOnePassAndCancellationStopsBetweenBatches)
{
  FedAvgShape shape;
  shape.members = 1;
  shape.rounds = 2;
  shape.shardSizes = {8};
  shape.roundCounts = {{4}, {4}};
  FixtureDirectory directory;
  const auto fixture = makeFullMlpFixture(directory, "one-role", shape);
  FedAvgSessions owner;
  makeSessions(fixture, owner);
  const auto drive = driveSessions(owner);
  BOOST_REQUIRE_MESSAGE(drive.completed, drive.failure);
  const auto oracle = fedAvgOracle(false, flattenInitial(mlpInitialValues(false)),
                                   fixture.roleSamples, shape.batchRows, 1, shape.learningRate);
  const auto& session = *owner.sessions.front();
  BOOST_CHECK_EQUAL(session.committedVersion(), 2U);
  BOOST_CHECK_SMALL(maxViolation(resultParameters(session), oracle.versions.back(), 5e-5, 5e-4),
                    1e-9);
  const auto details = nativeParseJson(owner.reports->front().back().details);
  BOOST_CHECK_EQUAL(details.at("local_batch").get<std::uint64_t>(), 4U);
  BOOST_CHECK_EQUAL(details.at("local_valid_samples").get<std::uint64_t>(), 8U);

  FedAvgSessions cancelled;
  makeSessions(fixture, cancelled);
  const auto statistics = std::make_shared<NativeWorkStatistics>();
  auto& interrupted = *cancelled.sessions.front();
  interrupted.setWorkStatistics(statistics);
  interrupted.setExecutionGuard([statistics] {
    if (statistics->snapshot().phases.count("training-update"))
      throw std::runtime_error("cancelled between local batches");
  });
  const auto failed = driveSessions(cancelled);
  BOOST_REQUIRE(failed.failed);
  BOOST_CHECK_EQUAL(failed.failure, "cancelled between local batches");
  const auto work = statistics->snapshot();
  BOOST_CHECK_EQUAL(work.phases.at("training-compute").calls, 1U);
  BOOST_CHECK_EQUAL(work.phases.at("training-update").calls, 1U);
  BOOST_CHECK_EQUAL(interrupted.committedVersion(), 0U);
  BOOST_CHECK_THROW(interrupted.terminalResult(), std::logic_error);
}

// ---------------------------------------------------------------------------
// Two members over three rounds
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(TwoMembersOverThreeRoundsMatchTheIndependentSimulation)
{
  FedAvgShape shape;
  shape.members = 2;
  shape.rounds = 3;
  shape.batchRows = 2;
  shape.learningRate = 0.05;
  shape.shardSizes = {5, 3};

  FixtureDirectory directory;
  const auto fixture = makeFullMlpFixture(directory, "two-members", shape);
  FedAvgSessions owner;
  makeSessions(fixture, owner);
  BOOST_REQUIRE_EQUAL(owner.sessions.size(), 2U);

  const auto drive = driveSessions(owner);
  BOOST_REQUIRE_MESSAGE(!drive.failed, "unexpected rejection: " + drive.failure);
  BOOST_REQUIRE(drive.completed);

  const auto initial = flattenInitial(mlpInitialValues(false));
  const auto oracle = fedAvgOracle(false, initial, fixture.roleSamples, 2, 3, 0.05);

  // Every round committed exactly one version on every end, in order.
  for (const auto& session : owner.sessions) {
    BOOST_CHECK(session->terminal());
    BOOST_CHECK_EQUAL(session->committedVersion(), 3U);
    const auto& seen = drive.versions.at(session->role());
    BOOST_REQUIRE_EQUAL(seen.size(), 3U);
    for (std::size_t round = 0; round < 3; ++round)
      BOOST_CHECK_EQUAL(seen[round], round + 1);
  }

  const auto coordinator = fixture.plan->roles().front();
  const auto member = fixture.plan->roles().back();
  // One Decision and one Advance per round, in version order, final only once.
  const auto decisions = owner.io->publishedOf("DECISION", coordinator);
  const auto advances = owner.io->publishedOf("ADVANCE", coordinator);
  BOOST_REQUIRE_EQUAL(decisions.size(), 3U);
  BOOST_REQUIRE_EQUAL(advances.size(), 3U);
  for (std::size_t round = 0; round < 3; ++round) {
    const auto decision = objectControl(decisions[round].bundle);
    const auto advance = objectControl(advances[round].bundle);
    BOOST_CHECK_EQUAL(decision.at("version").get<std::uint64_t>(), round + 1);
    BOOST_CHECK_EQUAL(decision.at("parent_version").get<std::uint64_t>(), round);
    BOOST_CHECK_EQUAL(decision.at("decision").get<std::string>(), std::string("commit"));
    BOOST_CHECK_EQUAL(advance.at("version").get<std::uint64_t>(), round + 1);
    BOOST_CHECK_EQUAL(advance.at("final").get<bool>(), round + 1 == 3);
    BOOST_CHECK_EQUAL(decision.at("total_valid_samples").get<std::uint64_t>(), 8U);
  }

  // The final parameter table is the sample-weighted merge of the two ends.
  for (const auto& session : owner.sessions) {
    const auto parameters = resultParameters(*session);
    BOOST_REQUIRE_EQUAL(parameters.size(), static_cast<std::size_t>(fixture.parameterCount));
    BOOST_CHECK_SMALL(maxViolation(parameters, oracle.versions.back(), 5e-5, 5e-4), 1e-9);
  }
  const auto parameters = resultParameters(*owner.sessions.front());
  BOOST_CHECK(maxDifference(parameters, std::vector<float>(initial.begin(), initial.end())) > 1e-3);

  // The reloaded prediction of the committed parameters matches the oracle.
  const auto probe = probeFeatureRows(fixture, 4);
  const auto productLogits = productPredictions(fixture, parameters, probe, 4);
  const auto referenceLogits = mlpPredictReference(fullMlpReference(oracle.versions.back()),
                                                   oracleProbeFeatures(fixture, 4), 4);
  BOOST_REQUIRE_EQUAL(productLogits.size(), referenceLogits.size());
  BOOST_CHECK_SMALL(maxViolation(productLogits, referenceLogits, 5e-5, 5e-4), 1e-9);

  const auto result = resultJson(*owner.sessions.front());
  BOOST_CHECK_EQUAL(result.at("final_version").get<std::uint64_t>(), 3U);
  BOOST_CHECK_EQUAL(result.at("member_count").get<std::uint64_t>(), 2U);

  // A wrong factor (equal weight per member) is clearly distinguishable.
  const auto wrong = meanOfDeltasReference(oracle, initial);
  BOOST_CHECK(maxDifference(oracle.versions.back(), wrong) > 1e-4);
  BOOST_CHECK(maxViolation(parameters, wrong, 5e-5, 5e-4) > 1.0);

  // The member published exactly one Delta per sealed bucket and round, with its
  // own sample count and its own local loss sum.
  for (std::uint64_t bucket = 0; bucket < fixture.bucketBytes.size(); ++bucket) {
    const auto deltas = owner.io->publishedOf("DELTA", member, bucket);
    BOOST_REQUIRE_EQUAL(deltas.size(), 3U);
    for (std::size_t round = 0; round < 3; ++round) {
      const auto control = objectControl(deltas[round].bundle);
      BOOST_CHECK_EQUAL(control.at("parent_version").get<std::uint64_t>(), round);
      BOOST_CHECK_EQUAL(control.at("valid_samples").get<std::uint64_t>(), 3U);
      BOOST_CHECK_CLOSE(control.at("loss_sum").get<double>(),
                        oracle.localLossSums[round][1], 1e-2);
    }
  }
}

// ---------------------------------------------------------------------------
// Four members, unequal and non-identically-distributed shards
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(FourMembersWithUnequalShardsMatchTheIndependentSimulation)
{
  FedAvgShape shape;
  shape.members = 4;
  shape.rounds = 3;
  shape.batchRows = 3;
  shape.learningRate = 0.05;
  shape.shardSizes = {7, 4, 9, 2};

  FixtureDirectory directory;
  const auto fixture = makeFullMlpFixture(directory, "four-members", shape);
  FedAvgSessions owner;
  makeSessions(fixture, owner);
  BOOST_REQUIRE_EQUAL(owner.sessions.size(), 4U);

  const auto drive = driveSessions(owner);
  BOOST_REQUIRE_MESSAGE(!drive.failed, "unexpected rejection: " + drive.failure);
  BOOST_REQUIRE(drive.completed);

  const auto initial = flattenInitial(mlpInitialValues(false));
  const auto oracle = fedAvgOracle(false, initial, fixture.roleSamples, 3, 3, 0.05);

  for (const auto& session : owner.sessions) {
    BOOST_CHECK(session->terminal());
    BOOST_CHECK_EQUAL(session->committedVersion(), 3U);
    const auto& seen = drive.versions.at(session->role());
    BOOST_REQUIRE_EQUAL(seen.size(), 3U);
    for (std::size_t round = 0; round < 3; ++round)
      BOOST_CHECK_EQUAL(seen[round], round + 1);
  }

  const auto parameters = resultParameters(*owner.sessions.front());
  BOOST_REQUIRE_EQUAL(parameters.size(), static_cast<std::size_t>(fixture.parameterCount));
  BOOST_CHECK_SMALL(maxViolation(parameters, oracle.versions.back(), 5e-5, 5e-4), 1e-9);

  const auto probe = probeFeatureRows(fixture, 4);
  const auto productLogits = productPredictions(fixture, parameters, probe, 4);
  const auto referenceLogits = mlpPredictReference(fullMlpReference(oracle.versions.back()),
                                                   oracleProbeFeatures(fixture, 4), 4);
  BOOST_REQUIRE_EQUAL(productLogits.size(), referenceLogits.size());
  BOOST_CHECK_SMALL(maxViolation(productLogits, referenceLogits, 5e-5, 5e-4), 1e-9);

  // The coordinator's own contribution is included and counted exactly once:
  // the Candidate lists every sealed role in sealed order with its own count.
  const auto coordinator = fixture.plan->roles().front();
  const auto candidates = owner.io->publishedOf("CANDIDATE", coordinator, 0);
  BOOST_REQUIRE_EQUAL(candidates.size(), 3U);
  for (std::size_t round = 0; round < 3; ++round) {
    const auto control = objectControl(candidates[round].bundle);
    const auto digests = control.at("contribution_digests");
    const auto samples = control.at("contribution_samples");
    BOOST_REQUIRE_EQUAL(digests.size(), 4U);
    BOOST_REQUIRE_EQUAL(samples.size(), 4U);
    std::uint64_t total = 0;
    for (std::size_t role = 0; role < 4; ++role) {
      BOOST_CHECK_EQUAL(samples[role].get<std::uint64_t>(), shape.shardSizes[role]);
      BOOST_CHECK(!digests[role].get<std::string>().empty());
      total += samples[role].get<std::uint64_t>();
    }
    BOOST_CHECK_EQUAL(total, 22U);
    BOOST_CHECK_EQUAL(control.at("total_valid_samples").get<std::uint64_t>(), 22U);
    BOOST_CHECK_EQUAL(control.at("parent_version").get<std::uint64_t>(), round);
  }
  // The coordinator publishes no Delta of its own.
  BOOST_CHECK(owner.io->publishedOf("DELTA", coordinator, 0).empty());

  // Every member's Delta count and local loss match its own shard traversal.
  for (std::size_t role = 1; role < 4; ++role) {
    const auto deltas = owner.io->publishedOf("DELTA", fixture.plan->roles()[role], 0);
    BOOST_REQUIRE_EQUAL(deltas.size(), 3U);
    for (std::size_t round = 0; round < 3; ++round) {
      const auto control = objectControl(deltas[round].bundle);
      BOOST_CHECK_EQUAL(control.at("valid_samples").get<std::uint64_t>(), shape.shardSizes[role]);
      BOOST_CHECK_CLOSE(control.at("loss_sum").get<double>(), oracle.localLossSums[round][role],
                        1e-2);
    }
  }

  // The wrong factor (equal weight per member) does not match.
  const auto wrong = meanOfDeltasReference(oracle, initial);
  BOOST_CHECK(maxDifference(oracle.versions.back(), wrong) > 1e-4);
  BOOST_CHECK(maxViolation(parameters, wrong, 5e-5, 5e-4) > 1.0);
}

// ---------------------------------------------------------------------------
// Multiple local steps, tail batches and the published kinds
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(MultipleLocalStepsKeepTailBatchesAndPublishNoGradient)
{
  // Shards of 5 and 3 rows with a batch cap of 2 give three and two local steps
  // per round; the last step of each end is a one-row tail batch.
  FedAvgShape shape;
  shape.members = 2;
  shape.rounds = 2;
  shape.batchRows = 2;
  shape.learningRate = 0.05;
  shape.shardSizes = {5, 3};

  FixtureDirectory directory;
  const auto fixture = makeFullMlpFixture(directory, "tail-batches", shape);
  FedAvgSessions owner;
  makeSessions(fixture, owner);

  const auto drive = driveSessions(owner);
  BOOST_REQUIRE_MESSAGE(!drive.failed, "unexpected rejection: " + drive.failure);
  BOOST_REQUIRE(drive.completed);

  const auto initial = flattenInitial(mlpInitialValues(false));
  const auto oracle = fedAvgOracle(false, initial, fixture.roleSamples, 2, 2, 0.05);
  const auto parameters = resultParameters(*owner.sessions.front());
  BOOST_CHECK_SMALL(maxViolation(parameters, oracle.versions.back(), 5e-5, 5e-4), 1e-9);

  // The tail batches were traversed: each end's sample count and loss sum cover
  // its whole shard, and the local step count is the batch count of that shard.
  const auto member = fixture.plan->roles().back();
  const auto deltas = owner.io->publishedOf("DELTA", member, 0);
  BOOST_REQUIRE_EQUAL(deltas.size(), 2U);
  for (std::size_t round = 0; round < 2; ++round) {
    const auto control = objectControl(deltas[round].bundle);
    BOOST_CHECK_EQUAL(control.at("valid_samples").get<std::uint64_t>(), 3U);
    BOOST_CHECK_CLOSE(control.at("loss_sum").get<double>(), oracle.localLossSums[round][1], 1e-2);
    BOOST_CHECK_EQUAL(oracle.localBatches[round][1], 2U);
    BOOST_CHECK_EQUAL(oracle.localBatches[round][0], 3U);
  }

  // Every published kind is a FedAvg kind and no gradient object exists.
  const auto kinds = owner.io->publishedKinds();
  BOOST_CHECK(kinds.count("GRADIENT") == 0);
  BOOST_CHECK(!owner.io->publishedAny("GRADIENT"));
  for (const auto& kind : kinds)
    BOOST_CHECK(FEDAVG_OBJECT_KINDS.count(kind) == 1);
  for (const auto& kind : {"DELTA", "CANDIDATE", "READY", "DECISION", "APPLIED", "ADVANCE",
                           "COMPLETE"})
    BOOST_CHECK(kinds.count(kind) == 1);

  // The local step and sample counters of the member's last progress report
  // cover both rounds and every tail batch.
  const auto details = nativeParseJson(owner.reports->back().back().details);
  BOOST_CHECK_EQUAL(details.at("local_batch").get<std::uint64_t>(), 4U);
  BOOST_CHECK_EQUAL(details.at("local_valid_samples").get<std::uint64_t>(), 6U);
}

// ---------------------------------------------------------------------------
// LoRA: the A and B factors are averaged separately
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(LoraFactorsAreAveragedSeparately)
{
  // With B = 0 the two averaging schemes differ only at second order in the
  // deltas.  Non-zero B factors, opposed label signs and a larger step make the
  // factor average and the product average separate clearly, so the
  // discriminating control is asserted on the trained factors, on the
  // effective weights and on the predictions.
  FedAvgShape shape;
  shape.members = 2;
  shape.rounds = 3;
  shape.batchRows = 2;
  shape.learningRate = 0.3;
  shape.shardSizes = {5, 5};
  shape.alternateLabelSign = true;

  FixtureDirectory directory;
  const auto fixture = makeLoraMlpFixture(directory, "lora", shape,
                                          loraDiscriminatingInitialValues());
  FedAvgSessions owner;
  makeSessions(fixture, owner);

  const auto drive = driveSessions(owner);
  BOOST_REQUIRE_MESSAGE(!drive.failed, "unexpected rejection: " + drive.failure);
  BOOST_REQUIRE(drive.completed);

  const auto initial = flattenInitial(loraDiscriminatingInitialValues());
  const auto oracle = fedAvgOracle(true, initial, fixture.roleSamples, 2, 3, 0.3);
  const auto parameters = resultParameters(*owner.sessions.front());
  BOOST_REQUIRE_EQUAL(parameters.size(), static_cast<std::size_t>(fixture.parameterCount));
  BOOST_CHECK_SMALL(maxViolation(parameters, oracle.versions.back(), 5e-5, 5e-4), 1e-9);

  // The committed factors are the separate factor average, and the reloaded
  // prediction and effective weights of those factors reproduce the oracle.
  const auto probe = probeFeatureRows(fixture, 4);
  const auto productLogits = productPredictions(fixture, parameters, probe, 4);
  const auto referenceLogits = mlpPredictReference(loraMlpReference(oracle.versions.back()),
                                                   oracleProbeFeatures(fixture, 4), 4);
  BOOST_REQUIRE_EQUAL(productLogits.size(), referenceLogits.size());
  BOOST_CHECK_SMALL(maxViolation(productLogits, referenceLogits, 5e-5, 5e-4), 1e-9);

  const auto productTheta = toDouble(parameters);
  const auto productEffective = loraMlpReference(productTheta);
  const auto correctEffective = loraMlpReference(oracle.versions.back());
  BOOST_CHECK_SMALL(maxViolation(productEffective.w1, correctEffective.w1, 5e-5, 5e-4), 1e-9);
  BOOST_CHECK_SMALL(maxViolation(productEffective.w2, correctEffective.w2, 5e-5, 5e-4), 1e-9);

  // Averaging each end's B*A is a different result and must not be used: it
  // disagrees with the committed factors, with their effective weights and
  // with the prediction, each by more than the comparison tolerance.
  const auto wrongParameters = loraProductAverageParameters(oracle.versions[2],
                                                           oracle.localThetas[2],
                                                           oracle.localSamples[2]);
  const auto wrongEffective = loraProductAverageReference(oracle.versions[2],
                                                          oracle.localThetas[2],
                                                          oracle.localSamples[2]);
  const auto wrongLogits = mlpPredictReference(wrongEffective, oracleProbeFeatures(fixture, 4), 4);
  BOOST_CHECK(maxDifference(productTheta, wrongParameters) > 1e-2);
  BOOST_CHECK(maxViolation(parameters, wrongParameters, 5e-5, 5e-4) > 1.0);
  BOOST_CHECK(maxDifference(productEffective.w1, wrongEffective.w1) > 1e-3);
  BOOST_CHECK(maxDifference(productEffective.w2, wrongEffective.w2) > 1e-3);
  BOOST_CHECK(maxViolation(productEffective.w1, wrongEffective.w1, 5e-5, 5e-4) > 1.0);
  BOOST_CHECK(maxViolation(productEffective.w2, wrongEffective.w2, 5e-5, 5e-4) > 1.0);
  BOOST_CHECK(maxDifference(referenceLogits, wrongLogits) > 1e-3);
  BOOST_CHECK(maxViolation(productLogits, wrongLogits, 5e-5, 5e-4) > 1.0);

  // Only the four LoRA factors are trainable and only they moved.
  const auto initialFlat = std::vector<float>(initial.begin(), initial.end());
  BOOST_CHECK(maxDifference(parameters, initialFlat) > 1e-2);
  for (const auto& session : owner.sessions)
    BOOST_CHECK_EQUAL(session->committedVersion(), 3U);
}

// ---------------------------------------------------------------------------
// Loss accounting
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(LocalLossIsSampleWeightedAndTheGlobalLossIsSeparate)
{
  FedAvgShape shape;
  shape.members = 2;
  shape.rounds = 2;
  shape.batchRows = 2;
  shape.learningRate = 0.05;
  shape.shardSizes = {5, 3};

  FixtureDirectory directory;
  const auto fixture = makeFullMlpFixture(directory, "loss-accounting", shape);
  FedAvgSessions owner;
  makeSessions(fixture, owner);

  const auto drive = driveSessions(owner);
  BOOST_REQUIRE_MESSAGE(!drive.failed, "unexpected rejection: " + drive.failure);
  BOOST_REQUIRE(drive.completed);

  const auto initial = flattenInitial(mlpInitialValues(false));
  const auto oracle = fedAvgOracle(false, initial, fixture.roleSamples, 2, 2, 0.05);
  const auto member = fixture.plan->roles().back();

  // The member's local loss is the sample-weighted mean of its per-batch losses
  // computed before each update: loss_sum / valid_samples of its own traversal.
  const auto deltas = owner.io->publishedOf("DELTA", member, 0);
  BOOST_REQUIRE_EQUAL(deltas.size(), 2U);
  for (std::size_t round = 0; round < 2; ++round) {
    const auto control = objectControl(deltas[round].bundle);
    const auto samples = control.at("valid_samples").get<std::uint64_t>();
    BOOST_CHECK_EQUAL(samples, 3U);
    const double localLoss = control.at("loss_sum").get<double>() / static_cast<double>(samples);
    const double expected = oracle.localLossSums[round][1] / 3.0;
    BOOST_CHECK_CLOSE(localLoss, expected, 1e-2);
  }

  // The coordinator's same-version global loss is the sample-weighted aggregate
  // over every sealed role of that round, held separately from the local loss.
  // It is sampled when each round's Candidate is published, because the round
  // state is cleared once the round is decided.
  BOOST_REQUIRE_EQUAL(drive.globalLosses.size(), 2U);
  for (std::size_t round = 0; round < 2; ++round) {
    const double total = oracle.localLossSums[round][0] + oracle.localLossSums[round][1];
    const double expected = total / 8.0;
    BOOST_CHECK_CLOSE(drive.globalLosses[round], expected, 1e-2);
    // The member's own local loss of the same round is a different value.
    const double localLoss = oracle.localLossSums[round][1] / 3.0;
    BOOST_CHECK(std::abs(localLoss - expected) > 1e-6);
  }
  BOOST_CHECK(drive.globalLosses.back() > 0.0);
  // A member never reports a global loss.
  BOOST_CHECK_EQUAL(owner.sessions.back()->globalRoundLoss(), 0.0);

  // No published object carries the global value: only the member's Delta and
  // Ready carry a loss field, and they carry the member's own local loss.
  for (const auto& object : owner.io->publishedAll()) {
    const auto control = objectControl(object.bundle);
    if (object.kind != "DELTA" && object.kind != "READY") {
      BOOST_CHECK(!control.contains("loss_sum"));
      continue;
    }
    BOOST_CHECK_EQUAL(object.writer, member);
    BOOST_CHECK_EQUAL(control.at("valid_samples").get<std::uint64_t>(), 3U);
  }
}

// ---------------------------------------------------------------------------
// Failure boundaries
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(MissingMemberAbortsTheRoundWithoutChangingTheDenominator)
{
  FedAvgShape shape;
  shape.members = 3;
  shape.rounds = 1;
  shape.batchRows = 2;
  shape.learningRate = 0.05;
  shape.shardSizes = {4, 3, 5};

  FixtureDirectory directory;
  const auto fixture = makeFullMlpFixture(directory, "missing-member", shape);
  const auto coordinator = fixture.plan->roles().front();
  const auto absent = fixture.plan->roles().back();
  FedAvgSessions owner;
  makeSessions(fixture, owner);
  // The last member never runs, so none of its Deltas exists.
  owner.sessions.pop_back();
  for (std::uint64_t bucket = 0; bucket < fixture.bucketBytes.size(); ++bucket)
    owner.io->drop(derivedObjectName(sealedInputEdge(fixture, coordinator, "DELTA", absent),
                                     0, bucket));

  const auto drive = driveSessions(owner);
  BOOST_REQUIRE(drive.failed);
  BOOST_CHECK_EQUAL(drive.failedRole, coordinator);
  BOOST_CHECK_MESSAGE(contains(drive.failure, "not available") ||
                      contains(drive.failure, "missing"),
                      "unexpected rejection: " + drive.failure);
  // No candidate, decision or advance: the denominator was never formed from
  // the surviving members.
  BOOST_CHECK(!owner.io->publishedAny("CANDIDATE"));
  BOOST_CHECK(!owner.io->publishedAny("DECISION"));
  BOOST_CHECK(!owner.io->publishedAny("ADVANCE"));
  BOOST_CHECK_EQUAL(owner.sessions.front()->committedVersion(), 0U);
  BOOST_CHECK(!owner.sessions.front()->terminal());
  BOOST_CHECK_THROW(owner.sessions.front()->terminalResult(), std::logic_error);
  // The surviving member still published its complete contribution.
  const auto survivor = fixture.plan->roles()[1];
  for (std::uint64_t bucket = 0; bucket < fixture.bucketBytes.size(); ++bucket)
    BOOST_CHECK_EQUAL(owner.io->publishedOf("DELTA", survivor, bucket).size(), 1U);
}

BOOST_AUTO_TEST_CASE(MisreportedCountIsRejectedBeforeAnyCandidate)
{
  FixtureDirectory directory;
  const auto fixture = makeFullMlpFixture(directory, "misreported-count", twoMemberShape());
  const auto coordinator = fixture.plan->roles().front();
  const auto member = fixture.plan->roles().back();
  FedAvgSessions owner;
  makeSessions(fixture, owner);
  // Every bucket of the member reports one sample more than its sealed shard
  // owns; the object stays self-consistent across its buckets.
  for (std::uint64_t bucket = 0; bucket < fixture.bucketBytes.size(); ++bucket) {
    const auto name = derivedObjectName(sealedInputEdge(fixture, coordinator, "DELTA", member),
                                        0, bucket);
    owner.io->rewrite(name, coordinator, [] (const TensorBundle& bundle) {
      return rewriteControl(bundle, [] (NativeJson& control) {
        control["valid_samples"] = control.at("valid_samples").get<std::uint64_t>() + 1;
      });
    });
  }

  const auto drive = driveSessions(owner);
  BOOST_REQUIRE(drive.failed);
  BOOST_CHECK_EQUAL(drive.failedRole, coordinator);
  BOOST_CHECK_MESSAGE(contains(drive.failure, "sealed shard"),
                      "unexpected rejection: " + drive.failure);
  BOOST_CHECK(!owner.io->publishedAny("CANDIDATE"));
  BOOST_CHECK(!owner.io->publishedAny("DECISION"));
  BOOST_CHECK(!owner.io->publishedAny("ADVANCE"));
  BOOST_CHECK_EQUAL(owner.sessions.front()->committedVersion(), 0U);
  BOOST_CHECK(!owner.sessions.front()->terminal());
}

BOOST_AUTO_TEST_CASE(ScaledDeltaIsRejectedBeforeAnyCandidate)
{
  FixtureDirectory directory;
  const auto fixture = makeFullMlpFixture(directory, "scaled-delta", twoMemberShape());
  const auto coordinator = fixture.plan->roles().front();
  const auto member = fixture.plan->roles().back();
  FedAvgSessions owner;
  makeSessions(fixture, owner);
  // A wrong factor on the wire: the payload of bucket 0 is doubled while its
  // bucket digest still commits to the unscaled values.
  const auto name = derivedObjectName(sealedInputEdge(fixture, coordinator, "DELTA", member), 0, 0);
  owner.io->rewrite(name, coordinator, [] (const TensorBundle& bundle) {
    return rewriteValues(bundle, [] (std::vector<float>& values) {
      for (auto& value : values)
        value *= 2.0f;
    });
  });

  const auto drive = driveSessions(owner);
  BOOST_REQUIRE(drive.failed);
  BOOST_CHECK_EQUAL(drive.failedRole, coordinator);
  BOOST_CHECK_MESSAGE(contains(drive.failure, "digest"),
                      "unexpected rejection: " + drive.failure);
  BOOST_CHECK(!owner.io->publishedAny("CANDIDATE"));
  BOOST_CHECK(!owner.io->publishedAny("DECISION"));
  BOOST_CHECK(!owner.io->publishedAny("ADVANCE"));
  BOOST_CHECK_EQUAL(owner.sessions.front()->committedVersion(), 0U);
  BOOST_CHECK(!owner.sessions.front()->terminal());
}

BOOST_AUTO_TEST_CASE(LatePreviousRoundDeltaIsRejectedBeforeTheRoundAdvances)
{
  FedAvgShape shape;
  shape.members = 2;
  shape.rounds = 2;
  shape.batchRows = 2;
  shape.learningRate = 0.05;
  shape.shardSizes = {4, 3};

  FixtureDirectory directory;
  const auto fixture = makeFullMlpFixture(directory, "late-packet", shape);
  const auto coordinator = fixture.plan->roles().front();
  const auto member = fixture.plan->roles().back();
  FedAvgSessions owner;
  makeSessions(fixture, owner);

  // The round-1 Delta name of bucket 0 delivers the round-0 object instead.
  std::shared_ptr<TensorBundle> previous;
  const auto lateName = derivedObjectName(sealedInputEdge(fixture, coordinator, "DELTA", member),
                                          1, 0);
  owner.io->rewrite(lateName, coordinator, [&previous] (const TensorBundle&) {
    if (!previous)
      throw std::runtime_error("the previous round object was not captured");
    return *previous;
  });

  bool failed = false;
  std::string failure;
  std::string failedRole;
  for (unsigned round = 0; round < 4096 && !failed; ++round) {
    if (!previous) {
      const auto published = owner.io->publishedOf("DELTA", member, 0);
      if (!published.empty())
        previous = std::make_shared<TensorBundle>(published.front().bundle);
    }
    for (auto& session : owner.sessions) {
      try {
        if (session->terminal())
          continue;
        session->advance();
      }
      catch (const std::exception& error) {
        failed = true;
        failure = error.what();
        failedRole = session->role();
        break;
      }
    }
  }

  BOOST_REQUIRE(failed);
  BOOST_CHECK_EQUAL(failedRole, coordinator);
  BOOST_CHECK_MESSAGE(contains(failure, "parent version"), "unexpected rejection: " + failure);
  // Round 0 committed; round 1 never advanced.
  BOOST_CHECK_EQUAL(owner.sessions.front()->committedVersion(), 1U);
  BOOST_CHECK(!owner.sessions.front()->terminal());
  const auto decisions = owner.io->publishedOf("DECISION", coordinator);
  BOOST_REQUIRE_EQUAL(decisions.size(), 1U);
  BOOST_CHECK_EQUAL(objectControl(decisions.front().bundle).at("version").get<std::uint64_t>(), 1U);
  BOOST_CHECK_EQUAL(owner.io->publishedOf("ADVANCE", coordinator).size(), 1U);
}

// ---------------------------------------------------------------------------
// Member verification of the candidate before Ready
// ---------------------------------------------------------------------------

void
runRejectedCandidateCase(const std::string& stem,
                         const std::function<TensorBundle(const TensorBundle&)>& rewrite)
{
  FixtureDirectory directory;
  const auto fixture = makeFullMlpFixture(directory, stem, twoMemberShape());
  const auto coordinator = fixture.plan->roles().front();
  const auto member = fixture.plan->roles().back();
  FedAvgSessions owner;
  makeSessions(fixture, owner);
  const auto name = derivedObjectName(sealedInputEdge(fixture, member, "CANDIDATE", coordinator),
                                      0, 0);
  owner.io->rewrite(name, member, rewrite);

  const auto drive = driveSessions(owner);
  BOOST_REQUIRE(drive.failed);
  BOOST_CHECK_EQUAL(drive.failedRole, member);
  // The member never published Ready and no commit happened anywhere.
  BOOST_CHECK(owner.io->publishedOf("READY", member).empty());
  BOOST_CHECK(!owner.io->publishedAny("DECISION"));
  BOOST_CHECK(!owner.io->publishedAny("ADVANCE"));
  for (const auto& session : owner.sessions) {
    BOOST_CHECK_EQUAL(session->committedVersion(), 0U);
    BOOST_CHECK(!session->terminal());
    BOOST_CHECK_THROW(session->terminalResult(), std::logic_error);
  }
}

BOOST_AUTO_TEST_CASE(MemberRejectsCandidateWithWrongVersion)
{
  runRejectedCandidateCase("candidate-version", [] (const TensorBundle& bundle) {
    return rewriteControl(bundle, [] (NativeJson& control) {
      control["parent_version"] = control.at("parent_version").get<std::uint64_t>() + 1;
    });
  });
}

BOOST_AUTO_TEST_CASE(MemberRejectsCandidateWithWrongLayout)
{
  // The bucket claims one element less than the sealed bucket table; the object
  // stays self-consistent, so only the sealed layout can reject it.
  runRejectedCandidateCase("candidate-layout", [] (const TensorBundle& bundle) {
    auto control = objectControl(bundle);
    auto values = objectValues(bundle);
    control["element_count"] = control.at("element_count").get<std::uint64_t>() - 1;
    values.pop_back();
    control["bucket_digest"] = trainingValueDigest(values);
    return rebuildObject(bundle, control, values);
  });
}

BOOST_AUTO_TEST_CASE(MemberRejectsCandidateWithWrongMemberCount)
{
  runRejectedCandidateCase("candidate-members", [] (const TensorBundle& bundle) {
    return rewriteControl(bundle, [] (NativeJson& control) {
      auto digests = control.at("contribution_digests");
      digests.erase(digests.size() - 1);
      control["contribution_digests"] = digests;
    });
  });
}

BOOST_AUTO_TEST_CASE(MemberRejectsCandidateWithWrongDigest)
{
  // The payload of one bucket no longer matches the digest the object commits
  // to, and the candidate digest no longer matches the reassembled candidate.
  runRejectedCandidateCase("candidate-digest", [] (const TensorBundle& bundle) {
    return rewriteValues(bundle, [] (std::vector<float>& values) {
      values.at(0) += 1.0f;
    });
  });
}

// ---------------------------------------------------------------------------
// Directed Delta and data locality
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(DeltaIsDirectedAndNoSampleLeavesADataNode)
{
  FedAvgShape shape;
  shape.members = 3;
  shape.rounds = 1;
  shape.batchRows = 2;
  shape.learningRate = 0.05;
  shape.shardSizes = {4, 3, 5};

  FixtureDirectory directory;
  const auto fixture = makeFullMlpFixture(directory, "directed-delta", shape);
  const auto coordinator = fixture.plan->roles().front();
  FedAvgSessions owner;
  makeSessions(fixture, owner);

  const auto drive = driveSessions(owner);
  BOOST_REQUIRE_MESSAGE(!drive.failed, "unexpected rejection: " + drive.failure);
  BOOST_REQUIRE(drive.completed);

  // Every Delta is addressed to the coordinator only, and every other object
  // kind keeps its sealed readers.
  for (const auto& object : owner.io->publishedAll()) {
    if (object.kind == "DELTA") {
      BOOST_REQUIRE_EQUAL(object.readers.size(), 1U);
      BOOST_CHECK_EQUAL(object.readers.front(), coordinator);
      BOOST_CHECK(object.writer != coordinator);
    }
    else if (object.kind == "CANDIDATE" || object.kind == "DECISION" ||
             object.kind == "ADVANCE" || object.kind == "START") {
      BOOST_CHECK_EQUAL(object.readers.size(), 2U);
      for (const auto& reader : object.readers)
        BOOST_CHECK(reader != coordinator);
    }
    else {
      BOOST_REQUIRE_EQUAL(object.readers.size(), 1U);
      BOOST_CHECK_EQUAL(object.readers.front(), coordinator);
    }
  }

  // No member ever read another member's Delta: only the coordinator fetched
  // each sealed Delta name.
  const auto first = fixture.plan->roles()[1];
  const auto second = fixture.plan->roles()[2];
  for (std::uint64_t bucket = 0; bucket < fixture.bucketBytes.size(); ++bucket) {
    const auto name = derivedObjectName(sealedInputEdge(fixture, coordinator, "DELTA", first),
                                        0, bucket);
    BOOST_CHECK_EQUAL(owner.io->readerFetches(name, second), 0U);
    BOOST_CHECK_EQUAL(owner.io->readerFetches(name, first), 0U);
    BOOST_CHECK(owner.io->readerFetches(name, coordinator) >= 1U);
  }

  // The boundary that exists: production refuses to project a Delta read for a
  // member outside its sealed readers, so no such edge can be derived.
  BOOST_CHECK_THROW(sealedInputEdge(fixture, second, "DELTA", first), std::invalid_argument);
  BOOST_CHECK_THROW(makeSealedTrainingEdge(fixture, sealedPlanEdge(fixture, "DELTA", first),
                                           second),
                    std::invalid_argument);
  BOOST_CHECK_THROW(makeSealedTrainingEdge(fixture, sealedPlanEdge(fixture, "DELTA", second),
                                           first),
                    std::invalid_argument);

  // A member's transport carries no Delta input at all, while the
  // coordinator's transport carries one Delta input per member.
  for (const auto& edge : makeTransport(fixture, 1, owner.io).inputs)
    BOOST_CHECK(edge.operationKind != "DELTA");
  for (const auto& edge : makeTransport(fixture, 2, owner.io).inputs)
    BOOST_CHECK(edge.operationKind != "DELTA");
  std::size_t deltaInputs = 0;
  for (const auto& edge : makeTransport(fixture, 0, owner.io).inputs) {
    if (edge.operationKind != "DELTA")
      continue;
    ++deltaInputs;
    BOOST_CHECK(edge.producerRole == first || edge.producerRole == second);
    BOOST_CHECK_EQUAL(edge.consumerRole, coordinator);
  }
  BOOST_CHECK_EQUAL(deltaInputs, 2U);

  // Nothing but the sealed control and value tensors is published, and the
  // values of one member's Delta cover exactly the trainable parameter vector
  // once per round: no sample, label or per-batch gradient is published.
  std::uint64_t deltaElements = 0;
  for (const auto& object : owner.io->publishedAll()) {
    const auto names = objectTensorNames(object.bundle);
    BOOST_CHECK(names.size() <= 2U);
    BOOST_CHECK(names.count(trainingObjectControlTensorName(object.bundle.name)) == 1);
    if (object.kind != "DELTA" && object.kind != "CANDIDATE")
      BOOST_CHECK(names.size() == 1U);
    if (object.kind == "DELTA" && object.writer == first) {
      const auto values = objectValues(object.bundle);
      deltaElements += values.size();
      BOOST_CHECK_EQUAL(values.size(), objectControl(object.bundle).at("element_count")
                        .get<std::uint64_t>());
    }
  }
  BOOST_CHECK_EQUAL(deltaElements, fixture.parameterCount);

  // One Delta object per sealed bucket, never one per local batch.
  for (std::size_t role = 1; role < 3; ++role)
    for (std::uint64_t bucket = 0; bucket < fixture.bucketBytes.size(); ++bucket)
      BOOST_CHECK_EQUAL(owner.io->publishedOf("DELTA", fixture.plan->roles()[role], bucket).size(),
                        1U);

  // Every role loaded only its own shard from its own source.
  for (std::size_t role = 0; role < 3; ++role) {
    const auto loaded = fixture.shards[role]->loadedIds();
    BOOST_REQUIRE(!loaded.empty());
    for (const auto& id : loaded)
      BOOST_CHECK_EQUAL(id, fixture.plan->spec.roles[role].shard.id);
  }
}

// ---------------------------------------------------------------------------
// Delivery: same-name refetch of a lost Advance and of a lost final ack
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(LostAdvanceIsRefetchedUnderTheSameObjectName)
{
  FixtureDirectory directory;
  const auto fixture = makeFullMlpFixture(directory, "lost-advance", twoMemberShape());
  const auto coordinator = fixture.plan->roles().front();
  const auto member = fixture.plan->roles().back();
  const auto advanceName = derivedObjectName(sealedInputEdge(fixture, member, "ADVANCE",
                                                             coordinator), 0, 0);
  FedAvgSessions owner;
  makeSessions(fixture, owner);
  owner.io->failOnce(advanceName);

  bool parked = false;
  for (unsigned attempt = 0; attempt < 64 && !parked; ++attempt) {
    for (auto& session : owner.sessions) {
      const auto result = session->advance();
      if (session->role() == member && result.state == NativeTrainingAdvance::Wait &&
          owner.io->fetches(advanceName) == 2) {
        parked = true;
        break;
      }
    }
  }
  BOOST_REQUIRE(parked);
  BOOST_CHECK_EQUAL(owner.io->fetches(advanceName), 2U);
  // The refetched object does not exist yet and no success was reported.
  BOOST_CHECK(!owner.sessions.back()->terminal());
  BOOST_CHECK_THROW(owner.sessions.back()->terminalResult(), std::logic_error);
  BOOST_CHECK_EQUAL(owner.io->publishedOf("ADVANCE", coordinator).size(), 0U);
  BOOST_CHECK_EQUAL(owner.io->publishedOf("APPLIED", member).size(), 1U);

  const auto drive = driveSessions(owner);
  BOOST_REQUIRE_MESSAGE(!drive.failed, "unexpected rejection: " + drive.failure);
  BOOST_REQUIRE(drive.completed);
  for (const auto& session : owner.sessions) {
    BOOST_CHECK(session->terminal());
    BOOST_CHECK_EQUAL(session->committedVersion(), 1U);
  }
  BOOST_CHECK_EQUAL(owner.io->publishedOf("ADVANCE", coordinator).size(), 1U);
  BOOST_CHECK_EQUAL(owner.io->fetches(advanceName), 2U);
}

BOOST_AUTO_TEST_CASE(LostFinalAcknowledgementIsRefetchedUnderTheSameObjectName)
{
  FixtureDirectory directory;
  const auto fixture = makeFullMlpFixture(directory, "lost-complete", twoMemberShape());
  const auto coordinator = fixture.plan->roles().front();
  const auto member = fixture.plan->roles().back();
  const auto completeName = derivedObjectName(sealedInputEdge(fixture, coordinator, "COMPLETE",
                                                              member), 0, 0);
  FedAvgSessions owner;
  makeSessions(fixture, owner);
  owner.io->failOnce(completeName);

  bool parked = false;
  for (unsigned attempt = 0; attempt < 64 && !parked; ++attempt) {
    for (auto& session : owner.sessions) {
      const auto result = session->advance();
      if (session->role() == coordinator && result.state == NativeTrainingAdvance::Wait &&
          owner.io->fetches(completeName) == 2) {
        parked = true;
        break;
      }
    }
  }
  BOOST_REQUIRE(parked);
  BOOST_CHECK_EQUAL(owner.io->fetches(completeName), 2U);
  // The coordinator must not answer the terminal result before the final
  // acknowledgement is confirmed.
  BOOST_CHECK(!owner.sessions.front()->terminal());
  BOOST_CHECK_THROW(owner.sessions.front()->terminalResult(), std::logic_error);

  const auto drive = driveSessions(owner);
  BOOST_REQUIRE_MESSAGE(!drive.failed, "unexpected rejection: " + drive.failure);
  BOOST_REQUIRE(drive.completed);
  BOOST_CHECK(owner.sessions.front()->terminal());
  BOOST_CHECK_EQUAL(owner.sessions.front()->committedVersion(), 1U);
  BOOST_CHECK_EQUAL(owner.io->publishedOf("COMPLETE", member).size(), 1U);
  BOOST_CHECK_EQUAL(owner.io->fetches(completeName), 2U);
}

BOOST_AUTO_TEST_SUITE_END()

} // namespace ndnsf::di::test
