// Spec 294 T007 pre-install rehearsal for the real handwritten-digit task.
//
// Drive production NativeTrainingSession instances over a local test bus and
// real ONNX Runtime graphs. Compare each decision against the independent
// FP64 reference in tests/fixtures/spec294/digits-task.hpp. The installed
// network experiment uses tests/installed-api/installed-training-probe.cpp.
//
// Build and run commands are in Experiments/recipes/spec294-optdigits.md.

#include "NDNSF-DistributedInference/cpp/adapters/onnx/NativeOnnxRecipeAssembler.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/OnnxRuntimeModelRunner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeModelRunner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-local.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-checkpoint.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-program.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-provider-session.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-state-store.hpp"
#include "tests/fixtures/native-dependency-bus.hpp"
#include "tests/fixtures/spec294/digits-task.hpp"
#include "tests/fixtures/spec294/training-session-transport.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <unistd.h>

using namespace ndnsf::di;
using namespace ndnsf::di::digits_fixture;

namespace {

// Plan tolerances: single FP32 step vs reference (1e-5, 1e-4); accumulated
// steps, rounds and prediction (5e-5, 5e-4).  The rehearsal uses the stricter
// accumulated bound the installed digit checks also apply.
constexpr double kSingleStepAtol = 1e-5;
constexpr double kSingleStepRtol = 1e-4;
constexpr double kAccumulatedAtol = 5e-5;
constexpr double kAccumulatedRtol = 5e-4;

std::shared_ptr<NativeModelRunner>
createOnnxRunner(const std::filesystem::path& modelPath,
                 const std::vector<std::string>& inputs,
                 const std::vector<std::string>& outputs,
                 const std::string& bundleScope)
{
  auto join = [] (const std::vector<std::string>& names) {
    std::string result;
    for (std::size_t index = 0; index < names.size(); ++index)
      result += (index == 0 ? "" : ",") + names[index];
    return result;
  };
  RegistryNativeModelRunnerFactory factory;
  registerOnnxRuntimeBackend(factory);
  return factory.create(NativeModelRunnerSpec{
    "/DigitsRehearsalRole", "onnx-model", "onnxruntime", modelPath.string(),
    {{"inputNames", join(inputs)}, {"outputNames", join(outputs)},
     {"forceOutputBundle", "true"}, {"outputBundleScope", bundleScope}}});
}

/** The same trainable layout the probe prepares for the digit task. */
TrainingLayout
digitsLayout()
{
  TrainingLayout layout;
  layout.inputs = {{"X", "float32", {kSampleCapacity, kFeatureWidth}},
                   {"Y", "float32", {kSampleCapacity, kLabelWidth}},
                   {"mask", "float32", {kSampleCapacity, 1}}};
  layout.parameters = {
    {"A1", "grad_A1", "float32", {2, kFeatureWidth}, 0, "W0_1", "layer1", "A", 2, kLoraAlpha},
    {"B1", "grad_B1", "float32", {kHiddenWidth, 2}, 128, "W0_1", "layer1", "B", 2, kLoraAlpha},
    {"A2", "grad_A2", "float32", {2, kHiddenWidth}, 192, "W0_2", "layer2", "A", 2, kLoraAlpha},
    {"B2", "grad_B2", "float32", {kLabelWidth, 2}, 256, "W0_2", "layer2", "B", 2, kLoraAlpha}};
  layout.outputNames = {"lossSum", "grad_A1", "grad_B1", "grad_A2", "grad_B2"};
  layout.predictionInputs = {{"X", "float32", {kSampleCapacity, kFeatureWidth}}};
  layout.predictionOutputNames = {"logits"};
  layout.frozenInitializers = {"W0_1", "W0_2", "alpha_r"};
  layout.sampleCapacity = kSampleCapacity;
  return layout;
}

/** Flat FP64 vector in the program parameter order A1, B1, A2, B2. */
std::vector<double>
flattenDouble(const DigitsState& state)
{
  std::vector<double> out;
  for (const auto value : state.a1) out.push_back(value);
  for (const auto value : state.b1) out.push_back(value);
  for (const auto value : state.a2) out.push_back(value);
  for (const auto value : state.b2) out.push_back(value);
  return out;
}

/** Write the installed provider's canonical shard format, preserving row order. */
TrainingRoleAssignment
prepareShard(const std::filesystem::path& root, std::uint64_t role,
             const std::vector<DigitsSample>& samples)
{
  const auto id = "digits-role" + std::to_string(role);
  NativeJson rows = NativeJson::array();
  for (const auto& sample : samples)
    rows.push_back(NativeJson{{"features", sample.features}, {"labels", sample.labels}});
  const auto wire = nativeCanonicalJson(NativeJson{
    {"schema", TRAINING_PROVIDER_SHARD_SCHEMA_V1}, {"id", id}, {"version", "v1"},
    {"feature_width", kFeatureWidth}, {"label_width", kLabelWidth}, {"samples", std::move(rows)}});
  std::filesystem::create_directories(root / id);
  std::ofstream file(root / id / "v1.shard", std::ios::binary);
  file.write(wire.data(), static_cast<std::streamsize>(wire.size()));
  file.close();
  if (!file)
    throw std::runtime_error("failed to write " + id);
  return {role, {id, "v1", nativePlanningDigest(wire), 0, samples.size(), kBatchRows}};
}

struct Commit
{
  TrainingLocalState state;
  double meanLoss = 0.0;
};

/** Capture each complete state before the next version replaces it. */
class CommitObserver final : public TrainingCheckpointPublisher
{
public:
  CommitObserver(const NativeTrainingPlanV1& plan, const std::filesystem::path& root)
    : contract(TrainingCheckpointContract::fromPlan(plan))
  {
    TrainingCheckpointStore::Options options;
    options.directory = root;
    options.quotaBytes = 4U << 20;
    options.validityMs = 1800000;
    std::filesystem::create_directories(root);
    std::filesystem::permissions(root, std::filesystem::perms::owner_all);
    store = std::make_shared<TrainingCheckpointStore>(std::move(options));
  }

  void
  publish(const TrainingCheckpointReference& reference) override
  {
    auto snapshot = store->loadCheckpoint(reference.reference, contract);
    if (snapshot.parentVersion != commits.size() || snapshot.completedVersion != commits.size() + 1 ||
        snapshot.updates != snapshot.completedVersion ||
        snapshot.parameters.size() != kTrainableParameters || !std::isfinite(meanLoss))
      throw std::runtime_error("inconsistent checkpoint at " + std::to_string(commits.size() + 1));
    Commit commit;
    commit.meanLoss = meanLoss;
    commit.state.updates = snapshot.updates;
    commit.state.parameters = std::move(snapshot.parameters);
    commits.push_back(std::move(commit));
    meanLoss = std::numeric_limits<double>::quiet_NaN();
  }

  TrainingCheckpointContract contract;
  std::shared_ptr<TrainingCheckpointStore> store;
  std::vector<Commit> commits;
  double meanLoss = std::numeric_limits<double>::quiet_NaN();
};

/** Both production sessions must reach the last observed decision. */
std::vector<Commit>
collectCommits(const TrainingProgram& program, const std::shared_ptr<NativeModelRunner>& runner,
               const std::filesystem::path& root, const std::string& frozenDigest,
               const std::string& trainingDigest, const std::string& graphDigest,
               const std::vector<TrainingRoleAssignment>& roles,
               bool fedAvg)
{
  namespace sf = training_session_fixture;
  TrainingSpec spec;
  spec.mode = fedAvg ? TrainingReplicaMode::FedAvg : TrainingReplicaMode::SyncDp;
  spec.replicas = 2;
  spec.roles = roles;
  spec.optimizer = {TrainingOptimizerKind::Sgd, kLearningRate};
  spec.maxResultBytes = 1U << 20;
  spec.checkpointEvery = 1;
  if (fedAvg) {
    spec.rounds = kFedAvgRounds;
  }
  else {
    std::uint64_t cursor = 0;
    for (std::uint64_t step = 0; step < kDpSteps; ++step) {
      auto left = roles.at(0).shard;
      auto right = roles.at(1).shard;
      left.begin = 24 * step;
      left.count = 24;
      right.begin = cursor;
      right.count = kRole1GroupCounts[step % 3];
      cursor += right.count;
      spec.steps.push_back({step, {{0, left}, {1, right}}});
    }
  }
  const auto plan = std::make_shared<const NativeTrainingPlanV1>(buildNativeTrainingPlanV1(
    spec, nativeTrainingGeometryFromLayout(program.layout()), program.digest(),
    program.layoutDigest(), program.initializerDigest(), frozenDigest, trainingDigest,
    graphDigest, sf::parameterByteSizes(program.layout())));
  if (plan->bucketBytes != std::vector<std::uint64_t>{kTrainableBytes})
    throw std::runtime_error("expected one 1104-byte trainable bucket");
  const auto bus = std::make_shared<tests::PartialBus>();
  // Like DiTrainingDp, the local bus delivers the complete encoded object
  // as one segment. V3 admission verifies this metadata on each peer read.
  const auto io = std::make_shared<tests::CancellableBusDependencyIo>(
    bus, [] (const DependencyEdge&, TensorBundle& bundle) {
      bundle.expectedSegments = 1;
      bundle.expectedBytes = bundle.payload.size();
      return true;
    });
  const auto observer = std::make_shared<CommitObserver>(
    *plan, root.parent_path() / (fedAvg ? "fedavg-checkpoints" : "dp-checkpoints"));
  struct Sessions
  {
    std::vector<std::unique_ptr<NativeTrainingSession>> all;
    ~Sessions()
    {
      for (const auto& session : all)
        session->release();
    }
  } sessions;
  const std::string requestId = fedAvg ? "/digits-fedavg" : "/digits-dp";
  for (const auto& role : roles) {
    NativeTrainingSession::Admission admission;
    admission.plan = plan;
    admission.binding = nativeTrainingRoleBindingFor(*plan, role.roleIndex);
    admission.program = program;
    admission.role = plan->roles().at(role.roleIndex);
    admission.requestId = requestId;
    admission.attemptEpoch = sf::ATTEMPT_EPOCH;
    admission.adapterId = "onnxruntime-cpu";
    admission.trainingRunner = runner;
    admission.shards = std::make_shared<NativeTrainingDirectoryShardSource>(
      root, admission.binding.shards, plan->geometry,
      NativeTrainingDirectoryShardSource::Limits{role.shard.count, 1U << 20});
    const sf::Projection projection{*plan, requestId, admission.binding.planDigest};
    auto transport = sf::makeTransport(projection, role.roleIndex, io, requestId);
    if (role.roleIndex == 0) {
      auto& ports = admission.checkpointing;
      ports.store = observer->store;
      ports.publisher = observer;
      ports.saverIdentity = "/provider-" + admission.role;
      ports.producerPrefix = ports.saverIdentity + "/training";
    }
    auto session = std::make_unique<NativeTrainingSession>(std::move(admission));
    session->attachTransport(std::move(transport));
    session->setProgressSink([observer, role, fedAvg, current = session.get()]
                             (const NativeTrainingProgressReport& progress) {
      if (progress.phase != "applied")
        return;
      const auto step = progress.completed;
      const auto data = nativeParseJson(progress.details);
      const auto expectedRows = fedAvg ? role.shard.count * step :
        role.roleIndex == 0 ? 24 * step : (step / 3) * 56 + (step % 3) * 19;
      const auto expectedBatches = fedAvg ? (role.roleIndex == 0 ? 23 : 18) * step : step;
      if (step != observer->commits.size() + 1 || current->committedVersion() != step ||
          data.at("local_valid_samples") != expectedRows || data.at("local_batch") != expectedBatches)
        throw std::runtime_error("unexpected training progress for " + current->role() +
                                 " at version " + std::to_string(step));
      if (role.roleIndex == 0)
        observer->meanLoss = current->globalRoundLoss();
    });
    sessions.all.push_back(std::move(session));
  }
  for (std::size_t pass = 0; pass < 4096; ++pass) {
    bool complete = true;
    for (const auto& session : sessions.all) {
      if (!session->terminal())
        session->advance();
      complete = complete && session->terminal();
    }
    if (complete)
      break;
  }
  auto& commits = observer->commits;
  if (commits.size() != spec.totalSteps())
    throw std::runtime_error("missing a production commit in " + requestId);
  const auto digest = nativeTrainingParameterDigest(program.layout(), commits.back().state.parameters);
  for (const auto& session : sessions.all) {
    const auto& bytes = session->terminalResult();
    const auto result = nativeParseJson(std::string(bytes.begin(), bytes.end()));
    if (result.at("parameter_digest") != digest || result.at("final_version") != spec.totalSteps() ||
        result.at("frozen_base_digest") != frozenDigest)
      throw std::runtime_error("session result differs from last commit in " + requestId);
  }
  return std::move(commits);
}

/** Comparison of one flat FP32 product vector with the FP64 reference under
 *  `atol + rtol * |reference|`.  `maxExcess` is max(diff - allowed); it is
 *  non-positive exactly when every element is inside the bound, and
 *  `outside` counts the elements that are not. */
struct ToleranceReport
{
  double maxAbsDiff = 0.0;
  double maxExcess = -1e300;
  std::size_t outside = 0;
  std::size_t first = 0;
  bool firstFound = false;
};

ToleranceReport
compareValues(const std::vector<float>& actual, const std::vector<double>& expected,
              double atol, double rtol)
{
  ToleranceReport result;
  const auto count = std::min(actual.size(), expected.size());
  for (std::size_t i = 0; i < count; ++i) {
    const double diff = std::fabs(static_cast<double>(actual[i]) - expected[i]);
    const double allowed = atol + rtol * std::fabs(expected[i]);
    result.maxAbsDiff = std::max(result.maxAbsDiff, diff);
    result.maxExcess = std::max(result.maxExcess, diff - allowed);
    if (!std::isfinite(diff) || diff > allowed) {
      ++result.outside;
      if (!result.firstFound) {
        result.firstFound = true;
        result.first = i;
      }
    }
  }
  if (actual.size() != expected.size())
    result.outside = std::max<std::size_t>(result.outside, 1);
  return result;
}

/** Number of elements outside the accumulated tolerance of a wrong variant. */
std::size_t
outsideCount(const std::vector<float>& actual, const DigitsState& alternative)
{
  std::size_t count = 0;
  const auto check = [&] (const std::vector<double>& values, std::size_t offset) {
    for (std::size_t i = 0; i < values.size(); ++i) {
      const double diff = std::fabs(static_cast<double>(actual[offset + i]) - values[i]);
      if (diff > kAccumulatedAtol + kAccumulatedRtol * std::fabs(values[i]))
        ++count;
    }
  };
  check(alternative.a1, 0);
  check(alternative.b1, 128);
  check(alternative.a2, 192);
  check(alternative.b2, 256);
  return count;
}

/** Rows of one role's shard padded to the fixed 32-row graph capacity. */
std::vector<float>
paddedFeatures(const std::vector<DigitsSample>& samples, std::size_t begin, std::size_t rows)
{
  std::vector<float> padded(static_cast<std::size_t>(kSampleCapacity) * kFeatureWidth, 0.0F);
  for (std::size_t row = 0; row < rows; ++row)
    for (std::size_t column = 0; column < kFeatureWidth; ++column)
      padded[row * kFeatureWidth + column] = samples[begin + row].features[column];
  return padded;
}

/** Check every committed version, including its pre-update mean loss and a
 *  fixed validation batch. Fail on the first divergent layer or logit. */
void
checkCommit(const std::string& mode, const Commit& commit, double referenceLoss,
            const DigitsState& reference, const TrainingLocalExecutor& executor,
            const DigitsBase& base, const std::vector<DigitsSample>& validation)
{
  const auto version = commit.state.updates;
  const auto atol = version == 1 ? kSingleStepAtol : kAccumulatedAtol;
  const auto rtol = version == 1 ? kSingleStepRtol : kAccumulatedRtol;
  const auto tag = mode + " version=" + std::to_string(version);
  const auto lossError = std::fabs(commit.meanLoss - referenceLoss);
  if (!std::isfinite(lossError) || lossError > atol + rtol * std::fabs(referenceLoss))
    throw std::runtime_error(tag + " loss=" + std::to_string(commit.meanLoss) +
                             " reference=" + std::to_string(referenceLoss));

  const auto params = compareValues(commit.state.parameters, flattenDouble(reference), atol, rtol);
  if (params.outside != 0) {
    const auto i = params.first;
    const auto offset = i < 128 ? 0 : i < 192 ? 128 : i < 256 ? 192 : 256;
    const auto factor = i < 128 ? "A1" : i < 192 ? "B1" : i < 256 ? "A2" : "B2";
    throw std::runtime_error(tag + " " + factor + "[" + std::to_string(i - offset) +
                             "] actual=" + std::to_string(commit.state.parameters.at(i)) +
                             " reference=" + std::to_string(flattenDouble(reference).at(i)));
  }
  const auto batch = rowsOf(validation, 0, kSampleCapacity);
  std::vector<double> w1;
  std::vector<double> w2;
  effectiveWeights(base, reference, w1, w2);
  const auto logits = executor.predict(commit.state, paddedFeatures(validation, 0, kSampleCapacity),
                                       kSampleCapacity);
  const auto expected = forwardLogits(w1, w2, batch.features, batch.rows);
  const auto prediction = compareValues(logits, expected, atol, rtol);
  if (prediction.outside != 0) {
    const auto i = prediction.first;
    throw std::runtime_error(tag + " logits row=" + std::to_string(i / kLabelWidth) +
                             " class=" + std::to_string(i % kLabelWidth));
  }
  std::printf("%s loss=%.12g ref=%.12g loss_abs_diff=%.6g param_max_abs_diff=%.6g "
              "logit_max_abs_diff=%.6g\n", tag.c_str(), commit.meanLoss, referenceLoss,
              lossError, params.maxAbsDiff, prediction.maxAbsDiff);
}

/** Sum of FP64 per-row cross entropies over a DP step's rows at `state`. */
double
referenceDpLoss(const DigitsBase& base, const DigitsState& state,
                const std::vector<DigitsSample>& role0,
                const std::vector<DigitsSample>& role1, std::size_t step)
{
  const auto group = step / 3;
  const auto position = step % 3;
  const auto begin = group * 56 + (position == 0 ? 0 : position == 1 ? 19 : 38);
  const auto role0Rows = rowsOf(role0, 24 * step, 24);
  const auto role1Rows = rowsOf(role1, begin, position == 2 ? 18 : 19);
  std::vector<double> w1;
  std::vector<double> w2;
  effectiveWeights(base, state, w1, w2);
  double sum = 0.0;
  for (const auto* rows : {&role0Rows, &role1Rows}) {
    const auto logits = forwardLogits(w1, w2, rows->features, rows->rows);
    for (const auto value : rowCrossEntropy(logits, rows->labels, rows->rows))
      sum += value;
  }
  return sum;
}

/** FP64 replay of one FedAvg local epoch (per-batch mean gradient applied by
 *  plain SGD, the tail batch kept).  Returns the local state and the sum of
 *  the per-batch losses measured before each update. */
struct LocalEpochReference
{
  DigitsState state;
  double lossSum = 0.0;
};

LocalEpochReference
referenceFedAvgEpoch(const DigitsBase& base, const DigitsState& start,
                     const std::vector<DigitsSample>& samples)
{
  LocalEpochReference result;
  result.state = start;
  for (std::size_t offset = 0; offset < samples.size(); offset += kBatchRows) {
    const auto count = std::min<std::size_t>(kBatchRows, samples.size() - offset);
    const auto rows = rowsOf(samples, offset, count);
    std::vector<double> w1;
    std::vector<double> w2;
    effectiveWeights(base, result.state, w1, w2);
    const auto logits = forwardLogits(w1, w2, rows.features, rows.rows);
    for (const auto value : rowCrossEntropy(logits, rows.labels, rows.rows))
      result.lossSum += value;
    const auto gradient = loraGradientSum(base, result.state, rows.features, rows.labels,
                                         rows.rows);
    applyGradient(result.state, gradient, kLearningRate, 1.0 / static_cast<double>(count));
  }
  return result;
}

/** True once any element in [begin, end) differs from the initial state. */
bool
factorMoved(const std::vector<float>& current, const std::vector<double>& initial,
            std::size_t begin, std::size_t end)
{
  for (std::size_t i = begin; i < end; ++i)
    if (static_cast<double>(current[i]) != initial[i])
      return true;
  return false;
}

} // namespace

int
main(int argc, char** argv) try
{
  std::filesystem::path dataDirectory = "/home/tma1/NDN/ndnsf-cache/spec294-digits";
  std::filesystem::path workRoot;
  for (int index = 1; index < argc; ++index) {
    const std::string option = argv[index];
    if (option == "--data-dir" && index + 1 < argc) dataDirectory = argv[++index];
    else if (option == "--work-root" && index + 1 < argc) workRoot = argv[++index];
    else {
      std::cerr << "usage: rehearse-optdigits-training [--data-dir DIR] [--work-root DIR]\n";
      return 2;
    }
  }
  const bool temporaryRoot = workRoot.empty();
  if (temporaryRoot)
    workRoot = std::filesystem::path("/tmp/digits-rehearsal-" + std::to_string(::getpid()));
  if (!std::filesystem::create_directories(workRoot))
    throw std::runtime_error("use a fresh rehearsal work directory");
  std::filesystem::permissions(workRoot, std::filesystem::perms::owner_all);
  struct WorkRootGuard
  {
    std::filesystem::path path;
    bool remove = false;
    ~WorkRootGuard()
    {
      if (remove) {
        std::error_code error;
        std::filesystem::remove_all(path, error);
      }
    }
  } guard{workRoot, temporaryRoot};

  bool failed = false;
  const auto require = [&failed] (bool condition, const std::string& message) {
    if (!condition) {
      std::cerr << "FAILED: " << message << "\n";
      failed = true;
    }
  };

  const auto dataset = buildDigitsDataset(dataDirectory);
  const auto baseTraining = trainFrozenBase(dataset.base);
  const auto base = baseTraining.base;
  const auto adapter = initialAdapter();
  const auto layout = digitsLayout();

  // --- Data identity and split -------------------------------------------------
  require(dataset.base.size() == kBaseSamples && dataset.role0.size() == kRoleRows0 &&
          dataset.role1.size() == kRoleRows1 && dataset.validation.size() == kValidationRows &&
          dataset.test.size() == kTestFileRows,
          "digit split row counts differ from the recipe");
  std::printf("DATA training_sha256=%s test_sha256=%s\n",
              dataset.trainingSha256.c_str(), dataset.testSha256.c_str());
  std::printf("SPLIT base=%zu role0=%zu role1=%zu validation=%zu test=%zu\n",
              dataset.base.size(), dataset.role0.size(), dataset.role1.size(),
              dataset.validation.size(), dataset.test.size());
  std::printf("IDS base=%s role0=%s role1=%s validation=%s test=%s\n",
              idsDigest(dataset.base).c_str(), idsDigest(dataset.role0).c_str(),
              idsDigest(dataset.role1).c_str(), idsDigest(dataset.validation).c_str(),
              idsDigest(dataset.test).c_str());
  std::printf("BASE_TRAIN_CE fp64=%.17g fp32=%.17g\n",
              baseTraining.finalTrainCeFp64, baseTraining.finalTrainCeFp32);

  // --- Graphs, program and real ORT runners -----------------------------------
  const auto trainPath = workRoot / "digits-train.onnx";
  const auto predictPath = workRoot / "digits-predict.onnx";
  {
    std::string wire;
    require(digitsTrainingModel(base).SerializeToString(&wire), "serialize training model");
    std::ofstream(trainPath, std::ios::binary).write(
      wire.data(), static_cast<std::streamsize>(wire.size()));
    require(digitsPredictionModel(base).SerializeToString(&wire), "serialize prediction model");
    std::ofstream(predictPath, std::ios::binary).write(
      wire.data(), static_cast<std::streamsize>(wire.size()));
  }
  std::string trainWire;
  std::string predictWire;
  {
    const auto read = [&] (const std::filesystem::path& path, std::string& into) {
      std::ifstream input(path, std::ios::binary);
      into.assign(std::istreambuf_iterator<char>(input),
                  std::istreambuf_iterator<char>());
    };
    read(trainPath, trainWire);
    read(predictPath, predictWire);
  }
  const auto trainRunner = createOnnxRunner(
    trainPath, {"X", "Y", "mask", "A1", "B1", "A2", "B2"},
    {"lossSum", "grad_A1", "grad_B1", "grad_A2", "grad_B2"}, "digits-training-output");
  const auto predictRunner = createOnnxRunner(
    predictPath, {"X", "A1", "B1", "A2", "B2"}, {"logits"}, "digits-prediction-output");

  TrainingProgram program("train", "predict", layout,
                          {adapter.a1, adapter.b1, adapter.a2, adapter.b2});
  const std::vector<std::uint8_t> trainBytes(trainWire.begin(), trainWire.end());
  const std::vector<std::uint8_t> predictBytes(predictWire.begin(), predictWire.end());
  const auto frozenBaseDigest = program.validateSource(trainBytes, &predictBytes);
  std::printf("PROGRAM train_bytes=%zu predict_bytes=%zu frozen_base_digest=%s\n",
              trainBytes.size(), predictBytes.size(), frozenBaseDigest.c_str());
  require(frozenBaseDigest ==
            "sha256:492dbbadd923540c2ed6242118a567dcd49774cae9d0ea39323c734e3c809771",
          "frozen base digest differs from the installed prepare result");
  require(program.layout().parameterCount() == kTrainableParameters,
          "trainable parameter count is not 276");
  require(base.w1.size() == 2048 && base.w2.size() == 320,
          "frozen base FP32 sizes differ from the recipe");

  TrainingLocalExecutor executor(program, trainRunner,
    TrainingOptimizerConfig{TrainingOptimizerKind::Sgd, kLearningRate}, predictRunner);

  const auto shardRoot = workRoot / "shards";
  const std::vector<TrainingRoleAssignment> roles{
    prepareShard(shardRoot, 0, dataset.role0), prepareShard(shardRoot, 1, dataset.role1)};
  const auto trainingDigest = nativePlanningDigest(trainWire);
  NativeCanonicalSource source;
  source.modelBytes = trainBytes;
  const NativeAssemblyControl control{std::chrono::steady_clock::now() + std::chrono::seconds(60),
                                      [] {}, 8U << 20, 8U << 20};
  const auto graphDigest = canonicalOnnxSourceIdentity(source, control).graphDigest;
  std::printf("INPUT program=%s training=%s role0=%s role1=%s\n", program.digest().c_str(),
              trainingDigest.c_str(), roles[0].shard.digest.c_str(), roles[1].shard.digest.c_str());

  const auto initialProduct = executor.initialState();
  const auto referenceInitial = initialState(adapter);
  require(initialProduct.parameters.size() == kTrainableParameters,
          "initial product state does not carry 276 parameters");
  const auto initialFlat = flattenDouble(referenceInitial);
  const auto initialReport = compareValues(initialProduct.parameters, initialFlat,
                                           kSingleStepAtol, kSingleStepRtol);
  std::printf("INITIAL max_abs_diff=%.6g max_excess=%.6g outside(1e-5,1e-4)=%zu\n",
              initialReport.maxAbsDiff, initialReport.maxExcess, initialReport.outside);
  require(initialReport.outside == 0,
          "initial parameters differ from the FP64 initial adapter");

  const auto dp = collectCommits(program, trainRunner, shardRoot, frozenBaseDigest,
                                 trainingDigest, graphDigest, roles, false);
  auto reference = referenceInitial;
  for (std::size_t step = 0; step < kDpSteps; ++step) {
    const auto samples = 24 + kRole1GroupCounts[step % 3];
    const auto loss = referenceDpLoss(base, reference, dataset.role0, dataset.role1, step);
    applyDpStep(reference, base, dataset.role0, dataset.role1, step, DpVariant::Exact);
    checkCommit("DP2", dp.at(step), loss / static_cast<double>(samples), reference,
                executor, base, dataset.validation);
  }
  const auto& product = dp.back().state;
  const auto& dpFinal = reference;
  for (const auto& port : layout.parameters) {
    const auto begin = static_cast<std::size_t>(port.offset);
    const auto end = begin + static_cast<std::size_t>(port.shape[0] * port.shape[1]);
    const bool first = factorMoved(dp[0].state.parameters, initialFlat, begin, end);
    const bool second = factorMoved(dp[1].state.parameters, initialFlat, begin, end);
    require(first == (port.loraFactor == "B") && second,
            "unexpected first movement for DP-2 " + port.name);
    std::printf("DP2 %s moved_at_1=%d moved_at_2=%d\n", port.name.c_str(), first, second);
  }
  {
    const auto outside = [&] (const DigitsState& alternative) {
      return outsideCount(product.parameters, alternative);
    };
    const auto perRole = outside(dpReference(base, adapter, dataset.role0, dataset.role1,
                                             DpVariant::PerRoleMean));
    const auto foreign = outside(dpReference(base, adapter, dataset.role0, dataset.role0,
                                             DpVariant::Exact));
    const auto missingAlpha = outside(dpReference(base, adapter, dataset.role0, dataset.role1,
                                                  DpVariant::MissingAlpha));
    const auto frozenW2 = outside(dpReference(base, adapter, dataset.role0, dataset.role1,
                                              DpVariant::FrozenW2Backprop));
    std::printf("DP2 ALTERNATIVES outside(5e-5,5e-4): per_role_mean=%zu foreign_shard=%zu "
                "missing_alpha=%zu frozen_w2=%zu\n",
                perRole, foreign, missingAlpha, frozenW2);
    require(perRole > 0 && foreign > 0 && missingAlpha > 0 && frozenW2 > 0,
            "DP-2 result is indistinguishable from a wrong variant");
  }

  const auto fed = collectCommits(program, trainRunner, shardRoot, frozenBaseDigest,
                                  trainingDigest, graphDigest, roles, true);
  auto fedReference = referenceInitial;
  const double weight0 = static_cast<double>(dataset.role0.size());
  const double weight1 = static_cast<double>(dataset.role1.size());
  const double totalWeight = weight0 + weight1;
  for (std::size_t round = 0; round < kFedAvgRounds; ++round) {
    // Independent FP64 reference for this round.
    const auto before = fedReference;
    const auto epoch0 = referenceFedAvgEpoch(base, before, dataset.role0);
    const auto epoch1 = referenceFedAvgEpoch(base, before, dataset.role1);
    auto next = before;
    const auto mergeInto = [&] (std::vector<double>& into,
                                const std::vector<double>& committedValues,
                                const std::vector<double>& first,
                                const std::vector<double>& second) {
      for (std::size_t i = 0; i < into.size(); ++i)
        into[i] = committedValues[i] +
                  (weight0 / totalWeight) * (first[i] - committedValues[i]) +
                  (weight1 / totalWeight) * (second[i] - committedValues[i]);
    };
    mergeInto(next.a1, before.a1, epoch0.state.a1, epoch1.state.a1);
    mergeInto(next.b1, before.b1, epoch0.state.b1, epoch1.state.b1);
    mergeInto(next.a2, before.a2, epoch0.state.a2, epoch1.state.a2);
    mergeInto(next.b2, before.b2, epoch0.state.b2, epoch1.state.b2);
    fedReference = next;

    const auto lossReference = epoch0.lossSum + epoch1.lossSum;
    checkCommit("FEDAVG2", fed.at(round), lossReference / totalWeight, fedReference,
                executor, base, dataset.validation);
  }
  const auto& fedProduct = fed.back().state;
  const auto& fedFinal = fedReference;
  for (const auto& port : layout.parameters) {
    const auto begin = static_cast<std::size_t>(port.offset);
    const auto end = begin + static_cast<std::size_t>(port.shape[0] * port.shape[1]);
    require(factorMoved(fed.front().state.parameters, initialFlat, begin, end),
            "first full FedAvg epoch did not update " + port.name);
  }
  {
    const auto outside = [&] (const DigitsState& alternative) {
      return outsideCount(fedProduct.parameters, alternative);
    };
    const auto equal = outside(fedAvgReference(base, adapter, dataset.role0, dataset.role1,
                                               FedAvgVariant::EqualWeightDeltas));
    const auto dropped = outside(fedAvgReference(base, adapter, dataset.role0, dataset.role1,
                                                 FedAvgVariant::DroppedTail));
    const auto missingAlpha = outside(fedAvgReference(base, adapter, dataset.role0,
                                                      dataset.role1,
                                                      FedAvgVariant::MissingAlpha));
    const auto frozenW2 = outside(fedAvgReference(base, adapter, dataset.role0, dataset.role1,
                                                  FedAvgVariant::FrozenW2Backprop));
    const auto meanComposed = outside(fedAvgReference(base, adapter, dataset.role0,
                                                      dataset.role1,
                                                      FedAvgVariant::MeanComposedDelta));
    std::printf("FEDAVG2 ALTERNATIVES outside(5e-5,5e-4): equal_weight=%zu dropped_tail=%zu "
                "missing_alpha=%zu frozen_w2=%zu mean_composed_delta=%zu\n",
                equal, dropped, missingAlpha, frozenW2, meanComposed);
    require(equal > 0 && dropped > 0 && missingAlpha > 0 && frozenW2 > 0 && meanComposed > 0,
            "FedAvg-2 result is indistinguishable from a wrong variant");
  }

  // --- Final holdout evaluation through the prediction graph -------------------
  const auto fullMetrics = [&] (const TrainingLocalState& state, const DigitsState& reference,
                                const std::vector<DigitsSample>& samples) {
    std::vector<double> collected;
    collected.reserve(samples.size() * static_cast<std::size_t>(kLabelWidth));
    for (std::size_t begin = 0; begin < samples.size(); begin += kSampleCapacity) {
      const auto rows = std::min<std::size_t>(kSampleCapacity, samples.size() - begin);
      const auto padded = paddedFeatures(samples, begin, rows);
      const auto logits = executor.predict(state, padded, kSampleCapacity);
      for (std::size_t row = 0; row < rows; ++row)
        for (std::size_t label = 0; label < kLabelWidth; ++label)
          collected.push_back(
            static_cast<double>(logits[row * static_cast<std::size_t>(kLabelWidth) + label]));
    }
    const auto actual = computeMetrics(collected, holdoutLabels(samples));
    const auto expected = computeMetrics(stateLogits(base, reference, samples),
                                         holdoutLabels(samples));
    return std::pair<DigitsMetrics, DigitsMetrics>{actual, expected};
  };
  const auto reportMetrics = [&] (const char* label, const DigitsMetrics& actual,
                                  const DigitsMetrics& expected,
                                  const std::vector<DigitsSample>& samples) {
    const auto ceOk = std::fabs(actual.crossEntropy - expected.crossEntropy) <=
                      kAccumulatedAtol + kAccumulatedRtol * std::fabs(expected.crossEntropy);
    const auto accuracyOk = std::fabs(actual.accuracy - expected.accuracy) <=
                            1.0 / static_cast<double>(samples.size()) + 1e-12;
    std::printf("%s rows=%zu ce=%.17g ref_ce=%.17g accuracy=%.17g ref_accuracy=%.17g "
                "ce_ok=%d accuracy_ok=%d correct=[%zu,%zu,%zu,%zu,%zu,%zu,%zu,%zu,%zu,%zu] "
                "wrong=[%zu,%zu,%zu,%zu,%zu,%zu,%zu,%zu,%zu,%zu]\n",
                label, actual.rows, actual.crossEntropy, expected.crossEntropy,
                actual.accuracy, expected.accuracy, ceOk, accuracyOk,
                actual.correct[0], actual.correct[1], actual.correct[2], actual.correct[3],
                actual.correct[4], actual.correct[5], actual.correct[6], actual.correct[7],
                actual.correct[8], actual.correct[9],
                actual.wrong[0], actual.wrong[1], actual.wrong[2], actual.wrong[3],
                actual.wrong[4], actual.wrong[5], actual.wrong[6], actual.wrong[7],
                actual.wrong[8], actual.wrong[9]);
    require(actual.rows == samples.size(), std::string(label) + ": row count differs");
    require(ceOk && accuracyOk, std::string(label) + ": metrics differ from FP64 reference");
    return std::pair<double, double>{actual.crossEntropy, expected.crossEntropy};
  };

  // Zero adapter: W_eff = W0, so the prediction graph must reproduce the base.
  auto zeroProduct = initialProduct;
  {
    const auto zero = zeroState();
    zeroProduct.parameters = [&] {
      std::vector<float> flat;
      for (const auto value : zero.a1) flat.push_back(static_cast<float>(value));
      for (const auto value : zero.b1) flat.push_back(static_cast<float>(value));
      for (const auto value : zero.a2) flat.push_back(static_cast<float>(value));
      for (const auto value : zero.b2) flat.push_back(static_cast<float>(value));
      return flat;
    }();
  }
  const auto zeroStateReference = zeroState();
  const auto baseVal = fullMetrics(zeroProduct, zeroStateReference, dataset.validation);
  const auto baseTest = fullMetrics(zeroProduct, zeroStateReference, dataset.test);
  const auto baseValCe = reportMetrics("BASE_VAL", baseVal.first, baseVal.second,
                                       dataset.validation);
  const auto baseTestCe = reportMetrics("BASE_TEST", baseTest.first, baseTest.second,
                                        dataset.test);

  const auto dpVal = fullMetrics(product, dpFinal, dataset.validation);
  const auto dpTest = fullMetrics(product, dpFinal, dataset.test);
  const auto dpValCe = reportMetrics("DP2_VAL", dpVal.first, dpVal.second, dataset.validation);
  const auto dpTestCe = reportMetrics("DP2_TEST", dpTest.first, dpTest.second, dataset.test);

  const auto fedVal = fullMetrics(fedProduct, fedFinal, dataset.validation);
  const auto fedTest = fullMetrics(fedProduct, fedFinal, dataset.test);
  const auto fedValCe = reportMetrics("FEDAVG2_VAL", fedVal.first, fedVal.second,
                                      dataset.validation);
  const auto fedTestCe = reportMetrics("FEDAVG2_TEST", fedTest.first, fedTest.second,
                                       dataset.test);

  const auto dpDeltaVal = baseValCe.first - dpValCe.first;
  const auto dpDeltaTest = baseTestCe.first - dpTestCe.first;
  const auto fedDeltaVal = baseValCe.first - fedValCe.first;
  const auto fedDeltaTest = baseTestCe.first - fedTestCe.first;
  std::printf("DELTA_CE dp_val=%.17g dp_test=%.17g fed_val=%.17g fed_test=%.17g\n",
              dpDeltaVal, dpDeltaTest, fedDeltaVal, fedDeltaTest);
  require(dpDeltaVal > 0.0 && dpDeltaTest > 0.0 && fedDeltaVal > 0.0 &&
          fedDeltaTest > 0.0, "one of the four delta CE values is not positive");

  require(baseValCe.second > dpValCe.second && baseTestCe.second > dpTestCe.second &&
          baseValCe.second > fedValCe.second && baseTestCe.second > fedTestCe.second,
          "FP64 holdout loss did not improve");
  require(readRawFile(trainPath) == trainWire && readRawFile(predictPath) == predictWire,
          "a frozen graph changed during training");
  std::printf("RESULT %s\n", failed ? "FAILED" : "PASS");
  return failed ? 1 : 0;
}
catch (const std::exception& error) {
  std::cerr << "RESULT FAILED " << error.what() << '\n';
  return 1;
}
