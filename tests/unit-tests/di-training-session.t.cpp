// Spec 294 T003: Provider training session and its local decision store.
//
// The cases drive one request-scoped NativeTrainingSession over a real ONNX
// Runtime training graph, a filesystem-backed shard source that verifies the
// shard version and the full-shard digest before any sample is read, and a
// program whose digests match the sealed plan.  Expected values come from the
// sealed plan, the layout and an independent TrainingLocalExecutor chain, never
// from the session's own progress or result payload.

#include "tests/boost-test.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-training-session.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-local.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-plan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-program.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-shard-reader.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-state-store.hpp"
#include "tests/fixtures/spec294/training-plan-fixture.hpp"
#include "tests/fixtures/spec294/training-runtime-fixture.hpp"

#include <atomic>
#include <cfenv>
#include <chrono>
#include <cstdint>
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
#include <vector>

#if defined(__GNUC__) && (defined(__i386__) || defined(__x86_64__)) && defined(__SSE__)
#include <xmmintrin.h>
#endif

namespace ndnsf::di::test {
namespace {

using namespace ndnsf::di::training_fixture;

/** Fixed graph row capacity of the session fixture graph. */
constexpr std::uint64_t SAMPLE_CAPACITY = 64;
/** Rows one synchronous-DP global step reads from the sealed step table. */
constexpr std::uint64_t SAMPLES_PER_STEP = 64;
/** Current attempt every admitted session and decision is bound to. */
constexpr std::uint64_t ATTEMPT_EPOCH = 1;
/** Header of the fixture-owned shard file. */
constexpr char SHARD_FILE_MAGIC[] = "ndnsf-di-training-shard-file-v1";

// ---------------------------------------------------------------------------
// Layout, graph and shard file owned by this suite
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
sessionLayout(std::size_t parameterCount)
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
  return layout;
}

std::vector<std::string>
sessionInputNames(std::size_t parameterCount)
{
  std::vector<std::string> names{"X", "Y", "mask"};
  for (const auto& parameter : parameterNames(parameterCount))
    names.push_back(parameter);
  return names;
}

std::vector<std::string>
sessionOutputNames(std::size_t parameterCount)
{
  std::vector<std::string> names{"lossSum"};
  for (const auto& gradient : gradientNames(parameterCount))
    names.push_back(gradient);
  return names;
}

/**
 * Training graph for the session fixture: every parameter `w_i` predicts `X`,
 * the masked squared error of that prediction is summed into `lossSum` and each
 * `grad_w_i` is that parameter's exact summed gradient.  Declared input and
 * output order is the order the layout and the runner contract use.
 */
onnx::ModelProto
sessionTrainingModel(std::size_t parameterCount)
{
  auto model = emptyModel("spec294-session-training");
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
    throw std::runtime_error("failed to serialize the session training graph");
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  output.write(wire.data(), static_cast<std::streamsize>(wire.size()));
  if (!output)
    throw std::runtime_error("failed to write the session training graph");
}

std::vector<TrainingSample>
sessionSamples(std::size_t count)
{
  std::vector<TrainingSample> samples;
  samples.reserve(count);
  for (std::size_t index = 0; index < count; ++index) {
    const auto feature = 1.0f + 0.01f * static_cast<float>(index % 7);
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
 * Filesystem-backed shard source.  It verifies the stored shard version and
 * the digest over the complete shard file against the admitted identity before
 * it builds a reader, so no sample is read from a substituted or stale shard.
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

/**
 * Source that serves the admitted shard file but reports another identity.  It
 * models a source that does not verify what it hands over, so the session's own
 * pre-read check is the only remaining boundary.
 */
class SubstitutedShardSource final : public NativeTrainingShardSource
{
public:
  SubstitutedShardSource(std::filesystem::path root, std::size_t sampleCapacity,
                         std::string version, std::string digest)
    : m_root(std::move(root))
    , m_sampleCapacity(sampleCapacity)
    , m_version(std::move(version))
    , m_digest(std::move(digest))
  {
  }

  NativeTrainingShardLoad
  load(const NativeTrainingShardIdentityV1& shard) const override
  {
    ++m_loads;
    auto file = readShardFile(m_root / (shard.id + ".shard"));
    NativeTrainingShardLoad result;
    result.reader = TrainingShardReader(std::move(file.samples), file.featureWidth,
                                        file.labelWidth, m_sampleCapacity, m_version,
                                        m_digest);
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
  std::string m_version;
  std::string m_digest;
  mutable std::atomic<unsigned> m_loads{0};
};

/** Source that serves a shorter shard under the admitted identity. */
class TruncatedShardSource final : public NativeTrainingShardSource
{
public:
  TruncatedShardSource(std::filesystem::path root, std::size_t sampleCapacity,
                       std::size_t sampleCount)
    : m_root(std::move(root))
    , m_sampleCapacity(sampleCapacity)
    , m_sampleCount(sampleCount)
  {
  }

  NativeTrainingShardLoad
  load(const NativeTrainingShardIdentityV1& shard) const override
  {
    ++m_loads;
    auto file = readShardFile(m_root / (shard.id + ".shard"));
    if (file.samples.size() > m_sampleCount)
      file.samples.resize(m_sampleCount);
    NativeTrainingShardLoad result;
    result.reader = TrainingShardReader(std::move(file.samples), file.featureWidth,
                                        file.labelWidth, m_sampleCapacity, shard.version,
                                        shard.digest);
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
  std::size_t m_sampleCount;
  mutable std::atomic<unsigned> m_loads{0};
};

/** Source whose first load is still pending; later loads delegate. */
class PendingShardSource final : public NativeTrainingShardSource
{
public:
  explicit PendingShardSource(std::shared_ptr<NativeTrainingShardSource> inner)
    : m_inner(std::move(inner))
    , m_promise(std::make_shared<std::promise<void>>())
    , m_future(m_promise->get_future().share())
  {
  }

  NativeTrainingShardLoad
  load(const NativeTrainingShardIdentityV1& shard) const override
  {
    if (!m_served) {
      m_served = true;
      NativeTrainingShardLoad pending;
      pending.pending = m_future;
      return pending;
    }
    return m_inner->load(shard);
  }

  void
  satisfy()
  {
    m_promise->set_value();
  }

private:
  std::shared_ptr<NativeTrainingShardSource> m_inner;
  std::shared_ptr<std::promise<void>> m_promise;
  std::shared_future<void> m_future;
  mutable bool m_served = false;
};

// ---------------------------------------------------------------------------
// Sealed plan, program and admission
// ---------------------------------------------------------------------------

/** One synchronous-DP spec whose single role owns exactly `steps` step ranges. */
TrainingSpec
sessionSpec(std::uint64_t steps, const std::string& shardDigest,
            std::uint64_t maxResultBytes = 0)
{
  auto spec = makeSyncDpSpec(1, steps, 1);
  for (auto& role : spec.roles)
    role.shard.digest = shardDigest;
  for (auto& step : spec.steps)
    for (auto& range : step.ranges)
      range.range.digest = shardDigest;
  if (maxResultBytes != 0)
    spec.maxResultBytes = maxResultBytes;
  // Deliberately not validated here: buildNativeTrainingPlanV1 validates the
  // computation table, and a case that tampers with it needs the rejection to
  // happen at the sealed-plan boundary.
  return spec;
}

struct SessionPlan
{
  TrainingProgram program;
  std::shared_ptr<const NativeTrainingPlanV1> plan;
  NativeTrainingRoleBindingV1 binding;
};

/** Build the program and the sealed plan that agrees with it. */
SessionPlan
makeSessionPlan(const TrainingLayout& layout, const std::vector<std::vector<float>>& initialValues,
                const std::string& stem, const TrainingSpec& spec)
{
  SessionPlan result;
  result.program = TrainingProgram("train", "predict", layout, initialValues,
                                   nativePlanningDigest(stem + "-frozen-base"));
  const auto geometry = nativeTrainingGeometryFromLayout(layout);
  const auto plan = buildNativeTrainingPlanV1(spec, geometry, result.program.digest(),
    result.program.layoutDigest(), result.program.initializerDigest(),
    result.program.frozenBaseDigest(), nativePlanningDigest(stem + "-source"),
    nativePlanningDigest(stem + "-graph"), makeParameterByteSizes(geometry.parameterCount));
  result.plan = std::make_shared<const NativeTrainingPlanV1>(plan);
  result.binding = nativeTrainingRoleBindingFor(*result.plan, 0);
  return result;
}

struct SessionHarness
{
  std::filesystem::path directory;
  std::filesystem::path modelPath;
  std::string shardDigest;
  TrainingLayout layout;
  SessionPlan sealed;
  std::shared_ptr<FileShardSource> shards;
  std::shared_ptr<NativeModelRunner> runner;
  std::shared_ptr<std::vector<NativeTrainingProgressReport>> reports;
};

/** Write the fixture graph and shard, then seal the plan that matches them. */
SessionHarness
makeHarness(const FixtureDirectory& fixture, const std::string& stem,
            std::size_t parameterCount, float initialValue, std::uint64_t steps,
            std::uint64_t maxResultBytes = 0)
{
  SessionHarness harness;
  harness.directory = fixture.root() / stem;
  std::filesystem::create_directories(harness.directory);
  harness.layout = sessionLayout(parameterCount);
  harness.modelPath = harness.directory / "train.onnx";
  writeModel(harness.modelPath, sessionTrainingModel(parameterCount));

  ShardFile shard;
  shard.version = "v1";
  shard.featureWidth = 1;
  shard.labelWidth = 1;
  shard.samples = sessionSamples(static_cast<std::size_t>(steps * SAMPLES_PER_STEP));
  const auto shardPath = harness.directory / "shard-0.shard";
  writeShardFile(shardPath, shard);
  harness.shardDigest = shardFileDigest(shardPath);

  harness.sealed = makeSessionPlan(harness.layout,
    std::vector<std::vector<float>>(parameterCount, std::vector<float>{initialValue}),
    stem, sessionSpec(steps, harness.shardDigest, maxResultBytes));
  harness.shards = std::make_shared<FileShardSource>(harness.directory, SAMPLE_CAPACITY);
  harness.runner = createOnnxRunner(harness.modelPath, sessionInputNames(parameterCount),
                                    sessionOutputNames(parameterCount), "training-output");
  harness.reports = std::make_shared<std::vector<NativeTrainingProgressReport>>();
  return harness;
}

NativeTrainingSession::Admission
makeAdmission(const SessionHarness& harness, const TrainingProgram* program = nullptr,
              const NativeTrainingRoleBindingV1* binding = nullptr,
              const std::shared_ptr<const NativeTrainingPlanV1>* plan = nullptr)
{
  NativeTrainingSession::Admission admission;
  admission.plan = plan != nullptr ? *plan : harness.sealed.plan;
  admission.binding = binding != nullptr ? *binding : harness.sealed.binding;
  admission.program = program != nullptr ? *program : harness.sealed.program;
  admission.role = "trainer-0";
  admission.requestId = "/session/" + harness.directory.filename().string();
  admission.attemptEpoch = ATTEMPT_EPOCH;
  admission.adapterId = "onnxruntime-cpu";
  admission.trainingRunner = harness.runner;
  admission.shards = harness.shards;
  return admission;
}

/** Install the report collector before the first advance(). */
void
collectReports(const SessionHarness& harness, NativeTrainingSession& session)
{
  const auto reports = harness.reports;
  session.setProgressSink([reports] (const NativeTrainingProgressReport& report) {
    reports->push_back(report);
  });
}

struct Drive
{
  std::vector<std::uint64_t> versions;
  unsigned advances = 0;
};

/** Advance until the terminal state; every intermediate call must complete. */
Drive
driveToTerminal(NativeTrainingSession& session)
{
  Drive drive;
  for (;;) {
    BOOST_REQUIRE(drive.advances < 32);
    const auto result = session.advance();
    ++drive.advances;
    if (result.state == NativeTrainingAdvance::Terminal)
      break;
    BOOST_REQUIRE(result.state == NativeTrainingAdvance::LocalExecution);
    drive.versions.push_back(session.committedVersion());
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
expectedParameters(const SessionHarness& harness, const TrainingProgram& program,
                   const NativeTrainingPlanV1& plan)
{
  TrainingLocalExecutor executor(program, harness.runner, plan.spec.optimizer);
  const auto load = harness.shards->load(harness.sealed.binding.shards.front());
  BOOST_REQUIRE(load.reader.has_value());
  auto state = executor.initialState();
  for (std::uint64_t step = 0; step < plan.totalSteps(); ++step) {
    state = executor.runDpStep(state, *load.reader,
                               static_cast<std::size_t>(step * SAMPLES_PER_STEP),
                               static_cast<std::size_t>(SAMPLES_PER_STEP),
                               static_cast<std::size_t>(SAMPLES_PER_STEP));
  }
  return state.parameters;
}

} // namespace

BOOST_AUTO_TEST_SUITE(DiTrainingSession)

// ---------------------------------------------------------------------------
// TrainingStateStore decision rules
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(CommitAdvancesTheCommittedVersionExactlyOnce)
{
  const auto layout = sessionLayout(1);
  const auto planDigest = nativePlanningDigest("spec294-session-store-plan");
  TrainingStateStore store(planDigest, "/session/store", ATTEMPT_EPOCH, layout,
                           std::vector<float>{0.5f});
  BOOST_CHECK_EQUAL(store.committedVersion(), 0U);
  BOOST_CHECK(!store.lastDecision().has_value());
  BOOST_CHECK_EQUAL(store.committedParameters().front(), 0.5f);

  TrainingDecisionRecord first;
  first.planDigest = planDigest;
  first.requestId = "/session/store";
  first.attemptEpoch = ATTEMPT_EPOCH;
  first.version = 1;
  first.members = {"trainer-0"};
  first.parameterDigest = nativeTrainingParameterDigest(layout, std::vector<float>{0.25f});
  const auto committed = store.commit(first, std::vector<float>{0.25f});
  BOOST_CHECK_EQUAL(committed.version, 1U);
  BOOST_CHECK_EQUAL(store.committedVersion(), 1U);
  BOOST_CHECK_EQUAL(store.committedParameters().front(), 0.25f);
  BOOST_REQUIRE(store.lastDecision().has_value());
  BOOST_CHECK_EQUAL(store.lastDecision()->version, 1U);
  BOOST_CHECK_EQUAL(store.lastDecision()->parameterDigest, first.parameterDigest);

  // Replaying the committed version must not advance or re-apply anything.
  const auto replay = first;
  BOOST_CHECK_THROW(store.commit(replay, std::vector<float>{0.25f}), std::invalid_argument);
  BOOST_CHECK_EQUAL(store.committedVersion(), 1U);
  BOOST_CHECK_EQUAL(store.committedParameters().front(), 0.25f);

  // The next consecutive version advances the store exactly once more.
  auto second = first;
  second.version = 2;
  second.parameterDigest = nativeTrainingParameterDigest(layout, std::vector<float>{0.125f});
  store.commit(second, std::vector<float>{0.125f});
  BOOST_CHECK_EQUAL(store.committedVersion(), 2U);
  BOOST_CHECK_EQUAL(store.committedParameters().front(), 0.125f);
  BOOST_CHECK_EQUAL(store.lastDecision()->version, 2U);
}

BOOST_AUTO_TEST_CASE(CandidateIdentityFollowsValuesAcrossCommitAndStart)
{
  const auto layout = sessionLayout(1);
  TrainingStateStore store(nativePlanningDigest("session-plan"), "/session/store",
                           ATTEMPT_EPOCH, layout, {0.5f});
  std::vector<float> candidate{0.0f};
  TrainingDecisionRecord decision{store.planDigest(), store.requestId(), ATTEMPT_EPOCH,
                                  1, {"trainer-0"}, store.parameterDigest(candidate)};
  BOOST_CHECK_EQUAL(decision.parameterDigest, nativeTrainingParameterDigest(layout, candidate));
  candidate.front() = -0.0f;
  BOOST_CHECK_THROW(store.commit(decision, candidate), std::invalid_argument);
  BOOST_CHECK_EQUAL(store.committedVersion(), 0U);
  BOOST_CHECK_THROW(store.parameterDigest({}), std::invalid_argument);
  // A failed conversion cannot populate the cache for a repeated invalid input.
  const std::vector<float> invalid{std::numeric_limits<float>::infinity()};
  for (int i = 0; i < 2; ++i)
    BOOST_CHECK_THROW(store.parameterDigest(invalid), std::invalid_argument);

  candidate.front() = 0.1f;
  decision.parameterDigest = store.parameterDigest(candidate);
  BOOST_CHECK_EQUAL(decision.parameterDigest, nativeTrainingParameterDigest(layout, candidate));
  auto wrong = decision;
  wrong.parameterDigest = nativePlanningDigest("foreign");
  BOOST_CHECK_THROW(store.commit(wrong, candidate), std::invalid_argument);
  store.commit(decision, candidate);
  BOOST_CHECK_EQUAL(store.parameterDigest(store.committedParameters()), decision.parameterDigest);
  candidate.front() = 0.25f;
  BOOST_CHECK_EQUAL(store.parameterDigest(candidate),
                    nativeTrainingParameterDigest(layout, candidate));
  BOOST_CHECK_EQUAL(store.parameterDigest(store.committedParameters()), decision.parameterDigest);
}

BOOST_AUTO_TEST_CASE(ParameterIdentityRespectsTheActiveRoundingMode)
{
  struct RestoreRounding
  {
    int saved = std::fegetround();
    ~RestoreRounding() { std::fesetround(saved); }
  } restore;
  const auto layout = sessionLayout(1);
  TrainingStateStore store(nativePlanningDigest("session-plan"), "/session/store",
                           ATTEMPT_EPOCH, layout, {0.5f});
  const std::vector<float> candidate{0.1f};
  for (int mode : {FE_TONEAREST, FE_UPWARD, FE_DOWNWARD, FE_TONEAREST}) {
    BOOST_REQUIRE_EQUAL(std::fesetround(mode), 0);
    std::string expected;
    try {
      expected = nativeTrainingParameterDigest(layout, candidate);
    }
    catch (const std::invalid_argument&) {
      BOOST_CHECK_THROW(store.parameterDigest(candidate), std::invalid_argument);
      continue;
    }
    BOOST_CHECK_EQUAL(store.parameterDigest(candidate), expected);
  }
}

#if defined(__GNUC__) && (defined(__i386__) || defined(__x86_64__)) && defined(__SSE__)
BOOST_AUTO_TEST_CASE(ParameterIdentityDoesNotReuseSubnormalConversions)
{
  struct RestoreControls
  {
    unsigned int saved = _mm_getcsr();
    ~RestoreControls() { _mm_setcsr(saved); }
  } controls;
  const auto layout = sessionLayout(1);
  TrainingStateStore store(nativePlanningDigest("session-plan"), "/session/store",
                           ATTEMPT_EPOCH, layout, {0.5f});
  const std::vector<float> candidate{std::numeric_limits<float>::denorm_min()};
  for (unsigned mode : {0U, 0x0040U, 0U}) {
    _mm_setcsr((controls.saved & ~0x0040U) | mode);
    BOOST_CHECK_EQUAL(store.parameterDigest(candidate),
                      nativeTrainingParameterDigest(layout, candidate));
  }
}
#endif

BOOST_AUTO_TEST_CASE(EveryInvalidDecisionIsRejectedBeforeAnyStateChange)
{
  const auto layout = sessionLayout(1);
  const auto planDigest = nativePlanningDigest("spec294-session-store-plan");
  TrainingStateStore store(planDigest, "/session/store", ATTEMPT_EPOCH, layout,
                           std::vector<float>{0.5f});
  const std::vector<float> candidate{0.75f};
  TrainingDecisionRecord valid;
  valid.planDigest = planDigest;
  valid.requestId = "/session/store";
  valid.attemptEpoch = ATTEMPT_EPOCH;
  valid.version = 1;
  valid.members = {"trainer-0"};
  valid.parameterDigest = nativeTrainingParameterDigest(layout, candidate);
  store.commit(valid, candidate);

  const auto expectRejected = [&store, &candidate] (const TrainingDecisionRecord& decision) {
    const auto version = store.committedVersion();
    const auto parameters = store.committedParameters();
    const auto lastVersion = store.lastDecision() ? store.lastDecision()->version : 0U;
    BOOST_CHECK_THROW(store.commit(decision, candidate), std::invalid_argument);
    BOOST_CHECK_EQUAL(store.committedVersion(), version);
    BOOST_CHECK(store.committedParameters() == parameters);
    BOOST_CHECK_EQUAL(store.lastDecision() ? store.lastDecision()->version : 0U, lastVersion);
  };

  auto foreignPlan = valid;
  foreignPlan.planDigest = nativePlanningDigest("spec294-session-other-plan");
  expectRejected(foreignPlan);

  auto foreignRequest = valid;
  foreignRequest.requestId = "/session/other";
  expectRejected(foreignRequest);

  auto staleAttempt = valid;
  staleAttempt.attemptEpoch = ATTEMPT_EPOCH + 1;
  expectRejected(staleAttempt);

  auto replayed = valid;
  replayed.version = 1;
  expectRejected(replayed);

  auto skipped = valid;
  skipped.version = 3;
  expectRejected(skipped);

  // The member-set cases carry the next consecutive version, so the version
  // rule passes and the member rule is the boundary that rejects them.
  auto emptyMembers = valid;
  emptyMembers.version = 2;
  emptyMembers.members.clear();
  expectRejected(emptyMembers);

  auto unsortedMembers = valid;
  unsortedMembers.version = 2;
  unsortedMembers.members = {"trainer-1", "trainer-0"};
  expectRejected(unsortedMembers);

  auto duplicatedMembers = valid;
  duplicatedMembers.version = 2;
  duplicatedMembers.members = {"trainer-0", "trainer-0"};
  expectRejected(duplicatedMembers);

  auto wrongDigest = valid;
  wrongDigest.version = 2;
  wrongDigest.parameterDigest = nativeTrainingParameterDigest(layout, std::vector<float>{0.5f});
  expectRejected(wrongDigest);

  // No rejection disturbed the store: the committed state is still version 1
  // with the first candidate, and the next consecutive decision still applies.
  BOOST_CHECK_EQUAL(store.committedVersion(), 1U);
  BOOST_CHECK_EQUAL(store.committedParameters().front(), 0.75f);
  auto next = valid;
  next.version = 2;
  next.parameterDigest = nativeTrainingParameterDigest(layout, std::vector<float>{0.625f});
  store.commit(next, std::vector<float>{0.625f});
  BOOST_CHECK_EQUAL(store.committedVersion(), 2U);
  BOOST_CHECK_EQUAL(store.committedParameters().front(), 0.625f);
}

// ---------------------------------------------------------------------------
// One real single-replica session over the fixture training graph
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(SingleReplicaSessionCommitsEveryStepAndSettlesTheCanonicalResult)
{
  FixtureDirectory fixture;
  const auto harness = makeHarness(fixture, "session", 1, 0.5f, 4);
  const auto& plan = *harness.sealed.plan;
  BOOST_REQUIRE_EQUAL(plan.totalSteps(), 4U);
  BOOST_REQUIRE_EQUAL(plan.spec.replicas, 1U);

  auto session = std::make_shared<NativeTrainingSession>(makeAdmission(harness));
  collectReports(harness, *session);
  BOOST_CHECK_EQUAL(session->role(), std::string("trainer-0"));
  BOOST_CHECK_EQUAL(session->planDigest(), harness.sealed.binding.planDigest);
  BOOST_CHECK_EQUAL(session->committedVersion(), 0U);
  BOOST_CHECK(!session->terminal());

  const auto drive = driveToTerminal(*session);
  // One commit per global step, in order.
  BOOST_REQUIRE_EQUAL(drive.versions.size(), 4U);
  BOOST_CHECK_EQUAL(drive.versions[0], 1U);
  BOOST_CHECK_EQUAL(drive.versions[1], 2U);
  BOOST_CHECK_EQUAL(drive.versions[2], 3U);
  BOOST_CHECK_EQUAL(drive.versions[3], 4U);
  BOOST_CHECK(session->terminal());
  BOOST_CHECK_EQUAL(session->committedVersion(), 4U);

  // Progress: monotone sequence, completed/total from committed steps.
  const auto& reports = *harness.reports;
  BOOST_REQUIRE(!reports.empty());
  std::uint64_t previousCompleted = 0;
  std::uint64_t previousSequence = 0;
  bool sawEveryCompleted = true;
  std::vector<bool> seen(5, false);
  for (const auto& report : reports) {
    const auto details = nativeParseJson(report.details);
    BOOST_CHECK_EQUAL(details.at("schema").get<std::string>(),
                      std::string(NATIVE_TRAINING_PROGRESS_SCHEMA_V1));
    BOOST_CHECK_EQUAL(details.at("request_id").get<std::string>(), session->requestId());
    BOOST_CHECK_EQUAL(details.at("plan_digest").get<std::string>(), session->planDigest());
    BOOST_CHECK_EQUAL(details.at("role").get<std::string>(), std::string("trainer-0"));
    BOOST_CHECK_EQUAL(details.at("total").get<std::uint64_t>(), 4U);
    BOOST_CHECK_EQUAL(report.total, 4U);
    BOOST_CHECK_EQUAL(report.completed, details.at("completed").get<std::uint64_t>());
    BOOST_CHECK_EQUAL(details.at("loss_basis").get<std::string>(), std::string("global"));
    BOOST_CHECK(details.at("latest_snapshot_digest").get<std::string>().empty());
    BOOST_CHECK(details.at("failure_boundary").get<std::string>().empty());
    const auto completed = details.at("completed").get<std::uint64_t>();
    const auto sequence = details.at("sequence").get<std::uint64_t>();
    BOOST_CHECK_GE(completed, previousCompleted);
    BOOST_CHECK_GT(sequence, previousSequence);
    BOOST_CHECK_EQUAL(details.at("phase").get<std::string>(), report.phase);
    previousCompleted = completed;
    previousSequence = sequence;
    if (completed < seen.size())
      seen[static_cast<std::size_t>(completed)] = true;
  }
  for (const auto value : seen)
    sawEveryCompleted = sawEveryCompleted && value;
  BOOST_CHECK(sawEveryCompleted);
  BOOST_CHECK_EQUAL(reports.back().phase, std::string("complete"));
  BOOST_CHECK_EQUAL(reports.back().completed, 4U);

  // Terminal result: the canonical ndnsf-di-training-result-v1 of this plan.
  const auto& encoded = session->terminalResult();
  const std::string wire(encoded.begin(), encoded.end());
  const auto result = nativeParseJson(wire);
  BOOST_CHECK_EQUAL(nativeCanonicalJson(result), wire);
  BOOST_CHECK_EQUAL(result.at("schema").get<std::string>(),
                    std::string(NATIVE_TRAINING_RESULT_SCHEMA_V1));
  BOOST_CHECK_EQUAL(result.at("request_id").get<std::string>(), session->requestId());
  BOOST_CHECK_EQUAL(result.at("plan_digest").get<std::string>(), harness.sealed.binding.planDigest);
  BOOST_CHECK_EQUAL(result.at("program_digest").get<std::string>(), plan.programDigest);
  BOOST_CHECK_EQUAL(result.at("layout_digest").get<std::string>(), plan.layoutDigest);
  BOOST_CHECK_EQUAL(result.at("initializer_digest").get<std::string>(), plan.initializerDigest);
  BOOST_CHECK_EQUAL(result.at("frozen_base_digest").get<std::string>(), plan.frozenBaseDigest);
  BOOST_CHECK_EQUAL(result.at("final_version").get<std::uint64_t>(), 4U);
  BOOST_CHECK_EQUAL(result.at("member_count").get<std::uint64_t>(), 1U);

  const auto& table = result.at("parameters");
  BOOST_REQUIRE_EQUAL(table.size(), harness.layout.parameters.size());
  std::uint64_t totalValues = 0;
  for (std::size_t index = 0; index < harness.layout.parameters.size(); ++index) {
    const auto& parameter = harness.layout.parameters[index];
    const auto& entry = table[index];
    BOOST_CHECK_EQUAL(entry.at("name").get<std::string>(), parameter.name);
    BOOST_CHECK_EQUAL(entry.at("dtype").get<std::string>(), std::string("float32"));
    BOOST_CHECK(entry.at("shape").get<std::vector<std::int64_t>>() == parameter.shape);
    BOOST_CHECK_EQUAL(entry.at("values").size(), 1U);
    totalValues += entry.at("values").size();
  }
  BOOST_CHECK_EQUAL(totalValues * sizeof(float), harness.layout.parameterCount() * sizeof(float));
  const auto values = tableValues(table);
  BOOST_CHECK_EQUAL(result.at("parameter_digest").get<std::string>(),
                    nativeTrainingParameterDigest(harness.layout, values));
  BOOST_CHECK(values == expectedParameters(harness, harness.sealed.program, plan));
  BOOST_CHECK_LE(encoded.size(), plan.spec.maxResultBytes);
}

// ---------------------------------------------------------------------------
// Terminal state, idempotence and release
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(TerminalStateIsStableAndResultIsOnlyValidThere)
{
  FixtureDirectory fixture;
  const auto harness = makeHarness(fixture, "terminal", 1, 0.5f, 4);
  auto session = std::make_shared<NativeTrainingSession>(makeAdmission(harness));
  collectReports(harness, *session);

  BOOST_CHECK_THROW(session->terminalResult(), std::logic_error);
  const auto drive = driveToTerminal(*session);
  BOOST_REQUIRE_EQUAL(drive.versions.size(), 4U);
  const auto encoded = session->terminalResult();
  BOOST_CHECK(!encoded.empty());

  // Repeated advance() calls keep returning the same terminal state and never
  // commit again.
  for (unsigned repeat = 0; repeat < 3; ++repeat) {
    const auto again = session->advance();
    BOOST_CHECK(again.state == NativeTrainingAdvance::Terminal);
    BOOST_CHECK_EQUAL(session->committedVersion(), 4U);
    BOOST_CHECK(session->terminalResult() == encoded);
  }
  BOOST_CHECK_EQUAL(harness.reports->back().phase, std::string("complete"));

  // release() destroys the retained result and leaves no state behind.
  session->release();
  BOOST_CHECK_THROW(session->terminalResult(), std::logic_error);
  BOOST_REQUIRE_NO_THROW(session->advance());
  BOOST_CHECK(session->terminal());
  BOOST_CHECK_EQUAL(session->committedVersion(), 4U);
  BOOST_CHECK_THROW(session->terminalResult(), std::logic_error);
}

// ---------------------------------------------------------------------------
// Wait path
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(PendingShardLoadParksTheSessionWithoutLosingOrDuplicatingAStep)
{
  FixtureDirectory fixture;
  const auto harness = makeHarness(fixture, "wait", 1, 0.5f, 4);
  auto pending = std::make_shared<PendingShardSource>(harness.shards);
  auto admission = makeAdmission(harness);
  admission.shards = pending;
  auto session = std::make_shared<NativeTrainingSession>(std::move(admission));
  collectReports(harness, *session);

  const auto waiting = session->advance();
  BOOST_CHECK(waiting.state == NativeTrainingAdvance::Wait);
  BOOST_CHECK(waiting.resume.valid());
  BOOST_CHECK_EQUAL(session->committedVersion(), 0U);
  BOOST_CHECK(!session->terminal());

  pending->satisfy();
  const auto resumed = session->advance();
  BOOST_CHECK(resumed.state == NativeTrainingAdvance::LocalExecution);
  BOOST_CHECK_EQUAL(session->committedVersion(), 1U);

  std::vector<std::uint64_t> versions{session->committedVersion()};
  unsigned advances = 0;
  while (!session->terminal()) {
    BOOST_REQUIRE(advances < 16);
    const auto result = session->advance();
    ++advances;
    if (result.state == NativeTrainingAdvance::LocalExecution)
      versions.push_back(session->committedVersion());
    else
      BOOST_REQUIRE(result.state == NativeTrainingAdvance::Terminal);
  }
  // Exactly one commit per step: no duplicate commit and no lost step.
  BOOST_REQUIRE_EQUAL(versions.size(), 4U);
  for (std::size_t index = 0; index < versions.size(); ++index)
    BOOST_CHECK_EQUAL(versions[index], index + 1);

  const auto result = nativeParseJson(std::string(session->terminalResult().begin(),
                                                  session->terminalResult().end()));
  BOOST_CHECK_EQUAL(result.at("final_version").get<std::uint64_t>(), 4U);
  BOOST_CHECK(tableValues(result.at("parameters")) ==
              expectedParameters(harness, harness.sealed.program, *harness.sealed.plan));
}

// ---------------------------------------------------------------------------
// Rejections before any sample is read
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(TamperedRoleBindingIsRejectedBeforeAnyShardLoad)
{
  FixtureDirectory fixture;
  const auto harness = makeHarness(fixture, "binding", 1, 0.5f, 4);
  auto tampered = harness.sealed.binding;
  tampered.trainingHostBytes += 1;
  const auto message = rejectionOf([&harness, &tampered] {
    NativeTrainingSession session(makeAdmission(harness, nullptr, &tampered));
  });
  BOOST_CHECK_MESSAGE(contains(message, "resource increment"), "unexpected rejection: " + message);
  BOOST_CHECK_EQUAL(harness.shards->loads(), 0U);
}

BOOST_AUTO_TEST_CASE(ProgramThatDiffersFromTheSealedPlanIsRejectedBeforeAnyShardLoad)
{
  FixtureDirectory fixture;
  const auto harness = makeHarness(fixture, "program", 1, 0.5f, 4);
  const auto foreign = TrainingProgram("train", "predict", harness.layout,
                                       std::vector<std::vector<float>>{{0.25f}},
                                       nativePlanningDigest("program-frozen-base"));
  const auto message = rejectionOf([&harness, &foreign] {
    NativeTrainingSession session(makeAdmission(harness, &foreign, nullptr));
  });
  BOOST_CHECK_MESSAGE(contains(message, "program digest"), "unexpected rejection: " + message);
  BOOST_CHECK_EQUAL(harness.shards->loads(), 0U);
}

BOOST_AUTO_TEST_CASE(BindingThatAuthorizesAnotherShardIdentityIsRejectedBeforeAnyShardLoad)
{
  FixtureDirectory fixture;
  const auto harness = makeHarness(fixture, "identity", 1, 0.5f, 4);
  auto tampered = harness.sealed.binding;
  BOOST_REQUIRE_EQUAL(tampered.shards.size(), 1U);
  BOOST_CHECK(harness.sealed.plan->spec.roleShardIds().at(0) ==
              std::vector<std::string>{"shard-0"});
  tampered.shards.front().id = "shard-9";
  const auto message = rejectionOf([&harness, &tampered] {
    NativeTrainingSession session(makeAdmission(harness, nullptr, &tampered));
  });
  // The binding no longer authorizes the shard the sealed plan names, so the
  // session must refuse the role before it asks the shard source for anything.
  BOOST_CHECK_MESSAGE(contains(message, "sealed plan contract"),
                      "unexpected rejection: " + message);
  BOOST_CHECK_EQUAL(harness.shards->loads(), 0U);
}

BOOST_AUTO_TEST_CASE(ShardWhoseVersionOrDigestDiffersIsRejectedBeforeAnySampleIsRead)
{
  FixtureDirectory fixture;
  const auto harness = makeHarness(fixture, "shard", 1, 0.5f, 4);
  {
    const auto stale = std::make_shared<SubstitutedShardSource>(
      harness.directory, SAMPLE_CAPACITY, "v0", harness.shardDigest);
    auto admission = makeAdmission(harness);
    admission.shards = stale;
    auto session = std::make_shared<NativeTrainingSession>(std::move(admission));
    collectReports(harness, *session);
    const auto message = rejectionOf([session] { session->advance(); });
    BOOST_CHECK_MESSAGE(contains(message, "admitted identity"), "unexpected rejection: " + message);
    BOOST_CHECK_EQUAL(stale->loads(), 1U);
    BOOST_CHECK_EQUAL(session->committedVersion(), 0U);
    BOOST_CHECK(!session->terminal());
    BOOST_CHECK_THROW(session->terminalResult(), std::logic_error);
    for (const auto& report : *harness.reports)
      BOOST_CHECK(report.phase != "computing");
  }
  {
    const auto substituted = std::make_shared<SubstitutedShardSource>(
      harness.directory, SAMPLE_CAPACITY, "v1", nativePlanningDigest("spec294-other-shard"));
    auto admission = makeAdmission(harness);
    admission.shards = substituted;
    auto session = std::make_shared<NativeTrainingSession>(std::move(admission));
    collectReports(harness, *session);
    const auto message = rejectionOf([session] { session->advance(); });
    BOOST_CHECK_MESSAGE(contains(message, "admitted identity"), "unexpected rejection: " + message);
    BOOST_CHECK_EQUAL(substituted->loads(), 1U);
    BOOST_CHECK_EQUAL(session->committedVersion(), 0U);
    BOOST_CHECK(!session->terminal());
    for (const auto& report : *harness.reports)
      BOOST_CHECK(report.phase != "computing");
  }
  {
    // The verifying source itself must refuse a tampered shard file.
    const auto tamperedPath = harness.directory / "shard-0.shard";
    ShardFile shard;
    shard.version = "v1";
    shard.featureWidth = 1;
    shard.labelWidth = 1;
    shard.samples = sessionSamples(4 * SAMPLES_PER_STEP);
    shard.samples.front().labels.front() = 7.5f;
    writeShardFile(tamperedPath, shard);
    const auto message = rejectionOf([session = std::make_shared<NativeTrainingSession>(
                                        makeAdmission(harness))] { session->advance(); });
    BOOST_CHECK_MESSAGE(contains(message, "digest differs from the admitted digest"),
                        "unexpected rejection: " + message);
  }
}

BOOST_AUTO_TEST_CASE(RangeOutsideTheSealedTableIsRejectedBeforeAnySampleIsRead)
{
  FixtureDirectory fixture;
  const auto harness = makeHarness(fixture, "range", 1, 0.5f, 4);
  {
    // A step range outside the role's sealed owned range cannot even be sealed.
    auto spec = sessionSpec(4, harness.shardDigest);
    spec.steps[3].ranges[0].range.count = SAMPLES_PER_STEP + 1;
    const auto message = rejectionOf([&harness, &spec] {
      const auto sealed = makeSessionPlan(harness.layout,
        std::vector<std::vector<float>>{{0.5f}}, "range", spec);
      NativeTrainingSession session(makeAdmission(harness, &sealed.program, &sealed.binding));
    });
    BOOST_CHECK_MESSAGE(contains(message, "step range"), "unexpected rejection: " + message);
    BOOST_CHECK_EQUAL(harness.shards->loads(), 0U);
  }
  {
    // A shard shorter than the sealed range is refused before the first read.
    const auto short0 = std::make_shared<TruncatedShardSource>(harness.directory, SAMPLE_CAPACITY,
                                                              SAMPLES_PER_STEP - 1);
    auto admission = makeAdmission(harness);
    admission.shards = short0;
    auto session = std::make_shared<NativeTrainingSession>(std::move(admission));
    collectReports(harness, *session);
    const auto message = rejectionOf([session] { session->advance(); });
    BOOST_CHECK_MESSAGE(contains(message, "exceeds the admitted shard"),
                        "unexpected rejection: " + message);
    BOOST_CHECK_EQUAL(short0->loads(), 1U);
    BOOST_CHECK_EQUAL(session->committedVersion(), 0U);
    BOOST_CHECK(!session->terminal());
    for (const auto& report : *harness.reports)
      BOOST_CHECK(report.phase != "computing");
  }
}

BOOST_AUTO_TEST_CASE(SingleReplicaFedAvgRequiresTheEntireAdmittedShard)
{
  FixtureDirectory fixture;
  auto harness = makeHarness(fixture, "fedavg", 1, 0.5f, 1);
  auto spec = makeFedAvgSpec(1, 1);
  auto& shard = spec.roles.front().shard;
  shard.digest = harness.shardDigest;
  shard.count = SAMPLES_PER_STEP - 1;
  for (const auto begin : {0U, 1U}) {
    shard.begin = begin;
    harness.sealed = makeSessionPlan(harness.layout, {{0.5f}}, "fedavg", spec);
    NativeTrainingSession session(makeAdmission(harness));
    collectReports(harness, session);
    BOOST_CHECK_EXCEPTION(session.advance(), std::invalid_argument, [] (const auto& error) {
      return std::string(error.what()) ==
             "training federated shard range does not cover its admitted shard";
    });
    BOOST_CHECK_EQUAL(session.committedVersion(), 0U);
    BOOST_CHECK_THROW(session.terminalResult(), std::logic_error);
    for (const auto& report : *harness.reports)
      BOOST_CHECK(report.phase != "computing");
    harness.reports->clear();
  }

  shard.begin = 0;
  shard.count = SAMPLES_PER_STEP;
  harness.sealed = makeSessionPlan(harness.layout, {{0.5f}}, "fedavg", spec);
  NativeTrainingSession session(makeAdmission(harness));
  collectReports(harness, session);
  driveToTerminal(session);
  BOOST_CHECK_EQUAL(session.committedVersion(), 1U);
  BOOST_REQUIRE(!harness.reports->empty());
  const auto progress = nativeParseJson(harness.reports->back().details);
  BOOST_CHECK_EQUAL(progress.at("local_valid_samples").get<std::uint64_t>(), shard.count);
}

BOOST_AUTO_TEST_CASE(ExecutionGuardFailureRejectsWithoutCommittingOrSettling)
{
  FixtureDirectory fixture;
  const auto harness = makeHarness(fixture, "guard", 1, 0.5f, 4);
  {
    // Cancellation before the session starts: nothing is admitted at all.
    auto session = std::make_shared<NativeTrainingSession>(makeAdmission(harness));
    collectReports(harness, *session);
    session->setExecutionGuard([] { throw std::runtime_error("training attempt was cancelled"); });
    const auto message = rejectionOf([session] { session->advance(); });
    BOOST_CHECK_MESSAGE(contains(message, "cancelled"), "unexpected rejection: " + message);
    // A cancelled attempt may report its own failure boundary, but it must
    // never report admitted work.
    for (const auto& report : *harness.reports)
      BOOST_CHECK_EQUAL(report.phase, std::string("failed"));
    BOOST_CHECK_EQUAL(harness.shards->loads(), 0U);
    BOOST_CHECK_EQUAL(session->committedVersion(), 0U);
    BOOST_CHECK(!session->terminal());
    BOOST_CHECK_THROW(session->terminalResult(), std::logic_error);
  }
  {
    // An attempt that expires after admission but before computation.
    auto session = std::make_shared<NativeTrainingSession>(makeAdmission(harness));
    collectReports(harness, *session);
    auto calls = std::make_shared<unsigned>(0);
    session->setExecutionGuard([calls] {
      if (++*calls >= 2)
        throw std::runtime_error("training attempt is no longer current");
    });
    const auto message = rejectionOf([session] { session->advance(); });
    BOOST_CHECK_MESSAGE(contains(message, "no longer current"), "unexpected rejection: " + message);
    BOOST_CHECK_EQUAL(harness.shards->loads(), 1U);
    BOOST_CHECK_EQUAL(session->committedVersion(), 0U);
    BOOST_CHECK(!session->terminal());
    BOOST_CHECK_THROW(session->terminalResult(), std::logic_error);
    for (const auto& report : *harness.reports)
      BOOST_CHECK(report.phase != "computing");
  }
}

// ---------------------------------------------------------------------------
// Isolation between two requests on the same graph
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(TwoSessionsOnOneGraphStartFromTheirOwnSealedInitialValues)
{
  FixtureDirectory fixture;
  const auto harness = makeHarness(fixture, "isolation", 1, 0.5f, 4);
  const auto spec = sessionSpec(4, harness.shardDigest);
  const auto first = makeSessionPlan(harness.layout, std::vector<std::vector<float>>{{0.5f}},
                                     "isolation-a", spec);
  const auto second = makeSessionPlan(harness.layout, std::vector<std::vector<float>>{{-0.25f}},
                                      "isolation-b", spec);
  BOOST_CHECK(first.program.digest() != second.program.digest());

  auto firstSession = std::make_shared<NativeTrainingSession>(
    makeAdmission(harness, &first.program, &first.binding, &first.plan));
  auto secondSession = std::make_shared<NativeTrainingSession>(
    makeAdmission(harness, &second.program, &second.binding, &second.plan));
  driveToTerminal(*firstSession);
  driveToTerminal(*secondSession);

  const auto firstValues = tableValues(nativeParseJson(std::string(
    firstSession->terminalResult().begin(), firstSession->terminalResult().end())).at("parameters"));
  const auto secondValues = tableValues(nativeParseJson(std::string(
    secondSession->terminalResult().begin(), secondSession->terminalResult().end()))
    .at("parameters"));
  BOOST_REQUIRE_EQUAL(firstValues.size(), 1U);
  BOOST_REQUIRE_EQUAL(secondValues.size(), 1U);
  // Each session committed its own sealed initial values, not the other's.
  BOOST_CHECK(firstValues == expectedParameters(harness, first.program, *first.plan));
  BOOST_CHECK(secondValues == expectedParameters(harness, second.program, *second.plan));
  BOOST_CHECK(firstValues.front() != secondValues.front());
  // Both trajectories move upward from their own sealed initial value, so a
  // session that had inherited the other request's state would not match.
  BOOST_CHECK(firstValues.front() > 0.5f);
  BOOST_CHECK(secondValues.front() > -0.25f);
  BOOST_CHECK(secondValues.front() < firstValues.front());

  // A later request on the same graph repeats its own result exactly.
  auto repeat = std::make_shared<NativeTrainingSession>(
    makeAdmission(harness, &first.program, &first.binding, &first.plan));
  driveToTerminal(*repeat);
  const auto repeatValues = tableValues(nativeParseJson(std::string(
    repeat->terminalResult().begin(), repeat->terminalResult().end())).at("parameters"));
  BOOST_CHECK(repeatValues == firstValues);
}

// ---------------------------------------------------------------------------
// Commit, completion and result bounds
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(ReadyDoesNotAuthorizeCommitAfterCancellationOrExpiry)
{
  FixtureDirectory fixture;
  for (const bool expire : {false, true}) {
    const auto harness = makeHarness(fixture, expire ? "expiry" : "cancel", 1, 0.5f, 1);
    auto admission = makeAdmission(harness);
    bool ready = false;
    admission.progressSink = [&] (const NativeTrainingProgressReport& report) {
      if (report.phase == "ready")
        ready = true;
      BOOST_CHECK_EQUAL(report.completed, 0U);
    };
    admission.executionGuard = [&] {
      if (ready && !expire)
        throw std::runtime_error("cancelled after ready");
    };
    admission.waitDeadline = [&] {
      using Clock = std::chrono::steady_clock;
      return ready && expire ? Clock::time_point::min() : Clock::time_point::max();
    };
    NativeTrainingSession session(std::move(admission));
    const auto message = rejectionOf([&] { session.advance(); });
    BOOST_CHECK(ready);
    BOOST_CHECK_MESSAGE(contains(message, expire ? "deadline expired" : "cancelled"), message);
    BOOST_CHECK_EQUAL(session.committedVersion(), 0U);
    BOOST_CHECK_THROW(session.advance(), std::runtime_error);
    BOOST_CHECK_THROW(session.terminalResult(), std::logic_error);
  }
}

BOOST_AUTO_TEST_CASE(FailedCompletionReportCannotTurnIntoSuccessOnRepeatedAdvance)
{
  FixtureDirectory fixture;
  const auto harness = makeHarness(fixture, "complete", 1, 0.5f, 1);
  NativeTrainingSession session(makeAdmission(harness));
  session.setProgressSink([] (const NativeTrainingProgressReport& report) {
    if (report.phase == "complete")
      throw std::runtime_error("completion report failed");
  });
  BOOST_REQUIRE(session.advance().state == NativeTrainingAdvance::LocalExecution);
  for (unsigned i = 0; i < 2; ++i) {
    BOOST_CHECK_EQUAL(rejectionOf([&] { session.advance(); }), "completion report failed");
    BOOST_CHECK(!session.terminal());
    BOOST_CHECK_THROW(session.terminalResult(), std::logic_error);
  }
  BOOST_CHECK_EQUAL(session.committedVersion(), 1U);
}

BOOST_AUTO_TEST_CASE(ResultLargerThanTheSealedBoundIsRejected)
{
  FixtureDirectory fixture;
  // 128 single-value parameters: the canonical parameter table alone exceeds
  // the encoded result lower bound a sealed plan may carry.
  const auto bound = nativeTrainingResultBytes(nativeTrainingGeometryFromLayout(sessionLayout(128)));
  const auto harness = makeHarness(fixture, "bound", 128, 0.5f, 1, bound);
  BOOST_CHECK_EQUAL(harness.sealed.plan->spec.maxResultBytes, bound);

  auto session = std::make_shared<NativeTrainingSession>(makeAdmission(harness));
  collectReports(harness, *session);
  // The single global step commits; settling the terminal result is what the
  // sealed bound must refuse.
  std::string message;
  for (unsigned attempt = 0; attempt < 8 && message.empty(); ++attempt)
    message = rejectionOf([session] { session->advance(); });
  BOOST_CHECK_MESSAGE(contains(message, "result bound"), "unexpected rejection: " + message);
  BOOST_CHECK_EQUAL(session->committedVersion(), 1U);
  BOOST_CHECK(!session->terminal());
  BOOST_CHECK_THROW(session->terminalResult(), std::logic_error);
  BOOST_CHECK_EQUAL(harness.reports->back().phase, std::string("failed"));
}

BOOST_AUTO_TEST_SUITE_END()

} // namespace ndnsf::di::test
