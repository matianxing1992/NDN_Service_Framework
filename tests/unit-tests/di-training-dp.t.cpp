// Spec 294 T004: multi-replica synchronous data-parallel training.
//
// The cases drive real NativeTrainingSession instances of every sealed role of
// one sealed plan over a real ONNX Runtime training graph, filesystem-backed
// shards and an in-memory DependencyIo double that carries the sealed object
// names.  Expected values come from an independent FP64 loop over the same
// global sample set (tests/fixtures/spec294/training-oracle.hpp) or from the
// published protected objects themselves; no case calls the product aggregator
// or the product optimizer to produce an expected value.
//
// Scope boundary: the double replaces the NDNSF_DATA_V1 transport hop only.  It
// enforces the sealed name, the sealed readers and the reconstruction contract
// (one segment, payload-sized bytes) and models lost, held and tampered
// objects.  It does not sign or verify packets.

#include "tests/boost-test.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeSelectionJsonValues.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-training-session.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/request-work-statistics.hpp"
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
#include "tests/fixtures/spec294/training-session-transport.hpp"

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
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace ndnsf::di::test {
namespace {

using namespace ndnsf::di::training_fixture;

using training_session_fixture::ATTEMPT_EPOCH;
using training_session_fixture::parameterByteSizes;
using training_session_fixture::roleIndexOf;

/** Header of the fixture-owned shard file. */
constexpr char SHARD_FILE_MAGIC[] = "ndnsf-di-training-shard-file-v1";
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

std::string
fileBytes(const std::filesystem::path& path)
{
  std::ifstream input(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(input)),
                     std::istreambuf_iterator<char>());
}

/**
 * Filesystem-backed shard source.  It verifies the stored shard version and the
 * digest over the complete shard file against the admitted identity before it
 * builds a reader, so no sample is read from a substituted or stale shard.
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
// Deterministic sample sets owned by this suite
// ---------------------------------------------------------------------------

/** Global sample set of the MLP cases: 4 features and 3 labels per row. */
std::vector<TrainingSample>
mlpGlobalSamples(std::size_t count)
{
  std::vector<TrainingSample> samples;
  samples.reserve(count);
  for (std::size_t index = 0; index < count; ++index) {
    const auto row = static_cast<double>(index);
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
    (void)row;
    samples.push_back(std::move(sample));
  }
  return samples;
}

/** Global sample set of the scalar cases: one feature and one label per row. */
std::vector<TrainingSample>
scalarGlobalSamples(const std::vector<std::pair<float, float>>& rows)
{
  std::vector<TrainingSample> samples;
  samples.reserve(rows.size());
  for (const auto& [feature, label] : rows)
    samples.push_back(TrainingSample{{feature}, {label}});
  return samples;
}

// ---------------------------------------------------------------------------
// Shape of one synchronous-DP configuration
// ---------------------------------------------------------------------------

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
  bool hierarchical = false;
  TrainingOptimizerKind optimizer = TrainingOptimizerKind::Sgd;
  bool binaryOptimizerDigest = false;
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

// ---------------------------------------------------------------------------
// Sealed plan, program and projected sealed edges
// ---------------------------------------------------------------------------

/** Everything one case needs to admit and drive every sealed role. */
struct DpFixture
{
  std::filesystem::path directory;
  std::string stem;
  std::string requestId;
  DpShape shape;
  TrainingLayout layout;
  TrainingProgram program;
  std::shared_ptr<const NativeTrainingPlanV1> plan;
  std::vector<NativeTrainingRoleBindingV1> bindings;
  std::shared_ptr<FileShardSource> shards;
  std::shared_ptr<NativeModelRunner> trainingRunner;
  std::shared_ptr<NativeModelRunner> predictionRunner;
  std::filesystem::path trainingModelPath;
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
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  output.write(wire.data(), static_cast<std::streamsize>(wire.size()));
  if (!output)
    throw std::runtime_error("failed to write the DP training graph");
}

/**
 * Write the fixture graphs and shards, then seal the plan that matches them.
 *
 * `bucketBytes` is the sealed bucket table of the plan.  The production builder
 * only splits buckets above TRAINING_BUCKET_MAX_BYTES, so a case that needs
 * several buckets seals its own table; every bucket stays a whole number of
 * parameters and the table covers `parameterCount * 4` bytes.
 */
DpFixture
makeDpFixture(const FixtureDirectory& fixture, const std::string& stem,
              const TrainingLayout& layout, const std::vector<std::vector<float>>& initialValues,
              const onnx::ModelProto& trainingModel, const onnx::ModelProto& predictionModel,
              const DpShape& shape, const std::vector<std::uint64_t>& bucketBytes,
              const std::vector<std::vector<TrainingSample>>& roleSamples)
{
  DpFixture result;
  result.stem = stem;
  result.requestId = "/dp-" + stem;
  result.shape = shape;
  result.layout = layout;
  result.directory = fixture.root() / stem;
  std::filesystem::create_directories(result.directory);
  result.trainingModelPath = result.directory / "train.onnx";
  writeModel(result.trainingModelPath, trainingModel);
  writeModel(result.directory / "predict.onnx", predictionModel);

  result.featureWidth = portWidth(layout.input(TRAINING_FEATURES_INPUT));
  result.labelWidth = portWidth(layout.input(TRAINING_LABELS_INPUT));
  result.program = TrainingProgram("train", "predict", layout, initialValues,
                                   nativePlanningDigest(stem + "-frozen-base"));
  result.parameterCount = layout.parameterCount();

  // One immutable shard per role, covered exactly by that role's step ranges.
  TrainingSpec spec;
  spec.mode = TrainingReplicaMode::SyncDp;
  spec.hierarchical = shape.hierarchical;
  spec.binaryOptimizerDigest = shape.binaryOptimizerDigest;
  spec.replicas = shape.replicas;
  spec.accumulation = shape.accumulation;
  spec.maxResultBytes = 64ULL << 20;
  spec.optimizer.kind = shape.optimizer;
  spec.optimizer.learningRate = shape.learningRate;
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
  for (std::uint64_t step = 0; step < shape.steps; ++step) {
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
  result.trainingRunner = createOnnxRunner(result.trainingModelPath, result.trainingInputs,
                                           result.trainingOutputs, "training-output");
  result.predictionRunner = createOnnxRunner(result.directory / "predict.onnx",
                                             result.predictionInputs, result.predictionOutputs,
                                             "prediction-output");
  return result;
}

training_session_fixture::Projection
projection(const DpFixture& fixture)
{
  return {*fixture.plan, fixture.requestId, fixture.bindings.front().planDigest};
}

const NativeTrainingPlanEdgeV1&
sealedPlanEdge(const DpFixture& fixture, const std::string& kind, const std::string& writer)
{
  for (const auto& edge : fixture.plan->edges)
    if (edge.operationKind == kind && edge.writers.front() == writer)
      return edge;
  throw std::invalid_argument("training plan has no sealed edge for " + kind + "/" + writer);
}

/** The sealed projected edge one role writes for one kind. */
DependencyEdge
sealedOutputEdge(const DpFixture& fixture, const std::string& role, const std::string& kind)
{
  const auto& sealed = sealedPlanEdge(fixture, kind, role);
  return makeSealedTrainingEdge(projection(fixture), sealed, sealed.readers.front());
}

/** The sealed projected edge one role reads for one kind and writer. */
DependencyEdge
sealedInputEdge(const DpFixture& fixture, const std::string& role, const std::string& kind,
                const std::string& writer)
{
  return makeSealedTrainingEdge(projection(fixture), sealedPlanEdge(fixture, kind, writer), role);
}

/** The sealed object name one reader instantiates for one step and bucket. */
std::string
derivedObjectName(const DependencyEdge& sealed, std::uint64_t step, std::uint64_t bucket)
{
  return deriveTrainingObjectEdge(sealed, step, bucket).plannedDataName;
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
 * its writer published), the sealed readers (a reader outside `consumerRoles`
 * is refused) and the reconstruction contract of the protected dependency path
 * (one segment whose bytes are the payload).  A case can hold an object to
 * deliver it later in another order, drop it, fail its first read once, or
 * rewrite the object a specific reader receives.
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
    ++m_publishes[name];
    m_objects[name] = bundle;
    m_published.push_back(PublishedObject{name, edge.operationKind, edge.producerRole,
                                          edge.microbatch, bundle});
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
  std::map<std::pair<std::string, std::string>, Rewrite> m_rewrites;
  std::set<std::string> m_hold;
  std::set<std::string> m_drop;
  std::set<std::string> m_failOnce;
  std::vector<std::string> m_deliveries;
  std::vector<PublishedObject> m_published;
};

/** Rewrite one published training object for a specific reader. */
TensorBundle
rewriteTrainingObject(const TensorBundle& bundle, const std::string& kind,
                      const std::function<void(TrainingObjectFacts&)>& mutateFacts,
                      const std::function<void(std::vector<float>&)>& mutateValues = {})
{
  const auto admission = admitTrainingObject(bundle, kind);
  auto facts = admission.facts;
  std::vector<float> values;
  if (kind == "GRADIENT") {
    for (const auto& tensor : admission.tensors) {
      if (tensor.name != trainingObjectValueTensorName(bundle.name)) continue;
      values.resize(tensor.payload.size() / sizeof(float));
      std::memcpy(values.data(), tensor.payload.data(), tensor.payload.size());
    }
    if (values.size() != facts.elementCount)
      throw std::runtime_error("rewritten training object lost its values");
    if (mutateValues) mutateValues(values);
    facts.bucketDigest = trainingValueDigest(values);
  }
  if (mutateFacts) mutateFacts(facts);
  return encodeTrainingObject(bundle.name, facts, values);
}

// ---------------------------------------------------------------------------
// Sessions and the round-robin driver
// ---------------------------------------------------------------------------

/** Every admitted role of one case, its progress log and the shared transport. */
struct DpSessions
{
  using ProgressLogs = std::vector<std::vector<NativeTrainingProgressReport>>;

  std::shared_ptr<MemoryDependencyIo> io = std::make_shared<MemoryDependencyIo>();
  std::vector<std::shared_ptr<NativeTrainingSession>> sessions;
  // Shared and never copied: the progress sink of a session owns a reference to
  // this log, so the log must not move with the owner.
  std::shared_ptr<ProgressLogs> reports = std::make_shared<ProgressLogs>();

  DpSessions() = default;
  DpSessions(const DpSessions&) = delete;
  DpSessions& operator=(const DpSessions&) = delete;
  DpSessions(DpSessions&&) = delete;
  DpSessions& operator=(DpSessions&&) = delete;

  ~DpSessions()
  {
    // No reader may stay parked on an unsettled read when a session is destroyed.
    io->settleAll();
  }
};

std::shared_ptr<NativeTrainingSession>
makeSession(const DpFixture& fixture, std::uint64_t roleIndex, DpSessions& owner)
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
  admission.adapterId = "onnxruntime-cpu";
  admission.trainingRunner = fixture.trainingRunner;
  admission.shards = fixture.shards;
  auto session = std::make_shared<NativeTrainingSession>(std::move(admission));
  // The sink owns a reference to the shared log, so the log address is stable
  // for the whole life of the session.
  const auto logs = owner.reports;
  session->setProgressSink([logs, index] (const NativeTrainingProgressReport& report) {
    (*logs)[index].push_back(report);
  });
  if (fixture.plan->spec.replicas > 1)
    session->attachTransport(makeTransport(projection(fixture), roleIndex, owner.io,
                                           "dp-session-" + fixture.stem));
  return session;
}

/** Build one session per sealed role of the fixture into `owner`. */
void
makeSessions(const DpFixture& fixture, DpSessions& owner)
{
  owner.reports->resize(static_cast<std::size_t>(fixture.shape.replicas));
  for (std::uint64_t role = 0; role < fixture.shape.replicas; ++role)
    owner.sessions.push_back(makeSession(fixture, role, owner));
}

/** Outcome of one round-robin drive of every sealed role. */
struct DpDrive
{
  bool completed = false;
  bool failed = false;
  std::string failure;
  std::string failedRole;
  std::map<std::string, std::string> lastWaitKind;
  unsigned advances = 0;
};

/** Advance every role until all of them are terminal or one of them fails. */
DpDrive
driveSessions(std::vector<std::shared_ptr<NativeTrainingSession>>& sessions,
              unsigned bound = 4096)
{
  DpDrive drive;
  std::vector<bool> done(sessions.size(), false);
  for (unsigned round = 0; round < bound; ++round) {
    bool pending = false;
    for (std::size_t index = 0; index < sessions.size(); ++index) {
      if (done[index]) continue;
      try {
        const auto result = sessions[index]->advance();
        ++drive.advances;
        if (result.state == NativeTrainingAdvance::Wait)
          drive.lastWaitKind[sessions[index]->role()] = result.waitKind;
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

/** Facts of one published protected object, decoded from its control tensor. */
TrainingObjectFacts
publishedFacts(const PublishedObject& object)
{
  return admitTrainingObject(object.bundle, object.kind).facts;
}

/** Float32 values of one published gradient bucket. */
std::vector<float>
publishedValues(const PublishedObject& object)
{
  const auto admission = admitTrainingObject(object.bundle, object.kind);
  std::vector<float> values;
  for (const auto& tensor : admission.tensors) {
    if (tensor.name != trainingObjectValueTensorName(object.bundle.name)) continue;
    values.resize(tensor.payload.size() / sizeof(float));
    std::memcpy(values.data(), tensor.payload.data(), tensor.payload.size());
  }
  return values;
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

bool
contains(const std::string& text, const std::string& part)
{
  return text.find(part) != std::string::npos;
}

// ---------------------------------------------------------------------------
// Independent FP64 centralized reference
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

enum class UpdateVariant { EXACT, ONLY_B, SKIP_BATCH, APPLY_TWICE };

/**
 * Centralized reference: one FP64 loop over the global sample set, one summed
 * gradient per global step, one division by the step's total valid samples and
 * one plain SGD update.  It never calls the product aggregator or optimizer.
 */
std::vector<double>
centralMlpReference(bool lora, const std::vector<TrainingSample>& global,
                    const std::vector<double>& initial, std::uint64_t steps,
                    std::uint64_t batch, double learningRate,
                    UpdateVariant variant = UpdateVariant::EXACT)
{
  auto theta = initial;
  for (std::uint64_t step = 0; step < steps; ++step) {
    if (variant == UpdateVariant::SKIP_BATCH && step == 1)
      continue;
    const auto rows = oracleBatch(global, step * batch, batch);
    const auto reference = lora ? loraMlpReference(theta) : fullMlpReference(theta);
    const auto effective = mlpGradient(reference, rows.features, rows.labels, rows.mask, rows.rows);
    const auto gradient = lora
      ? mlpLoraGradient(effective, std::vector<double>(theta.begin(), theta.begin() + 4),
                        std::vector<double>(theta.begin() + 4, theta.begin() + 10),
                        std::vector<double>(theta.begin() + 10, theta.begin() + 16),
                        std::vector<double>(theta.begin() + 16, theta.begin() + 19))
      : effective;
    auto flat = flattenMlpGradient(gradient);
    for (auto& value : flat)
      value /= static_cast<double>(rows.rows);
    for (std::size_t index = 0; index < theta.size(); ++index) {
      if (variant == UpdateVariant::ONLY_B && (index < 4 || (index >= 10 && index < 16)))
        continue;
      theta[index] = sgdUpdate(theta[index], flat[index], learningRate);
      if (variant == UpdateVariant::APPLY_TWICE && step == 1)
        theta[index] = sgdUpdate(theta[index], flat[index], learningRate);
    }
  }
  return theta;
}

/** Centralized scalar reference over the same global sample set. */
std::vector<double>
centralScalarReference(const std::vector<TrainingSample>& global,
                       const std::vector<double>& initial, std::uint64_t steps,
                       std::uint64_t batch, double learningRate)
{
  auto theta = initial;
  for (std::uint64_t step = 0; step < steps; ++step) {
    std::vector<std::pair<double, double>> rows;
    for (std::uint64_t index = 0; index < batch; ++index) {
      const auto& sample = global[static_cast<std::size_t>(step * batch + index)];
      rows.emplace_back(static_cast<double>(sample.features.front()),
                        static_cast<double>(sample.labels.front()));
    }
    const auto reference = dpAggregate({scalarBatchReference(theta.front(), rows)});
    theta.front() = sgdUpdate(theta.front(), reference.gradient, learningRate);
  }
  return theta;
}

std::vector<double>
mlpPredictions(bool lora, const std::vector<double>& theta,
               const std::vector<double>& probeFeatures, std::size_t rows)
{
  const auto reference = lora ? loraMlpReference(theta) : fullMlpReference(theta);
  return mlpPredictReference(reference, probeFeatures, rows);
}

std::vector<double>
probeFeatures(const std::vector<TrainingSample>& global, std::size_t rows)
{
  std::vector<double> features;
  for (std::size_t row = 0; row < rows; ++row)
    for (const auto value : global[row].features)
      features.push_back(static_cast<double>(value));
  return features;
}

/** Predictions of one committed parameter vector through the real graph. */
std::vector<float>
productPredictions(const DpFixture& fixture, const std::vector<float>& parameters,
                   const std::vector<float>& features, std::size_t rows)
{
  TrainingLocalExecutor executor(fixture.program, fixture.trainingRunner,
                                 fixture.plan->spec.optimizer, fixture.predictionRunner);
  TrainingLocalState state;
  state.parameters = parameters;
  return executor.predict(state, features, rows);
}

// ---------------------------------------------------------------------------
// Configurations shared by several cases
// ---------------------------------------------------------------------------

/** Full-parameter MLP program of one case. */
DpFixture
makeFullMlpFixture(const FixtureDirectory& fixture, const std::string& stem, const DpShape& shape,
                   const std::vector<TrainingSample>& global)
{
  return makeDpFixture(fixture, stem, mlpLayout(false), mlpInitialValues(false),
                       mlpTrainingModel(false), mlpPredictionModel(false), shape,
                       {96, 24, 72, 12}, splitGlobalSamples(global, shape));
}

/** LoRA MLP program of one case. */
DpFixture
makeLoraMlpFixture(const FixtureDirectory& fixture, const std::string& stem, const DpShape& shape,
                   const std::vector<TrainingSample>& global)
{
  return makeDpFixture(fixture, stem, mlpLayout(true), mlpInitialValues(true),
                       mlpTrainingModel(true), mlpPredictionModel(true), shape,
                       {16, 24, 24, 12}, splitGlobalSamples(global, shape));
}

/** Two-role full-parameter configuration used by the delivery and failure cases. */
DpFixture
makeTwoRoleFixture(const FixtureDirectory& fixture, const std::string& stem)
{
  const auto global = mlpGlobalSamples(9);
  DpShape shape;
  shape.replicas = 2;
  shape.steps = 1;
  shape.roleStepCounts = {3, 6};
  shape.batchRows = 2;
  shape.accumulation = 4;
  shape.learningRate = 0.05;
  return makeFullMlpFixture(fixture, stem, shape, global);
}

} // namespace

BOOST_AUTO_TEST_SUITE(DiTrainingDp)

// ---------------------------------------------------------------------------
// The hand-computable two-role example of the Spec
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(DpTwoRoleScalarExampleMatchesTheCentralizedReference)
{
  // data-model.md: y_hat = w x, loss = (y_hat - y)^2 / 2, w = 0, lr = 0.1;
  // role A holds (1,1), role B holds three (1,3), local batch 1, K = 3.
  // DP gives w = 0.25 and mean loss 3.5; averaging the two role means would
  // give 0.2.
  const auto global = scalarGlobalSamples({{1.0f, 1.0f}, {1.0f, 3.0f}, {1.0f, 3.0f}, {1.0f, 3.0f}});
  DpShape shape;
  shape.replicas = 2;
  shape.steps = 1;
  shape.roleStepCounts = {1, 3};
  shape.batchRows = 1;
  shape.accumulation = 3;
  shape.learningRate = 0.1;

  FixtureDirectory directory;
  const auto fixture = makeDpFixture(directory, "scalar-example", scalarLayout(), {{0.0f}},
                                     scalarTrainingModel(), scalarPredictionModel(), shape, {4},
                                     splitGlobalSamples(global, shape));
  DpSessions owner;
  makeSessions(fixture, owner);
  BOOST_REQUIRE_EQUAL(owner.sessions.size(), 2U);

  const auto drive = driveSessions(owner.sessions);
  BOOST_REQUIRE_MESSAGE(!drive.failed, "unexpected rejection: " + drive.failure);
  BOOST_REQUIRE(drive.completed);

  const auto reference = centralScalarReference(global, {0.0}, 1, 4, 0.1);
  BOOST_CHECK_CLOSE(reference.front(), 0.25, 1e-9);

  for (const auto& session : owner.sessions) {
    BOOST_CHECK(session->terminal());
    BOOST_CHECK_EQUAL(session->committedVersion(), 1U);
    const auto parameters = resultParameters(*session);
    BOOST_REQUIRE_EQUAL(parameters.size(), 1U);
    // The whole example is exact in FP32: -1 + -9 = -10, divided once by 4.
    BOOST_CHECK_EQUAL(parameters.front(), 0.25f);
    BOOST_CHECK_CLOSE(static_cast<double>(parameters.front()), reference.front(), 1e-5);
  }
  const auto result = resultJson(*owner.sessions.front());
  BOOST_CHECK_EQUAL(result.at("final_version").get<std::uint64_t>(), 1U);
  BOOST_CHECK_EQUAL(result.at("member_count").get<std::uint64_t>(), 2U);

  // The published contributions carry the raw sums, never a per-role mean.
  const auto first = owner.io->publishedObject("GRADIENT", "trainer-0", 0);
  const auto second = owner.io->publishedObject("GRADIENT", "trainer-1", 0);
  const auto firstFacts = publishedFacts(first);
  const auto secondFacts = publishedFacts(second);
  BOOST_CHECK_EQUAL(firstFacts.validSamples, 1U);
  BOOST_CHECK_EQUAL(secondFacts.validSamples, 3U);
  BOOST_CHECK_CLOSE(firstFacts.lossSum, 0.5, 1e-6);
  BOOST_CHECK_CLOSE(secondFacts.lossSum, 13.5, 1e-6);
  BOOST_CHECK_EQUAL(publishedValues(first).front(), -1.0f);
  BOOST_CHECK_EQUAL(publishedValues(second).front(), -9.0f);

  // The decision divides once by the total valid sample count.
  const auto decision = publishedFacts(owner.io->publishedObject("DECISION", "trainer-0"));
  BOOST_CHECK_EQUAL(decision.totalValidSamples, 4U);
  BOOST_CHECK_EQUAL(decision.version, 1U);
  BOOST_CHECK_EQUAL(decision.decision, std::string("commit"));
  const double loss = (firstFacts.lossSum + secondFacts.lossSum) / 4.0;
  BOOST_CHECK_CLOSE(loss, 3.5, 1e-9);

  // The wrong mean-of-means result must stay clearly distinguishable.
  const double roleMeanA = static_cast<double>(publishedValues(first).front()) /
                           static_cast<double>(firstFacts.validSamples);
  const double roleMeanB = static_cast<double>(publishedValues(second).front()) /
                           static_cast<double>(secondFacts.validSamples);
  const double wrongW = sgdUpdate(0.0, 0.5 * (roleMeanA + roleMeanB), 0.1);
  BOOST_CHECK_CLOSE(wrongW, 0.2, 1e-9);
  BOOST_CHECK(std::abs(static_cast<double>(resultParameters(*owner.sessions.front()).front()) -
                       wrongW) > 0.04);
}

// ---------------------------------------------------------------------------
// Equal global batch across DP-1, DP-2 and DP-4
// ---------------------------------------------------------------------------

static void
checkGlobalBatchAcrossReplicas(bool lora)
{
  // Preserve the original 12-row full-parameter case. LoRA uses the installed
  // matrix: four adjacent ranges of 1, 2, 3 and 4 rows, with K=5.
  const std::uint64_t rows = lora ? 10 : 12;
  const auto global = mlpGlobalSamples(4 * rows);
  const auto initial = flattenInitial(mlpInitialValues(lora));
  const auto reference = centralMlpReference(lora, global, initial, 4, rows, 0.05);
  const auto referencePredictions = mlpPredictions(lora, reference, probeFeatures(global, 4), 4);

  const auto makeShape = [lora] (std::uint64_t replicas, std::vector<std::uint64_t> counts) {
    DpShape shape;
    shape.replicas = replicas;
    shape.steps = 4;
    shape.roleStepCounts = std::move(counts);
    shape.batchRows = 2;
    shape.accumulation = lora ? 5 : 6;
    shape.learningRate = 0.05;
    return shape;
  };

  FixtureDirectory directory;
  const auto makeFixture = lora ? makeLoraMlpFixture : makeFullMlpFixture;
  const auto dp1 = makeFixture(directory, "dp1", makeShape(1, {rows}), global);
  const auto dp2 = makeFixture(directory, "dp2", lora ? makeShape(2, {3, 7})
                                                     : makeShape(2, {7, 5}), global);
  const auto dp4 = makeFixture(directory, "dp4", lora ? makeShape(4, {1, 2, 3, 4})
                                                     : makeShape(4, {5, 4, 2, 1}), global);

  std::vector<std::vector<float>> results;
  std::vector<std::vector<float>> predictions;
  for (const auto* fixture : {&dp1, &dp2, &dp4}) {
    DpSessions owner;
    makeSessions(*fixture, owner);
    const auto statistics = std::make_shared<NativeWorkStatistics>();
    owner.sessions.front()->setWorkStatistics(statistics);
    const auto drive = driveSessions(owner.sessions);
    BOOST_REQUIRE_MESSAGE(!drive.failed, "unexpected rejection: " + drive.failure);
    BOOST_REQUIRE(drive.completed);
    const auto snapshot = statistics->snapshot();
    BOOST_REQUIRE(snapshot.phaseComplete);
    BOOST_CHECK_EQUAL(snapshot.activeSpans, 0U);
    for (const auto* name : {"training-shard", "training-update", "training-parameter-digest"})
      BOOST_CHECK_EQUAL(snapshot.phases.at(name).calls, 4U);
    BOOST_CHECK_EQUAL(snapshot.phases.count("training-ready-optimizer-digest"), 0U);
    BOOST_CHECK_EQUAL(snapshot.phases.count("training-result-optimizer-digest"), 0U);
    if (owner.sessions.size() == 1)
      BOOST_CHECK_EQUAL(snapshot.phases.count("training-reduce"), 0U);
    else
      BOOST_CHECK_EQUAL(snapshot.phases.at("training-reduce").calls, 4U);
    for (const auto& session : owner.sessions) {
      BOOST_CHECK(session->terminal());
      BOOST_CHECK_EQUAL(session->committedVersion(), 4U);
    }
    const auto parameters = resultParameters(*owner.sessions.front());
    BOOST_REQUIRE_EQUAL(parameters.size(), static_cast<std::size_t>(fixture->parameterCount));
    BOOST_CHECK_SMALL(maxViolation(parameters, reference, 5e-5, 5e-4), 1e-9);
    results.push_back(parameters);

    const auto productLogits = productPredictions(*fixture, parameters,
      [&global] {
        std::vector<float> features;
        for (std::size_t row = 0; row < 4; ++row)
          for (const auto value : global[row].features)
            features.push_back(value);
        return features;
      }(), 4);
    BOOST_REQUIRE_EQUAL(productLogits.size(), referencePredictions.size());
    BOOST_CHECK_SMALL(maxViolation(productLogits, referencePredictions, 5e-5, 5e-4), 1e-9);
    predictions.push_back(productLogits);

    const auto result = resultJson(*owner.sessions.front());
    BOOST_CHECK_EQUAL(result.at("final_version").get<std::uint64_t>(), 4U);
    BOOST_CHECK_EQUAL(result.at("member_count").get<std::uint64_t>(), fixture->shape.replicas);

    // Every microbatch of every step was accumulated; no tail batch was dropped.
    const auto& last = (*owner.reports).front().back();
    const auto details = nativeParseJson(last.details);
    const auto expectedBatches = fixture->shape.steps *
      ((fixture->shape.roleStepCounts.front() + fixture->shape.batchRows - 1) /
       fixture->shape.batchRows);
    BOOST_CHECK_EQUAL(details.at("local_batch").get<std::uint64_t>(), expectedBatches);
    BOOST_CHECK_EQUAL(details.at("local_valid_samples").get<std::uint64_t>(),
                      fixture->shape.steps * fixture->shape.roleStepCounts.front());
    BOOST_CHECK_EQUAL(details.at("completed").get<std::uint64_t>(), 4U);
    BOOST_CHECK_EQUAL(details.at("total").get<std::uint64_t>(), 4U);
  }

  // The three degrees agree with each other, not only with the reference.
  BOOST_CHECK_SMALL(maxDifference(results[0], results[1]), 5e-5);
  BOOST_CHECK_SMALL(maxDifference(results[0], results[2]), 5e-5);
  BOOST_CHECK_SMALL(maxDifference(predictions[0], predictions[1]), 5e-5);
  BOOST_CHECK_SMALL(maxDifference(predictions[0], predictions[2]), 5e-5);

  // The update really moved the parameters away from the sealed initial values.
  const auto initialFlat = std::vector<float>(initial.begin(), initial.end());
  BOOST_CHECK(maxDifference(results[2], initialFlat) > 1e-3);
  if (lora) {
    // The short run's A updates are smaller than the accumulated FP32
    // tolerance. Check that both A tensors actually moved, independently
    // of the numerical bound, and reject a B-only run by that same check.
    const auto movedBothA = [&initialFlat] (const auto& state) {
      return !std::equal(initialFlat.begin(), initialFlat.begin() + 4, state.begin()) &&
             !std::equal(initialFlat.begin() + 10, initialFlat.begin() + 16, state.begin() + 10);
    };
    const auto onlyB = centralMlpReference(true, global, initial, 4, rows, 0.05,
                                           UpdateVariant::ONLY_B);
    BOOST_CHECK(!movedBothA(onlyB));
    for (const auto& actual : results)
      BOOST_CHECK(movedBothA(actual));
    for (const auto variant : {UpdateVariant::SKIP_BATCH, UpdateVariant::APPLY_TWICE}) {
      const auto incorrect = centralMlpReference(true, global, initial, 4, rows, 0.05, variant);
      for (const auto& actual : results)
        BOOST_CHECK_GT(maxViolation(actual, incorrect, 5e-5, 5e-4), 1.0);
    }
  }
}

// ---------------------------------------------------------------------------
// Full parameters and LoRA each match a central FP64 run across all degrees.

BOOST_AUTO_TEST_CASE(EqualGlobalBatchAcrossDpOneTwoAndFourMatchesTheCentralizedReference)
{
  checkGlobalBatchAcrossReplicas(false);
}

BOOST_AUTO_TEST_CASE(LoraEqualGlobalBatchAcrossDpOneTwoAndFourMatchesTheCentralizedReference)
{
  checkGlobalBatchAcrossReplicas(true);
}

// ---------------------------------------------------------------------------
// LoRA program and frozen base
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(LoraProgramMovesOnlyTheTrainableFactors)
{
  const auto global = mlpGlobalSamples(24);
  const auto initial = flattenInitial(mlpInitialValues(true));
  DpShape shape;
  shape.replicas = 2;
  shape.steps = 2;
  shape.roleStepCounts = {7, 5};
  shape.batchRows = 2;
  shape.accumulation = 4;
  shape.learningRate = 0.05;

  FixtureDirectory directory;
  const auto fixture = makeLoraMlpFixture(directory, "lora", shape, global);
  const auto modelBefore = fileBytes(fixture.trainingModelPath);
  BOOST_REQUIRE(!modelBefore.empty());

  DpSessions owner;
  makeSessions(fixture, owner);
  const auto drive = driveSessions(owner.sessions);
  BOOST_REQUIRE_MESSAGE(!drive.failed, "unexpected rejection: " + drive.failure);
  BOOST_REQUIRE(drive.completed);

  const auto reference = centralMlpReference(true, global, initial, 2, 12, 0.05);
  for (const auto& session : owner.sessions) {
    BOOST_CHECK(session->terminal());
    BOOST_CHECK_EQUAL(session->committedVersion(), 2U);
    const auto parameters = resultParameters(*session);
    BOOST_REQUIRE_EQUAL(parameters.size(), static_cast<std::size_t>(fixture.parameterCount));
    BOOST_CHECK_SMALL(maxViolation(parameters, reference, 5e-5, 5e-4), 1e-9);
  }

  // The result carries exactly the four trainable LoRA factors, in layout order.
  const auto table = resultJson(*owner.sessions.front()).at("parameters");
  BOOST_REQUIRE_EQUAL(table.size(), 4U);
  BOOST_CHECK_EQUAL(table[0].at("name").get<std::string>(), std::string("A1"));
  BOOST_CHECK_EQUAL(table[1].at("name").get<std::string>(), std::string("B1"));
  BOOST_CHECK_EQUAL(table[2].at("name").get<std::string>(), std::string("A2"));
  BOOST_CHECK_EQUAL(table[3].at("name").get<std::string>(), std::string("B2"));

  // The trainable factors moved and the frozen base bytes did not.
  const auto initialFlat = std::vector<float>(initial.begin(), initial.end());
  BOOST_CHECK(maxDifference(resultParameters(*owner.sessions.front()), initialFlat) > 1e-3);
  BOOST_CHECK_EQUAL(fileBytes(fixture.trainingModelPath), modelBefore);

  onnx::ModelProto model;
  BOOST_REQUIRE(model.ParseFromString(modelBefore));
  const auto initializer = [&model] (const std::string& name) -> const onnx::TensorProto* {
    for (const auto& entry : model.graph().initializer())
      if (entry.name() == name) return &entry;
    return nullptr;
  };
  const auto* base = initializer("W0_1");
  BOOST_REQUIRE(base != nullptr);
  BOOST_REQUIRE_EQUAL(base->dims_size(), 2);
  BOOST_CHECK_EQUAL(base->dims(0), 4);
  BOOST_CHECK_EQUAL(base->dims(1), 6);
  const auto frozen = mlpFrozenW1();
  BOOST_REQUIRE_EQUAL(static_cast<std::size_t>(base->float_data_size()), frozen.size());
  for (std::size_t index = 0; index < frozen.size(); ++index)
    BOOST_CHECK_EQUAL(base->float_data(static_cast<int>(index)), frozen[index]);
  BOOST_CHECK_EQUAL(fixture.program.frozenBaseDigest(), fixture.plan->frozenBaseDigest);

  // Predictions of the trained factors agree with the centralized reference.
  const auto referencePredictions = mlpPredictions(true, reference, probeFeatures(global, 4), 4);
  std::vector<float> features;
  for (std::size_t row = 0; row < 4; ++row)
    for (const auto value : global[row].features)
      features.push_back(value);
  const auto productLogits = productPredictions(fixture, resultParameters(*owner.sessions.front()),
                                                features, 4);
  BOOST_REQUIRE_EQUAL(productLogits.size(), referencePredictions.size());
  BOOST_CHECK_SMALL(maxViolation(productLogits, referencePredictions, 5e-5, 5e-4), 1e-9);
}

// ---------------------------------------------------------------------------
// Gradient accumulation
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(GradientAccumulationSumsEveryMicrobatchWithoutPerBatchMeans)
{
  // batchRows = 1 forces one microbatch per sample; K = 5 covers every role.
  const auto global = scalarGlobalSamples({
    {1.0f, 1.0f}, {2.0f, 1.0f}, {1.0f, 2.0f}, {2.0f, 2.0f}, {1.0f, 3.0f},
    {1.0f, 1.0f}, {2.0f, 1.0f}, {1.0f, 2.0f}, {2.0f, 2.0f}, {1.0f, 3.0f}});
  DpShape shape;
  shape.replicas = 2;
  shape.steps = 2;
  shape.roleStepCounts = {3, 2};
  shape.batchRows = 1;
  shape.accumulation = 5;
  shape.learningRate = 0.05;

  FixtureDirectory directory;
  const auto fixture = makeDpFixture(directory, "accumulation", scalarLayout(), {{0.0f}},
                                     scalarTrainingModel(), scalarPredictionModel(), shape, {4},
                                     splitGlobalSamples(global, shape));
  DpSessions owner;
  makeSessions(fixture, owner);
  const auto drive = driveSessions(owner.sessions);
  BOOST_REQUIRE_MESSAGE(!drive.failed, "unexpected rejection: " + drive.failure);
  BOOST_REQUIRE(drive.completed);

  const auto reference = centralScalarReference(global, {0.0}, 2, 5, 0.05);
  for (const auto& session : owner.sessions) {
    const auto parameters = resultParameters(*session);
    BOOST_REQUIRE_EQUAL(parameters.size(), 1U);
    BOOST_CHECK_CLOSE(static_cast<double>(parameters.front()), reference.front(), 1e-5);
    BOOST_CHECK_EQUAL(session->committedVersion(), 2U);
  }

  // Each published contribution is the raw sum over the role's whole step range.
  const auto firstRound = owner.io->publishedOf("GRADIENT", "trainer-0", 0);
  const auto secondRound = owner.io->publishedOf("GRADIENT", "trainer-1", 0);
  BOOST_REQUIRE_EQUAL(firstRound.size(), 2U);
  BOOST_REQUIRE_EQUAL(secondRound.size(), 2U);
  const auto first = publishedFacts(firstRound.front());
  const auto second = publishedFacts(secondRound.front());
  BOOST_CHECK_EQUAL(first.validSamples, 3U);
  BOOST_CHECK_EQUAL(second.validSamples, 2U);
  const auto decisions = owner.io->publishedOf("DECISION", "trainer-0", 0);
  BOOST_REQUIRE_EQUAL(decisions.size(), 2U);
  BOOST_CHECK_EQUAL(publishedFacts(decisions.front()).totalValidSamples, 5U);
  BOOST_CHECK_EQUAL(publishedFacts(decisions.back()).totalValidSamples, 5U);

  // Every microbatch ran: three plus two per global step, over two steps.
  const auto role0 = nativeParseJson((*owner.reports)[0].back().details);
  const auto role1 = nativeParseJson((*owner.reports)[1].back().details);
  BOOST_CHECK_EQUAL(role0.at("local_batch").get<std::uint64_t>(), 6U);
  BOOST_CHECK_EQUAL(role1.at("local_batch").get<std::uint64_t>(), 4U);
  BOOST_CHECK_EQUAL(role0.at("local_valid_samples").get<std::uint64_t>(), 6U);
  BOOST_CHECK_EQUAL(role1.at("local_valid_samples").get<std::uint64_t>(), 4U);

  // The second step started from the committed version, not from the initial
  // values: the two published rounds differ.
  BOOST_CHECK(publishedValues(firstRound[0]).front() != publishedValues(firstRound[1]).front());
}

// ---------------------------------------------------------------------------
// Aggregation rules
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(AggregationSumsInSealedRoleOrderAndDividesOnce)
{
  // Three roles over four buckets: the writer's counts must be added once
  // across its buckets, and the buckets must be summed in sealed role order.
  const auto global = mlpGlobalSamples(9);
  DpShape shape;
  shape.replicas = 3;
  shape.steps = 1;
  shape.roleStepCounts = {4, 3, 2};
  shape.batchRows = 2;
  shape.accumulation = 2;
  shape.learningRate = 0.05;

  FixtureDirectory directory;
  const auto fixture = makeFullMlpFixture(directory, "aggregation", shape, global);
  DpSessions owner;
  makeSessions(fixture, owner);
  const auto drive = driveSessions(owner.sessions);
  BOOST_REQUIRE_MESSAGE(!drive.failed, "unexpected rejection: " + drive.failure);
  BOOST_REQUIRE(drive.completed);

  const auto roles = fixture.plan->roles();
  BOOST_REQUIRE_EQUAL(roles.size(), 3U);

  // One logical source publication per writer per bucket.
  for (const auto& role : roles) {
    for (std::uint64_t bucket = 0; bucket < 4; ++bucket) {
      const auto name = derivedObjectName(sealedOutputEdge(fixture, role, "GRADIENT"), 0, bucket);
      BOOST_CHECK_EQUAL(owner.io->publishes(name), 1U);
      BOOST_CHECK_EQUAL(owner.io->publishedOf("GRADIENT", role, bucket).size(), 1U);
    }
  }

  // Every member committed the same candidate digest and the same version.
  const auto decision = publishedFacts(owner.io->publishedObject("DECISION", "trainer-0"));
  BOOST_CHECK_EQUAL(decision.version, 1U);
  BOOST_CHECK_EQUAL(decision.totalValidSamples, 9U);
  BOOST_CHECK(decision.members == roles);
  for (const auto& role : roles) {
    if (role == "trainer-0") continue;
    const auto ready = publishedFacts(owner.io->publishedObject("READY", role));
    BOOST_CHECK_EQUAL(ready.candidateDigest, decision.candidateDigest);
    BOOST_CHECK_EQUAL(ready.validSamples,
                      shape.roleStepCounts[static_cast<std::size_t>(roleIndexOf(*fixture.plan,
                                                                                role))]);
    const auto applied = publishedFacts(owner.io->publishedObject("APPLIED", role));
    BOOST_CHECK_EQUAL(applied.candidateDigest, decision.candidateDigest);
    BOOST_CHECK_EQUAL(applied.version, 1U);
  }
  const auto advance = publishedFacts(owner.io->publishedObject("ADVANCE", "trainer-0"));
  BOOST_CHECK_EQUAL(advance.candidateDigest, decision.candidateDigest);
  BOOST_CHECK_EQUAL(advance.version, 1U);
  BOOST_CHECK_EQUAL(advance.final, true);
  for (const auto& session : owner.sessions) {
    BOOST_CHECK_EQUAL(session->committedVersion(), 1U);
    BOOST_CHECK(session->terminal());
  }

  // Independent re-implementation of the aggregation rule in FP32, in sealed
  // role order, with exactly one division by the total valid sample count.
  const auto bucketLayout = makeTrainingBucketLayout(fixture.plan->bucketBytes,
                                                     fixture.parameterCount);
  BOOST_REQUIRE_EQUAL(bucketLayout.bucketCount(), 4U);
  std::vector<float> total(static_cast<std::size_t>(fixture.parameterCount), 0.0f);
  for (std::uint64_t bucket = 0; bucket < bucketLayout.bucketCount(); ++bucket) {
    const auto offset = static_cast<std::size_t>(bucketLayout.offsets[static_cast<std::size_t>(bucket)]);
    const auto count = static_cast<std::size_t>(bucketLayout.counts[static_cast<std::size_t>(bucket)]);
    bool first = true;
    for (const auto& role : roles) {
      const auto values = publishedValues(owner.io->publishedObject("GRADIENT", role, bucket));
      BOOST_REQUIRE_EQUAL(values.size(), count);
      for (std::size_t index = 0; index < count; ++index) {
        if (first)
          total[offset + index] = values[index];
        else
          total[offset + index] += values[index];
      }
      first = false;
    }
  }
  const auto initial = flattenInitial(mlpInitialValues(false));
  std::vector<float> expected(initial.begin(), initial.end());
  for (std::size_t index = 0; index < expected.size(); ++index) {
    const auto gradient = static_cast<float>(static_cast<double>(total[index]) / 9.0);
    expected[index] = static_cast<float>(static_cast<double>(expected[index]) -
                                         shape.learningRate * static_cast<double>(gradient));
  }
  const auto committed = resultParameters(*owner.sessions.front());
  BOOST_REQUIRE_EQUAL(committed.size(), expected.size());
  // Bitwise equality: a different summation order or a second division would
  // change the last bits of the FP32 sum.
  BOOST_CHECK_MESSAGE(committed == expected,
                      "aggregation differs from the sealed-order single division");
  BOOST_CHECK(maxDifference(committed, expected) == 0.0);

  // The counts of one writer were added once, not once per bucket.
  std::uint64_t samples = 0;
  for (const auto& role : roles)
    samples += publishedFacts(owner.io->publishedObject("GRADIENT", role)).validSamples;
  BOOST_CHECK_EQUAL(samples, 9U);
  BOOST_CHECK_EQUAL(decision.totalValidSamples, samples);
}

/** Pack individual binary32 words explicitly, independent of the host's byte order. */
static std::string
momentDigest(const std::vector<double>& moments)
{
  std::vector<std::uint8_t> bytes;
  for (double moment : moments) {
    const auto value = static_cast<float>(moment);
    std::uint32_t bits;
    static_assert(sizeof(bits) == sizeof(value));
    std::memcpy(&bits, &value, sizeof(bits));
    for (unsigned shift = 0; shift < 32; shift += 8)
      bytes.push_back(static_cast<std::uint8_t>(bits >> shift));
  }
  return nativePlanningDigest(bytes.data(), bytes.size());
}

static std::pair<std::vector<std::string>, std::string>
checkHierarchicalAdamW(bool binary)
{
  FixtureDirectory directory;
  const DpShape shape{4, 3, {1, 2, 3, 4}, 2, 2, 0.001, true, TrainingOptimizerKind::AdamW,
                      binary};
  const auto batch = globalBatch(shape);
  const auto global = mlpGlobalSamples(batch * shape.steps);
  const auto fixture = makeFullMlpFixture(directory, "paired-sums", shape, global);
  const auto roles = fixture.plan->roles();
  DpSessions owner;
  makeSessions(fixture, owner);
  std::vector<std::shared_ptr<NativeWorkStatistics>> statistics;
  for (const auto& session : owner.sessions) {
    auto clock = [tick = std::int64_t{0}] () mutable {
      ++tick;
      return NativeWorkClock{2 * tick, tick};
    };
    statistics.push_back(std::make_shared<NativeWorkStatistics>(clock));
    session->setWorkStatistics(statistics.back());
  }
  const auto complete = derivedObjectName(sealedInputEdge(fixture, roles[0], "COMPLETE",
                                                           roles[3]), shape.steps - 1, 0);
  owner.io->failOnce(complete);
  const auto drive = driveSessions(owner.sessions);
  BOOST_REQUIRE_MESSAGE(drive.completed, "hierarchical run failed: " + drive.failure);
  BOOST_CHECK_EQUAL(owner.io->fetches(complete), 2U);
  BOOST_CHECK_EQUAL(owner.io->publishes(complete), 1U);
  BOOST_CHECK(!owner.io->publishedAny("GRADIENT"));
  for (const auto& stats : statistics) {
    const auto work = stats->snapshot();
    BOOST_REQUIRE(work.phaseComplete);
    BOOST_CHECK_EQUAL(work.activeSpans, 0U);
    BOOST_CHECK_EQUAL(work.droppedSpans, 0U);
    for (const auto* name : {"training-parameter-digest", "training-ready-optimizer-digest",
                             "training-result-optimizer-digest"}) {
      const auto calls = std::string(name) == "training-result-optimizer-digest" ? 1 : shape.steps;
      const auto& phase = work.phases.at(name);
      BOOST_CHECK_EQUAL(phase.calls, calls);
      BOOST_CHECK_EQUAL(phase.exclusiveWallNs, 2 * calls);
      BOOST_REQUIRE(phase.exclusiveThreadCpuNs.has_value());
      BOOST_CHECK_EQUAL(*phase.exclusiveThreadCpuNs, calls);
    }
  }

  // Each object must be a raw sum over the indicated contiguous rows. The
  // groups have 3 and 7 samples, so averaging their means would be incorrect.
  auto theta = flattenInitial(mlpInitialValues(false));
  AdamWReferenceState adam, stored;
  std::vector<std::string> decisions;
  std::string publicDigest, firstPublicDigest;
  for (std::size_t step = 0; step < shape.steps; ++step) {
    const auto model = fullMlpReference(theta);
    const auto gradient = [&] (std::size_t first, std::size_t count) {
      const auto rows = oracleBatch(global, step * batch + first, count);
      return flattenMlpGradient(mlpGradient(model, rows.features, rows.labels, rows.mask,
                                             rows.rows));
    };
    const auto checkSum = [&] (const std::string& kind, std::size_t writer,
                                const std::vector<double>& expected) {
      std::vector<float> values;
      for (std::size_t bucket = 0; bucket < 4; ++bucket) {
        const auto objects = owner.io->publishedOf(kind, roles.at(writer), bucket);
        BOOST_REQUIRE_EQUAL(objects.size(), shape.steps);
        const auto& object = objects.at(step);
        BOOST_CHECK_EQUAL(owner.io->fetches(object.name), 1U);
        BOOST_CHECK_EQUAL(owner.io->publishes(object.name), 1U);
        const auto facts = publishedFacts(object);
        BOOST_CHECK_EQUAL(facts.parentVersion, step);
        BOOST_CHECK_EQUAL(facts.elementOffset, values.size());
        const auto slice = publishedValues(object);
        values.insert(values.end(), slice.begin(), slice.end());
      }
      BOOST_CHECK_SMALL(maxViolation(values, expected, 5e-5, 5e-4), 1e-9);
      return values;
    };
    checkSum("GRADIENT_UP", 1, gradient(1, 2));
    checkSum("GRADIENT_UP", 3, gradient(6, 4));
    checkSum("GRADIENT_GROUP", 0, gradient(0, 3));
    checkSum("GRADIENT_GROUP", 2, gradient(3, 7));
    auto total = gradient(0, batch);
    const auto sum = checkSum("GRADIENT_DOWN", 0, total);
    BOOST_CHECK(checkSum("GRADIENT_DOWN", 2, total) == sum);
    // The central FP64 oracle checks the math. For exact state bytes use the
    // published FP32 sum and round the input and stored moments at each step.
    std::vector<double> mean;
    for (float value : sum)
      mean.push_back(static_cast<float>(static_cast<double>(value) / static_cast<double>(batch)));
    adamwUpdate(theta, mean, shape.learningRate, 0.9, 0.999, 1e-8, 0.0, stored);
    for (auto* moments : {&stored.m, &stored.v})
      for (double& value : *moments)
        value = static_cast<float>(value);
    publicDigest = nativePlanningDigest(nativeCanonicalJson(NativeJson{
      {"step", stored.step}, {"m", stored.m}, {"v", stored.v}}));
    if (step == 0)
      firstPublicDigest = publicDigest;
    const auto expectedDigest = binary ? nativePlanningDigest(nativeCanonicalJson(NativeJson{
      {"schema", "ndnsf-di-ready-adamw-f32le-v1"}, {"step", stored.step}, {"count", sum.size()},
      {"m", momentDigest(stored.m)}, {"v", momentDigest(stored.v)}})) : publicDigest;
    const auto down = publishedFacts(owner.io->publishedOf("GRADIENT_DOWN", roles[0]).at(step));
    BOOST_CHECK(down.members == roles);
    BOOST_CHECK(down.contributionSamples == shape.roleStepCounts);
    const auto decision = publishedFacts(owner.io->publishedOf("DECISION", roles[0]).at(step));
    decisions.push_back(decision.candidateDigest);
    BOOST_CHECK_EQUAL(decision.totalValidSamples, batch);
    for (std::size_t i = 1; i < roles.size(); ++i) {
      const auto ready = publishedFacts(owner.io->publishedOf("READY", roles[i]).at(step));
      BOOST_CHECK_EQUAL(ready.gradientDigest, down.contributionDigest);
      BOOST_CHECK_EQUAL(ready.contributionDigest, down.contributionDigests.at(i));
      BOOST_CHECK_EQUAL(ready.lossSum, down.contributionLosses.at(i));
      BOOST_CHECK_EQUAL(ready.candidateDigest, decision.candidateDigest);
      BOOST_CHECK_EQUAL(ready.optimizerDigest, expectedDigest);
    }
    for (auto& component : total)
      component /= static_cast<double>(batch);
    theta = adamwUpdate(theta, total, shape.learningRate, 0.9, 0.999, 1e-8, 0.0, adam);
  }
  const auto finalReady = publishedFacts(owner.io->publishedOf("READY", roles[3]).back());
  for (const auto& session : owner.sessions) {
    BOOST_CHECK_EQUAL(session->committedVersion(), shape.steps);
    BOOST_CHECK_SMALL(maxViolation(resultParameters(*session), theta, 5e-5, 5e-4), 1e-9);
    const auto result = resultJson(*session);
    BOOST_CHECK_EQUAL(result.at("parameter_digest").get<std::string>(), finalReady.candidateDigest);
    BOOST_CHECK_EQUAL(result.at("optimizer_digest").get<std::string>(), publicDigest);
    BOOST_CHECK(session->advance().state == NativeTrainingAdvance::Terminal);
  }
  BOOST_CHECK_EQUAL(owner.io->publishedOf("DECISION", roles[0]).size(), shape.steps);
  if (binary) {
    // A correct legacy digest for the exact same moments must not downgrade READY.
    DpSessions mixed;
    makeSessions(fixture, mixed);
    const auto edge = sealedInputEdge(fixture, roles[0], "READY", roles[1]);
    mixed.io->rewrite(derivedObjectName(edge, 0, 0), roles[0],
      [firstPublicDigest] (const TensorBundle& bundle) {
        return rewriteTrainingObject(bundle, "READY", [&] (TrainingObjectFacts& facts) {
          facts.optimizerDigest = firstPublicDigest;
        });
      });
    const auto failed = driveSessions(mixed.sessions);
    BOOST_REQUIRE(failed.failed);
    BOOST_CHECK_EQUAL(failed.failedRole, roles[0]);
    BOOST_CHECK_MESSAGE(contains(failed.failure, "training READY"), failed.failure);
    BOOST_CHECK(!mixed.io->publishedAny("DECISION"));
  }
  return {decisions, publicDigest};
}

BOOST_AUTO_TEST_CASE(HierarchicalSumsMatchTheCentralGradientAndAdamWAcrossSteps)
{
  const auto legacy = checkHierarchicalAdamW(false);
  const auto binary = checkHierarchicalAdamW(true);
  BOOST_CHECK(binary.first == legacy.first);
  BOOST_CHECK_EQUAL(binary.second, legacy.second);
}

// ---------------------------------------------------------------------------
// Rejections before commit
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(HierarchicalReductionRejectsMissingAndConflictingContributions)
{
  FixtureDirectory directory;
  const DpShape shape{4, 1, {1, 2, 3, 4}, 2, 2, 0.05, true};
  const auto fixture = makeFullMlpFixture(directory, "paired-faults", shape, mlpGlobalSamples(10));
  const auto roles = fixture.plan->roles();
  using Edit = std::function<void(TrainingObjectFacts&, std::vector<float>&)>;
  const auto reject = [&] (const std::string& kind, std::size_t writer,
                            const std::string& reason, const Edit& edit, bool rehash = true) {
    DpSessions owner;
    makeSessions(fixture, owner);
    const auto& reader = sealedPlanEdge(fixture, kind, roles.at(writer)).readers.front();
    const auto edge = sealedInputEdge(fixture, reader, kind, roles.at(writer));
    const auto count = kind == "READY" ? 1U : 4U;
    if (!edit) {
      owner.io->drop(derivedObjectName(edge, 0, count - 1));
    }
    else {
      // Withhold only this hop until the real writer has published every
      // bucket. Rebuild the whole commitment to isolate membership and local
      // contribution checks from stale-digest rejection.
      for (unsigned i = 0; i < count; ++i)
        owner.io->hold(derivedObjectName(edge, 0, i));
      const auto waiting = driveSessions(owner.sessions, 16);
      BOOST_REQUIRE_MESSAGE(!waiting.failed && !waiting.completed, waiting.failure);
      BOOST_CHECK_EQUAL(waiting.lastWaitKind.at(reader), kind);
      std::vector<TrainingObjectFacts> facts;
      std::vector<std::vector<float>> values;
      std::vector<std::string> digests;
      for (unsigned i = 0; i < count; ++i) {
        const auto object = owner.io->publishedObject(kind, roles.at(writer), i);
        facts.push_back(publishedFacts(object));
        values.push_back(publishedValues(object));
        edit(facts.back(), values.back());
        if (!values.back().empty()) {
          facts.back().bucketDigest = trainingValueDigest(values.back());
          digests.push_back(facts.back().bucketDigest);
        }
      }
      for (unsigned i = 0; i < count; ++i) {
        const auto name = derivedObjectName(edge, 0, i);
        if (rehash && !digests.empty())
          facts[i].contributionDigest = trainingContributionDigest(facts[i], digests);
        owner.io->rewrite(name, reader, [fact = facts[i], value = values[i]] (const auto& input) {
          return encodeTrainingObject(input.name, fact, value);
        });
        owner.io->release(name);
      }
    }
    const auto drive = driveSessions(owner.sessions);
    BOOST_REQUIRE_MESSAGE(drive.failed, kind + " unexpectedly accepted: " + reason);
    BOOST_CHECK_EQUAL(drive.failedRole, reader);
    BOOST_CHECK_MESSAGE(contains(drive.failure, reason), kind + ": " + drive.failure);
    BOOST_CHECK(!owner.io->publishedAny("DECISION"));
    for (const auto& session : owner.sessions)
      BOOST_CHECK_EQUAL(session->committedVersion(), 0U);
  };

  reject("GRADIENT_UP", 1, "source differs", [] (auto& f, auto&) { f.writer = "trainer-3"; });
  reject("GRADIENT_GROUP", 2, "not available", {});
  reject("GRADIENT_GROUP", 2, "gradient members", [] (auto& f, auto&) {
    f.members[1] = "trainer-1";
  });
  reject("GRADIENT_GROUP", 0, "gradient members", [] (auto& f, auto&) {
    f.members[1] = f.members[0];
  });
  reject("GRADIENT_DOWN", 2, "gradient members", [] (auto& f, auto&) {
    f.contributionDigests.pop_back();
  });
  reject("GRADIENT_DOWN", 0, "count differs", [] (auto& f, auto&) {
    ++f.contributionSamples[0];
  });
  reject("GRADIENT_DOWN", 2, "differs from local input", [] (auto& f, auto&) {
    f.contributionDigests[3] = nativePlanningDigest("another local gradient");
  });
  reject("GRADIENT_GROUP", 2, "gradient buckets", [] (auto& f, auto&) {
    if (f.bucket == 1)
      f.contributionLosses[1] += 1;
  }, false);
  reject("GRADIENT_DOWN", 0, "gradient digest", [] (auto& f, auto& values) {
    if (f.bucket == 2)
      values[0] += 1;
  }, false);
  reject("GRADIENT_GROUP", 0, "non-finite", [] (auto&, auto& values) {
    values[0] = std::numeric_limits<float>::infinity();
  });
  reject("READY", 3, "training READY", [] (auto& f, auto&) {
    f.optimizerDigest = nativePlanningDigest("different moments");
  });
  reject("READY", 2, "training READY", [] (auto& f, auto&) {
    f.gradientDigest = nativePlanningDigest("different global sum");
  });
  reject("READY", 1, "training READY", [] (auto& f, auto&) {
    f.gradientDigest.clear();
    f.optimizerDigest.clear();
  });
}

BOOST_AUTO_TEST_CASE(HierarchicalGroupReplayAndCancellationCannotAdvanceTheRound)
{
  FixtureDirectory directory;
  const DpShape shape{4, 2, {1, 2, 3, 4}, 2, 2, 0.05, true};
  const auto fixture = makeFullMlpFixture(directory, "paired-replay", shape, mlpGlobalSamples(20));
  const auto roles = fixture.plan->roles();
  const auto edge = sealedInputEdge(fixture, roles[0], "GRADIENT_GROUP", roles[2]);
  const auto name = derivedObjectName(edge, 1, 1);
  for (bool cancel : {false, true}) {
    DpSessions owner;
    makeSessions(fixture, owner);
    bool cancelled = false;
    owner.sessions[0]->setExecutionGuard([&] {
      if (cancelled)
        throw std::runtime_error("cancelled during group exchange");
    });
    owner.io->hold(name);
    const auto waiting = driveSessions(owner.sessions, 32);
    BOOST_REQUIRE_MESSAGE(!waiting.failed && !waiting.completed, waiting.failure);
    BOOST_REQUIRE_EQUAL(owner.io->fetches(name), 1U);
    BOOST_REQUIRE_EQUAL(owner.io->publishes(name), 1U);
    if (cancel) {
      // Cancellation wins even if the held read settles before the next wake.
      cancelled = true;
    }
    else {
      const auto old = owner.io->publishedOf("GRADIENT_GROUP", roles[2], 1).at(0);
      owner.io->rewrite(name, roles[0], [old] (const TensorBundle&) { return old.bundle; });
    }
    owner.io->release(name);
    const auto drive = driveSessions(owner.sessions);
    BOOST_REQUIRE(drive.failed);
    BOOST_CHECK_EQUAL(drive.failedRole, roles[0]);
    BOOST_CHECK_MESSAGE(contains(drive.failure, cancel ? "cancelled during" : "parent version"),
                        drive.failure);
    const auto& coordinator = owner.sessions[0];
    BOOST_CHECK_THROW(coordinator->advance(), std::exception);
    coordinator->release();
    BOOST_CHECK(coordinator->releaseFailure().empty());
    BOOST_CHECK(coordinator->advance().state == NativeTrainingAdvance::Terminal);
    BOOST_CHECK_THROW(coordinator->terminalResult(), std::logic_error);
    BOOST_CHECK_EQUAL(owner.io->publishedOf("DECISION", roles[0]).size(), 1U);
    BOOST_CHECK_EQUAL(owner.io->publishedOf("GRADIENT_DOWN", roles[0]).size(), 1U);
    for (const auto& session : owner.sessions)
      BOOST_CHECK_EQUAL(session->committedVersion(), 1U);
  }
}

BOOST_AUTO_TEST_CASE(WrongParentVersionIsRejectedBeforeCommit)
{
  FixtureDirectory directory;
  const auto fixture = makeTwoRoleFixture(directory, "parent-version");
  const auto coordinator = fixture.plan->roles().front();
  const auto member = fixture.plan->roles().back();
  const auto name = derivedObjectName(sealedInputEdge(fixture, coordinator, "GRADIENT", member),
                                      0, 1);
  DpSessions owner;
  makeSessions(fixture, owner);
  owner.io->rewrite(name, coordinator, [] (const TensorBundle& bundle) {
    return rewriteTrainingObject(bundle, "GRADIENT", [] (TrainingObjectFacts& facts) {
      facts.parentVersion = 7;
    });
  });

  const auto drive = driveSessions(owner.sessions);
  BOOST_REQUIRE(drive.failed);
  BOOST_CHECK_EQUAL(drive.failedRole, coordinator);
  BOOST_CHECK_MESSAGE(contains(drive.failure, "parent version"),
                      "unexpected rejection: " + drive.failure);
  BOOST_CHECK_EQUAL(owner.sessions.front()->committedVersion(), 0U);
  BOOST_CHECK(!owner.sessions.front()->terminal());
  BOOST_CHECK_THROW(owner.sessions.front()->terminalResult(), std::logic_error);
  BOOST_CHECK(!owner.io->publishedAny("DECISION"));
  BOOST_CHECK(!owner.io->publishedAny("ADVANCE"));
}

BOOST_AUTO_TEST_CASE(ContributionFromAnUnsealedRoleIsRejectedBeforeCommit)
{
  FixtureDirectory directory;
  const auto fixture = makeTwoRoleFixture(directory, "forged-source");
  const auto coordinator = fixture.plan->roles().front();
  const auto member = fixture.plan->roles().back();
  const auto name = derivedObjectName(sealedInputEdge(fixture, coordinator, "GRADIENT", member),
                                      0, 0);
  DpSessions owner;
  makeSessions(fixture, owner);
  owner.io->rewrite(name, coordinator, [] (const TensorBundle& bundle) {
    return rewriteTrainingObject(bundle, "GRADIENT", [] (TrainingObjectFacts& facts) {
      facts.writer = "trainer-9";
    });
  });

  const auto drive = driveSessions(owner.sessions);
  BOOST_REQUIRE(drive.failed);
  BOOST_CHECK_EQUAL(drive.failedRole, coordinator);
  BOOST_CHECK_MESSAGE(contains(drive.failure, "source differs from its sealed edge"),
                      "unexpected rejection: " + drive.failure);
  BOOST_CHECK_EQUAL(owner.sessions.front()->committedVersion(), 0U);
  BOOST_CHECK(!owner.sessions.front()->terminal());
  BOOST_CHECK_THROW(owner.sessions.front()->terminalResult(), std::logic_error);
  BOOST_CHECK(!owner.io->publishedAny("DECISION"));
}

BOOST_AUTO_TEST_CASE(ObjectFromAnotherAttemptIsRejectedBeforeCommit)
{
  FixtureDirectory directory;
  const auto fixture = makeTwoRoleFixture(directory, "other-attempt");
  const auto coordinator = fixture.plan->roles().front();
  const auto member = fixture.plan->roles().back();
  const auto name = derivedObjectName(sealedInputEdge(fixture, coordinator, "GRADIENT", member),
                                      0, 2);
  DpSessions owner;
  makeSessions(fixture, owner);
  owner.io->rewrite(name, coordinator, [] (const TensorBundle& bundle) {
    return rewriteTrainingObject(bundle, "GRADIENT", [] (TrainingObjectFacts& facts) {
      facts.attemptEpoch = ATTEMPT_EPOCH + 1;
    });
  });

  const auto drive = driveSessions(owner.sessions);
  BOOST_REQUIRE(drive.failed);
  BOOST_CHECK_EQUAL(drive.failedRole, coordinator);
  BOOST_CHECK_MESSAGE(contains(drive.failure, "attempt that is not current"),
                      "unexpected rejection: " + drive.failure);
  BOOST_CHECK_EQUAL(owner.sessions.front()->committedVersion(), 0U);
  BOOST_CHECK(!owner.sessions.front()->terminal());
  BOOST_CHECK_THROW(owner.sessions.front()->terminalResult(), std::logic_error);
  BOOST_CHECK(!owner.io->publishedAny("DECISION"));
}

BOOST_AUTO_TEST_CASE(LostBucketIsRejectedBeforeCommit)
{
  FixtureDirectory directory;
  const auto fixture = makeTwoRoleFixture(directory, "lost-bucket");
  const auto coordinator = fixture.plan->roles().front();
  const auto member = fixture.plan->roles().back();
  DpSessions owner;
  makeSessions(fixture, owner);
  // The writer publishes every bucket, but bucket 3 never reaches the reader.
  const auto lost = derivedObjectName(sealedInputEdge(fixture, coordinator, "GRADIENT", member),
                                      0, 3);
  owner.io->drop(lost);

  const auto drive = driveSessions(owner.sessions);
  BOOST_REQUIRE(drive.failed);
  BOOST_CHECK_EQUAL(drive.failedRole, coordinator);
  BOOST_CHECK_MESSAGE(contains(drive.failure, "not available"),
                      "unexpected rejection: " + drive.failure);
  BOOST_CHECK_EQUAL(owner.sessions.front()->committedVersion(), 0U);
  BOOST_CHECK(!owner.sessions.front()->terminal());
  BOOST_CHECK_THROW(owner.sessions.front()->terminalResult(), std::logic_error);
  BOOST_CHECK(!owner.io->publishedAny("DECISION"));
  // The writer really did publish all four buckets; only the delivery was lost.
  BOOST_CHECK_EQUAL(owner.io->publishedOf("GRADIENT", member, 3).size(), 1U);
}

BOOST_AUTO_TEST_CASE(ConflictingDuplicateContributionIsRejectedBeforeCommit)
{
  FixtureDirectory directory;
  const auto fixture = makeTwoRoleFixture(directory, "conflicting-duplicate");
  const auto coordinator = fixture.plan->roles().front();
  const auto member = fixture.plan->roles().back();
  const auto name = derivedObjectName(sealedInputEdge(fixture, coordinator, "GRADIENT", member),
                                      0, 1);
  DpSessions owner;
  makeSessions(fixture, owner);
  // Bucket 1 claims another contribution identity than bucket 0 of the same
  // writer, so the writer's counts would be added twice.
  owner.io->rewrite(name, coordinator, [] (const TensorBundle& bundle) {
    return rewriteTrainingObject(bundle, "GRADIENT", [] (TrainingObjectFacts& facts) {
      facts.contributionDigest = nativePlanningDigest("another-contribution");
      facts.validSamples = facts.validSamples + 1;
    });
  });

  const auto drive = driveSessions(owner.sessions);
  BOOST_REQUIRE(drive.failed);
  BOOST_CHECK_EQUAL(drive.failedRole, coordinator);
  BOOST_CHECK_MESSAGE(contains(drive.failure, "conflicts with an admitted bucket"),
                      "unexpected rejection: " + drive.failure);
  BOOST_CHECK_EQUAL(owner.sessions.front()->committedVersion(), 0U);
  BOOST_CHECK(!owner.sessions.front()->terminal());
  BOOST_CHECK_THROW(owner.sessions.front()->terminalResult(), std::logic_error);
  BOOST_CHECK(!owner.io->publishedAny("DECISION"));
}

BOOST_AUTO_TEST_CASE(NonFiniteContributionValueIsRejectedBeforeCommit)
{
  FixtureDirectory directory;
  const auto fixture = makeTwoRoleFixture(directory, "non-finite");
  const auto coordinator = fixture.plan->roles().front();
  const auto member = fixture.plan->roles().back();
  const auto name = derivedObjectName(sealedInputEdge(fixture, coordinator, "GRADIENT", member),
                                      0, 2);
  DpSessions owner;
  makeSessions(fixture, owner);
  // The payload digest is recomputed, so the object is admitted and the
  // non-finite value is caught by the sealed summation instead.
  owner.io->rewrite(name, coordinator, [] (const TensorBundle& bundle) {
    return rewriteTrainingObject(bundle, "GRADIENT", {}, [] (std::vector<float>& values) {
      values.at(0) = std::numeric_limits<float>::quiet_NaN();
    });
  });

  const auto drive = driveSessions(owner.sessions);
  BOOST_REQUIRE(drive.failed);
  BOOST_CHECK_EQUAL(drive.failedRole, coordinator);
  BOOST_CHECK_MESSAGE(contains(drive.failure, "non-finite"),
                      "unexpected rejection: " + drive.failure);
  BOOST_CHECK_EQUAL(owner.sessions.front()->committedVersion(), 0U);
  BOOST_CHECK(!owner.sessions.front()->terminal());
  BOOST_CHECK_THROW(owner.sessions.front()->terminalResult(), std::logic_error);
  BOOST_CHECK(!owner.io->publishedAny("DECISION"));
}

BOOST_AUTO_TEST_CASE(InconsistentCandidateIsRejectedBeforeCommit)
{
  FixtureDirectory directory;
  const auto fixture = makeTwoRoleFixture(directory, "inconsistent-candidate");
  const auto coordinator = fixture.plan->roles().front();
  const auto member = fixture.plan->roles().back();
  const auto name = derivedObjectName(sealedInputEdge(fixture, coordinator, "READY", member), 0, 0);
  DpSessions owner;
  makeSessions(fixture, owner);
  owner.io->rewrite(name, coordinator, [] (const TensorBundle& bundle) {
    return rewriteTrainingObject(bundle, "READY", [] (TrainingObjectFacts& facts) {
      facts.candidateDigest = nativePlanningDigest("another-candidate");
    });
  });

  const auto drive = driveSessions(owner.sessions);
  BOOST_REQUIRE(drive.failed);
  BOOST_CHECK_EQUAL(drive.failedRole, coordinator);
  BOOST_CHECK_MESSAGE(contains(drive.failure, "candidate differs from a member's Ready"),
                      "unexpected rejection: " + drive.failure);
  BOOST_CHECK_EQUAL(owner.sessions.front()->committedVersion(), 0U);
  BOOST_CHECK(!owner.sessions.front()->terminal());
  BOOST_CHECK_THROW(owner.sessions.front()->terminalResult(), std::logic_error);
  BOOST_CHECK(!owner.io->publishedAny("DECISION"));
  BOOST_CHECK(!owner.io->publishedAny("ADVANCE"));
}

// ---------------------------------------------------------------------------
// A missing member
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(MissingMemberAbortsTheRoundWithoutChangingTheDenominator)
{
  FixtureDirectory directory;
  const auto fixture = makeTwoRoleFixture(directory, "missing-member");
  const auto coordinator = fixture.plan->roles().front();
  const auto member = fixture.plan->roles().back();
  DpSessions owner;
  makeSessions(fixture, owner);
  // The member never runs, so none of its contributions exists.
  owner.sessions.pop_back();
  for (std::uint64_t bucket = 0; bucket < 4; ++bucket)
    owner.io->drop(derivedObjectName(sealedInputEdge(fixture, coordinator, "GRADIENT", member),
                                     0, bucket));

  const auto drive = driveSessions(owner.sessions);
  BOOST_REQUIRE(drive.failed);
  BOOST_CHECK_EQUAL(drive.failedRole, coordinator);
  BOOST_CHECK_MESSAGE(contains(drive.failure, "not available"),
                      "unexpected rejection: " + drive.failure);
  // No decision, so no denominator was ever formed from the surviving member.
  BOOST_CHECK(!owner.io->publishedAny("DECISION"));
  BOOST_CHECK(!owner.io->publishedAny("ADVANCE"));
  BOOST_CHECK_EQUAL(owner.sessions.front()->committedVersion(), 0U);
  BOOST_CHECK(!owner.sessions.front()->terminal());
  BOOST_CHECK_THROW(owner.sessions.front()->terminalResult(), std::logic_error);
  // The surviving role still published its own complete contribution.
  BOOST_CHECK_EQUAL(owner.io->publishedOf("GRADIENT", coordinator, 0).size(), 1U);
  BOOST_CHECK_EQUAL(owner.io->publishedOf("GRADIENT", coordinator, 3).size(), 1U);
}

// ---------------------------------------------------------------------------
// Delivery: out-of-order buckets and same-name refetch
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(OutOfOrderBucketDeliveryAdmitsEveryBucketOnce)
{
  const auto global = mlpGlobalSamples(9);
  DpShape shape;
  shape.replicas = 2;
  shape.steps = 1;
  shape.roleStepCounts = {4, 5};
  shape.batchRows = 2;
  shape.accumulation = 3;
  shape.learningRate = 0.05;

  FixtureDirectory directory;
  const auto fixture = makeFullMlpFixture(directory, "out-of-order", shape, global);
  const auto coordinator = fixture.plan->roles().front();
  const auto member = fixture.plan->roles().back();
  DpSessions owner;
  makeSessions(fixture, owner);

  std::vector<std::string> held;
  for (std::uint64_t bucket = 0; bucket < 4; ++bucket) {
    held.push_back(derivedObjectName(sealedInputEdge(fixture, coordinator, "GRADIENT", member),
                                     0, bucket));
    owner.io->hold(held.back());
  }

  // The coordinator parks instead of aggregating an incomplete round.
  auto parked = false;
  for (unsigned attempt = 0; attempt < 16 && !parked; ++attempt) {
    const auto result = owner.sessions.front()->advance();
    parked = result.state == NativeTrainingAdvance::Wait;
    if (parked) BOOST_CHECK_EQUAL(result.waitKind, "GRADIENT");
  }
  BOOST_REQUIRE(parked);
  BOOST_CHECK_EQUAL(owner.sessions.front()->committedVersion(), 0U);
  BOOST_CHECK(!owner.io->publishedAny("DECISION"));

  // The member publishes all four buckets while they are still held, so the
  // coordinator keeps waiting although every object exists.
  auto published = false;
  for (unsigned attempt = 0; attempt < 16 && !published; ++attempt) {
    owner.sessions.back()->advance();
    published = owner.io->publishedOf("GRADIENT", member, 3).size() == 1;
  }
  BOOST_REQUIRE(published);
  BOOST_CHECK(!owner.io->publishedAny("DECISION"));

  // Deliver the buckets in reverse order.
  for (auto entry = held.rbegin(); entry != held.rend(); ++entry)
    owner.io->release(*entry);

  const auto drive = driveSessions(owner.sessions);
  BOOST_REQUIRE_MESSAGE(!drive.failed, "unexpected rejection: " + drive.failure);
  BOOST_REQUIRE(drive.completed);

  // The delivery really was out of order and every bucket was admitted once.
  const auto deliveries = owner.io->deliveries();
  std::vector<std::size_t> positions;
  for (const auto& name : held) {
    const auto found = std::find(deliveries.begin(), deliveries.end(), name);
    BOOST_REQUIRE(found != deliveries.end());
    positions.push_back(static_cast<std::size_t>(found - deliveries.begin()));
    BOOST_CHECK_EQUAL(owner.io->fetches(name), 1U);
  }
  BOOST_CHECK(positions[0] > positions[1]);
  BOOST_CHECK(positions[1] > positions[2]);
  BOOST_CHECK(positions[2] > positions[3]);

  const auto reference = centralMlpReference(false, global, flattenInitial(mlpInitialValues(false)),
                                             1, 9, 0.05);
  const auto parameters = resultParameters(*owner.sessions.front());
  BOOST_CHECK_SMALL(maxViolation(parameters, reference, 1e-5, 1e-4), 1e-9);
  for (std::uint64_t bucket = 0; bucket < 4; ++bucket)
    BOOST_CHECK_EQUAL(owner.io->publishedOf("GRADIENT", member, bucket).size(), 1U);
}

BOOST_AUTO_TEST_CASE(LostAdvanceIsRefetchedUnderTheSameObjectName)
{
  FixtureDirectory directory;
  const auto fixture = makeTwoRoleFixture(directory, "lost-advance");
  const auto coordinator = fixture.plan->roles().front();
  const auto member = fixture.plan->roles().back();
  const auto advanceName = derivedObjectName(sealedInputEdge(fixture, member, "ADVANCE",
                                                             coordinator), 0, 0);
  DpSessions owner;
  makeSessions(fixture, owner);
  owner.io->failOnce(advanceName);

  // Drive until the member hits the lost Advance.
  bool parked = false;
  for (unsigned attempt = 0; attempt < 64 && !parked; ++attempt) {
    for (auto& session : owner.sessions) {
      const auto result = session->advance();
      if (session->role() == member && result.state == NativeTrainingAdvance::Wait &&
          owner.io->fetches(advanceName) == 2) {
        BOOST_CHECK_EQUAL(result.waitKind, "ADVANCE");
        parked = true;
        break;
      }
    }
  }
  BOOST_REQUIRE(parked);
  // The same object name was refetched, the session was not destroyed and no
  // success was reported.
  BOOST_CHECK_EQUAL(owner.io->fetches(advanceName), 2U);
  BOOST_CHECK(!owner.sessions.back()->terminal());
  BOOST_CHECK_THROW(owner.sessions.back()->terminalResult(), std::logic_error);
  // First boundary of the loss: the coordinator publishes Advance only after it
  // received every member's Applied, so at this point the refetched object does
  // not exist yet and the member must stay parked on it.  The hub records every
  // publication unconditionally; only the armed read fails.
  BOOST_CHECK_EQUAL(owner.io->publishedOf("ADVANCE", coordinator).size(), 0U);
  BOOST_CHECK_EQUAL(owner.io->publishedOf("APPLIED", member).size(), 1U);

  const auto drive = driveSessions(owner.sessions);
  BOOST_REQUIRE_MESSAGE(!drive.failed, "unexpected rejection: " + drive.failure);
  BOOST_REQUIRE(drive.completed);
  for (const auto& session : owner.sessions) {
    BOOST_CHECK(session->terminal());
    BOOST_CHECK_EQUAL(session->committedVersion(), 1U);
  }
  // The refetch read the one published Advance object, not a second one.
  BOOST_CHECK_EQUAL(owner.io->publishedOf("ADVANCE", coordinator).size(), 1U);
  BOOST_CHECK_EQUAL(owner.io->fetches(advanceName), 2U);
  BOOST_CHECK_EQUAL(publishedFacts(owner.io->publishedObject("COMPLETE", member)).advanceDigest,
                    nativePlanningDigest(nativeCanonicalJson(encodeTrainingObjectFacts(
                      publishedFacts(owner.io->publishedObject("ADVANCE", coordinator))))));
}

BOOST_AUTO_TEST_CASE(LostFinalAcknowledgementIsRefetchedUnderTheSameObjectName)
{
  FixtureDirectory directory;
  const auto fixture = makeTwoRoleFixture(directory, "lost-complete");
  const auto coordinator = fixture.plan->roles().front();
  const auto member = fixture.plan->roles().back();
  const auto completeName = derivedObjectName(sealedInputEdge(fixture, coordinator, "COMPLETE",
                                                               member), 0, 0);
  DpSessions owner;
  makeSessions(fixture, owner);
  owner.io->failOnce(completeName);

  bool parked = false;
  for (unsigned attempt = 0; attempt < 64 && !parked; ++attempt) {
    for (auto& session : owner.sessions) {
      const auto result = session->advance();
      if (session->role() == coordinator && result.state == NativeTrainingAdvance::Wait &&
          owner.io->fetches(completeName) == 2) {
        BOOST_CHECK_EQUAL(result.waitKind, "COMPLETE");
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

  const auto drive = driveSessions(owner.sessions);
  BOOST_REQUIRE_MESSAGE(!drive.failed, "unexpected rejection: " + drive.failure);
  BOOST_REQUIRE(drive.completed);
  BOOST_CHECK(owner.sessions.front()->terminal());
  BOOST_CHECK_EQUAL(owner.sessions.front()->committedVersion(), 1U);
  BOOST_CHECK_EQUAL(owner.io->publishedOf("COMPLETE", member).size(), 1U);
  BOOST_CHECK_EQUAL(owner.io->fetches(completeName), 2U);
}

BOOST_AUTO_TEST_SUITE_END()

} // namespace ndnsf::di::test
